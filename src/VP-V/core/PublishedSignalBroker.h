// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Part D1 (DESIGN-4K-FEED.md section A, step 2.1): general skeleton "published" signal
// ("tell me when product X of frame N is published") with subscribe and unsubscribe-and-wait.
//
// Threading & lifetime contract:
//   - Subscribe(host, product, cb) -> non-zero token (product == 0 matches any product for `host`).
//   - Notify(host, product, seq): snapshots matching subscribers under the broker mutex, increments
//     each entry's inFlight counter, releases the broker mutex BEFORE invoking any callback, then
//     decrements inFlight and notifies the CV when an unsubscribed entry finishes.
//   - UnsubscribeAndWait(token): removes the entry under the broker mutex, marks it inactive, and
//     blocks on the CV until every in-flight invocation for that token has returned (guaranteed zero
//     calls after UnsubscribeAndWait returns; safe against concurrent Notify on lane or P1CpuFill
//     threads). If invoked re-entrantly from its own callback thread, it marks inactive and waits
//     for all other threads' in-flight invocations to finish without self-deadlock.
//
// Pure C++14, zero Windows/GPU headers.

#include "Products.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace VpSkeleton {

class PublishedSignalBroker {
public:
    using Callback = std::function<void(ProductId, uint64_t)>;
    using ExceptionSink = std::function<void(const void*, ProductId, uint64_t, const char*)>;

    void SetExceptionSink(ExceptionSink sink)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        exceptionSink_ = std::move(sink);
    }

    uint64_t CallbackExceptions() const
    {
        return callbackExceptions_.load(std::memory_order_relaxed);
    }

    uint64_t Subscribe(const void* host, ProductId product, Callback cb)
    {
        if (!cb)
            return 0u;
        auto entry = std::make_shared<Entry>();
        entry->host = host;
        entry->product = product;
        entry->cb = std::move(cb);
        std::lock_guard<std::mutex> lock(mutex_);
        entry->token = ++nextToken_;
        entries_.push_back(entry);
        return entry->token;
    }

    void UnsubscribeAndWait(uint64_t token)
    {
        if (token == 0u)
            return;
        std::shared_ptr<Entry> removed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if ((*it)->token == token) {
                    removed = *it;
                    removed->active = false;
                    entries_.erase(it);
                    break;
                }
            }
        }
        if (!removed)
            return;
        const std::thread::id self = std::this_thread::get_id();
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&]() {
            if (removed->inFlight == 0u)
                return true;
            // Re-entrant self-unsubscribe guard: wait until all OTHER threads finish; never self-deadlock even with concurrent Notify calls.
            const uint32_t selfCalls = static_cast<uint32_t>(
                std::count(removed->inFlightThreads.begin(), removed->inFlightThreads.end(), self));
            return removed->inFlight <= selfCalls;
        });
    }

    void Notify(const void* host, ProductId product, uint64_t seq,
                const ExceptionSink& onException = ExceptionSink())
    {
        std::vector<std::shared_ptr<Entry>> targets;
        const std::thread::id self = std::this_thread::get_id();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            targets.reserve(entries_.size());
            try {
                for (const std::shared_ptr<Entry>& e : entries_) {
                    if (!e->active)
                        continue;
                    if (e->host != host)
                        continue;
                    if (e->product != 0u && e->product != product)
                        continue;
                    e->inFlightThreads.push_back(self);   // push BEFORE ++inFlight so bad_alloc cannot leak inFlight
                    ++e->inFlight;
                    targets.push_back(e);
                }
            } catch (...) {
                bool anyWake = false;
                for (const std::shared_ptr<Entry>& e : targets) {
                    if (e->inFlight > 0u)
                        --e->inFlight;
                    auto it = std::find(e->inFlightThreads.begin(), e->inFlightThreads.end(), self);
                    if (it != e->inFlightThreads.end())
                        e->inFlightThreads.erase(it);
                    if (!e->active)
                        anyWake = true;
                }
                if (anyWake)
                    cv_.notify_all();
                throw;
            }
        }
        if (targets.empty())
            return;
        struct ReleaseGuard {
            PublishedSignalBroker* broker;
            std::vector<std::shared_ptr<Entry>>* targets;
            std::thread::id self;
            ~ReleaseGuard() noexcept
            {
                bool anyWake = false;
                {
                    std::lock_guard<std::mutex> lock(broker->mutex_);
                    for (const std::shared_ptr<Entry>& e : *targets) {
                        if (e->inFlight > 0u)
                            --e->inFlight;
                        auto it = std::find(e->inFlightThreads.begin(), e->inFlightThreads.end(), self);
                        if (it != e->inFlightThreads.end())
                            e->inFlightThreads.erase(it);
                        if (!e->active)
                            anyWake = true;
                    }
                }
                if (anyWake)
                    broker->cv_.notify_all();
            }
        } guard{ this, &targets, self };
        auto reportException = [&](const char* what) noexcept {
            callbackExceptions_.fetch_add(1u, std::memory_order_relaxed);
            const char* msg = (what != nullptr && what[0] != '\0') ? what : "unknown exception";
            if (onException) {
                try {
                    onException(host, product, seq, msg);
                } catch (...) {
                }
                return;
            }
            ExceptionSink sinkCopy;
            try {
                std::lock_guard<std::mutex> lock(mutex_);
                sinkCopy = exceptionSink_;
            } catch (...) {
                return;
            }
            if (sinkCopy) {
                try {
                    sinkCopy(host, product, seq, msg);
                } catch (...) {
                }
            }
        };
        for (const std::shared_ptr<Entry>& e : targets) {
            if (!e->cb)
                continue;
            try {
                e->cb(product, seq);
            } catch (const std::exception& ex) {
                reportException(ex.what());
            } catch (...) {
                reportException("unknown exception");
            }
        }
    }

    size_t SubscriberCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    struct Entry {
        uint64_t token = 0;
        const void* host = nullptr;
        ProductId product = 0;
        Callback cb;
        bool active = true;
        uint32_t inFlight = 0;
        std::vector<std::thread::id> inFlightThreads;
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t nextToken_ = 0;
    std::vector<std::shared_ptr<Entry>> entries_;
    ExceptionSink exceptionSink_;
    std::atomic<uint64_t> callbackExceptions_{ 0 };
};

} // namespace VpSkeleton
