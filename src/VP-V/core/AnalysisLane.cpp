// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "AnalysisLaneInternal.h"
#include "VramUsers.h"

#include <DebugLog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "LaneRunnerImpl.inl"

namespace VpSkeleton {

#include "AnalysisLaneTypes.inl"
#include "AnalysisLaneCore.inl"
#include "AnalysisLaneFrameAndStatus.inl"
#include "AnalysisLaneCarryAndRegulator.inl"

// ---------------------------------------------------------------------------------------------
// LaneWorkerThreads
// ---------------------------------------------------------------------------------------------

bool LaneWorkerThreads::Start()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (running_.load(std::memory_order_acquire) || !lane_.Active())
        return false;
    stop_.store(false, std::memory_order_release);
    lane_.SetWorkersRunning(true);
    running_.store(true, std::memory_order_release);
    try {
        threads_.reserve(2);
        threads_.emplace_back([this]() { Loop(Backend::Ofa); });
        threads_.emplace_back([this]() { Loop(Backend::Cpu); });
    } catch (...) {
        stop_.store(true, std::memory_order_release);
        lane_.NotifyWake();
        for (std::thread& t : threads_)
            if (t.joinable())
                t.join();
        threads_.clear();
        running_.store(false, std::memory_order_release);
        lane_.SetWorkersRunning(false);
        throw;
    }
    return true;
}

void LaneWorkerThreads::Stop()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (!running_.load(std::memory_order_acquire))
        return;
    stop_.store(true, std::memory_order_release);
    lane_.NotifyWake();
    for (std::thread& t : threads_)
        if (t.joinable())
            t.join();
    threads_.clear();
    running_.store(false, std::memory_order_release);
    lane_.SetWorkersRunning(false);
}

void LaneWorkerThreads::Loop(Backend b)
{
    uint32_t consecutiveExceptions = 0u;
    while (!stop_.load(std::memory_order_acquire)) {
        try {
            const uint64_t seen = lane_.WakeCount();
            if (!lane_.StepWorker(b, 0, &stop_))
                if (!stop_.load(std::memory_order_acquire))
                    lane_.WaitWake(seen, 500u);
            consecutiveExceptions = 0u;
        } catch (const std::exception& e) {
            lane_.NoteWorkerException(b, e.what());
            ++consecutiveExceptions;
            if (!stop_.load(std::memory_order_acquire)) {
                if (consecutiveExceptions == 1u)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } catch (...) {
            lane_.NoteWorkerException(b, "unknown exception");
            ++consecutiveExceptions;
            if (!stop_.load(std::memory_order_acquire)) {
                if (consecutiveExceptions == 1u)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
}

} // namespace VpSkeleton
