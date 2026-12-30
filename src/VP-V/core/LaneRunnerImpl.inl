// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line method definitions for VpSkeleton::LaneRunner (LaneRunner.h).
// Included ONCE at global scope in AnalysisLane.cpp (compiled in VideoProcessor-Lib,
// VideoProcessor-BetaTests, and VideoProcessor-BetaTestsHost; zero duplicate-symbol risk).
#pragma once

#include <VP-V/core/ComputeOnce.h>
#include "LaneRunner.h"

#include <exception>
#include <string>

namespace VpSkeleton {

LaneRunner::LaneRunner(SlotTable& table, const VpIndicator::Indicator* indicator, std::function<uint64_t()> nowUs)
    : table_(table)
    , indicator_(indicator)
    , nowUs_(std::move(nowUs))
{
    ProductId maxId = 0;
    for (size_t i = 0; i < table_.Count(); ++i)
        if (table_.NodeAt(i).id > maxId)
            maxId = table_.NodeAt(i).id;
    states_ = std::vector<State>(table_.Count() == 0 ? size_t(0) : size_t(maxId) + 1u);
    for (size_t i = 0; i < table_.Count(); ++i) {
        const Node& n = table_.NodeAt(i);
        State& st = states_[n.id];
        st.node = &n;
        st.set = &table_.At(i);
    }
}

void LaneRunner::Register(ILaneProducer* p)
{
    const ProductId id = p ? p->Product() : kNoProduct;
    State* st = StateOf(id);
    if (!st || !st->node || st->producer) {
        ++ignoredProducers_;
        return;
    }
    st->producer = p;
}

void LaneRunner::QuiesceAndDisableAll()
{
    for (State& st : states_) {
        if (!st.node)
            continue;
        if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
            std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
            st.laned.store(false, std::memory_order_release);
        } else {
            st.laned.store(false, std::memory_order_release);
        }
    }
}

void LaneRunner::CancelRemainingInFlight()
{
    for (State& st : states_) {
        if (!st.node || (st.node->backend != Backend::Cpu && st.node->backend != Backend::Ofa))
            continue;
        SourceFrameView droppedSrc;
        std::lock_guard<std::mutex> stepLock(st.stepMutex);
        std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
        st.laned.store(false, std::memory_order_release);
        const Phase p = st.phase.load(std::memory_order_acquire);
        if (p == Phase::Idle)
            continue;
        if (p == Phase::Claimed) {
            st.pins.Unpin();
            ReleaseSource(st, &droppedSrc);
            st.set->Unclaim(st.ticket);
            st.phase.store(Phase::Idle, std::memory_order_release);
            st.activeSeq.store(~uint64_t(0), std::memory_order_release);
            continue;
        }
        if (p == Phase::Running && st.producer) {
            st.producer->Cancel(st.job);
            st.counters.cancelled.fetch_add(1, std::memory_order_relaxed);
        }
        st.phase.store(Phase::Abandoning, std::memory_order_release);
        AbandonJobLocked(st, &droppedSrc);
    }
}

void LaneRunner::CarryHistoryFrom(const LaneRunner& prev)
{
    if (this == &prev)
        return;
    for (State& dst : states_) {
        if (!dst.node || dst.node->backend != Backend::Cpu)
            continue;
        const State* srcPtr = prev.StateOf(dst.node->id);
        if (!srcPtr || !srcPtr->node || srcPtr->node->backend != Backend::Cpu)
            continue;
        std::vector<State::OwnerFormDone> doneSnap;
        std::vector<State::WorkerBegan> beganSnap;
        {
            std::lock_guard<std::mutex> prevLock(const_cast<std::mutex&>(srcPtr->cpuChunkMutex));
            doneSnap.reserve(srcPtr->ownerFormDoneCount);
            for (size_t i = 0; i < srcPtr->ownerFormDoneCount; ++i) {
                const size_t idx = (srcPtr->ownerFormDoneHead + State::kOwnerFormDoneCap - srcPtr->ownerFormDoneCount + i)
                                   % State::kOwnerFormDoneCap;
                if (srcPtr->ownerFormDoneSeqs[idx].valid)
                    doneSnap.push_back(srcPtr->ownerFormDoneSeqs[idx]);
            }
            beganSnap.reserve(srcPtr->workerBeganCount);
            for (size_t i = 0; i < srcPtr->workerBeganCount; ++i) {
                const size_t idx = (srcPtr->workerBeganHead + State::kOwnerFormDoneCap - srcPtr->workerBeganCount + i)
                                   % State::kOwnerFormDoneCap;
                if (srcPtr->workerBeganSeqs[idx].valid)
                    beganSnap.push_back(srcPtr->workerBeganSeqs[idx]);
            }
        }
        if (doneSnap.empty() && beganSnap.empty())
            continue;
        std::lock_guard<std::mutex> dstLock(dst.cpuChunkMutex);
        for (const State::OwnerFormDone& d : doneSnap)
            RecordOwnerFormDoneLocked(dst, d.seq, d.honoured, d.mask);
        for (const State::WorkerBegan& b : beganSnap)
            RecordWorkerBeganLocked(dst, b.seq, b.honoured);
    }
}

LaneRunner::OwnerFormClaim LaneRunner::BeginOwnerFormOrTakeOver(ProductId id, uint64_t seq)
{
    if (indicator_ != nullptr && indicator_->HandedOver())
        return OwnerFormClaim::InFlightFailed;
    State* sp = StateOf(id);
    if (!sp || !sp->producer || !sp->node || sp->node->backend != Backend::Cpu)
        return OwnerFormClaim::Proceed;
    State& st = *sp;
    SourceFrameView droppedSrc;   // declared BEFORE lock: destroyed AFTER cpuChunkMutex is unlocked
    std::unique_lock<std::mutex> lock(st.cpuChunkMutex);
    const VpIndicator::CounterMask contentReads = st.node->reads & ~VpIndicator::Bit(VpIndicator::kGraph);
    const Phase p = st.phase.load(std::memory_order_acquire);
    if ((p == Phase::Running || p == Phase::Completing) && st.seq == seq) {
        bool stampFresh = true;
        if (indicator_ != nullptr) {
            const VpIndicator::Stamp cur = indicator_->StampOf(seq);
            if (indicator_->HandedOver())
                return OwnerFormClaim::InFlightFailed;
            stampFresh = VpIndicator::SameOrStartupFullOnly(
                indicator_, seq, st.set->LaneHeader(st.ticket).honoured, cur, contentReads);
        }
        if (!stampFresh) {
            if (p == Phase::Running) {
                st.producer->Cancel(st.job);
                st.counters.cancelled.fetch_add(1, std::memory_order_relaxed);
            }
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            AbandonJobLocked(st, &droppedSrc);
            st.ownerFormActiveSeqs.push_back(seq);
            return OwnerFormClaim::Proceed;
        }
        const bool alreadyBegan = st.began;
        uint64_t publishedSeq = 0;
        const StepOutcome res = TakeOverLocked(st, &droppedSrc, &publishedSeq);
        if (res == StepOutcome::Published) {
            lock.unlock();
            InvokePublishedSink(st.node->id, publishedSeq);
            return OwnerFormClaim::TookOverPublished;
        }
        if (alreadyBegan)
            return OwnerFormClaim::InFlightFailed;       // TakeOver ended non-Published after Begin() already ran on seq (same stamp)
        st.ownerFormActiveSeqs.push_back(seq);
        return OwnerFormClaim::Proceed;
    }
    VpIndicator::Stamp beganStamp;
    if (FindWorkerBeganLocked(st, seq, &beganStamp)) {
        bool sameStamp = true;
        if (indicator_ != nullptr) {
            const VpIndicator::Stamp cur = indicator_->StampOf(seq);
            if (indicator_->HandedOver())
                return OwnerFormClaim::InFlightFailed;
            sameStamp = !beganStamp.ancient
                && VpIndicator::SameOrStartupFullOnly(indicator_, seq, beganStamp, cur, contentReads);
        }
        if (sameStamp)
            return OwnerFormClaim::TookOverPublished;    // Worker already ran Begin() on seq for this stamp: read published slot if present, else decline without duplicate RunCpuLive
    }
    st.ownerFormActiveSeqs.push_back(seq);
    return OwnerFormClaim::Proceed;
}

void LaneRunner::EndOwnerForm(ProductId id, uint64_t seq, bool succeeded,
                              const VpIndicator::Stamp& honoured,
                              VpIndicator::CounterMask mask)
{
    State* sp = StateOf(id);
    if (!sp || !sp->producer || !sp->node || sp->node->backend != Backend::Cpu)
        return;
    State& st = *sp;
    std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
    for (auto it = st.ownerFormActiveSeqs.begin(); it != st.ownerFormActiveSeqs.end(); ++it) {
        if (*it == seq) {
            st.ownerFormActiveSeqs.erase(it);
            break;
        }
    }
    if (succeeded)
        RecordOwnerFormDoneLocked(st, seq, honoured, mask);
}

bool LaneRunner::TakeOverCpuInFlight(ProductId id, uint64_t seq)
{
    State* sp = StateOf(id);
    if (!sp || !sp->producer || !sp->node || sp->node->backend != Backend::Cpu)
        return false;
    State& st = *sp;
    SourceFrameView droppedSrc;   // declared BEFORE lock: destroyed AFTER cpuChunkMutex is unlocked (lock-order invariant)
    uint64_t publishedSeq = 0;
    StepOutcome res = StepOutcome::Ran;
    {
        std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
        const Phase p = st.phase.load(std::memory_order_acquire);
        if ((p != Phase::Running && p != Phase::Completing) || st.seq != seq)
            return false;
        res = TakeOverLocked(st, &droppedSrc, &publishedSeq);
    }
    if (res == StepOutcome::Published)
        InvokePublishedSink(st.node->id, publishedSeq);
    return res != StepOutcome::WaitingDevice;
}

LaneRunner::GpuTakeOver LaneRunner::TakeOverGpuDeferred(ProductId id, uint64_t seq, IGpuDispatcher* dispatcher, int liveIndex)
{
    State* sp = StateOf(id);
    if (!sp || !sp->producer || !sp->node || sp->node->backend != Backend::GpuCompute ||
        dispatcher == nullptr || !dispatcher->SupportsBlitRingToLive() || liveIndex < 0)
    {
        return GpuTakeOver::NotInFlight;
    }
    State& st = *sp;
    const Phase p = st.phase.load(std::memory_order_acquire);
    if ((p != Phase::Running && p != Phase::Completing) || st.seq != seq)
        return GpuTakeOver::NotInFlight;
    bool finished = (p == Phase::Completing);
    if (p == Phase::Running)
    {
        const uint64_t t0 = Now();
        const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(st.job.seq), "lane", static_cast<int64_t>(st.node->id));
        ChunkResult r = ChunkResult::More;
        try {
            while (r == ChunkResult::More)
                r = st.producer->RunChunk(st.job, 0u);
        } catch (...) {
            st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
            try { st.producer->Cancel(st.job); } catch (...) {}
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            AbandonJobLocked(st, nullptr);
            throw;
        }
        const uint64_t t1 = Now();
        const uint64_t dt = t1 > t0 ? t1 - t0 : uint64_t(0);
        st.costUs += dt;
        st.counters.laneUs.fetch_add(dt, std::memory_order_relaxed);
        if (r == ChunkResult::Done)
        {
            finished = true;
        }
        else
        {
            st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
            st.producer->Cancel(st.job);
        }
    }
    const bool blitted = finished && dispatcher->BlitRingToLive(id, st.job.ringSlot, liveIndex);
    if (finished && !blitted)
        st.producer->Cancel(st.job);   // T1 Hunk 5: close generic Cancel asymmetry if BlitRingToLive fails
    st.suppressAbandonedCount = blitted;   // T5 #1d: sticky across WaitingDevice retries
    st.phase.store(Phase::Abandoning, std::memory_order_release);
    // T8 SW3-01: keep AbandonJobLocked (:677) as the single owner of clearing st.activeSeq,
    // strictly after st.set->Abandon confirms completion (never clear activeSeq on WaitingDevice).
    const StepOutcome abandonOutcome = AbandonJobLocked(st, nullptr);
    if (blitted)
    {
        if (st.node->orderedChain)   // T5 #1b: advance orderedChain immediately after successful blit
            st.chain.Published(st.seq);
        st.counters.latePublishes.fetch_add(1, std::memory_order_relaxed);
        return GpuTakeOver::Completed;
    }
    (void)abandonOutcome;   // T5 #1a/#1c: WaitingDevice stays in Phase::Abandoning with activeSeq intact
    return GpuTakeOver::Failed;
}

StepOutcome LaneRunner::Step(ProductId id, uint32_t budgetUs, bool completeOnDone)
{
    State* sp = StateOf(id);
    if (!sp || !sp->producer || !sp->node)
        return StepOutcome::NoProducer;
    State& st = *sp;
    std::unique_lock<std::mutex> stepGuard;
    if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa)
        stepGuard = std::unique_lock<std::mutex>(st.stepMutex);
    if (!st.laned.load(std::memory_order_acquire)) {
        if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
            std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
            const Phase p = st.phase.load(std::memory_order_acquire);
            if (p == Phase::Idle)
                return StepOutcome::NotLaned;
            if (p == Phase::Running) {
                st.producer->Cancel(st.job);
                st.counters.cancelled.fetch_add(1, std::memory_order_relaxed);
                st.phase.store(Phase::Abandoning, std::memory_order_release);
            } else if (p == Phase::Claimed) {
                st.phase.store(Phase::Abandoning, std::memory_order_release);
            }
        } else {
            const Phase p = st.phase.load(std::memory_order_acquire);
            if (p == Phase::Idle)
                return StepOutcome::NotLaned;
            // A job in flight: a claimed or running one is abandoned here; one already complete is
            // published normally (its work is done).
            if (p == Phase::Running) {
                st.producer->Cancel(st.job);
                st.counters.cancelled.fetch_add(1, std::memory_order_relaxed);
                st.phase.store(Phase::Abandoning, std::memory_order_release);
            } else if (p == Phase::Claimed) {
                st.phase.store(Phase::Abandoning, std::memory_order_release);
            }
        }
    }
    for (;;) {
        StepOutcome o = StepOutcome::Failed;
        switch (st.phase.load(std::memory_order_acquire)) {
        case Phase::Idle:
            if (!StartJob(st, &o))
                return o;
            break;   // Claimed: carry on in this Step
        case Phase::Claimed:
            if (!PrepareJob(st, &o))
                return o;
            break;   // Running (or Abandoning): carry on in this Step
        case Phase::Running:
            return RunJob(st, budgetUs, completeOnDone);
        case Phase::Completing:
            return CompleteJob(st);
        case Phase::Abandoning:
            return AbandonJob(st);
        }
    }
}

bool LaneRunner::HasOwnerFormActiveLocked(const State& st, uint64_t seq)
{
    for (uint64_t s : st.ownerFormActiveSeqs)
        if (s == seq)
            return true;
    return false;
}

bool LaneRunner::FindOwnerFormDoneLocked(const State& st, uint64_t seq, State::OwnerFormDone* out)
{
    for (size_t i = 0; i < st.ownerFormDoneCount; ++i) {
        if (st.ownerFormDoneSeqs[i].valid && st.ownerFormDoneSeqs[i].seq == seq) {
            if (out)
                *out = st.ownerFormDoneSeqs[i];
            return true;
        }
    }
    return false;
}

void LaneRunner::RecordOwnerFormDoneLocked(State& st, uint64_t seq,
                                           const VpIndicator::Stamp& honoured, VpIndicator::CounterMask mask)
{
    State::OwnerFormDone e;
    e.seq = seq;
    e.honoured = honoured;
    e.mask = mask;
    e.valid = true;
    for (size_t i = 0; i < st.ownerFormDoneCount; ++i) {
        if (st.ownerFormDoneSeqs[i].valid && st.ownerFormDoneSeqs[i].seq == seq) {
            st.ownerFormDoneSeqs[i] = e;
            return;
        }
    }
    st.ownerFormDoneSeqs[st.ownerFormDoneHead] = e;
    st.ownerFormDoneHead = (st.ownerFormDoneHead + 1u) % st.ownerFormDoneSeqs.size();
    if (st.ownerFormDoneCount < st.ownerFormDoneSeqs.size())
        ++st.ownerFormDoneCount;
}

bool LaneRunner::FindWorkerBeganLocked(const State& st, uint64_t seq, VpIndicator::Stamp* outHonoured)
{
    for (size_t i = 0; i < st.workerBeganCount; ++i) {
        if (st.workerBeganSeqs[i].valid && st.workerBeganSeqs[i].seq == seq) {
            if (outHonoured)
                *outHonoured = st.workerBeganSeqs[i].honoured;
            return true;
        }
    }
    return false;
}

void LaneRunner::RecordWorkerBeganLocked(State& st, uint64_t seq, const VpIndicator::Stamp& honoured)
{
    State::WorkerBegan e;
    e.seq = seq;
    e.honoured = honoured;
    e.valid = true;
    for (size_t i = 0; i < st.workerBeganCount; ++i) {
        if (st.workerBeganSeqs[i].valid && st.workerBeganSeqs[i].seq == seq) {
            st.workerBeganSeqs[i] = e;
            return;
        }
    }
    st.workerBeganSeqs[st.workerBeganHead] = e;
    st.workerBeganHead = (st.workerBeganHead + 1u) % st.workerBeganSeqs.size();
    if (st.workerBeganCount < st.workerBeganSeqs.size())
        ++st.workerBeganCount;
}

StepOutcome LaneRunner::TakeOverLocked(State& st, SourceFrameView* droppedSrc, uint64_t* publishedSeqOut)
{
    const Phase p = st.phase.load(std::memory_order_acquire);
    if (p == Phase::Running) {
        const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(st.job.seq), "lane", static_cast<int64_t>(st.node->id));
        for (;;) {
            const uint64_t t0 = Now();
            ChunkResult r = ChunkResult::Failed;
            try {
                r = st.producer->RunChunk(st.job, kTakeoverBudgetUs);
            } catch (...) {
                st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
                try { st.producer->Cancel(st.job); } catch (...) {}
                st.phase.store(Phase::Abandoning, std::memory_order_release);
                AbandonJobLocked(st, droppedSrc);
                throw;
            }
            const uint64_t t1 = Now();
            const uint64_t dt = t1 > t0 ? t1 - t0 : uint64_t(0);
            st.costUs += dt;
            st.counters.laneUs.fetch_add(dt, std::memory_order_relaxed);
            if (r == ChunkResult::More)
                continue;
            if (r == ChunkResult::Done) {
                st.phase.store(Phase::Completing, std::memory_order_release);
                break;
            }
            st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            return AbandonJobLocked(st, droppedSrc);
        }
    }
    const StepOutcome res = CompleteJobLocked(st, droppedSrc, publishedSeqOut);
    if (res == StepOutcome::Published)
        st.counters.renderAssisted.fetch_add(1, std::memory_order_relaxed);
    return res;
}

bool LaneRunner::StartJob(State& st, StepOutcome* out)
{
    uint64_t seq = st.nextSeq;
    const uint64_t skip = skipBefore_.load(std::memory_order_acquire);
    if (skip > seq)
        seq = skip;
    const uint64_t lateSkip = lateSkipBefore_.load(std::memory_order_acquire);
    const uint64_t lateFloor = lateSkip > st.node->sealLag ? lateSkip - st.node->sealLag : 0u;
    if (lateFloor > seq)
        seq = lateFloor;
    if (indicator_ && indicator_->HasSealed()) {
        // B3 X1: a lagged-seal product's frame stays open until its final seal (N + sealLag): its lane job may still publish
        // it (LATE). sealLag 0 = today (the frames after the last sealed one). A frame accepted on time claims Stale (skipped).
        // R22 / FIX3-D3: two-phase Claimed -> Writing + TakeOverCpuInFlight eliminate pre-Begin and mid-chunk CPU duplicate
        // races by construction, so asyncMargin is 0 (no depth 1-2 queue starvation; orderedChain nodes are never lead-skipped).
        const uint64_t asyncMargin = 0u;
        const uint64_t sealedNext = indicator_->LastSealed() + 1u + asyncMargin;
        const uint64_t lag = st.node->sealLag;
        const uint64_t floorSeq = sealedNext > lag ? sealedNext - lag : 0u;
        if (floorSeq > seq)
            seq = floorSeq;
    }
    if (seq + 1u > arrived_.load(std::memory_order_acquire)) {
        *out = StepOutcome::WaitingSource;
        return false;
    }
    if (st.readsSource && (!find_ || !find_(seq, nullptr))) {   // presence only: no keepAlive copy
        st.nextSeq = seq + 1u;
        st.counters.skippedDropped.fetch_add(1, std::memory_order_relaxed);
        *out = StepOutcome::Late;
        return false;
    }
    // Only Refused gates here; the CarryForward verdict is informational (the slot table decides the reduced form).
    if (st.node->orderedChain && st.chain.Admit(seq) == ChainOrder::Verdict::Refused) {
        // Out of order for the chain (not after the last published frame): refused visibly, the lane moves on.
        st.nextSeq = seq + 1u;
        st.counters.chainRefused.fetch_add(1, std::memory_order_relaxed);
        *out = StepOutcome::Late;
        return false;
    }
    if (DiscontinuityMoved(seq)) {
        RecordDiscontinuityDeferred(st, seq);
        *out = StepOutcome::WaitingDiscontinuity;
        return false;
    }
    if (st.producer != nullptr && st.producer->DeferBegin(seq)) {
        *out = StepOutcome::WaitingInputs;
        return false;
    }
    const Provenance prov = st.node->backend == Backend::Ofa ? Provenance::AheadOfa : Provenance::AheadLane;
    const uint64_t completed = releaseCompleted_ ? releaseCompleted_(st.node->id) : ~uint64_t(0);
    LaneTicket t;
    switch (st.set->Claim(seq, prov, completed, &t)) {
    case ClaimResult::Claimed:
        break;
    case ClaimResult::Stale:
        st.nextSeq = seq + 1u;
        st.counters.staleSkips.fetch_add(1, std::memory_order_relaxed);
        if (st.set->RenderMade(seq)) {
            st.counters.workerReused.fetch_add(1, std::memory_order_relaxed);
            InvokeWorkerReusedSink(st.node->id, seq);
        }
        *out = StepOutcome::Late;
        return false;
    case ClaimResult::TooEarly:
        RecordWaitSlot(st, seq, WaitSlotReason::TooEarly);
        *out = StepOutcome::WaitingSlot;
        return false;
    case ClaimResult::ReleasePending:
        RecordWaitSlot(st, seq, WaitSlotReason::ReleasePending);
        *out = StepOutcome::WaitingSlot;
        return false;
    default:
        *out = StepOutcome::Failed;
        return false;
    }
    st.seq = seq;
    st.ticket = t;
    st.began = false;
    st.pinWaitCounted = false;
    st.costUs = 0;
    st.pins.count = 0;
    st.phase.store(Phase::Claimed, std::memory_order_release);
    return true;
}

bool LaneRunner::PrepareJob(State& st, StepOutcome* out)
{
    if (!st.set->LaneContinue(st.ticket)) {
        st.phase.store(Phase::Abandoning, std::memory_order_release);
        return true;
    }
    if (!st.set->Writable(st.ticket)) {
        // A late reader of the slot's previous tenant still holds a pin (a single-store product's lag-1 reader, a late lane
        // reader): this job waits (Transient). Counted once per job, not per poll.
        if (!st.pinWaitCounted) {
            st.pinWaitCounted = true;
            st.set->MutableCounters().writeWaitPinned.fetch_add(1, std::memory_order_relaxed);
        }
        RecordWaitSlot(st, st.seq, WaitSlotReason::Pinned);
        *out = StepOutcome::WaitingSlot;
        return false;
    }
    const SourceFrameView* src = nullptr;
    if (st.readsSource) {
        SourceFrameView v;
        if (!find_ || !find_(st.seq, &v)) {
            st.counters.skippedDropped.fetch_add(1, std::memory_order_relaxed);
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            return true;
        }
        st.src = std::move(v);   // kept (with its planes) until the job returns to Idle
        src = &st.src;
    }
    Header& hdr = st.set->LaneHeader(st.ticket);
    if (!table_.LaneAncestors(st.node->id, st.seq, hdr, st.pins)) {
        *out = StepOutcome::WaitingInputs;
        return false;
    }
    // The stamp is read AFTER the pins: a late event then either precedes the Begin (honoured) or
    // is seen by the seal (mismatch -> live).
    hdr.honoured = indicator_ ? indicator_->StampOf(st.seq) : VpIndicator::Stamp();
    if (DiscontinuityMoved(st.seq, &hdr.honoured)) {
        st.pins.Unpin();
        st.src = SourceFrameView();
        st.set->Unclaim(st.ticket);
        st.phase.store(Phase::Idle, std::memory_order_release);
        RecordDiscontinuityDeferred(st, st.seq);
        *out = StepOutcome::WaitingDiscontinuity;
        return false;
    }
    hdr.seq = st.seq;   // F182: refresh slot header seq on ring-slot reuse so GPU dispatch never trips stale takeover stamp
    hdr.prov = st.ticket.prov;
    hdr.cgen = 0;
    hdr.costUs = 0;

    LaneJobContext& job = st.job;
    job = LaneJobContext();
    job.node = st.node;
    job.seq = st.seq;
    job.ticket = st.ticket;
    job.ringSlot = int(st.ticket.slot);
    job.inputs = &st.pins;
    job.source = src;
    job.out = ring_ ? ring_(st.node->id, job.ringSlot) : nullptr;
    job.outBytes = bytes_ ? bytes_(st.node->id) : size_t(0);
    job.header = &hdr;
    job.chainReduced = hdr.chainReduced;
    if (input_)
        for (size_t k = 0; k < st.pins.count && k < job.inputData.size(); ++k)
            if (st.pins.sets[k] != nullptr)   // null: an absent chain-self input (carry-forward)
                job.inputData[k] = input_(st.pins.sets[k]->Product(), st.pins.seqs[k], st.pins.liveIndex[k]);

    // C5-SKREDS MUST-1: a publication of this frame by the product's owner fill (the same law over the same inputs) is adopted:
    // copied into the slot and published as the job's result, never computed a second time (counted workerAdopted).
    // Runs strictly outside cpuChunkMutex (adopt_ takes SkeletonMemo's lock).
    if (adopt_ && st.node->backend == Backend::Cpu && job.out != nullptr && job.outBytes != 0
        && adopt_(st.node->id, st.seq, job.out, job.outBytes)) {
        bool adopted = false;
        {
            std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
            bool adoptFresh = true;
            if (indicator_ != nullptr) {
                const VpIndicator::Stamp cur = indicator_->StampOf(st.seq);
                if (DiscontinuityMoved(st.seq, &cur)
                    || !VpIndicator::SameOrStartupFullOnly(indicator_, st.seq, hdr.honoured, cur, st.node->reads)
                    || (indicator_->HasSealed() && st.seq + st.node->sealLag <= indicator_->LastSealed()))
                    adoptFresh = false;
            }
            if (!st.laned.load(std::memory_order_acquire) || !adoptFresh || !st.set->LaneContinue(st.ticket)) {
                st.phase.store(Phase::Abandoning, std::memory_order_release);
                return true;
            }
            st.counters.workerAdopted.fetch_add(1, std::memory_order_relaxed);
            st.activeSeq.store(st.seq, std::memory_order_release);
            st.phase.store(Phase::Completing, std::memory_order_release);   // began stays false: nothing was submitted (the default fence values apply)
            adopted = true;
        }
        // Notify SkeletonMemo strictly AFTER unlocking cpuChunkMutex (preserves stepMutex -> SkeletonMemo::mutex_ -> cpuChunkMutex).
        if (adopted)
            InvokeCarriedAdoptedSink(st.node->id, st.seq);
        return true;
    }

    SourceFrameView droppedSrc;   // declared BEFORE cpuChunkMutex: destroyed AFTER unlock (lock-order invariant)
    bool adoptedCarriedOwnerForm = false;
    bool ownerFormWaited = false;
    auto enterWritingAndBegin = [&]() -> bool {
        if (st.node->backend == Backend::Cpu && HasOwnerFormActiveLocked(st, st.seq)) {
            st.pins.Unpin();
            ReleaseSource(st, &droppedSrc);
            ownerFormWaited = true;
            *out = StepOutcome::WaitingSlot;
            return false;
        }
        State::OwnerFormDone done;
        if (st.node->backend == Backend::Cpu && FindOwnerFormDoneLocked(st, st.seq, &done)) {
            bool doneFresh = true;
            if (indicator_ != nullptr) {
                const VpIndicator::Stamp cur = indicator_->StampOf(st.seq);
                if (indicator_->HandedOver()) {
                    st.phase.store(Phase::Abandoning, std::memory_order_release);
                    return true;
                }
                doneFresh = !done.honoured.ancient && VpIndicator::SameFor(done.honoured, cur, done.mask);
            }
            if (doneFresh) {
                if (!st.laned.load(std::memory_order_acquire)
                    || DiscontinuityMoved(st.seq)
                    || (indicator_ && indicator_->HasSealed() && st.seq + st.node->sealLag <= indicator_->LastSealed())
                    || !st.set->LaneContinue(st.ticket)) {
                    st.phase.store(Phase::Abandoning, std::memory_order_release);
                    return true;
                }
                if (carriedAdopt_ && job.out != nullptr && job.outBytes != 0
                    && (indicator_ == nullptr || VpIndicator::SameFor(hdr.honoured, done.honoured, done.mask))
                    && carriedAdopt_(st.node->id, st.seq, job.out, job.outBytes)) {
                    st.counters.workerAdopted.fetch_add(1, std::memory_order_relaxed);
                    st.activeSeq.store(st.seq, std::memory_order_release);
                    st.phase.store(Phase::Completing, std::memory_order_release);
                    adoptedCarriedOwnerForm = true;
                    return true;
                }
                st.phase.store(Phase::Abandoning, std::memory_order_release);
                return true;
            }
            // ComputeCpuOwnerForm already executed RunCpuLive (and fired U*/lane:*) on st.seq:
            // never fall through to Begin(job) a second time even when doneFresh is false (e.g. ancient/changed stamp).
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            return true;
        }
        if (!st.laned.load(std::memory_order_acquire)
            || DiscontinuityMoved(st.seq)
            || (indicator_ && indicator_->HasSealed() && st.seq + st.node->sealLag <= indicator_->LastSealed())
            || !st.set->StartWriting(st.ticket)) {
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            return true;
        }
        const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(job.seq), "lane", static_cast<int64_t>(st.node->id));
        bool beganOk = false;
        try {
            beganOk = st.producer->Begin(job);
        } catch (...) {
            st.counters.beginFailures.fetch_add(1, std::memory_order_relaxed);
            st.phase.store(Phase::Abandoning, std::memory_order_release);
            AbandonJobLocked(st, &droppedSrc);
            throw;
        }
        if (!beganOk) {
            st.counters.beginFailures.fetch_add(1, std::memory_order_relaxed);
            st.phase.store(Phase::Abandoning, std::memory_order_release);   // nothing submitted: the default fence values apply
            return true;
        }
        st.began = true;
        if (st.node->backend == Backend::Cpu)
            RecordWorkerBeganLocked(st, st.seq, hdr.honoured);
        VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(st.node->id))).c_str(), job.seq, ::ComputeOnce::Variant(0));   // compute-once: the lane worker compute (one per product, frame)
        if (hdr.chainReduced)   // counted once the job really started (not on a failed Begin)
            st.counters.chainCarryForward.fetch_add(1, std::memory_order_relaxed);
        st.activeSeq.store(st.seq, std::memory_order_release);
        st.phase.store(Phase::Running, std::memory_order_release);
        return true;
    };

    bool entered = false;
    if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
        std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
        entered = enterWritingAndBegin();
    } else {
        entered = enterWritingAndBegin();
    }
    // Notify SkeletonMemo / wait-slot observer strictly AFTER unlocking cpuChunkMutex.
    if (ownerFormWaited)
        RecordWaitSlot(st, st.seq, WaitSlotReason::OwnerForm);
    if (adoptedCarriedOwnerForm)
        InvokeCarriedAdoptedSink(st.node->id, st.seq);
    return entered;
}

void LaneRunner::RecordWaitSlot(State& st, uint64_t seq, WaitSlotReason reason)
{
    if (st.lastWaitSlotSeq == seq && st.lastWaitSlotReason == reason)
        return;
    st.lastWaitSlotSeq = seq;
    st.lastWaitSlotReason = reason;
    switch (reason) {
    case WaitSlotReason::TooEarly:
        st.counters.waitSlotTooEarly.fetch_add(1, std::memory_order_relaxed);
        break;
    case WaitSlotReason::ReleasePending:
        st.counters.waitSlotReleasePending.fetch_add(1, std::memory_order_relaxed);
        break;
    case WaitSlotReason::Pinned:
        st.counters.waitSlotPinned.fetch_add(1, std::memory_order_relaxed);
        break;
    case WaitSlotReason::OwnerForm:
        st.counters.waitSlotOwnerForm.fetch_add(1, std::memory_order_relaxed);
        break;
    default:
        return;
    }
    if (waitSlotSink_) {
        const uint64_t sealed = (indicator_ && indicator_->HasSealed()) ? indicator_->LastSealed() : 0u;
        InvokeWaitSlotSink(st.node->id, seq, reason, st.node->ring, sealed);
    }
}

StepOutcome LaneRunner::RunJobLocked(State& st, uint32_t budgetUs, bool completeOnDone, SourceFrameView* droppedOut, uint64_t* publishedSeqOut)
{
    if (st.phase.load(std::memory_order_acquire) != Phase::Running)
        return StepOutcome::Ran;   // already completed or abandoned by TakeOverCpuInFlight
    if (!st.set->LaneContinue(st.ticket)) {
        st.producer->Cancel(st.job);
        st.counters.cancelled.fetch_add(1, std::memory_order_relaxed);
        st.phase.store(Phase::Abandoning, std::memory_order_release);
        return AbandonJobLocked(st, droppedOut);
    }
    const uint64_t t0 = Now();
    const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(st.job.seq), "lane", static_cast<int64_t>(st.node->id));
    ChunkResult r = ChunkResult::Failed;
    try {
        r = st.producer->RunChunk(st.job, budgetUs);
    } catch (...) {
        st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
        try { st.producer->Cancel(st.job); } catch (...) {}
        st.phase.store(Phase::Abandoning, std::memory_order_release);
        AbandonJobLocked(st, droppedOut);
        throw;
    }
    const uint64_t t1 = Now();
    const uint64_t dt = t1 > t0 ? t1 - t0 : uint64_t(0);
    st.costUs += dt;
    st.counters.laneUs.fetch_add(dt, std::memory_order_relaxed);
    if (r == ChunkResult::More)
        return StepOutcome::Ran;
    if (r == ChunkResult::Done) {
        st.phase.store(Phase::Completing, std::memory_order_release);
        return completeOnDone ? CompleteJobLocked(st, droppedOut, publishedSeqOut) : StepOutcome::Ran;
    }
    st.counters.chunkFailures.fetch_add(1, std::memory_order_relaxed);
    st.phase.store(Phase::Abandoning, std::memory_order_release);
    return AbandonJobLocked(st, droppedOut);
}

StepOutcome LaneRunner::RunJob(State& st, uint32_t budgetUs, bool completeOnDone)
{
    uint64_t publishedSeq = 0;
    StepOutcome res = StepOutcome::Ran;
    if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
        SourceFrameView droppedSrc;   // destroyed AFTER cpuChunkMutex is unlocked
        {
            std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
            res = RunJobLocked(st, budgetUs, completeOnDone, &droppedSrc, &publishedSeq);
        }
    } else {
        res = RunJobLocked(st, budgetUs, completeOnDone, nullptr, &publishedSeq);
    }
    if (res == StepOutcome::Published)
        InvokePublishedSink(st.node->id, publishedSeq);
    return res;
}

StepOutcome LaneRunner::CompleteJobLocked(State& st, SourceFrameView* droppedOut, uint64_t* publishedSeqOut)
{
    if (st.phase.load(std::memory_order_acquire) != Phase::Completing)
        return StepOutcome::Ran;   // already completed by TakeOverCpuInFlight
    // The header is ours only while the slot is: after the seal it belongs to the slot's tenant.
    if (st.set->LaneContinue(st.ticket))
        st.set->LaneHeader(st.ticket).costUs = st.costUs > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(st.costUs);
    // An adopted frame never began the producer: the default fence values (as AbandonJob), not the producer's.
    const PublishResult r = st.set->Publish(st.ticket, st.began ? st.producer->ProducerSignal() : uint64_t(0),
                                            st.began ? st.producer->ProducerCompleted() : ~uint64_t(0));
    if (r == PublishResult::NotComplete)
        return StepOutcome::WaitingDevice;
    const uint64_t completedSeq = st.seq;
    st.pins.Unpin();
    ReleaseSource(st, droppedOut);
    st.nextSeq = completedSeq + 1u;
    st.phase.store(Phase::Idle, std::memory_order_release);
    st.activeSeq.store(~uint64_t(0), std::memory_order_release);
    if (r == PublishResult::Published) {
        if (st.node->orderedChain)
            st.chain.Published(completedSeq);
        st.counters.published.fetch_add(1, std::memory_order_relaxed);
        if (publishedSeqOut)
            *publishedSeqOut = completedSeq;
        return StepOutcome::Published;
    }
    st.counters.latePublishes.fetch_add(1, std::memory_order_relaxed);
    return StepOutcome::Late;
}

StepOutcome LaneRunner::CompleteJob(State& st)
{
    uint64_t publishedSeq = 0;
    StepOutcome res = StepOutcome::Ran;
    if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
        SourceFrameView droppedSrc;   // destroyed AFTER cpuChunkMutex is unlocked
        {
            std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
            res = CompleteJobLocked(st, &droppedSrc, &publishedSeq);
        }
    } else {
        res = CompleteJobLocked(st, nullptr, &publishedSeq);
    }
    if (res == StepOutcome::Published)
        InvokePublishedSink(st.node->id, publishedSeq);
    return res;
}

void LaneRunner::ReportSinkException(ProductId id, uint64_t seq, const char* what) noexcept
{
    publishedSinkExceptions_.fetch_add(1u, std::memory_order_relaxed);
    if (sinkExceptionHandler_) {
        try {
            sinkExceptionHandler_(id, seq, (what != nullptr && what[0] != '\0') ? what : "unknown exception");
        } catch (...) {
        }
    }
}

void LaneRunner::InvokePublishedSink(ProductId id, uint64_t seq) noexcept
{
    if (!publishedSink_)
        return;
    try {
        publishedSink_(id, seq);
    } catch (const std::exception& e) {
        ReportSinkException(id, seq, e.what());
    } catch (...) {
        ReportSinkException(id, seq, "unknown exception");
    }
}

void LaneRunner::InvokeWorkerReusedSink(ProductId id, uint64_t seq) noexcept
{
    if (!workerReusedSink_)
        return;
    try {
        workerReusedSink_(id);
    } catch (const std::exception& e) {
        ReportSinkException(id, seq, e.what());
    } catch (...) {
        ReportSinkException(id, seq, "unknown exception");
    }
}

void LaneRunner::InvokeCarriedAdoptedSink(ProductId id, uint64_t seq) noexcept
{
    if (!carriedAdoptedSink_)
        return;
    try {
        carriedAdoptedSink_(id);
    } catch (const std::exception& e) {
        ReportSinkException(id, seq, e.what());
    } catch (...) {
        ReportSinkException(id, seq, "unknown exception");
    }
}

void LaneRunner::InvokeWaitSlotSink(ProductId id, uint64_t seq, WaitSlotReason reason, uint8_t ring, uint64_t sealed) noexcept
{
    if (!waitSlotSink_)
        return;
    try {
        waitSlotSink_(id, seq, reason, ring, sealed);
    } catch (const std::exception& e) {
        ReportSinkException(id, seq, e.what());
    } catch (...) {
        ReportSinkException(id, seq, "unknown exception");
    }
}

StepOutcome LaneRunner::AbandonJobLocked(State& st, SourceFrameView* droppedOut)
{
    if (st.phase.load(std::memory_order_acquire) != Phase::Abandoning)
        return StepOutcome::Abandoned;
    const uint64_t signal = st.began ? st.producer->ProducerSignal() : uint64_t(0);
    const uint64_t completed = st.began ? st.producer->ProducerCompleted() : ~uint64_t(0);
    if (!st.set->Abandon(st.ticket, signal, completed))
        return StepOutcome::WaitingDevice;
    const bool countAbandoned = !st.suppressAbandonedCount;
    st.suppressAbandonedCount = false;
    st.pins.Unpin();
    ReleaseSource(st, droppedOut);
    st.nextSeq = st.seq + 1u;
    st.phase.store(Phase::Idle, std::memory_order_release);
    st.activeSeq.store(~uint64_t(0), std::memory_order_release);
    if (countAbandoned)
        st.counters.abandoned.fetch_add(1, std::memory_order_relaxed);
    return StepOutcome::Abandoned;
}

StepOutcome LaneRunner::AbandonJob(State& st)
{
    if (st.node->backend == Backend::Cpu || st.node->backend == Backend::Ofa) {
        SourceFrameView droppedSrc;   // destroyed AFTER cpuChunkMutex is unlocked
        std::lock_guard<std::mutex> lock(st.cpuChunkMutex);
        return AbandonJobLocked(st, &droppedSrc);
    }
    return AbandonJobLocked(st, nullptr);
}

void LaneRunner::RecordDiscontinuityDeferred(State& st, uint64_t seq)
{
    if (st.lastDeferredSeq != seq) {
        st.lastDeferredSeq = seq;
        st.counters.discontinuityDeferred.fetch_add(1, std::memory_order_relaxed);
    }
}

bool LaneRunner::DiscontinuityMoved(uint64_t seq, const VpIndicator::Stamp* stampOpt) const
{
    if (indicator_ == nullptr)
        return false;
    if (discontinuityMask_ == 0u || builtStamp_.era == 0u)
        return indicator_->HandedOver();
    const VpIndicator::Stamp cur = stampOpt != nullptr ? *stampOpt : indicator_->StampOf(seq);
    if (indicator_->HandedOver())
        return true;
    return !SameDiscontinuityStamp(builtStamp_, cur, discontinuityMask_);
}

}  // namespace VpSkeleton
