// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "LaneInterfaces.h"
#include "OrderedChain.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

// Skeleton S3: the lane runner. One state machine per product that drives an ILaneProducer through
// the S1 slot protocol: Claim, Writable, input pins (LaneAncestors), stamp (StampOf, after the pins),
// Begin, chunks, Publish (stamp last) or Abandon. It owns no thread: the host calls Step(product,
// budget) from that product's lane thread (OFA worker, CPU worker, or the render idle gap). Pure C++14,
// no Windows, no GPU; out-of-line bodies live in LaneRunnerImpl.inl (included once by AnalysisLane.cpp).
// Clocks are injected so tests are deterministic.
//
// Timing decides WHEN a job runs, never WHAT it contains: the finished bytes depend only on the
// frame, its inputs and the producer's deterministic chunking. A job the seal took, or a tier-plan
// change took away, is cancelled at the next Step and its buffer returned (never a silent drop: every
// path has a counter the host shows).
namespace VpSkeleton {

enum class StepOutcome : uint8_t {
    NoProducer,     // nothing registered for the product
    NotLaned,       // the plan gave the product no lane
    WaitingSource,        // the next frame has not arrived
    WaitingSlot,          // claim too early / release pending / lane buffer still pinned
    WaitingInputs,        // an input has no content yet (retry next Step)
    WaitingDevice,        // producer fence not passed yet (publish or abandon retried)
    WaitingDiscontinuity, // Indicator discontinuity moved past this graph's built stamp; deferred until Configure rebuilds
    Ran,            // one chunk ran (a job in progress)
    Published,      // the job's result was published
    Late,           // the frame was skipped or its result was discarded by the seal
    Abandoned,      // the job was cancelled and its buffer returned
    Failed,         // the claim is out of range
};

enum class WaitSlotReason : uint8_t {
    None,
    TooEarly,        // ClaimResult::TooEarly: ring slot still held by an unretired earlier frame
    ReleasePending,  // ClaimResult::ReleasePending: slot's release fence has not completed yet
    Pinned,          // !Writable: a reader still pins the slot's previous tenant
    OwnerForm,       // HasOwnerFormActiveLocked: render thread is computing the owner form for this seq
};

inline const char* WaitSlotReasonName(WaitSlotReason r) noexcept
{
    switch (r) {
    case WaitSlotReason::TooEarly: return "too_early";
    case WaitSlotReason::ReleasePending: return "release_pending";
    case WaitSlotReason::Pinned: return "pinned";
    case WaitSlotReason::OwnerForm: return "owner_form";
    default: return "none";
    }
}

struct LaneProductCounters {
    std::atomic<uint64_t> published{ 0 };
    std::atomic<uint64_t> staleSkips{ 0 };
    std::atomic<uint64_t> workerReused{ 0 };     // QKP slice C: of staleSkips, frames the render thread made first (RunAheadNow): the worker skipped, nothing recomputed
    std::atomic<uint64_t> latePublishes{ 0 };
    std::atomic<uint64_t> skippedDropped{ 0 };   // source frame unknown or dropped
    std::atomic<uint64_t> cancelled{ 0 };        // the seal (or the plan) took a running job
    std::atomic<uint64_t> abandoned{ 0 };        // buffers returned without a result
    std::atomic<uint64_t> beginFailures{ 0 };
    std::atomic<uint64_t> chunkFailures{ 0 };
    std::atomic<uint64_t> laneUs{ 0 };           // measured producer time
    std::atomic<uint64_t> chainCarryForward{ 0 };// ordered chain: jobs run in the declared reduced form (no predecessor)
    std::atomic<uint64_t> chainRefused{ 0 };     // ordered chain: out-of-order work refused (never run, never published)
    std::atomic<uint64_t> workerAdopted{ 0 };    // C5-SKREDS MUST-1: frames a reader's owner fill had published (the memo's spot): copied, not recomputed
    std::atomic<uint64_t> renderAssisted{ 0 };   // R22: in-flight pure-CPU jobs finished cooperatively on the render thread (0 duplicate computes)
    std::atomic<uint64_t> discontinuityDeferred{ 0 }; // distinct frames deferred because Indicator discontinuity already moved past this graph's built stamp
    // A11: distinct (seq, reason) transitions into StepOutcome::WaitingSlot so the exact cause of P1/lane waits is observed, not inferred.
    std::atomic<uint64_t> waitSlotTooEarly{ 0 };
    std::atomic<uint64_t> waitSlotReleasePending{ 0 };
    std::atomic<uint64_t> waitSlotPinned{ 0 };
    std::atomic<uint64_t> waitSlotOwnerForm{ 0 };
};

// Discontinuity stamp comparison matching GraphOwner::KeyOf / RebuildReasons: compares `era` and the
// counter bits in `mask`, intentionally ignoring `Stamp::ancient` so ancient stamps never paralyze workers
// or trigger no-op Configure thrashing.
inline bool SameDiscontinuityStamp(const VpIndicator::Stamp& a, const VpIndicator::Stamp& b,
                                   VpIndicator::CounterMask mask)
{
    if (a.era != b.era)
        return false;
    for (size_t i = 0; i < size_t(VpIndicator::kCounterCount); ++i)
        if ((mask & VpIndicator::Bit(VpIndicator::Counter(i))) != 0u && a.v[i] != b.v[i])
            return false;
    return true;
}

class LaneRunner {
public:
    LaneRunner(SlotTable& table, const VpIndicator::Indicator* indicator, std::function<uint64_t()> nowUs);

    LaneRunner(const LaneRunner&) = delete;
    LaneRunner& operator=(const LaneRunner&) = delete;

    // ---- setup (before the lane threads start) ----

    // One producer per product present in the table; others are ignored and counted.
    void Register(ILaneProducer* p);

    void SetBuffers(std::function<uint8_t*(ProductId, int)> ring,
                    std::function<const uint8_t*(ProductId, uint64_t, int)> input,
                    std::function<size_t(ProductId)> bytes)
    {
        ring_ = std::move(ring);
        input_ = std::move(input);
        bytes_ = std::move(bytes);
    }

    // Copies the held view of `seq` (planes kept alive by its keepAlive) into *out; false: not held.
    // `out` may be null (presence test only).
    void SetSources(std::function<bool(uint64_t, SourceFrameView*)> find) { find_ = std::move(find); }
    void SetReleaseCompleted(std::function<uint64_t(ProductId)> f) { releaseCompleted_ = std::move(f); }
    // QKP slice C: told (worker thread) of each frame the render thread made first that this worker then skipped.
    void SetWorkerReusedSink(std::function<void(ProductId)> f) { workerReusedSink_ = std::move(f); }
    // C5-SKREDS MUST-1 (one computation per frame): a CPU product's frame an Acquire reader already published by the owner fill (the
    // memo's spot: an ahead frame the lane could not hold then) is COPIED into the claimed slot instead of being computed again, the
    // same reuse the seal's live fill makes (SkeletonAcquireLane.h binds both). (product, frame, dst, bytes) -> copied. Set before
    // the lane threads start (the binder runs with them joined); called on the product's lane thread.
    void SetAdopt(std::function<bool(ProductId, uint64_t, uint8_t*, size_t)> f) { adopt_ = std::move(f); }
    // Leaf-lock-only variant invoked under cpuChunkMutex (must ONLY read CarriedCpuCache, never SkeletonMemo).
    void SetCarriedAdopt(std::function<bool(ProductId, uint64_t, uint8_t*, size_t)> f) { carriedAdopt_ = std::move(f); }
    // Invoked on the worker thread STRICTLY AFTER unlocking cpuChunkMutex when carriedAdopt_ succeeded.
    void SetCarriedAdoptedSink(std::function<void(ProductId)> f) { carriedAdoptedSink_ = std::move(f); }
    // A11: invoked on the worker thread (zero locks held) once per distinct (seq, reason) transition into WaitingSlot.
    // Args: (product, seq, reason, ringSlots, lastSealedSeq).
    using WaitSlotSink = std::function<void(ProductId, uint64_t, WaitSlotReason, uint8_t, uint64_t)>;
    void SetWaitSlotSink(WaitSlotSink f) { waitSlotSink_ = std::move(f); }
    // Part D1 (DESIGN-4K-FEED.md section A): general skeleton "published" signal invoked strictly AFTER cpuChunkMutex is released.
    using PublishedSink = std::function<void(ProductId, uint64_t)>;
    void SetPublishedSink(PublishedSink f) { publishedSink_ = std::move(f); }
    // S5: catch, count, and report exceptions thrown by published/observer sinks without terminating the worker thread.
    using SinkExceptionHandler = std::function<void(ProductId, uint64_t, const char*)>;
    void SetSinkExceptionHandler(SinkExceptionHandler f) { sinkExceptionHandler_ = std::move(f); }
    uint64_t PublishedSinkExceptions() const { return publishedSinkExceptions_.load(std::memory_order_relaxed); }
    void SetReadsSource(ProductId id, bool reads)
    {
        if (State* st = StateOf(id))
            st->readsSource = reads;
    }
    // Setup only (before lane threads start): defer ahead claims/dispatches once Indicator::StampOf(seq) has
    // moved past `builtStamp` on `mask` (discontinuity counters that guarantee Configure will rebuild this graph).
    void SetDiscontinuityGuard(const VpIndicator::Stamp& builtStamp, VpIndicator::CounterMask mask)
    {
        builtStamp_ = builtStamp;
        discontinuityMask_ = mask;
    }

    // ---- any thread ----

    void OnSourceFrame(uint64_t seq)
    {
        const uint64_t want = seq + 1u;   // newest arrived seq + 1; 0 = none yet
        uint64_t cur = arrived_.load(std::memory_order_relaxed);
        while (cur < want
               && !arrived_.compare_exchange_weak(cur, want, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void SetLaned(ProductId id, bool laned)
    {
        if (State* st = StateOf(id))
            st->laned.store(laned, std::memory_order_release);
    }
    // Render thread (Configure state swap): disables every node on a superseded runner,
    // synchronising Backend::Cpu nodes under cpuChunkMutex so any worker already past the
    // laned check finishes StartWriting+Begin (becoming visible as SlotState::Writing to
    // TakeOverCpuInFlight) and any worker arriving later abandons before StartWriting.
    void QuiesceAndDisableAll();

    // Render thread (after CarryCpuFrom / before exposing a replacement LaneState): waits for any
    // concurrent worker Step() on this superseded runner to exit (stepMutex), then cancels and
    // abandons any remaining Phase::Claimed / Running / Completing / Abandoning CPU or OFA job under
    // cpuChunkMutex so shared stateful ILaneProducer instances and st.pins/st.src/st.ticket never race.
    void CancelRemainingInFlight();
    bool Laned(ProductId id) const
    {
        const State* st = StateOf(id);
        return st && st->laned.load(std::memory_order_acquire);
    }
    void SetSkipBefore(uint64_t seq) { skipBefore_.store(seq, std::memory_order_release); }
    // B3 X1: a late lane skips to the frame after the late seal. A lagged-seal product's frames stay open until N + sealLag, so
    // its skip is lowered by its lag, as the sealed floor in StartJob is (sealLag 0 = SetSkipBefore, today).
    void SetLateSkipBefore(uint64_t seq) { lateSkipBefore_.store(seq, std::memory_order_release); }
    void SetAsyncCpuWorkers(bool active) { asyncCpuWorkers_.store(active, std::memory_order_release); }
    bool AsyncCpuWorkers() const { return asyncCpuWorkers_.load(std::memory_order_acquire); }

    const LaneProductCounters& Counters(ProductId id) const
    {
        const State* st = StateOf(id);
        return st ? st->counters : none_;
    }
    uint64_t IgnoredProducers() const { return ignoredProducers_; }
    bool HasProducer(ProductId id) const
    {
        const State* st = StateOf(id);
        return st && st->producer != nullptr;
    }
    // The producer's prediction of its next chunk (0 = unknown or no producer). Lane thread of the product.
    uint32_t PredictChunkUs(ProductId id) const
    {
        const State* st = StateOf(id);
        return st && st->producer ? st->producer->PredictChunkUs() : 0u;
    }
    // X1 SHOULD (102b:255): true iff this product's lane runner currently has a job in flight
    // (Running or Completing) for `seq`. Thread-safe (atomic phase + activeSeq).
    bool HasActiveJobFor(ProductId id, uint64_t seq) const
    {
        const State* st = StateOf(id);
        if (!st)
            return false;
        const Phase p = st->phase.load(std::memory_order_acquire);
        if (p != Phase::Running && p != Phase::Completing)
            return false;
        return st->activeSeq.load(std::memory_order_acquire) == seq;
    }
    bool HasActiveJob(ProductId id) const
    {
        const State* st = StateOf(id);
        if (!st)
            return false;
        const Phase p = st->phase.load(std::memory_order_acquire);
        return p == Phase::Running || p == Phase::Completing;
    }

    // ---- render thread (pure-CPU cooperative handoff; Backend::Cpu ONLY, zero driver/GPU calls) ----

    enum class OwnerFormClaim : uint8_t { Proceed, TookOverPublished, InFlightFailed };

    // Render thread: serialise ComputeCpuOwnerForm against PrepareJob's StartWriting+Begin for Backend::Cpu.
    // If a worker job for `seq` is already Running or Completing, finishes it cooperatively under cpuChunkMutex;
    // otherwise registers `seq` in ownerFormActiveSeqs so PrepareJob defers until EndOwnerForm completes.
    OwnerFormClaim BeginOwnerFormOrTakeOver(ProductId id, uint64_t seq);

    // Render thread: release one active owner-form registration for `seq`, recording completion on success.
    void EndOwnerForm(ProductId id, uint64_t seq, bool succeeded,
                      const VpIndicator::Stamp& honoured = VpIndicator::Stamp(),
                      VpIndicator::CounterMask mask = 0);

    // Render thread: copy valid (seq, honoured) workerBeganSeqs and ownerFormDoneSeqs history rings from
    // a predecessor runner across a carrying Configure() / SeedCarriedCpuFrom() so a rebuilt runner never
    // forgets CPU work already begun or completed on carried frames.
    void CarryHistoryFrom(const LaneRunner& prev);

    // Called from SlotSet::Seal via SlotTable::Resolve's onCpuWriting hook when a Backend::Cpu slot
    // is already in SlotState::Writing for frame `seq`. Finishes the remaining pure-CPU chunks under
    // the product's cpuChunkMutex and publishes the slot so Seal immediately accepts Published with
    // zero duplicate Begin/ComputeOnce work. Never touches Backend::Ofa or Backend::GpuCompute.
    bool TakeOverCpuInFlight(ProductId id, uint64_t seq);

    // Render thread (GPU-legal Entrance phase, AnalysisLane::RunDeferredLive): finish an in-flight
    // chunked Backend::GpuCompute lane job for `seq` from its next chunk and blit Ring -> Live so
    // step 0 (and ComputeOnce U1) is never re-executed from scratch on the live path.
    enum class GpuTakeOver : uint8_t { NotInFlight, Completed, Failed };
    GpuTakeOver TakeOverGpuDeferred(ProductId id, uint64_t seq, IGpuDispatcher* dispatcher, int liveIndex);

    // ---- the product's lane thread only ----

    StepOutcome Step(ProductId id, uint32_t budgetUs, bool completeOnDone = false);

private:
    enum class Phase : uint8_t { Idle, Claimed, Running, Completing, Abandoning };

    struct State {
        const Node* node = nullptr;
        SlotSet* set = nullptr;
        ILaneProducer* producer = nullptr;
        bool readsSource = false;
        std::atomic<bool> laned{ true };
        LaneProductCounters counters;
        // Per-product worker Step() exclusion lock (Backend::Cpu and Backend::Ofa; never locked by TakeOverCpuInFlight
        // or QuiesceAndDisableAll). Lock order: stepMutex -> (SkeletonMemo::mutex_ inside adopt_) -> cpuChunkMutex.
        std::mutex stepMutex;
        // Per-product chunk & cooperative handoff lock (Backend::Cpu and Backend::Ofa; never locked for GpuCompute).
        // Serialises StartWriting+Begin, RunChunk, CompleteJobLocked, AbandonJobLocked, QuiesceAndDisableAll, and TakeOverCpuInFlight.
        std::mutex cpuChunkMutex;
        // lane-thread private (for Backend::Cpu, synchronized by cpuChunkMutex across Running/Completing/Abandoning)
        std::atomic<Phase> phase{ Phase::Idle };
        std::atomic<uint64_t> activeSeq{ ~uint64_t(0) };   // X1 SHOULD (102b:255): seq of the Running/Completing job (~0 = none)
        bool suppressAbandonedCount = false;               // sticky across WaitingDevice retries when BlitRingToLive already counted latePublishes
        uint64_t nextSeq = 0;
        uint64_t lastDeferredSeq = ~uint64_t(0);   // dedupe discontinuityDeferred to distinct frames
        uint64_t lastWaitSlotSeq = ~uint64_t(0);   // A11: dedupe WaitingSlot logs/counters per (seq, reason)
        WaitSlotReason lastWaitSlotReason = WaitSlotReason::None;
        uint64_t seq = 0;
        LaneTicket ticket;
        LaneInputs pins;
        LaneJobContext job;
        SourceFrameView src;      // the job's own copy of the source view: its keepAlive holds the planes
        bool began = false;       // the producer's fence values are meaningful
        bool pinWaitCounted = false;   // this job already counted its wait on a pinned slot
        uint64_t costUs = 0;
        ChainOrder chain;         // ordered-chain products: the last published frame
        // Protected strictly by cpuChunkMutex: serialises ComputeCpuOwnerForm vs PrepareJob.
        static constexpr size_t kOwnerFormDoneCap = SlotSet::kRenderMadeMarks;
        struct OwnerFormDone {
            uint64_t seq = ~uint64_t(0);
            VpIndicator::Stamp honoured;
            VpIndicator::CounterMask mask = 0;
            bool valid = false;
        };
        std::vector<uint64_t> ownerFormActiveSeqs;
        std::array<OwnerFormDone, kOwnerFormDoneCap> ownerFormDoneSeqs{};
        size_t ownerFormDoneCount = 0;
        size_t ownerFormDoneHead = 0;
        // Ring of Backend::Cpu (seq, honoured) pairs where PrepareJob already executed Begin(job) (and fired U*/lane:*).
        // Prevents ComputeCpuOwnerForm from re-running RunCpuLive under the SAME stamp if the worker later abandons/publishes late,
        // while still allowing legitimate recomputation if a kFull/settings stamp bump invalidates the worker's honoured stamp.
        struct WorkerBegan {
            uint64_t seq = ~uint64_t(0);
            VpIndicator::Stamp honoured;
            bool valid = false;
        };
        std::array<WorkerBegan, kOwnerFormDoneCap> workerBeganSeqs{};
        size_t workerBeganCount = 0;
        size_t workerBeganHead = 0;
    };

    static bool HasOwnerFormActiveLocked(const State& st, uint64_t seq);
    static bool FindOwnerFormDoneLocked(const State& st, uint64_t seq, State::OwnerFormDone* out);
    static void RecordOwnerFormDoneLocked(State& st, uint64_t seq,
                                          const VpIndicator::Stamp& honoured, VpIndicator::CounterMask mask);
    static bool FindWorkerBeganLocked(const State& st, uint64_t seq, VpIndicator::Stamp* outHonoured);
    static void RecordWorkerBeganLocked(State& st, uint64_t seq, const VpIndicator::Stamp& honoured);

    // Precondition: cpuChunkMutex is held and phase is Running or Completing with st.seq matching caller.
    StepOutcome TakeOverLocked(State& st, SourceFrameView* droppedSrc, uint64_t* publishedSeqOut = nullptr);

    State* StateOf(ProductId id) { return id < states_.size() ? &states_[id] : nullptr; }
    const State* StateOf(ProductId id) const { return id < states_.size() ? &states_[id] : nullptr; }

    // The job is over: drop the view copy (and its keepAlive) so the host's planes can be recycled.
    // When `droppedOut` is provided, moves `st.src` there so the caller destroys it AFTER unlocking cpuChunkMutex.
    static void ReleaseSource(State& st, SourceFrameView* droppedOut = nullptr)
    {
        if (droppedOut)
            *droppedOut = std::move(st.src);
        st.src = SourceFrameView();
        st.job.source = nullptr;
    }

    uint64_t Now() const { return nowUs_ ? nowUs_() : 0u; }

    // Idle: pick the frame and claim its slot. False: *out says why the Step ends.
    bool StartJob(State& st, StepOutcome* out);

    // Claimed: Writable, pins, stamp, context, StartWriting + Begin. True: the phase moved on (Running,
    // Completing, or Abandoning). False: the Step ends with *out.
    bool PrepareJob(State& st, StepOutcome* out);

    StepOutcome RunJobLocked(State& st, uint32_t budgetUs, bool completeOnDone, SourceFrameView* droppedOut, uint64_t* publishedSeqOut = nullptr);
    StepOutcome RunJob(State& st, uint32_t budgetUs, bool completeOnDone);

    StepOutcome CompleteJobLocked(State& st, SourceFrameView* droppedOut, uint64_t* publishedSeqOut = nullptr);
    StepOutcome CompleteJob(State& st);

    StepOutcome AbandonJobLocked(State& st, SourceFrameView* droppedOut);
    StepOutcome AbandonJob(State& st);

    static void RecordDiscontinuityDeferred(State& st, uint64_t seq);
    void RecordWaitSlot(State& st, uint64_t seq, WaitSlotReason reason);
    bool DiscontinuityMoved(uint64_t seq, const VpIndicator::Stamp* stampOpt = nullptr) const;
    void ReportSinkException(ProductId id, uint64_t seq, const char* what) noexcept;
    void InvokePublishedSink(ProductId id, uint64_t seq) noexcept;
    void InvokeWorkerReusedSink(ProductId id, uint64_t seq) noexcept;
    void InvokeCarriedAdoptedSink(ProductId id, uint64_t seq) noexcept;
    void InvokeWaitSlotSink(ProductId id, uint64_t seq, WaitSlotReason reason, uint8_t ring, uint64_t sealed) noexcept;

    SlotTable& table_;
    const VpIndicator::Indicator* indicator_;
    std::function<uint64_t()> nowUs_;
    VpIndicator::Stamp builtStamp_;
    VpIndicator::CounterMask discontinuityMask_ = 0;
    std::vector<State> states_;
    std::function<uint8_t*(ProductId, int)> ring_;
    std::function<const uint8_t*(ProductId, uint64_t, int)> input_;
    std::function<size_t(ProductId)> bytes_;
    std::function<bool(uint64_t, SourceFrameView*)> find_;
    std::function<uint64_t(ProductId)> releaseCompleted_;
    std::function<void(ProductId)> workerReusedSink_;
    std::function<bool(ProductId, uint64_t, uint8_t*, size_t)> adopt_;
    std::function<bool(ProductId, uint64_t, uint8_t*, size_t)> carriedAdopt_;
    std::function<void(ProductId)> carriedAdoptedSink_;
    WaitSlotSink waitSlotSink_;
    PublishedSink publishedSink_;
    SinkExceptionHandler sinkExceptionHandler_;
    std::atomic<uint64_t> publishedSinkExceptions_{ 0 };
    std::atomic<uint64_t> arrived_{ 0 };
    std::atomic<uint64_t> skipBefore_{ 0 };
    std::atomic<uint64_t> lateSkipBefore_{ 0 };   // B3 X1: SetLateSkipBefore (lowered by each node's sealLag)
    std::atomic<bool> asyncCpuWorkers_{ false };
    uint64_t ignoredProducers_ = 0;
    LaneProductCounters none_;
};

} // namespace VpSkeleton
