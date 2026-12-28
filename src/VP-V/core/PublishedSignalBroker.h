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
//     threads). If invoked re-entrantly from its own callback thread, it marks inactive and returns
//     immediately without self-deadlock.
//
// Pure C++14, zero Windows/GPU headers.

#include "Products.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace VpSkeleton {

class PublishedSignalBroker {
public:
    using Callback = std::function<void(ProductId, uint64_t)>;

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
            // Re-entrant self-unsubscribe guard: never self-deadlock if a callback unsubscribes itself.
            if (removed->inFlight == 1u && removed->inFlightThread == self)
                return true;
            return false;
        });
    }

    void Notify(const void* host, ProductId product, uint64_t seq)
    {
        std::vector<std::shared_ptr<Entry>> targets;
        const std::thread::id self = std::this_thread::get_id();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const std::shared_ptr<Entry>& e : entries_) {
                if (!e->active)
                    continue;
                if (e->host != host)
                    continue;
                if (e->product != 0u && e->product != product)
                    continue;
                ++e->inFlight;
                e->inFlightThread = self;
                targets.push_back(e);
            }
        }
        if (targets.empty())
            return;
        struct ReleaseGuard {
            PublishedSignalBroker* broker;
            std::vector<std::shared_ptr<Entry>>* targets;
            ~ReleaseGuard() noexcept
            {
                bool anyWake = false;
                {
                    std::lock_guard<std::mutex> lock(broker->mutex_);
                    for (const std::shared_ptr<Entry>& e : *targets) {
                        if (e->inFlight > 0u)
                            --e->inFlight;
                        if (e->inFlight == 0u && !e->active)
                            anyWake = true;
                    }
                }
                if (anyWake)
                    broker->cv_.notify_all();
            }
        } guard{ this, &targets };
        for (const std::shared_ptr<Entry>& e : targets) {
            if (e->cb)
                e->cb(product, seq);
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
        std::thread::id inFlightThread{};
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t nextToken_ = 0;
    std::vector<std::shared_ptr<Entry>> entries_;
};

} // namespace VpSkeleton
