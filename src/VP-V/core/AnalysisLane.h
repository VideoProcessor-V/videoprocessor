// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "GapScheduler.h"
#include "Indicator.h"
#include "LaneGapChunk.h"
#include "LaneInterfaces.h"
#include "LaneLease.h"
#include "LaneRunner.h"
#include "ProductGraph.h"
#include "ProductSlots.h"
#include "Products.h"
#include "Regulator.h"
#include "SealPoint.h"
#include "VramGovernor.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Skeleton S3-S7: the analysis lane facade. THE one object the renderer will hold (null when
// analysis_lane = off: nothing is constructed, no hook does anything, no thread starts). It owns the
// per-graph state (graph, SlotTable, CpuBuffers per CPU node, LaneRunner, source ring, gap works) as a
// std::shared_ptr<LaneState> swapped with std::atomic_store at a rebuild: a lane worker takes the
// shared_ptr at the start of each step, so the old table dies with its last holder and is never freed
// under a worker. Pure C++14, no Windows, no GPU, no libplacebo; clocks are injected.
//
// HOST CALL SITES (generic, inert until the M2 H1 layer wires them; the renderer gets one line each):
//   capture/conversion thread  OnConvertedFrame          -> OnSourceFrame(view)
//   render thread, render start BeforeRender             -> while ((w = DeterministicWaitUs(seq, slack)) > 0)
//                                                             wait w us;   then OnRenderStart(seq, slack)
//   render thread, post-submit  AfterRender              -> OnPostSubmitGap(gapEndUs)
//   render thread, present done retired                  -> OnFrameRetired(seq, releaseFenceValue)
//   render thread, queue drop   frame never rendered     -> OnFrameDropped(seq)
//   render thread, per frame    PassTimers + slack       -> OnFrameTiming(seq, slackMs, renderOnlyMs, missed)
//   render thread, source cut   source stats cut event   -> OnCut()
//   render thread, settings     OnSettings               -> Configure(settings, registry, consumers, ...)
//   render thread, status       GetModuleStatus          -> StatusLines()
//   render thread, fallbacks    FallbackStatus sync      -> Fallbacks()   (FallbackCatalog::Sync each)
//   render thread, diagnostics  DiagnosticHistory        -> RegulatorTraces(), the regulator decisions
//   walk call site              active-picture walk      -> EffectiveWalk() (Original = Bill's walk)
//   OFA / CPU worker threads    LaneWorkerThreads        -> StepWorker(Ofa | Cpu, budgetUs) in a loop
//   keys (M2 H2 settings hook)  analysis_lane, analysis_lane_chunk_us, analysis_lane_deterministic,
//                               analysis_lane_test_wait_ms, source_stats_walk -> LaneSettings::Parse
//
// PRODUCER / SOURCE CONTRACT. (1) A SourceFrameView handed to OnSourceFrame owns its planes through
// keepAlive: the lane copies the view for the whole of a job, so the host may recycle the planes
// the moment every copy is released (ring overwrite, OnFrameDropped, job end), never earlier.
// (2) An ILaneProducer's Begin may follow an unfinished job of a previous graph's runner (a graph
// swap re-registers the same producer with the new runner): Begin resets ALL job state. Device work of
// that abandoned job lands in the OLD graph's buffers, which the host keeps until the old LaneState
// (and so its last holder) is released.
//
// Timing decides WHEN lane work runs, never WHAT a product contains: every product is the pure
// function of the frame and its inputs; the live (in-render) form is bit-identical for CPU products.
namespace VpSkeleton {

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------

struct LaneSettings {
    enum class Mode : uint8_t { Off, Shadow, On };
    enum class Det : uint8_t { Auto, On, Off };

    Mode mode = Mode::Off;                   // OD 11-29 (1), restoring OD 11-11: off until camera acceptance (W6-1 paths kept for analysis_lane=on)
    uint32_t chunkUs = 0;                    // 0 = derived from the measured frame period
    Det deterministic = Det::Auto;           // Auto follows the host's deterministic run
    uint32_t testWaitUs = 0;                 // explicit bounded test wait for N1 (0 = none)
    VpLaneProducts::WalkSource walk = VpLaneProducts::WalkSource::Original;

    // One config key. False for an unknown key or an invalid value (the setting is left unchanged).
    bool Parse(const char* key, const char* value);

private:
    static bool EqI(const char* a, const char* b);
    static bool ParseUInt(const char* s, uint32_t maxValue, uint32_t* out);
};

// ---------------------------------------------------------------------------------------------
// The source ring: the views the lane reads. Capacity = the graph's framesInFlight. The host keeps
// the planes valid until OnFrameRetired / OnFrameDropped. Workers read through a mutex; the render
// thread reads lock-free through a seqlock mirror (it never takes the mutex).
//
// LOCK ORDER: a view's keepAlive deleter is host code (typically a pool release that takes the pool's
// own lock). It can run on ANY thread that drops the last copy: the capture thread (Store overwrite),
// the render thread (Drop, OnFrameRetired, an old LaneState's destruction), or a lane worker
// (LaneRunner::ReleaseSource). It must be thread-safe, and the ring never runs it under its mutex: a
// displaced view is moved into a local and destroyed after the lock is released, so a deleter may even
// call back into the ring.
// ---------------------------------------------------------------------------------------------

class LaneSourceRing {
public:
    explicit LaneSourceRing(size_t capacity);

    size_t Capacity() const { return cap_; }

    void Store(const SourceFrameView& v);

    // The frame will never be rendered: the ring lets go of its copy (the planes live on in any lane
    // job's own copy until the job ends).
    void Drop(uint64_t seq);

    // Let go of every held frame (the ring of a graph that was swapped out: the new ring carries the
    // frames on, so the host pool is not held twice). The copies die outside the lock.
    void Clear();

    // Worker side (mutex): COPIES the held view of seq into *out (the copy owns the planes through
    // its keepAlive, so a later overwrite or drop cannot free them under the caller). False: not held.
    bool Find(uint64_t seq, SourceFrameView* out) const;

    // Safe pinned lookup: delegates to Find() so no caller can obtain an unpinned raw luma pointer
    // that a concurrent Store() overwrite could free mid-read.
    bool TryGet(uint64_t seq, SourceFrameView* out) const;

    bool Newest(uint64_t* out) const;

    // Carry the held frames over from the ring of the previous graph (ascending seq).
    void CopyFrom(const LaneSourceRing& other);

private:
    static constexpr uint64_t kInvalid = ~uint64_t(0);
    struct Mirror {
        std::atomic<uint64_t> seq;
        std::atomic<uintptr_t> luma{ 0 };
        std::atomic<uint32_t> width{ 0 };
        std::atomic<uint32_t> height{ 0 };
        std::atomic<uint32_t> stride{ 0 };
        std::atomic<uint32_t> shift{ 0 };
    };

    const size_t cap_;
    mutable std::mutex mutex_;
    std::vector<SourceFrameView> views_;
    std::vector<char> has_;
    std::vector<Mirror> mirror_;
    bool any_ = false;
    uint64_t newest_ = 0;
};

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

    int IndexOf(ProductId id) const { return id < indexOfId.size() ? indexOfId[id] : -1; }
};

// ---------------------------------------------------------------------------------------------
// C9 commit A: the published read of a CPU product by an OUTSIDE worker (doc 93 C9P s2b).
// ---------------------------------------------------------------------------------------------

// A seqlock on the slot word, with the public SlotSet calls only (no pin, nothing written): Read(seq, allowPublished)
// names the ring slot of a Published / Sealed result; `pass(bytes, n)` reads it; then, after an acquire fence, the slot
// must still name the same ring slot for the same frame (Published / Sealed) under the same lane-header claim generation.
// Otherwise the lane (or the render's release) reused the slot during the pass: Recycled, and whatever `pass` produced is
// discarded by the caller. A result is a pure function of the frame, so an unchanged word means unchanged bytes. Any thread.
// Memory order: the read side relies on the writer's claim CAS (an acq_rel / seq_cst RMW on the slot word) being ordered before its
// plain ring writes - true on x86 (TSO: stores are not reordered with an earlier locked RMW). On a weakly ordered CPU (ARM)
// that is not enough: the writer needs a release fence after the claim (and the reader's acquire fence stays), else a pass
// could see new bytes under the old word. VP builds x64 only today; revisit before any ARM build.
inline bool SlotBlocksCarried(const SlotSet& set, uint64_t seq)
{
    if (seq > kSlotSeqMask - set.Ring())
        return true;
    const SlotWord w = set.WordFor(seq);
    const uint64_t mine = seq + set.Ring();
    if (w.seq != mine)
        return false;
    return w.state == SlotState::Claimed
        || w.state == SlotState::Writing
        || w.state == SlotState::Rejected
        || w.state == SlotState::RejectedLaneOwned
        || w.state == SlotState::Abandoned;
}

inline bool SlotBlocksCarriedWrite(const SlotSet& set, uint64_t seq)
{
    if (seq > kSlotSeqMask - set.Ring())
        return true;
    const SlotWord w = set.WordFor(seq);
    const uint64_t mine = seq + set.Ring();
    if (w.seq != mine)
        return false;
    return w.state == SlotState::Writing
        || w.state == SlotState::Rejected
        || w.state == SlotState::RejectedLaneOwned
        || w.state == SlotState::Abandoned;
}

inline bool PublishedSlotValid(const SlotSet& set, uint64_t seq,
                               const VpIndicator::Indicator* indicator = nullptr,
                               VpIndicator::CounterMask readsMask = ~VpIndicator::CounterMask(0))
{
    if (indicator != nullptr && indicator->HandedOver())
        return false;
    const PublishedSlotView v = set.PublishedViewOf(seq);
    if (!v.present)
        return false;
    if (indicator != nullptr) {
        const VpIndicator::Stamp cur = indicator->StampOf(seq);
        const VpIndicator::CounterMask mask = readsMask != ~VpIndicator::CounterMask(0) ? readsMask : v.reads;
        if (indicator->HandedOver() || !v.hasStamp || !VpIndicator::SameFor(v.honoured, cur, mask))
            return false;
    }
    return true;
}

template <class Pass>
inline PublishedRead ReadPublishedBytes(const SlotSet& set, const CpuBuffers& bufs, uint64_t seq, Pass&& pass,
                                        const VpIndicator::Indicator* indicator = nullptr,
                                        VpIndicator::CounterMask readsMask = ~VpIndicator::CounterMask(0))
{
    if (indicator != nullptr && indicator->HandedOver())
        return PublishedRead::Recycled;
    const PublishedSlotView v0 = set.PublishedViewOf(seq);
    const bool isLane = v0.present && UsesLaneHeader(v0.state);
    const bool isLive = v0.present && UsesLiveHeader(v0.state);
    if ((!isLane && !isLive) || v0.index < 0 || static_cast<uint16_t>(v0.index) >= (isLane ? set.Ring() : set.LivePool()))
        return PublishedRead::Absent;
    pass(isLane ? bufs.Ring(size_t(v0.index)) : bufs.Live(size_t(v0.index)), bufs.Bytes());
    std::atomic_thread_fence(std::memory_order_acquire);
    const PublishedSlotView v1 = set.PublishedViewOf(seq);
    const bool same = v1.present && (isLane ? UsesLaneHeader(v1.state) : UsesLiveHeader(v1.state))
                      && v1.index == v0.index && v1.seq == seq && v1.gen == v0.gen && v1.cgen == v0.cgen;
    if (!same)
        return PublishedRead::Recycled;
    // B6 M-1 / MED-4: verify the atomically snapshotted honoured stamp (read inside PublishedViewOf with zero
    // non-atomic header access) against Indicator::StampOf(seq) so unchanged-dims seeks never return stale bytes.
    if (indicator != nullptr) {
        const VpIndicator::Stamp cur = indicator->StampOf(seq);
        const VpIndicator::CounterMask mask = readsMask != ~VpIndicator::CounterMask(0) ? readsMask : v0.reads;
        if (indicator->HandedOver() || !v0.hasStamp || !VpIndicator::SameFor(v0.honoured, cur, mask))
            return PublishedRead::Recycled;
    }
    return PublishedRead::Copied;
}

// The same through a lease (AnalysisLane::Lease / IExternalDemand::LeaseFor of product `id`: the lease holds the state, so
// the table and the bytes ring live for the call). `needBytes` must equal the product's buffer size (a different source
// size is Absent, never a partial copy). Any thread.
template <class Pass>
inline PublishedRead ReadPublishedBytes(const LaneLease& lease, ProductId id, uint64_t seq, size_t needBytes, Pass&& pass)
{
    if (!lease.Valid() || lease.bytes == nullptr || lease.bytes->Bytes() != needBytes)
        return PublishedRead::Absent;
    const SlotSet* set = lease.table->Find(id);
    if (set == nullptr)
        return PublishedRead::Absent;
    const Node* node = lease.table->NodeOf(id);
    return ReadPublishedBytes(*set, *lease.bytes, seq, std::forward<Pass>(pass),
                              lease.indicator, node != nullptr ? node->reads : ~VpIndicator::CounterMask(0));
}

// P1's engine half of frame `seq` (source `src`) from a lease of kP1HalfLuma: Engine8Half of the published half plane into
// `out` (HalfDim(w) x HalfDim(h) bytes). Exact for the lane's 10-bit tap views (msbShift 6). On Absent / Recycled `out`
// holds nothing usable. Any thread.
PublishedRead ReadPublishedEngine8(const LaneLease& lease, uint64_t seq, Dims src, uint8_t* out);

// The published-engine-view hook (LaneInterfaces.h PublishedEngine8Fn) over a lease source: each call takes the CURRENT lease
// of P1 from `leases` (IExternalDemand::LeaseFor(host, kP1HalfLuma) at the hand-off), so a rebuilt lane is followed.
PublishedEngine8Fn PublishedEngine8Of(LaneLeaseSource leases);

// ---------------------------------------------------------------------------------------------
// The facade.
// ---------------------------------------------------------------------------------------------

class AnalysisLane {
public:
    using CpuLiveCompute = std::function<bool(const Node&, const SourceFrameView*,
                                              const std::array<const uint8_t*, kMaxInputs>&, uint8_t*, size_t)>;
    using LiveFill = std::function<bool(const Node&, uint64_t, int, Header&, uint32_t)>;

    // `indicator` is the host's central Indicator (not owned; may be null: the lane is then unavailable).
    // Resync Q0 (plan 50 gap G3): the lane holds the Indicator by SHARED HANDLE (BindIndicator, rebound on an era
    // change by FrameSeal) and, with SetExternalSeal(true), never seals it itself: FrameSeal owns the one seal per
    // frame and calls OnSealed(seq, changed). The raw-pointer constructor is the standalone path (the lane seals
    // itself in OnRenderStart); it is kept for the lane's existing tests and must not be used next to a FrameSeal.
    AnalysisLane(VpIndicator::Indicator* indicator, std::function<uint64_t()> nowUs);
    AnalysisLane(std::shared_ptr<VpIndicator::Indicator> indicator, std::function<uint64_t()> nowUs);
    ~AnalysisLane();
    AnalysisLane(const AnalysisLane&) = delete;
    AnalysisLane& operator=(const AnalysisLane&) = delete;

    // The frame-bound source-resolution monitor's readiness (Monitor::ReadyFor), consulted by
    // DeterministicWaitUs after the lane's own products. `onMissed` runs once per frame whose bound ran
    // out (Monitor::NoteWaitMissed). Setup / render thread. Null = none (today's behaviour).
    void SetReadyProbe(std::function<bool(uint64_t)> ready, std::function<void()> onMissed)
    {
        readyProbe_ = std::move(ready);
        readyMissed_ = std::move(onMissed);
    }
    uint64_t ReadyProbeMisses() const { return readyProbeMisses_; }

    // ---- FrameSeal integration (render thread) ----

    // Rebind the lane to a (new-era) Indicator. A state built on the previous Indicator keeps it alive through
    // LaneState::indHold, so a worker never reads a destroyed Indicator; the next Configure rebuilds the graph
    // (the era is part of the graph key) on the new one. The first observation after a rebind is not a change.
    void BindIndicator(const std::shared_ptr<VpIndicator::Indicator>& indicator);
    // True between BindIndicator and the rebuild at the next OnRenderStart.
    bool RebuildPending() const { return rebuildPending_; }
    uint64_t RebindRebuilds() const { return rebindRebuilds_; }
    // FrameSeal owns the seal: OnRenderStart no longer seals; the lane learns the frame's changed mask
    // through OnSealed (called by FrameSeal before OnRenderStart of the same frame).
    void SetExternalSeal(bool on) { externalSeal_ = on; }
    bool ExternalSeal() const { return externalSeal_; }
    // When enabled by a host that drives Configure on NeedsDiscontinuityRebuild(seq), ahead workers and
    // RunAheadNow defer frames whose Indicator::StampOf(seq) already moved past this graph's built discontinuity
    // stamp (kSettings* / kRebase* / era), avoiding duplicate computes on a doomed pre-discontinuity graph.
    void SetDeferAheadOnDiscontinuity(bool on) { deferAheadOnDiscontinuity_ = on; }
    bool DeferAheadOnDiscontinuity() const { return deferAheadOnDiscontinuity_; }
    // Render thread: true when Indicator::StampOf(seq) has moved past the active state's built discontinuity stamp.
    bool NeedsDiscontinuityRebuild(uint64_t seq) const;
    // Render thread. `changed` is FrameSeal's SealAndObserve result for `seq`.
    void OnSealed(uint64_t seq, VpIndicator::CounterMask changed);
    // The resync storm hold (Shadow::StormSafeSettings().laneT0): while held the regulator is kept at the
    // conservative floor (T0). Released when the storm ends; the regulator then recovers as usual.
    void SetStormHold(bool held);
    bool StormHold() const { return stormHold_; }
    uint64_t StormHoldEngagements() const { return stormHoldEngagements_; }
    uint64_t IndicatorRebinds() const { return indicatorRebinds_; }
    // OnRenderStart calls in external-seal mode whose frame was not sealed by FrameSeal first (a wiring bug:
    // counted, never silently sealed twice).
    uint64_t ExternalSealMisses() const { return externalSealMisses_; }

    // ---- setup (before the lane threads start) ----

    // Setup only: before the lane worker threads start (LaneWorkerThreads::Start marks them). A product
    // WITHOUT a producer gets no lane (it is in-render-only: the seal fills it live, nothing waits for
    // it, nothing counts it missing); register producers before Configure. A producer registered later
    // is wired into the live graph at once (not regulated until the next rebuild).
    void RegisterProducer(ILaneProducer* p);
    // Registered producers (tests / diagnostics): how many, and whether this exact object is one of them. Read-only; no behaviour reads them.
    size_t ProducerCount() const { return producers_.size(); }
    bool HasProducer(const ILaneProducer* p) const;
    // LaneWorkerThreads tells the lane whether its threads run (setup-order assertion and async CPU worker lead).
    void SetWorkersRunning(bool running);
    void SetGpuDispatcher(IGpuDispatcher* d) { dispatcher_ = d; }
    void SetLiveFill(LiveFill fill) { liveFill_ = std::move(fill); }
    void SetExternalLiveFill(LiveFill fill) { externalLiveFill_ = std::move(fill); }
    void RegisterCpuLiveCompute(ProductId id, CpuLiveCompute fn) { cpuLive_[id] = std::move(fn); }

    // ---- B1 GET-OR-COMPUTE-AND-PUBLISH (refs/126 s1.2; SkeletonAcquire.h / SkeletonAcquireLane.h) ----
    // The registered CPU live computes ARE the owning units' fills of their lane products: Acquire runs them through
    // ComputeCpuOwnerForm (the same RunCpuLive law as the seal's live fill, never a second law). A product a reader
    // already published for frame N before its seal (an Acquire memo of the default variant) is COPIED into the slot's
    // live buffer by the seal instead of being computed twice (`PublishedLookup`, counted SealReusedPublished()). A frame an
    // Acquire had the lane make AHEAD (RunAheadNow) is accepted by its seal and counted there too (design s9.4 b; AheadSealReused()).
    // Render thread.
    using PublishedLookup = std::function<bool(ProductId, uint64_t, uint8_t*, size_t)>;
    using SealComputedSink = std::function<void(ProductId)>;
    using WorkerAdoptedSink = std::function<void(ProductId)>;
    using InputResolver = std::function<const uint8_t*(ProductId, uint64_t, size_t)>;
    void SetPublishedLookup(PublishedLookup f) { publishedLookup_ = std::move(f); }
    void SetSealComputedSink(SealComputedSink f) { sealComputedSink_ = std::move(f); }
    void SetWorkerAdoptedSink(WorkerAdoptedSink f) { workerAdoptedSink_ = std::move(f); }
    uint64_t SealReusedPublished() const { return sealReusedPublished_; }
    std::vector<ProductId> CpuLiveProducts() const;
    bool HasGpuDispatcher() const { return dispatcher_ != nullptr; }

    // ---- QKP slice C (design s2.4 / s9.4): the lane CLAIM for a frame ahead of the render frame ----
    // The render thread asks the lane to make product `id` of frame `seq` NOW, into the ring slot of that frame, instead of the memo
    // making a second copy: the same Claim / Publish protocol the worker runs (a compare-exchange on the slot word, so the worker and
    // this call can never both own a frame), the same RunCpuLive law with the inputs pinned. The frame is marked made-by-render
    // (SlotSet::MarkRenderMade): the worker that finds the slot taken counts WorkerReused (LaneRunner), the seal counts it reused.
    //   Ran      the frame is Published in its slot (or already was: a reuse): the caller reads it through ReadOf
    //   Claimed  a worker is writing it right now: nothing is computed twice, the caller reports LanePending (visible, no wait)
    //   NotNode  no graph / not a node of this graph: the memo's own owner fill path
    //   Declined why names the reason (visible): beyond the lane's slots, an input not published, dropped, a GPU form outside a
    //            GPU-legal phase, no compute registered, an ordered chain (worker only), the fill refused
    // A GPU lane product is never dispatched here: its ahead form is recorded by the seal / RunDeferredLive at Entrance, and a call
    // outside that phase is Declined "lane GPU ahead: not at a GPU-legal phase" (design s9.4 d). Render thread.
    // C5-SKREDS (get-or-compute of the inputs, OD 11-12 17:26 / 11-13 13:34): an input of the frame that is itself a CPU lane product
    // AHEAD of the render frame and not made yet is made FIRST by its own claim (the same law, into its own slot: one copy), then the
    // pins are tried once more. Without it an ahead ask of P4 declined whenever no lane worker had made P1 of that frame (at lane
    // lead 1 the workers publish nothing ahead by themselves), so a reader's ask could never make the frame it is meant to make.
    // `ownerMayFill` (Declined only): the frame cannot be made in the lane's slots NOW (beyond its slots, or an input still not made),
    // but the product's owner form may make it in the memo's own spot (SkeletonMemo::Acquire then runs the owner fill, whose inputs
    // are got-or-computed through the same Acquire chain). False for every other decline (a GPU node, dropped, an ordered chain,
    // published outside the lane, no compute, the fill refused, ...): those stay declined.
    enum class AheadRun : uint8_t { Ran, Claimed, NotNode, Declined };
    struct AheadRunResult {
        AheadRun kind = AheadRun::NotNode;
        const char* why = "";
        bool ownerMayFill = false;
    };
    AheadRunResult RunAheadNow(ProductId id, uint64_t seq) { return RunAheadNowAt(id, seq, 0u); }
    // The input recursion is bounded by the graph (lag-0 edges are acyclic; a lead input is bounded by the slots); this is the guard.
    static constexpr unsigned kAheadInputDepth = 8u;
    AheadRunResult RunAheadNowAt(ProductId id, uint64_t seq, unsigned depth);
    // The ledger of slice C (render thread; the worker's skips are LaneRunner counters workerReused).
    uint64_t AheadMadeByRender() const { return aheadMadeByRender_; }
    uint64_t AheadClaimedByWorker() const { return aheadClaimedByWorker_; }
    uint64_t AheadAlreadyMade() const { return aheadAlreadyMade_; }
    uint64_t AheadBeyondSlots() const { return aheadBeyondSlots_; }
    uint64_t AheadGpuNotLegal() const { return aheadGpuNotLegal_; }
    uint64_t AheadSealReused() const { return aheadSealReused_; }
    // GF-P2b MUST-4 (2): Configures that kept the graph but rebuilt the state because its lane decisions moved, and Configures that kept
    // the state and re-planned only the other VRAM users (both shown on the status lines).
    uint64_t PlanMovedRebuilds() const { return planMovedRebuilds_.load(std::memory_order_relaxed); }
    uint64_t UsersReplans() const { return usersReplans_.load(std::memory_order_relaxed); }
    // The CURRENT governor plan of every VRAM user: a kept state's users re-plan when one was made for it, else the state's own plan
    // (null without a state). The skeleton reads the memo's grant (kUserSkeletonMemo) and the users' shortfall here. Any thread.
    std::shared_ptr<const GovernorPlan> CurrentGovernorPlan() const;
    // The seal compute in a DECLARED reduced form (an input missing at the seal): counted apart from sealComputed, which is the
    // compute-once ledger of the full form (L-CORE s1 SHOULD): the two are different results of one frame.
    uint64_t SealComputedReduced() const { return sealComputedReduced_; }
    // The product is a node of the current graph (render thread); `backend` receives its backend.
    bool IsNode(ProductId id, Backend* backend = nullptr) const;
    bool RegulatorDropped(ProductId id) const;
    // Bytes of a CPU product's frame buffer in the current graph (0 = not a CPU node / no graph).
    size_t CpuBytesOf(ProductId id) const;
    // The owning unit's CPU form of product `id` for frame `seq` into `dst` (n bytes): the registered live compute with
    // the inputs read from the slots exactly like the seal's live fill; an input the slots do not hold is asked of
    // `inputOf` (the Acquire chain: get-or-compute of the input). False = no node / no registered compute / declined.
    bool ComputeCpuOwnerForm(ProductId id, uint64_t seq, uint8_t* dst, size_t n, const InputResolver& inputOf = InputResolver());
    // W6-CARBON HIGH-3: OverloadArbiter FillOff shedding of optional Fill-class products (render thread).
    void SetOptionalFillProducts(std::vector<ProductId> ids);
    void SetOptionalFillsAllowed(bool allowed);
    bool OptionalFillsAllowed() const { return optionalFillsAllowed_.load(std::memory_order_acquire); }
    // SK-W stage D: products whose frames are PUBLISHED by a producer outside the lane (the vector engine feed for P2m / P3, the camera
    // fit worker for P7 ...): the lane never makes them, so the seal's live fill declines them (counted, shown) instead of recording a GPU
    // fill nothing can run. A frame the outside producer published in time is sealed like any lane result. Render thread.
    void SetExternalProducts(const std::vector<ProductId>& ids) { externalIds_ = ids; }
    const std::vector<ProductId>& ExternalProducts() const { return externalIds_; }
    uint64_t ExternalDeclined() const { return externalDeclined_; }
    // The render-device release fence's completed value for a product (lane polls it before reuse).
    void SetReleaseCompleted(std::function<uint64_t(ProductId)> f) { releaseCompleted_ = std::move(f); }
    // QKP slice C (R14-73): the memo's ledgers. Set before the lane starts (SkeletonAcquireLane.h BindLaneToMemo). `reduced` is told on
    // the render thread when a seal computed a DECLARED reduced form; `reused` on the worker when it skipped a frame the render thread
    // made first (the sink must be thread-safe: the memo's Note* take its mutex).
    void SetAheadSinks(std::function<void(ProductId)> reduced, std::function<void(ProductId)> reused)
    {
        sealReducedSink_ = std::move(reduced);
        workerReusedSink_ = std::move(reused);
    }
    // C5-SKREDS MUST-1: the lane WORKER's twin of SetPublishedLookup (LaneRunner::SetAdopt): a frame the product's owner fill already
    // published for an Acquire reader is copied into the worker's claimed slot, not computed again. Set like the sinks above (the
    // binder runs with the worker threads joined); called on the lane threads (the callee must be thread-safe: the memo's mutex).
    using WorkerAdopt = std::function<bool(ProductId, uint64_t, uint8_t*, size_t)>;
    void SetWorkerAdopt(WorkerAdopt f) { workerAdopt_ = std::move(f); }
    // 70b G0: GPU live deferral. On, a GPU-compute product's live fill at the seal (OnRenderStart, BEFORE the
    // render lock: no GPU recording there) only reserves the live buffer and records a LivePending entry; the
    // render thread later calls RunDeferredLive(seq) at a GPU-legal phase (Entrance), which dispatches the
    // entries in topological order through IGpuDispatcher::DispatchLive. Off (default): today's behaviour (the
    // dispatcher records at the seal). Needs a dispatcher; liveFill_ still wins when set (unchanged precedence).
    void SetGpuLiveDeferred(bool on) { gpuLiveDeferred_ = on; }
    bool GpuLiveDeferred() const { return gpuLiveDeferred_; }

    // B4 S2 gate parity: when false (SkeletonModule::RegulatorGate::Observe, "shedding off"),
    // soft indicator/cut/storm events must not step the regulator down into ForcedLive/Dropped while
    // OnFrameTiming is withheld, while hard resyncs (kFull/kGraph/kRebuildFull) still pass through
    // to preserve ConservativeFloor. Default true preserves standalone unit test behavior.
    void SetRegulatorSheddingEnabled(bool enabled) { regulatorSheddingEnabled_.store(enabled, std::memory_order_release); }
    bool RegulatorSheddingEnabled() const { return regulatorSheddingEnabled_.load(std::memory_order_acquire); }

    // ---- render thread ----

    // OnSettings: advance the graph (GraphOwner::Update), on a rebuild build the new LaneState (tier plan
    // through the VRAM governor, lane grants, runner, regulator, gap chunk cap) and swap it in. Returns
    // the rebuild reasons (0 = graph kept). Mode Off clears everything and returns 0.
    uint32_t Configure(const LaneSettings& s, const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                       const GraphSettings& gsIn, const CardProfile& card, const TierInput& tier, uint64_t fromSeq,
                       bool hostDeterministic, uint64_t workerSkipBefore = 0);

    // Render start of frame `seq`: seal it in the Indicator (reporting what changed to the regulator),
    // then seal every product in topological order. A regulator-dropped product declines (FillDeclined,
    // visible); CPU products fill live through their registered one-shot compute (bit-identical to the
    // lane); others through SetLiveFill, else the GPU dispatcher. The returned reference stays valid
    // until the next OnRenderStart / Configure. Shadow mode computes the same results (ShadowOnly()).
    const std::vector<ProductFrameResult>& OnRenderStart(uint64_t seq, uint32_t presentSlackUs);

    // N1: before OnRenderStart a deterministic run (or an explicit test wait) may hold the seal a
    // bounded time for a lane still working on a product whose in-render form would differ. Returns the
    // microseconds to wait now (0 = seal now). Call it in a loop; each call assumes the previous
    // returned time was waited:  while ((w = DeterministicWaitUs(seq, slack)) > 0) Wait(w);
    // A bound that ran out is counted once per frame (determinism fallback).
    uint32_t DeterministicWaitUs(uint64_t seq, uint32_t presentSlackUs);

    // Post-submit idle gap: run the lane GPU-compute products (render thread) until gapEndUs.
    GapReport OnPostSubmitGap(uint64_t gapEndUs);

    // ---- 70b G0: deferred GPU live fills, product reads (render thread) ----

    struct LivePending {
        ProductId id = kNoProduct;
        uint64_t seq = 0;
        int live = -1;
        Header hdr;
        uint32_t missing = 0;
    };
    struct DeferredReport {
        uint64_t run = 0;       // dispatched and succeeded
        uint64_t failed = 0;    // DispatchLive returned false, or an input failed and no missing-input form
        uint64_t stale = 0;     // entries of an earlier frame or graph (never dispatched; their reads say Failed)
    };

    // The GPU live fills still waiting for RunDeferredLive (render thread; topological order).
    const std::vector<LivePending>& LivePendingList() const { return livePending_; }

    // Entrance of frame `seq`: dispatch its pending GPU live fills in topological order. An entry whose input
    // failed this frame runs in the product's missing-input form when declared, else fails too (cascade).
    // Entries of another frame or graph are stale: never dispatched, counted, their reads say Failed.
    DeferredReport RunDeferredLive(uint64_t seq);
    // Render thread: fails and drains pending deferred GPU live fills without dispatching (e.g. VRAM refusal at Entrance).
    bool CancelDeferredLive(uint64_t seq);
    const DeferredReport& DeferredTotals() const { return deferredTotals_; }

    // Where the render reads product `id` of frame `seq` (render thread). A GPU live fill still pending is
    // Pending, one whose deferred dispatch failed is Failed: both carry no ReadInfo (kind None), so a reader
    // falls back exactly as for a missing product. CPU products also give their bytes.
    struct ProductRead {
        enum State : uint8_t { None, Ring, Live, Pending, Failed } state = None;
        ReadInfo info;
        const uint8_t* cpu = nullptr;
        size_t cpuBytes = 0;
    };
    ProductRead ReadOf(ProductId id, uint64_t seq) const;

    // W23-SK-B1 + W23-REG-H6: atomically pin the lane ring/live slot FIRST via SlotSet::PinRef, then derive
    // Ring/Live pointers & waitValue from the pinned slot — zero TOCTOU window and zero silent unpinned fallback.
    struct PinnedProductRead {
        ProductRead read;
        std::shared_ptr<const void> pin;
    };
    PinnedProductRead ReadAndPinOf(ProductId id, uint64_t seq) const;

    // The source view of frame `seq` (render thread, lock-free mirror; no keepAlive: the render holds the frame).
    bool SourceOf(uint64_t seq, SourceFrameView* out) const;

    // The frame's last use is over (presented / render-ahead slot retired).
    void OnFrameRetired(uint64_t seq, uint64_t releaseFenceValue);

    // The frame will never be rendered: free its slot on every set.
    void OnFrameDropped(uint64_t seq);

    // Per presented frame: the regulator's input (slack, render-only time, deadline missed) plus the
    // lanes' lateness since the last frame; the regulator's states are applied to the runner.
    void OnFrameTiming(uint64_t seq, double slackMs, double renderOnlyMs, bool missed);

    // A source cut: the regulator steps down one level.
    void OnCut();

    // ---- capture / conversion thread ----

    void OnSourceFrame(const SourceFrameView& v);

    // ---- lane worker threads (OFA worker for Ofa, CPU worker for Cpu) ----

    // Step every laned product of backend `b` once, in tier then topological order. True when any made
    // progress. budgetUs 0 = the chunk cap.
    bool StepWorker(Backend b, uint32_t budgetUs);

    uint64_t WakeCount() const { return wake_.load(std::memory_order_acquire); }
    // Wait until the wake count differs from `seen` or the timeout passes (a lost notify is covered by it).
    bool WaitWake(uint64_t seen, uint32_t timeoutUs);
    void NotifyWake();

    // ---- queries ----

    bool Active() const { return bool(std::atomic_load(&state_)); }
    bool ShadowOnly() const { return settings_.mode == LaneSettings::Mode::Shadow; }
    const LaneSettings& Settings() const { return settings_; }
    std::shared_ptr<LaneState> State() const { return std::atomic_load(&state_); }
    // The generation of the CURRENT state (0 = no state). Any thread.
    uint64_t Generation() const { const std::shared_ptr<LaneState> st = std::atomic_load(&state_); return st ? st->generation : 0; }
    // A lease on the CURRENT state for an outside worker (the camera fit thread): the shared hold keeps the table, the buffers
    // and the Indicator alive across any number of rebuilds; the holder compares `generation` with Generation() and rebinds.
    // `bytesProduct` names the CPU product whose bytes ring the holder writes (kInvalidProduct-style: pass a product not in the
    // graph, or leave default, for none). Empty lease (Valid() false) when the lane is inactive. Any thread.
    LaneLease Lease(ProductId bytesProduct = ProductId(0xFFFFu)) const;
    const Regulator& GetRegulator() const { return regulator_; }
    std::shared_ptr<const CarriedCpuCache> CarriedCpu() const { return carried_; }
    void ClearCarried() { if (carried_) carried_->Clear(); }
    // Render thread: atomically rebuilds the active state cleanly without carrying any CPU/GPU slots and
    // without storing a null state_ (preserving concurrent OnSourceFrame ring frames across rollback).
    uint32_t RebuildCleanWithoutCarry(const LaneSettings& s, const Registry& reg,
                                      const std::vector<ConsumerDecl>& consumers,
                                      const GraphSettings& gs, const CardProfile& card, const TierInput& tier,
                                      uint64_t fromSeq, bool hostDeterministic, uint64_t workerSkipBefore);
    // Render thread: carries live-stamp-valid pure causal CPU products (SlotTable + carried_) from a superseded
    // same-dims lane whose worker threads have already stopped into this newly configured lane.
    void SeedCarriedCpuFrom(const AnalysisLane& prev, uint64_t fromSeq);
    // True iff any Backend::GpuCompute node currently has a chunked lane job in flight (Running / Completing).
    bool HasInFlightGpuJob() const;
    // Drains the published (ProductId, seq) GPU slots carried into the current state across a non-discontinuity
    // Configure rebuild so SkeletonGpuDispatcher::Configure can preserve/blit their ring textures. Render thread.
    std::vector<std::pair<ProductId, uint64_t>> TakePendingGpuCarry();
    // Marks any carried GPU slots whose textures could not be reused or blitted as failed so readers never
    // observe uninitialized GPU memory from a carried slot. Render thread.
    void InvalidateCarriedGpu(const std::vector<std::pair<ProductId, uint64_t>>& uncarried);
    uint32_t ChunkCapUs() const { return chunkCapUs_.load(std::memory_order_relaxed); }
    bool Deterministic() const { return det_; }
    uint64_t MissedBounds() const { return missedBounds_; }
    uint32_t Rebuilds() const { return owner_.Rebuilds(); }
    LeadState Lead() const { return lead_; }
    uint64_t TotalAhead() const { return totalAhead_; }
    uint64_t TotalInRender() const { return totalInRender_; }
    uint64_t TotalDeclined() const { return totalDeclined_; }
    size_t RegulatorTraces(RegTrace* out, size_t max) const { return regulator_.Traces(out, max); }

    // The active-picture walk to use: Bill's original unless the lane was requested AND P4 is available.
    VpLaneProducts::WalkSource EffectiveWalk() const;

    // Plain language, one line per fact.
    std::vector<std::string> StatusLines() const;

    // The automatic downgrades (no silent fallbacks): analysis_lane, analysis_lane_determinism,
    // source_stats_walk.
    std::vector<FallbackCatalog::Decision> Fallbacks() const;

private:
    bool IsOff() const { return mode_.load(std::memory_order_acquire) == uint8_t(LaneSettings::Mode::Off); }

    bool P4Available() const;

    static std::string NameOf(const LaneState& st, ProductId id);

    void Clear();

    // Pure causal lane-owned CPU products whose law inputs are invariant across non-discontinuity reconfigures
    // (kRebuildQueue | kRebuildCard | kRebuildConsumers | kRebuildHistory). Admits strictly P1 and P4 today;
    // never ordered chains, held state, singleton stores, look-ahead readers, or non-cpuLive products.
    bool CanCarryCpuNode(const Graph& oldG, const Graph& newG, ProductId id, unsigned depth = 0) const;

    // Wait-free carry of already-published pure causal CPU products across a non-discontinuity reconfigure
    // (queue / card / consumer / history / VRAM plan): directly publishes in-ring frames >= fromSeq into the
    // replacement SlotTable before the atomic state swap (zero off-thread P1 gap), and caches beyond-ring
    // overflow and recent history (< fromSeq) in carried_ for off-thread copyPublished / render-thread Acquire.
    bool AncestorsAvailableForCarry(const LaneState& newSt, const Node& nn, uint64_t seq) const;
    void CarryCpuFrom(const LaneState& oldSt, LaneState& newSt, uint64_t fromSeq);

    // Pure causal lane-owned GPU compute products whose law inputs are invariant across non-discontinuity reconfigures.
    bool CanCarryGpuNode(const Graph& oldG, const Graph& newG, ProductId id, unsigned depth = 0) const;

    // Carries already-published GPU compute slots (>= fromSeq) into the replacement SlotTable across a
    // non-discontinuity reconfigure and records them in newSt.gpuCarried for SkeletonGpuDispatcher::Configure.
    void CarryGpuFrom(const LaneState& oldSt, LaneState& newSt, uint64_t fromSeq);

    bool CopyCarriedCpu(ProductId id, uint64_t seq, uint8_t* dst, size_t n);

    void PruneCarriedCpu(uint64_t sealedSeq, const LaneState& st);

    void NotifyNewest(LaneState& st);

    std::shared_ptr<LaneState> BuildState(const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                                          const GraphSettings& gs, const CardProfile& card, const TierInput& tier,
                                          uint64_t fromSeq, uint64_t workerSkipBefore,
                                          const VpIndicator::Stamp& builtStamp);

    // Regulator products of a graph: lane products with their identical / reduced-mode / measured cost.
    void ConfigureRegulatorFor(const LaneState& st, const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                               const GraphSettings& gs, const CardProfile& card, const TierInput& tier);

    void ConfigureRegulator();

    // GF-P2b MUST-4 (2): do two plans of the SAME graph make the same decisions for the LANE's own products? Every product's grant /
    // tier / history depth, the product users' grants (ids from kUserProductBase), the history caps and the over-budget flags.
    // Plain-language text (notice, lines) and the measured figures (budget, totals, ms) are not decisions: a new card reading alone
    // does not rebuild the lane. The other VRAM users' grants are compared apart (SameUserGrants).
    static bool SameGrant(const UserGrant& x, const UserGrant& y);
    static bool SameLaneDecisions(const TierPlan& a, const TierPlan& b);
    // Every user's grant, in order (the users plan the skeleton reads: the memo's kUserSkeletonMemo grant among them).
    static bool SameUserGrants(const GovernorPlan& a, const GovernorPlan& b);

    bool IsOptionalFill(ProductId id) const;

    // The regulator's states onto the runner and the slots: a product moved into the render or dropped
    // has no lane (its misses are expected, not counted); forced live stays laned.
    // W6-CARBON HIGH-3: when OverloadArbiter enters FillOff (!optionalFillsAllowed_), optional Fill-class
    // products are also stripped of lane grants so ahead jobs stop immediately.
    void ApplyRegulator(LaneState& st);
    // CF-C REGULATOR: log the regulator actions recorded since the last call (render thread; nothing new = no work).
    void DrainRegulatorLedger();

    // The ONE CPU live law (seal live fill and Acquire's owner fill): the registered compute of node `n` for frame `seq` with its
    // inputs read from the slots (a lead reads the published result); an input bit set in `missing` stays null, an input the
    // slots do not hold is asked of `inputOf` when given (Acquire chain). Render thread.
    // Always pins source keepAlive via LaneSourceRing::Find so concurrent Store() overwrites
    // cannot free source luma buffers under a live CPU compute (e.g. HalfLumaRows).
    bool RunCpuLive(const LaneState& st, const Node& n, uint64_t seq, uint32_t missing, uint8_t* dst, size_t bytes,
                    const InputResolver& inputOf, bool allowPublishedInputs = false) const;

    // The live (in-render) form of a product.
    bool LiveFillOf(LaneState& st, const Node& n, uint64_t seq, int live, Header& hdr, uint32_t missing);

    // 70b G0: failed deferred live fills (product, frame), kept for the frames still readable (bounded).
    void MarkFailed(ProductId id, uint64_t seq);
    bool IsFailed(ProductId id, uint64_t seq) const;

    // While the storm hold is in force keep the regulator at the conservative floor (T0), once per frame.
    // The Indicator was replaced (new era) since the graph was built: rebuild it on the new one from
    // the inputs of the last Configure (the state is swapped like any Configure rebuild; the ring's
    // frames are carried over; the previous state keeps the previous Indicator alive until its last
    // worker lets go).
    void RebuildOnRebind(uint64_t seq);

    struct SavedConfig {
        Registry reg;
        std::vector<ConsumerDecl> consumers;
        GraphSettings gs;
        CardProfile card;
        TierInput tier;
        bool hostDet = false;
    };

    void ApplyStorm();

    VpIndicator::Indicator* ind_;
    uint32_t indEra_ = 0;                                 // render thread only; ind_'s era (0 = none)
    std::shared_ptr<VpIndicator::Indicator> indHandle_;   // render thread only
    bool externalSeal_ = false;
    bool deferAheadOnDiscontinuity_ = false;
    bool haveSealedSeq_ = false;
    uint64_t sealedSeq_ = 0;
    bool stormHold_ = false;
    bool stormEdgePending_ = false;
    std::function<bool(uint64_t)> readyProbe_;
    std::function<void()> readyMissed_;
    uint64_t readyProbeMisses_ = 0;
    std::unique_ptr<SavedConfig> cfg_;
    std::vector<HistoryCap> historyCaps_;   // the governor's last grant below full history (see Configure)
    bool rebuildPending_ = false;
    uint64_t rebindRebuilds_ = 0;
    uint64_t stormHoldEngagements_ = 0;
    uint64_t indicatorRebinds_ = 0;
    uint64_t externalSealMisses_ = 0;
    std::function<uint64_t()> nowUs_;
    LaneSettings settings_;
    std::shared_ptr<LaneState> state_;         // swapped with std::atomic_store / atomic_load
    std::atomic<uint64_t> planMovedRebuilds_{ 0 };   // GF-P2b MUST-4 (2): kept-graph Configures whose VRAM plan moved (written on the render thread)
    std::atomic<uint64_t> planMovedLastSeq_{ 0 };    // the frame of the last one
    // GF-P2b MUST-4 (2): the other VRAM users' re-plan of a KEPT state (its generation: a newer state's own plan wins).
    struct UsersPlan {
        uint64_t generation = 0;
        GovernorPlan plan;
    };
    std::shared_ptr<const UsersPlan> usersPlan_;     // std::atomic_load / atomic_store (status lines read it from any thread)
    std::atomic<uint64_t> usersReplans_{ 0 };
    std::atomic<uint64_t> stateGeneration_{ 0 };   // last LaneState::generation handed out; also bumped when the state is dropped (Lease() reads it)
    std::shared_ptr<LaneState> renderState_;   // the render thread's hold (keeps returned references valid)
    uint64_t renderSeq_ = 0;                    // the frame of the last OnRenderStart (render thread; ReadOf's ahead edge)
    bool haveRenderSeq_ = false;
    GraphOwner owner_;
    VramGovernor governor_;
    Regulator regulator_;
    uint64_t ledgerCursor_ = 0;   // regulator actions already written to the log (reset when the regulator is configured)
    std::vector<RegProduct> regProducts_;
    std::vector<ILaneProducer*> producers_;
    IGpuDispatcher* dispatcher_ = nullptr;
    LiveFill liveFill_;
    LiveFill externalLiveFill_;
    // 70b G0 (render thread)
    static constexpr size_t kFailedKept = 64;
    bool gpuLiveDeferred_ = false;
    std::vector<LivePending> livePending_;
    const LaneState* pendingState_ = nullptr;   // the graph the pending entries and failures belong to
    std::vector<std::pair<ProductId, uint64_t>> failed_;
    DeferredReport deferredTotals_;
    std::map<ProductId, CpuLiveCompute> cpuLive_;
    PublishedLookup publishedLookup_;      // B1: the seal copies an Acquire-published default-variant CPU form (render thread)
    SealComputedSink sealComputedSink_;    // B1: notifies the memo ONLY when the seal actually computes via RunCpuLive
    WorkerAdoptedSink workerAdoptedSink_;  // C5-SKREDS: notifies the memo AFTER cpuChunkMutex unlock when carriedAdopt_ hits
    uint64_t aheadMadeByRender_ = 0;
    uint64_t aheadClaimedByWorker_ = 0;
    uint64_t aheadAlreadyMade_ = 0;
    uint64_t aheadBeyondSlots_ = 0;
    uint64_t aheadGpuNotLegal_ = 0;
    uint64_t aheadSealReused_ = 0;
    uint64_t sealComputedReduced_ = 0;
    uint64_t sealReusedPublished_ = 0;     // seal live fills served from that publication, plus seals accepting a RunAheadNow frame (never computed twice)
    std::vector<ProductId> externalIds_;   // products published outside the lane (SetExternalProducts)
    uint64_t externalDeclined_ = 0;        // seal-time live fills of those products that were declined (nothing published in time)
    std::function<uint64_t(ProductId)> releaseCompleted_;
    std::function<void(ProductId)> sealReducedSink_;
    std::function<void(ProductId)> workerReusedSink_;
    WorkerAdopt workerAdopt_;   // C5-SKREDS MUST-1 (SetWorkerAdopt)
    std::vector<ProductFrameResult> empty_;
    std::string error_;
    double periodMs_ = 0.0;
    std::atomic<uint32_t> chunkCapUs_{ 1000 };
    std::atomic<uint8_t> mode_{ 0 };   // LaneSettings::Mode, readable from the lane threads
    std::atomic<int> workersRunning_{ 0 };   // LaneWorkerThreads running (setup-order assertion)
    bool det_ = false;
    bool observedOnce_ = false;
    uint32_t lastSlackUs_ = 0;
    LeadState lead_ = LeadState::Ok;

    // N1 wait bookkeeping (render thread)
    bool waitValid_ = false;
    uint64_t waitSeq_ = 0;
    uint32_t waitedUs_ = 0;
    uint32_t lastAskUs_ = 0;
    bool missCounted_ = false;
    uint64_t missedBounds_ = 0;

    // statistics (render thread)
    uint32_t lastAhead_ = 0, lastInRender_ = 0, lastDeclined_ = 0;
    uint64_t totalAhead_ = 0, totalInRender_ = 0, totalDeclined_ = 0;
    std::vector<uint32_t> lateRing_;
    size_t lateRingSize_ = 0;
    size_t lateRingPos_ = 0;
    uint32_t lateRingSum_ = 0;

    std::atomic<uint64_t> wake_{ 0 };
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    std::shared_ptr<CarriedCpuCache> carried_ = std::make_shared<CarriedCpuCache>();
    bool forceCleanNoCarry_ = false;
    std::vector<ProductId> optionalFillIds_;
    std::atomic<bool> optionalFillsAllowed_{ true };
    std::atomic<bool> regulatorSheddingEnabled_{ true };
};

// ---------------------------------------------------------------------------------------------
// Optional real worker threads: one per lane backend (OFA, CPU), woken by OnSourceFrame / retire,
// never started in Off mode. Stop() joins.
// ---------------------------------------------------------------------------------------------

class LaneWorkerThreads {
public:
    explicit LaneWorkerThreads(AnalysisLane& lane) : lane_(lane) {}
    ~LaneWorkerThreads() { Stop(); }
    LaneWorkerThreads(const LaneWorkerThreads&) = delete;
    LaneWorkerThreads& operator=(const LaneWorkerThreads&) = delete;

    // False (no thread started) when the lane is off / unavailable or the threads already run.
    bool Start();

    void Stop();

    bool Running() const { return running_.load(std::memory_order_acquire); }

private:
    void Loop(Backend b);

    AnalysisLane& lane_;
    mutable std::mutex lifecycleMutex_;
    std::atomic<bool> stop_{ false };
    std::atomic<bool> running_{ false };
    std::vector<std::thread> threads_;
};

} // namespace VpSkeleton
