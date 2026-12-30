// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Consolidated per-generation queue/flight state and single-source pop/prune helpers
// shared between VpvHostAccess::RendererState (renderer DLLs) and pure-CPU unit tests.
// Pure C++14, zero GPU / D3D11 / libplacebo / Windows.h dependencies.
//
// Canonical Lock Order (strictly enforced across all src/VP-V/ callers):
//   m_stateMutex -> m_queueMutex -> m_queueHoldMutex (strict leaf lock)
//   1. NEVER acquire blocking m_stateMutex while holding m_queueMutex.
//      (Bill's LibplaceboVideoRenderer::OnVideoState holds m_stateMutex across OnStateAccepted.)
//   2. NEVER acquire m_queueMutex or any other lock while holding m_queueHoldMutex.
//   3. QueueFlightStateT::ResetLocked, PopFrontQueueWithMetaAndTransitionLocked, and
//      BacklogDropPruneAndCountLocked NEVER call Notify(), notify_all(), or DebugLog::Log().

#include <VP-V/core/vprenderer/QueueTimingPolicy.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vpv
{
namespace QueueFlight
{

template <typename MetaT>
struct QueueFlightStateT
{
    enum class ResetMode : uint8_t
    {
        // OnQueueFlush, BeforeReset, BeforeResetLiveQueue.
        // Clears: pendingLowLatencyDrop, pendingDequeuedStateTransition, 4 in-flight fields,
        //         startupSlackOverrideCount, all 4 postRenderBacklog* fields, backlogRun.
        // Preserves: frameMeta inside struct (caller clears frameMeta only in OnQueueFlush).
        GenerationReset,

        // OnStateAccepted(materialSourceTransition == true).
        // Clears: pendingLowLatencyDrop, 4 in-flight fields, all 4 postRenderBacklog* fields, backlogRun.
        // SETS:   pendingDequeuedStateTransition = true (NEVER clears it!).
        // Preserves: startupSlackOverrideCount, frameMeta.
        MaterialSourceTransition,

        // BeforeStop / Stage0_StopAsyncDemands.
        // Clears: all 4 postRenderBacklog* fields, 4 in-flight fields, backlogRun.
        // Preserves: frameMeta, pendingLowLatencyDrop, pendingDequeuedStateTransition, startupSlackOverrideCount
        //            (teardown does not bump generation or drop queued frames).
        StopTeardown,

        // WaitForDequeueLocked (top of wait before CanDequeueLocked).
        // Clears: 4 in-flight fields, all 4 postRenderBacklog* fields.
        // Preserves: frameMeta, backlogRun (sustained excess-depth counter survives frame-to-frame waits),
        //            pendingLowLatencyDrop, pendingDequeuedStateTransition, startupSlackOverrideCount.
        WaitForDequeue,

        // OnBacklogDrop (under r.m_queueMutex, after Bill popped/cleared m_frameQueue).
        // Clears: all 4 postRenderBacklog* fields, backlogRun.
        // Preserves: frameMeta (caller performs range prune < nextSeq / clear), 4 in-flight fields,
        //            pendingLowLatencyDrop, pendingDequeuedStateTransition (caller may SET true if empty & dropped),
        //            startupSlackOverrideCount.
        BacklogDrop
    };

    struct ConsumedPostRenderArm
    {
        bool matched = false;
        bool lowLatency = false;
    };

    // ---- Mutex-guarded fields (ALL reads/writes strictly under r.m_queueMutex) ----

    // Bounded map of per-sequence metadata (under m_queueMutex; pruned on dequeue/flush/drop).
    std::unordered_map<uint64_t, MetaT> frameMeta;
    // Exact un-dequeued sequences evicted/popped from the queue while frameMeta was erased (under m_queueMutex);
    // drained on dequeue to emit QueueEvent::Drop outside m_queueMutex before FramePhase::Begin.
    // Cap matches SkeletonModule's kDropQueue (128).
    static constexpr size_t kMaxPendingDropSeqs = 128u;
    std::vector<uint64_t> pendingDropSeqs;
    uint64_t pendingDropSeqsOverflowCount = 0u;
    QueueTimingPolicy::BacklogRunState backlogRun;
    // Half-2 cadence-repeat excursion guard (guarded by r.m_queueMutex).
    bool dequeuedCadenceRepeatInFlight = false;
    // Pre-5s nominal-rate / render-cycle excursion guard (guarded by r.m_queueMutex).
    bool dequeuedRenderInFlight = false;
    int64_t dequeuedRenderStartQpc = 0;
    double dequeuedMeasuredRateHz = 0.0;

    // ---- Atomic fields (exact memory orderings preserved) ----
    // Plain load() callers MUST use std::memory_order_acquire on both bool atomics.

    // Wave B (T-A3): pending immediate frame drop when Competitive 0-frame queue was momentarily empty at PlanOutputs.
    std::atomic<bool> pendingLowLatencyDrop{ false };
    // Sweep 2C (SW2C-03): marks the first frame enqueued after an in-place OnStateAccepted source transition
    // so render-thread HDR10+/low-latency/grain/scene resets fire at the exact dequeued transition boundary.
    std::atomic<bool> pendingDequeuedStateTransition{ false };

    // mutable ONLY because TryResolveQueueTarget accesses via `const RendererState* const rs`.
    mutable std::atomic<uint64_t> startupSlackOverrideCount{ 0 };
    // F45: bounded cut-hide wait state for non-stall drift drops (guarded by r.m_queueMutex; survives WaitForDequeue).
    mutable int64_t driftDropCutWaitStartQpc = 0;
    mutable std::atomic<uint64_t> driftDropCutTimeoutCount{ 0 };

    // ---- 4 postRenderBacklog* fields (ALL read/write/clear coherently under r.m_queueMutex) ----
    // No direct reads or writes permitted outside QueueFlightStateT helpers.
    mutable bool postRenderBacklogCheckArmed = false;
    mutable uint64_t postRenderBacklogGeneration = 0;
    mutable uint32_t postRenderBacklogThreadId = 0;
    mutable bool postRenderBacklogLowLatency = false;

    // ---- Helpers (ALL require r.m_queueMutex held) ----

    void DisarmPostRenderBacklogCheckLocked() const noexcept
    {
        postRenderBacklogCheckArmed = false;
        postRenderBacklogGeneration = 0;
        postRenderBacklogThreadId = 0;
        postRenderBacklogLowLatency = false;
    }

    void ArmPostRenderBacklogCheckLocked(bool lowLatency, uint64_t generation, uint32_t threadId) noexcept
    {
        postRenderBacklogLowLatency = lowLatency;
        postRenderBacklogGeneration = generation;
        postRenderBacklogThreadId = threadId;
        postRenderBacklogCheckArmed = true;
    }

    // Coherently reads (armed, threadId, generation, lowLatency) under r.m_queueMutex and
    // clears all 4 fields iff armed on currentThreadId (preventing TOCTOU & stale metadata).
    ConsumedPostRenderArm TryConsumePostRenderBacklogCheckLocked(
        uint32_t currentThreadId,
        uint64_t currentGeneration) const noexcept
    {
        ConsumedPostRenderArm out;
        if (!postRenderBacklogCheckArmed || postRenderBacklogThreadId != currentThreadId)
            return out;
        out.matched = (postRenderBacklogGeneration == currentGeneration);
        out.lowLatency = postRenderBacklogLowLatency;
        DisarmPostRenderBacklogCheckLocked();
        return out;
    }

    void RecordPendingDropLocked(uint64_t seq)
    {
        if (seq == 0u)
            return;
        if (std::find(pendingDropSeqs.begin(), pendingDropSeqs.end(), seq) != pendingDropSeqs.end())
            return;
        if (pendingDropSeqs.size() >= kMaxPendingDropSeqs)
        {
            pendingDropSeqs.erase(pendingDropSeqs.begin());
            ++pendingDropSeqsOverflowCount;
        }
        pendingDropSeqs.push_back(seq);
    }

    std::vector<uint64_t> TakePendingDropsBeforeLocked(uint64_t beforeSeq)
    {
        std::vector<uint64_t> out;
        if (pendingDropSeqs.empty() || beforeSeq == 0u)
            return out;
        out.reserve(pendingDropSeqs.size());
        size_t keep = 0u;
        for (size_t i = 0u; i < pendingDropSeqs.size(); ++i)
        {
            const uint64_t seq = pendingDropSeqs[i];
            if (seq < beforeSeq)
                out.push_back(seq);
            else
                pendingDropSeqs[keep++] = seq;
        }
        pendingDropSeqs.resize(keep);
        return out;
    }

    void ClearInFlightLocked() noexcept
    {
        dequeuedCadenceRepeatInFlight = false;
        dequeuedRenderInFlight = false;
        dequeuedRenderStartQpc = 0;
        dequeuedMeasuredRateHz = 0.0;
    }

    // Precondition: caller holds r.m_queueMutex. NEVER notifies or logs.
    void ResetLocked(ResetMode mode) noexcept
    {
        switch (mode)
        {
        case ResetMode::GenerationReset:
            pendingDropSeqs.clear();
            pendingDropSeqsOverflowCount = 0u;
            pendingLowLatencyDrop.store(false, std::memory_order_release);
            pendingDequeuedStateTransition.store(false, std::memory_order_release);
            ClearInFlightLocked();
            startupSlackOverrideCount.store(0u, std::memory_order_relaxed);
            driftDropCutWaitStartQpc = 0;
            driftDropCutTimeoutCount.store(0u, std::memory_order_relaxed);
            DisarmPostRenderBacklogCheckLocked();
            backlogRun.Reset();
            return;

        case ResetMode::MaterialSourceTransition:
            pendingLowLatencyDrop.store(false, std::memory_order_release);
            pendingDequeuedStateTransition.store(true, std::memory_order_release);
            ClearInFlightLocked();
            driftDropCutWaitStartQpc = 0;
            DisarmPostRenderBacklogCheckLocked();
            backlogRun.Reset();
            return;

        case ResetMode::StopTeardown:
            DisarmPostRenderBacklogCheckLocked();
            ClearInFlightLocked();
            driftDropCutWaitStartQpc = 0;
            backlogRun.Reset();
            return;

        case ResetMode::WaitForDequeue:
            ClearInFlightLocked();
            DisarmPostRenderBacklogCheckLocked();
            return;

        case ResetMode::BacklogDrop:
            DisarmPostRenderBacklogCheckLocked();
            driftDropCutWaitStartQpc = 0;
            backlogRun.Reset();
            return;
        }
    }
};

// Precondition: caller holds r.m_queueMutex and has verified !fileSource / !m_currentFrameMeta.fileFrame
// where policy exempts file frames. NEVER notifies or logs.
// Pops front() from `queue`, preserves frameMeta if another queued entry shares dropped.sourceSequence
// (e.g. a cadence repeat), otherwise erases frameMeta[dropped.sourceSequence] and propagates
// stateTransitionBefore onto the surviving front entry (default-inserting MetaT if absent) or onto
// flight.pendingDequeuedStateTransition when the queue becomes empty. Invokes `onDiscard(dropped)`.
template <typename QueueT, typename MetaT, typename OnDiscardFn>
bool PopFrontQueueWithMetaAndTransitionLocked(
    QueueT& queue,
    QueueFlightStateT<MetaT>& flight,
    OnDiscardFn&& onDiscard)
{
    if (queue.empty())
        return false;
    auto dropped = std::move(queue.front());
    queue.pop_front();
    bool sameSeqRemaining = false;
    for (const auto& qf : queue)
    {
        if (qf.sourceSequence == dropped.sourceSequence)
        {
            sameSeqRemaining = true;
            break;
        }
    }
    if (!sameSeqRemaining)
    {
        const auto dropMetaIt = flight.frameMeta.find(dropped.sourceSequence);
        if (dropMetaIt != flight.frameMeta.end())
        {
            const bool hadTransition = dropMetaIt->second.stateTransitionBefore;
            const bool wasUndequeued = !dropMetaIt->second.dequeuedOnce;
            flight.frameMeta.erase(dropMetaIt);
            if (wasUndequeued)
                flight.RecordPendingDropLocked(dropped.sourceSequence);
            if (hadTransition)
            {
                if (!queue.empty())
                    flight.frameMeta[queue.front().sourceSequence].stateTransitionBefore = true;
                else
                    flight.pendingDequeuedStateTransition.store(true, std::memory_order_release);
            }
        }
    }
    onDiscard(dropped);
    return true;
}

struct BacklogDropPruneResult
{
    uint64_t nextSeq = 0;
    uint64_t realDroppedFrames = 0;
    bool queueEmptyAfterDrop = false;
    bool droppedTransition = false;
};

// Precondition: caller holds r.m_queueMutex after Bill popped/cleared `queue`. NEVER notifies or logs.
// Counts real never-dequeued dropped frames (!dequeuedOnce), prunes stale frameMeta (< nextSeq or all if empty),
// and propagates any dropped stateTransitionBefore onto frameMeta[nextSeq] (default-inserting if absent) or
// onto flight.pendingDequeuedStateTransition when the queue became empty.
template <typename QueueT, typename MetaT>
BacklogDropPruneResult BacklogDropPruneAndCountLocked(
    const QueueT& queue,
    QueueFlightStateT<MetaT>& flight)
{
    BacklogDropPruneResult out;
    if (queue.empty())
    {
        out.queueEmptyAfterDrop = true;
        std::vector<uint64_t> droppedSeqs;
        droppedSeqs.reserve(flight.frameMeta.size());
        for (const auto& kv : flight.frameMeta)
        {
            if (kv.second.stateTransitionBefore)
                out.droppedTransition = true;
            if (!kv.second.dequeuedOnce)
            {
                ++out.realDroppedFrames;
                droppedSeqs.push_back(kv.first);
            }
        }
        // Sort ascending before recording so any cap eviction discards the oldest sequences deterministically
        // instead of hash-table iteration order.
        std::sort(droppedSeqs.begin(), droppedSeqs.end());
        for (uint64_t seq : droppedSeqs)
            flight.RecordPendingDropLocked(seq);
        flight.frameMeta.clear();
        if (out.droppedTransition)
            flight.pendingDequeuedStateTransition.store(true, std::memory_order_release);
        return out;
    }

    out.nextSeq = queue.front().sourceSequence;
    for (auto it = flight.frameMeta.begin(); it != flight.frameMeta.end(); )
    {
        if (it->first < out.nextSeq)
        {
            if (it->second.stateTransitionBefore)
                out.droppedTransition = true;
            if (!it->second.dequeuedOnce)
                ++out.realDroppedFrames;
            it = flight.frameMeta.erase(it);
        }
        else
        {
            ++it;
        }
    }
    if (out.droppedTransition)
        flight.frameMeta[out.nextSeq].stateTransitionBefore = true;
    return out;
}

struct PendingDropChunk
{
    uint64_t survivorSeq = 0u;
    uint32_t count = 0u;
};

// Pure-CPU helper shared by LvrHostQueueDispatch::OnFrameDequeued and CPU unit tests.
// Excludes seq == 0 and any sequences in the cadence drift-drop suffix [driftStart, sourceSequence),
// sorts and deduplicates, then coalesces contiguous runs into chunks <= maxChunk (matching
// SkeletonModuleInternal.h::kMaxDropsPerEvent = 16) so SkeletonModule / SkeletonMemo / MotionFeed
// receive exact [survivorSeq - count, survivorSeq) Drop notifications with zero dropsLost.
inline std::vector<PendingDropChunk> BuildPendingDropChunks(
    std::vector<uint64_t> pendingDrops,
    uint64_t sourceSequence,
    uint64_t driftDropDelta,
    uint64_t maxChunk = 16u)
{
    std::vector<PendingDropChunk> chunks;
    if (pendingDrops.empty() || sourceSequence == 0u || maxChunk == 0u)
        return chunks;
    const uint64_t driftStart = (driftDropDelta == 0u)
        ? sourceSequence
        : (sourceSequence > driftDropDelta ? (sourceSequence - driftDropDelta) : 0u);
    pendingDrops.erase(
        std::remove_if(pendingDrops.begin(), pendingDrops.end(),
            [driftStart](uint64_t seq) { return seq == 0u || seq >= driftStart; }),
        pendingDrops.end());
    if (pendingDrops.size() > 1u)
    {
        std::sort(pendingDrops.begin(), pendingDrops.end());
        pendingDrops.erase(std::unique(pendingDrops.begin(), pendingDrops.end()), pendingDrops.end());
    }
    size_t idx = 0u;
    while (idx < pendingDrops.size())
    {
        const uint64_t runStart = pendingDrops[idx];
        uint64_t runEnd = runStart;
        ++idx;
        while (idx < pendingDrops.size() &&
            pendingDrops[idx] == runEnd + 1u &&
            (runEnd - runStart + 1u) < maxChunk)
        {
            runEnd = pendingDrops[idx];
            ++idx;
        }
        PendingDropChunk chunk;
        chunk.survivorSeq = runEnd + 1u;
        chunk.count = static_cast<uint32_t>(runEnd - runStart + 1u);
        chunks.push_back(chunk);
    }
    return chunks;
}

// H5 / M3 runtime seam: pure-CPU drop-notification assembly shared by
// LvrHostQueueDispatch::OnFrameDequeued and unit tests.
// Uses sourceSequence as driftSurvivor whenever prevSourceSequence + 1u is in pendingDrops
// (so a dead evicted frame is never emitted as the drift survivor).
struct DequeueDropAction
{
    enum class Kind : uint8_t { OverflowGap, PendingDropChunk, DriftDrop };
    Kind kind = Kind::PendingDropChunk;
    uint64_t survivorSeq = 0u;
    uint32_t count = 0u;
    uint32_t flags = 0u;
    const char* gapCause = nullptr;
    bool dropListOverflow = false;
};

inline std::vector<DequeueDropAction> BuildDequeueDropActions(
    std::vector<uint64_t> pendingDrops,
    uint64_t pendingDropOverflowCount,
    uint64_t driftDropDelta,
    uint64_t sourceSequence,
    uint64_t prevSourceSequence,
    uint64_t frameGeneration,
    uint64_t prevFrameGeneration,
    bool gapBefore,
    const char* gapCause,
    uint32_t driftDropFlag = 0u,
    uint64_t maxChunk = 16u)
{
    std::vector<DequeueDropAction> actions;
    if (pendingDropOverflowCount > 0u)
    {
        DequeueDropAction ov;
        ov.kind = DequeueDropAction::Kind::OverflowGap;
        ov.gapCause = (gapBefore && gapCause != nullptr)
            ? gapCause
            : "queue drop tracker overflow";
        ov.dropListOverflow = true;
        actions.push_back(ov);
        return actions;
    }

    const bool canComputeSurvivor =
        prevSourceSequence > 0u && prevSourceSequence < (std::numeric_limits<uint64_t>::max)();
    const uint64_t candidateDriftSurvivor = canComputeSurvivor ? (prevSourceSequence + 1u) : 0u;
    const bool candidateSurvivorEvicted =
        (driftDropDelta == 1u && canComputeSurvivor &&
         std::find(pendingDrops.begin(), pendingDrops.end(), candidateDriftSurvivor) != pendingDrops.end());

    if (!pendingDrops.empty())
    {
        // Pending drops record only never-dequeued queue evictions (!dequeuedOnce), whereas Bill's
        // m_sceneCorrectionDropCount increments after OnFrameDequeued on an already-dequeued frame.
        // Never subtract driftDropDelta as a suffix from pendingDrops or adjacent queue drops are lost.
        const std::vector<PendingDropChunk> chunks =
            BuildPendingDropChunks(std::move(pendingDrops), sourceSequence, 0u, maxChunk);
        for (const PendingDropChunk& chunk : chunks)
        {
            DequeueDropAction a;
            a.kind = DequeueDropAction::Kind::PendingDropChunk;
            a.survivorSeq = chunk.survivorSeq;
            a.count = chunk.count;
            a.flags = 0u;
            actions.push_back(a);
        }
    }

    if (driftDropDelta > 0u && sourceSequence > 0u)
    {
        const uint64_t driftSurvivor = (driftDropDelta == 1u &&
            prevFrameGeneration == frameGeneration &&
            prevSourceSequence > 0u &&
            prevSourceSequence < sourceSequence &&
            !candidateSurvivorEvicted)
            ? candidateDriftSurvivor
            : sourceSequence;
        DequeueDropAction d;
        d.kind = DequeueDropAction::Kind::DriftDrop;
        d.survivorSeq = driftSurvivor;
        d.count = static_cast<uint32_t>((std::min<uint64_t>)(driftDropDelta, (std::numeric_limits<uint32_t>::max)()));
        d.flags = driftDropFlag;
        actions.push_back(d);
    }
    return actions;
}

// L3: shared steady sub-rate capture detector used by both LvrHostIngressAndQueue and
// LvrHostQueueDispatch. Steady sub-rate capture (e.g. 6/12 fps inside a 24p signal mode)
// stamps uniform gapFrames > 0 with gapCause == "missed frames" on every consecutive queued frame.
// Require >= kMinSteadySubRateFrames (3) consecutive non-repeat frames so 2 consecutive real
// overflow/glitch gaps on a shallow 2-frame queue never suppress epoch boundaries.
constexpr size_t kMinSteadySubRateFrames = 3u;

template <typename QueueT, typename MetaMapT>
inline bool IsSteadySubRateStream(const QueueT& queue, const MetaMapT& frameMeta)
{
    size_t nonRepeatValidCount = 0;
    size_t nonRepeatGapCount = 0;
    uint32_t commonGapFrames = 0;
    bool uniformSubRateGap = true;
    for (size_t index = 0; index < queue.size(); ++index)
    {
        const auto& q = queue[index];
        if (q.cadenceRepeat || !q.state)
            continue;
        ++nonRepeatValidCount;
        const auto metaIt = frameMeta.find(q.sourceSequence);
        if (metaIt == frameMeta.end() || !metaIt->second.gapBefore)
        {
            uniformSubRateGap = false;
            continue;
        }
        const auto& m = metaIt->second;
        const bool isMissedFrameGap = m.gapFrames > 0u &&
            m.gapCause != nullptr &&
            std::strcmp(m.gapCause, "missed frames") == 0;
        if (!isMissedFrameGap)
        {
            uniformSubRateGap = false;
            continue;
        }
        if (commonGapFrames == 0u)
            commonGapFrames = m.gapFrames;
        else if (m.gapFrames != commonGapFrames)
            uniformSubRateGap = false;
        ++nonRepeatGapCount;
    }
    return uniformSubRateGap &&
        nonRepeatValidCount >= kMinSteadySubRateFrames &&
        nonRepeatGapCount == nonRepeatValidCount;
}

}  // namespace QueueFlight
}  // namespace Vpv
