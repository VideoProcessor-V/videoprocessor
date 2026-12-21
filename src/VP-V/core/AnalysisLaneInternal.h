// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Internal per-graph state and worker/cache types for AnalysisLane.
// Split out of AnalysisLane.h so callers that only hold/query AnalysisLane do not pull in
// LaneRunner.h or LaneGapChunk.h. Member declaration order in LaneState is FROZEN byte-for-byte
// (indHold first / destroyed last; table before runner / destroyed after runner). Pure C++14.
#include "AnalysisLane.h"
#include "LaneGapChunk.h"
#include "LaneRunner.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace VpSkeleton {

// ---------------------------------------------------------------------------------------------
// Lane GPU-compute products share the render thread's idle gap: an IGapWork adapter per product that
// calls runner.Step(id, budget) on the render thread.
// ---------------------------------------------------------------------------------------------

// LaneStepProgressed and the gap-chunk law: core/LaneGapChunk.h (one copy; S-3a's LaneSpareWork gap face calls the same law).
class LaneComputeGapWork : public IGapWork {
public:
    LaneComputeGapWork(LaneRunner* runner, ProductId id, Tier tier, double heavyMs, std::function<uint64_t()> nowUs)
        : runner_(runner), id_(id), tier_(tier), heavyMs_(heavyMs), nowUs_(std::move(nowUs))
    {
    }

    GapClass Class() const override { return GapClass::LaneCompute; }
    uint16_t Id() const override { return id_; }
    Tier WorkTier() const override { return tier_; }
    double HeavyMs() const override { return heavyMs_; }
    bool HasWork() const override { return !gap_.idle && runner_ != nullptr && runner_->Laned(id_); }
    // The gap-chunk law (core/LaneGapChunk.h): predict = max(measured, device prediction), halving on cap-no-fit, one Step per chunk.
    uint32_t PredictUs() const override { return gap_.PredictUs(runner_, id_); }
    void OnCapNoFit() override { gap_.OnCapNoFit(); }
    void RunChunk(uint32_t budgetUs) override { gap_.RunChunk(runner_, id_, budgetUs, nowUs_); }

    void Wake() { gap_.Wake(); }
    uint64_t Chunks() const { return gap_.chunks; }

private:
    LaneRunner* runner_;
    ProductId id_;
    Tier tier_;
    double heavyMs_;
    std::function<uint64_t()> nowUs_;
    LaneGapChunk gap_;
};

// ---------------------------------------------------------------------------------------------
// The per-graph state.
// ---------------------------------------------------------------------------------------------

struct LaneNodeInfo {
    bool sourceFrame = false;
    bool identical = true;
    bool reducedMode = false;
    std::string name;
};

struct CarriedCpuEntry {
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    VpIndicator::Stamp honoured;
    VpIndicator::CounterMask carryMask = 0;
};

class CarriedCpuCache {
public:
    void Put(ProductId id, uint64_t seq, std::shared_ptr<const std::vector<uint8_t>> bytes,
             const VpIndicator::Stamp& honoured, VpIndicator::CounterMask carryMask);

    std::shared_ptr<const std::vector<uint8_t>> Find(ProductId id, uint64_t seq, size_t expectedBytes,
                                                     const VpIndicator::Indicator* ind = nullptr) const;

    bool Copy(ProductId id, uint64_t seq, size_t expectedBytes, std::vector<uint8_t>* out,
              const VpIndicator::Indicator* ind = nullptr) const;

    bool CopyTo(ProductId id, uint64_t seq, uint8_t* dst, size_t n,
                const VpIndicator::Indicator* ind = nullptr) const;

    void Clear();

    void Erase(ProductId id, uint64_t seq);

    void EraseProduct(ProductId id);

    void EraseProductThrough(ProductId id, uint64_t upToSeq);

    void EraseSeq(uint64_t seq);

    void Snapshot(std::vector<std::pair<std::pair<ProductId, uint64_t>, CarriedCpuEntry>>& out) const;

    template <class KeepFn>
    void Prune(uint64_t sealedSeq, KeepFn keepOf)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = map_.begin(); it != map_.end();) {
            const uint64_t keep = keepOf(it->first.first);
            if (it->first.second + keep < sealedSeq)
                it = map_.erase(it);
            else
                ++it;
        }
    }

private:
    mutable std::mutex mutex_;
    std::map<std::pair<ProductId, uint64_t>, CarriedCpuEntry> map_;
};

struct LaneState {
    // Keeps the Indicator this state's runner reads alive (declared first: destroyed last). Null when the
    // lane was built on a raw pointer (tests); `indicator` always holds the live pointer either way.
    std::shared_ptr<VpIndicator::Indicator> indHold;
    VpIndicator::Indicator* indicator = nullptr;
    Graph graph;
    std::unique_ptr<LaneSourceRing> ring;
    std::unique_ptr<SlotTable> table;                 // (declared before the runner: destroyed after it)
    std::vector<std::unique_ptr<CpuBuffers>> bufs;    // per node index; null unless the node is CPU
    std::vector<LaneNodeInfo> info;                   // per node index
    std::vector<int> indexOfId;                       // ProductId -> node index, -1 none
    TierPlan plan;
    std::unique_ptr<LaneRunner> runner;
    std::array<std::vector<ProductId>, 4> workerOrder;   // per Backend: tier, then topological
    std::vector<std::unique_ptr<LaneComputeGapWork>> gapWorks;
    GapScheduler gap;
    std::vector<uint64_t> lateSeen;                   // per node index (render thread)
    std::vector<uint64_t> missSeen;                   // per node index (render thread)
    uint64_t firstSeq = 0;                            // the first frame this graph serves
    uint64_t nextExpectedRetire = 0;                  // next frame seq expected to retire or drop in order (render thread)
    uint64_t lastReleaseFence = 0;                    // FIX3-D2: monotonic max releaseFenceValue seen in OnFrameRetired (render thread)
    uint64_t generation = 0;                          // 1,2,3...: one per built state (LaneLease staleness check)
    std::string capsMismatch;                         // non-empty: the real plan's history caps differ from the trial's
    VpIndicator::Stamp builtStamp;                    // Indicator stamp GraphOwner::Update built this graph for
    VpIndicator::CounterMask discontinuityMask = 0;   // counters whose advance guarantees a discontinuity rebuild
    std::vector<std::pair<ProductId, uint64_t>> gpuCarried; // published GPU slots carried across a non-discontinuity rebuild
    std::atomic<bool> leaseBlocked{ false };          // set during RebuildCleanWithoutCarry so Lease() never serves stale slots

    ~LaneState();

    int IndexOf(ProductId id) const { return id < indexOfId.size() ? indexOfId[id] : -1; }
};

}  // namespace VpSkeleton
