// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside namespace VpSkeleton by AnalysisLane.cpp (single TU).
#pragma once

const std::vector<ProductFrameResult>& AnalysisLane::OnRenderStart(uint64_t seq, uint32_t presentSlackUs)
{
    if (settings_.mode == LaneSettings::Mode::Off || ind_ == nullptr)
        return empty_;
    if (rebuildPending_)
        RebuildOnRebind(seq);
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return empty_;
    // 70b G0: entries the previous frame never ran (no Entrance reached) are stale: failed, counted.
    for (const LivePending& e : livePending_)
        MarkFailed(e.id, e.seq);
    deferredTotals_.stale += livePending_.size();
    livePending_.clear();
    if (pendingState_ != st.get())
        failed_.clear();   // another graph: its failures named the old graph's slots
    pendingState_ = st.get();
    renderState_ = st;
    renderSeq_ = seq;   // ReadOf: frames after this one are ahead (their Published slot is readable)
    haveRenderSeq_ = true;
    lastSlackUs_ = presentSlackUs;

    if (externalSeal_) {
        // One seal owner: FrameSeal sealed this frame and reported it through OnSealed.
        const bool missed = !haveSealedSeq_ || sealedSeq_ != seq;
        lastFrameUnsealed_.store(missed, std::memory_order_release);
        if (missed)
            externalSealMisses_.fetch_add(1, std::memory_order_relaxed);
    } else {
        lastFrameUnsealed_.store(false, std::memory_order_release);
        const VpIndicator::CounterMask changed = ind_->SealAndObserve(seq);
        const VpIndicator::CounterMask hardResyncMask =
            VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kGraph);
        if (observedOnce_ && changed != 0 &&
            ((changed & hardResyncMask) != 0 || regulatorSheddingEnabled_.load(std::memory_order_acquire)))
            regulator_.OnIndicatorChange(changed);   // the first observation is not a change
        observedOnce_ = true;
        ApplyStorm();
    }
    regulator_.OnUnfedFrame(stormHold_);   // B4 S3: an unfed step-down recovers (no-op while fed)
    ApplyRegulator(*st);
    DrainRegulatorLedger();
    if (seq < st->firstSeq)
        return empty_;

    LeadInput li;
    li.presentSeq = seq >= st->graph.settings.renderAhead ? seq - st->graph.settings.renderAhead : 0u;
    uint64_t newest = 0;
    if (!st->ring->Newest(&newest))
        newest = seq;
    li.newestQueuedSeq = newest;
    li.renderAhead = st->graph.settings.renderAhead;
    li.laneLead = st->graph.settings.laneLead;
    li.mode = st->graph.settings.queueMode;
    lead_ = CheckLead(li);

    const VpIndicator::Stamp stamp = ind_->StampOf(seq);
    LaneState* sp = st.get();
    auto fill = [this, sp](const Node& n, uint64_t s, int live, Header& hdr, uint32_t missing) {
        if (RegulatorDropped(n.id)) {
            if (carried_)
                carried_->Erase(n.id, s);
            return false;   // dropped by the regulator or FillOff: declined, visible
        }
        const bool timeP1P4 = (n.id == kP1HalfLuma || n.id == kP4SourceStats) && static_cast<bool>(nowUs_);
        const uint64_t t0 = timeP1P4 ? nowUs_() : 0u;
        const bool ok = LiveFillOf(*sp, n, s, live, hdr, missing);
        if (timeP1P4 && ok) {
            const uint64_t t1 = nowUs_();
            if (t1 >= t0 && (t1 - t0) > p1p4LiveFillMaxUs_)
                p1p4LiveFillMaxUs_ = t1 - t0;
        }
        return ok;
    };
    st->table->SetDeterministicSeal(det_);   // B3 X1: a deterministic run seals lagged-seal products at the final seal only
    auto onCpuWriting = [sp](ProductId id, uint64_t s) -> bool {
        return sp->runner && sp->runner->TakeOverCpuInFlight(id, s);
    };
    const std::vector<ProductFrameResult>& res = st->table->Resolve(seq, stamp, fill, onCpuWriting);
    lastAhead_ = lastInRender_ = lastDeclined_ = 0;
    for (const ProductFrameResult& r : res) {
        if (carried_ && (r.final != SealOutcome::Sealed || (r.liveFilled && r.missingInputs != 0)))
            carried_->Erase(r.id, r.seq);
        if (r.seal.outcome == SealOutcome::Sealed && r.seal.reason == SealReason::Accepted) {
            ++lastAhead_;
            if (r.id == kP1HalfLuma)
                ++p1Ahead_;
            else if (r.id == kP4SourceStats)
                ++p4Ahead_;
            const int ri = st->IndexOf(r.id);
            if (ri >= 0 && st->table->At(size_t(ri)).RenderMade(seq)) {
                ++aheadSealReused_;   // design s9.4 b: the seal of a frame RunAheadNow made accepts it, computes nothing
                ++sealReusedPublished_;   // s9.4 b "counted sealReused": the Acquire's (ahead) publication reused by the seal; AheadSealReused is its share
            }
        }
        if (r.liveFilled) {
            ++lastInRender_;
            if (r.id == kP1HalfLuma)
                ++p1InRender_;
            else if (r.id == kP4SourceStats)
                ++p4InRender_;
        }
        if (r.final == SealOutcome::Unavailable && r.finalReason == SealReason::FillDeclined)
            ++lastDeclined_;
    }
    if (st->graph.maxSealLag > 0) {
        // B3 X1: the final seal of lagged-seal frames N = seq - sealLag (after this frame's seal, so a lead ancestor is
        // sealed). Their classes are counted on the product's set (ahead / live-filled / late / absent, StatusLines).
        const std::vector<ProductFrameResult>& lag = st->table->ResolveLagged(seq, stamp, fill, onCpuWriting);
        for (const ProductFrameResult& r : lag) {
            if (r.sealLag != 0 && carried_ && (r.final != SealOutcome::Sealed || (r.liveFilled && r.missingInputs != 0)))
                carried_->Erase(r.id, r.seq);
            if (r.liveFilled)
                ++lastInRender_;
            if (r.final == SealOutcome::Unavailable && r.finalReason == SealReason::FillDeclined)
                ++lastDeclined_;
        }
    }
    totalAhead_ += lastAhead_;
    totalInRender_ += lastInRender_;
    totalDeclined_ += lastDeclined_;
    PruneCarriedCpu(seq, *st);
    return res;
}

uint32_t AnalysisLane::DeterministicWaitUs(uint64_t seq, uint32_t presentSlackUs)
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return 0;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st || (!det_ && settings_.testWaitUs == 0))
        return 0;
    if (!waitValid_ || seq != waitSeq_) {
        waitValid_ = true;
        waitSeq_ = seq;
        waitedUs_ = 0;
        lastAskUs_ = 0;
        missCounted_ = false;
    } else {
        waitedUs_ += lastAskUs_;
    }
    WaitPolicy p;
    p.deterministicRun = true;
    p.explicitTestWait = settings_.testWaitUs > 0;
    p.presentSlackUs = presentSlackUs;
    const double guard = regulator_.MarginMs() * 1000.0;
    p.guardUs = guard > 0.0 ? uint32_t(guard + 0.5) : 0u;
    p.testWaitUs = settings_.testWaitUs;
    uint32_t more = 0;
    bool missed = false;
    bool probeMissed = false;
    for (size_t i = 0; i < st->table->Count(); ++i) {
        const Node& n = st->table->NodeAt(i);
        if (n.backend == Backend::RenderOnly || !st->runner->Laned(n.id) || !st->runner->HasProducer(n.id))
            continue;   // no producer: nothing to wait for (the seal fills it live), no bound burnt
        // B3 X1: a lagged-seal product is sealed at its final seal only in a deterministic run: no wait at N; the wait (same
        // bound, same missed-bound count) is for its frame N = seq - sealLag, finalised at this render start (ResolveLagged).
        uint64_t waitSeq = seq;
        const SlotSet& set = st->table->At(i);
        if (n.sealLag > 0) {
            if (seq < n.sealLag || seq - n.sealLag < st->firstSeq)
                continue;   // no frame of this graph to finalise yet
            waitSeq = seq - n.sealLag;
            // X1 SHOULD (102b:255): skip deterministic final-seal wait when the runner holds no active job
            // for waitSeq and the slot is not Writing (e.g. P2(0) whose inputs can never arrive), while
            // preserving waiting for in-flight jobs (e.g. P2(1)).
            const SlotState stateAtN = set.StateOf(waitSeq);
            if (!st->runner->HasActiveJobFor(n.id, waitSeq) && stateAtN != SlotState::Writing)
                continue;
        }
        uint32_t m = 0;
        const Variants v = st->info[i].identical ? Variants::Identical : Variants::NonIdentical;
        const WaitDecision d = DecideWait(v, set.LaneGranted(), set.StateOf(waitSeq), p, waitedUs_, &m);
        if (d == WaitDecision::Wait)
            more = (std::max)(more, m);
        else if (d == WaitDecision::BoundMissed)
            missed = true;
    }
    // Q3 (N1): the source-resolution monitor's frame-bound decision needs the analysis through
    // s - D. Same bounded wait as a laned product (deterministic runs only, inside the present
    // slack, never a late present); a bound that runs out is counted here and reported to the
    // probe's owner (SRM NoteWaitMissed), so the run is visibly not reproducible.
    if (readyProbe_ && !readyProbe_(seq)) {
        uint32_t m = 0;
        const WaitDecision d = DecideWait(Variants::NonIdentical, true, SlotState::Writing, p, waitedUs_, &m);
        if (d == WaitDecision::Wait)
            more = (std::max)(more, m);
        else if (d == WaitDecision::BoundMissed) {
            missed = true;
            probeMissed = true;
        }
    }
    if (more > 0) {
        lastAskUs_ = more;
        return more;
    }
    lastAskUs_ = 0;
    if (missed && !missCounted_) {
        ++missedBounds_;
        missCounted_ = true;
        if (probeMissed) {
            ++readyProbeMisses_;
            if (readyMissed_)
                readyMissed_();
        }
    }
    return 0;
}

GapReport AnalysisLane::OnPostSubmitGap(uint64_t gapEndUs)
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return GapReport();
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return GapReport();
    for (const std::unique_ptr<LaneComputeGapWork>& w : st->gapWorks)
        w->Wake();
    return st->gap.RunGap(gapEndUs, nowUs_);
}

AnalysisLane::DeferredReport AnalysisLane::RunDeferredLive(uint64_t seq)
{
    DeferredReport r;
    if (livePending_.empty())
        return r;
    std::vector<LivePending> todo;
    todo.swap(livePending_);
    LaneState* st = renderState_.get();
    for (const LivePending& e : todo) {
        if (st == nullptr || e.seq != seq || pendingState_ != st) {
            MarkFailed(e.id, e.seq);
            ++r.stale;
            continue;
        }
        const int idx = st->IndexOf(e.id);
        if (idx < 0 || dispatcher_ == nullptr) {
            MarkFailed(e.id, e.seq);
            ++r.failed;
            continue;
        }
        const Node& n = st->table->NodeAt(size_t(idx));
        uint32_t missing = e.missing;
        for (size_t k = 0; k < n.inputCount; ++k) {
            uint64_t aseq = 0;
            if (InputSeq(n.inputs[k], seq, &aseq) && IsFailed(n.inputs[k].product, aseq))
                missing |= 1u << k;
        }
        bool ok = false;
        if (missing == 0u && st->runner) {
            const LaneRunner::GpuTakeOver to = st->runner->TakeOverGpuDeferred(e.id, seq, dispatcher_, e.live);
            if (to == LaneRunner::GpuTakeOver::Completed) {
                ok = true;
            } else if (to == LaneRunner::GpuTakeOver::NotInFlight) {
                const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(n.id));
                ok = (missing == e.missing || n.missingInputForm)
                     && dispatcher_->DispatchLive(n, seq, e.live, e.hdr, missing);
            }
        } else if (missing == e.missing || n.missingInputForm) {
            const ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(n.id));
            ok = dispatcher_->DispatchLive(n, seq, e.live, e.hdr, missing);
        }
        if (ok) {
            ++r.run;
        } else {
            MarkFailed(e.id, e.seq);
            ++r.failed;
        }
    }
    deferredTotals_.run += r.run;
    deferredTotals_.failed += r.failed;
    deferredTotals_.stale += r.stale;
    return r;
}

bool AnalysisLane::CancelDeferredLive(uint64_t seq)
{
    if (livePending_.empty())
        return false;
    std::vector<LivePending> todo;
    todo.swap(livePending_);
    const LaneState* st = renderState_.get();
    for (const LivePending& e : todo) {
        MarkFailed(e.id, e.seq);
        if (st == nullptr || e.seq != seq || pendingState_ != st)
            ++deferredTotals_.stale;
        else
            ++deferredTotals_.failed;
    }
    return true;
}

AnalysisLane::ProductRead AnalysisLane::ReadOf(ProductId id, uint64_t seq) const
{
    ProductRead out;
    const LaneState* st = renderState_.get();
    if (st == nullptr)
        return out;
    const int idx = st->IndexOf(id);
    if (idx < 0)
        return out;
    if (IsFailed(id, seq)) {
        out.state = ProductRead::Failed;
        return out;
    }
    for (const LivePending& e : livePending_)
        if (e.id == id && e.seq == seq) {
            out.state = ProductRead::Pending;
            return out;
        }
    // QKP slice C (RunAheadNow contract: "the caller reads it through ReadOf"): a CPU product's frame AHEAD of the render frame
    // (after the last OnRenderStart) is read from its Published slot: its seal has not run yet, and RunAheadNow / the worker made
    // it with the one law the seal accepts. The render frame and older frames stay sealed-only (a lagged seal is not bypassed).
    const bool indValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
    const bool ahead = haveRenderSeq_ && seq > renderSeq_ && st->graph.nodes[size_t(idx)].backend == Backend::Cpu;
    const SlotSet& set = st->table->At(size_t(idx));
    out.info = set.Read(seq, ahead && indValid);
    bool indStillValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
    if (ahead && out.info.kind == ReadInfo::Ring && out.info.header != nullptr
        && set.StateOf(seq) == SlotState::Published) {
        const VpIndicator::Stamp cur = ind_ != nullptr ? ind_->StampOf(seq) : VpIndicator::Stamp{};
        indStillValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
        if (!indStillValid || (ind_ != nullptr && !VpIndicator::SameFor(out.info.header->honoured, cur, st->graph.nodes[size_t(idx)].reads))) {
            out.info = ReadInfo();
        }
    }
    if (out.info.kind == ReadInfo::None) {
        const CpuBuffers* b = st->bufs[size_t(idx)].get();
        if (b != nullptr && carried_ && indStillValid && !RegulatorDropped(id)
            && !SlotBlocksCarried(set, seq)
            && !(!ahead && set.StateOf(seq) == SlotState::Published)) {
            const std::shared_ptr<const std::vector<uint8_t>> carried =
                carried_->Find(id, seq, b->Bytes(), ind_);
            if (carried) {
                out.state = ProductRead::Live;
                out.cpu = carried->data();
                out.cpuBytes = carried->size();
            }
        }
        return out;
    }
    out.state = out.info.kind == ReadInfo::Ring ? ProductRead::Ring : ProductRead::Live;
    const CpuBuffers* b = st->bufs[size_t(idx)].get();
    if (b != nullptr) {
        out.cpu = out.info.kind == ReadInfo::Ring ? b->Ring(size_t(out.info.index)) : b->Live(size_t(out.info.index));
        out.cpuBytes = b->Bytes();
    }
    return out;
}

bool AnalysisLane::IsPublishedAwaitingSeal(ProductId id, uint64_t seq) const
{
    const LaneState* st = renderState_.get();
    if (st == nullptr || !st->table || rebuildPending_)
        return false;
    const int idx = st->IndexOf(id);
    if (idx < 0)
        return false;
    return st->table->At(size_t(idx)).PublishedAwaitingSeal(seq);
}

AnalysisLane::PinnedProductRead AnalysisLane::ReadAndPinOf(ProductId id, uint64_t seq) const
{
    PinnedProductRead res;
    const std::shared_ptr<LaneState> st = renderState_;
    if (!st)
        return res;
    const int idx = st->IndexOf(id);
    if (idx < 0)
        return res;
    if (IsFailed(id, seq)) {
        res.read.state = ProductRead::Failed;
        return res;
    }
    for (const LivePending& e : livePending_)
        if (e.id == id && e.seq == seq) {
            res.read.state = ProductRead::Pending;
            return res;
        }
    const bool indValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
    const bool ahead = haveRenderSeq_ && seq > renderSeq_ && st->graph.nodes[size_t(idx)].backend == Backend::Cpu;
    AncestorRef ref{};
    int liveIndex = -1;
    SlotSet& set = st->table->At(size_t(idx));
    if (!set.PinRef(seq, &ref, &liveIndex, !(ahead && indValid))) {
        const CpuBuffers* b = st->bufs[size_t(idx)].get();
        if (b != nullptr && carried_ && indValid && !RegulatorDropped(id) && !SlotBlocksCarried(set, seq)
            && !(!ahead && set.StateOf(seq) == SlotState::Published)) {
            const std::shared_ptr<const std::vector<uint8_t>> carried =
                carried_->Find(id, seq, b->Bytes(), ind_);
            if (carried) {
                res.read.state = ProductRead::Live;
                res.read.cpu = carried->data();
                res.read.cpuBytes = carried->size();
                res.pin = carried;
            }
        }
        return res;   // PinRef failed and no carried entry -> ProductRead::None (never hand out an unpinned slot pointer)
    }
    struct SlotPinGuard {
        std::shared_ptr<LaneState> state;
        size_t tableIndex = 0;
        uint64_t seq = 0;
        int liveIndex = -1;
        ~SlotPinGuard()
        {
            if (state && state->table && tableIndex < state->table->Count())
                state->table->At(tableIndex).Unpin(seq, liveIndex);
        }
    };
    auto guard = std::make_shared<SlotPinGuard>();
    guard->state = st;
    guard->tableIndex = size_t(idx);
    guard->seq = seq;
    guard->liveIndex = liveIndex;
    res.pin = std::shared_ptr<const void>(std::move(guard));

    // Slot is now pinned: populate ReadInfo & CPU pointer strictly from the pinned slot (liveIndex vs ref.slotIndex).
    const ReadInfo ri = set.Read(seq, ahead && indValid);
    bool indStillValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
    if (ahead && indValid && liveIndex < 0 && ri.header != nullptr && set.StateOf(seq) == SlotState::Published) {
        const VpIndicator::Stamp cur = ind_ != nullptr ? ind_->StampOf(seq) : VpIndicator::Stamp{};
        indStillValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
        if (!indStillValid || (ind_ != nullptr && !VpIndicator::SameFor(ri.header->honoured, cur, st->graph.nodes[size_t(idx)].reads))) {
            res = PinnedProductRead();
            const CpuBuffers* b = st->bufs[size_t(idx)].get();
            if (b != nullptr && carried_ && indStillValid && !RegulatorDropped(id) && !SlotBlocksCarried(set, seq)
                && !(!ahead && set.StateOf(seq) == SlotState::Published)) {
                const std::shared_ptr<const std::vector<uint8_t>> carried =
                    carried_->Find(id, seq, b->Bytes(), ind_);
                if (carried) {
                    res.read.state = ProductRead::Live;
                    res.read.cpu = carried->data();
                    res.read.cpuBytes = carried->size();
                    res.pin = carried;
                }
            }
            return res;
        }
    }
    if (liveIndex >= 0) {
        res.read.state = ProductRead::Live;
        res.read.info.kind = ReadInfo::Live;
        res.read.info.index = uint32_t(liveIndex);
        res.read.info.waitValue = 0;
        res.read.info.header = ri.kind == ReadInfo::Live ? ri.header : nullptr;
    } else {
        res.read.state = ProductRead::Ring;
        res.read.info.kind = ReadInfo::Ring;
        res.read.info.index = uint32_t(ref.slotIndex);
        res.read.info.waitValue = ri.kind == ReadInfo::Ring ? ri.waitValue : 0;
        res.read.info.header = ri.kind == ReadInfo::Ring ? ri.header : nullptr;
    }
    const CpuBuffers* b = st->bufs[size_t(idx)].get();
    if (b != nullptr) {
        res.read.cpu = res.read.state == ProductRead::Ring
            ? b->Ring(size_t(res.read.info.index))
            : b->Live(size_t(res.read.info.index));
        res.read.cpuBytes = b->Bytes();
    }
    return res;
}

bool AnalysisLane::SourceOf(uint64_t seq, SourceFrameView* out) const
{
    const LaneState* st = renderState_.get();
    return st != nullptr && st->ring->Find(seq, out);
}

void AnalysisLane::OnFrameRetired(uint64_t seq, uint64_t releaseFenceValue)
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return;
    st->nextExpectedRetire = (std::max)(st->nextExpectedRetire, seq + 1u);
    if (releaseFenceValue > st->lastReleaseFence)
        st->lastReleaseFence = releaseFenceValue;
    // B3 X1: with a lagged-seal product (graph K = maxSealLag > 0) every release and the source drop run K frames later: a
    // frame and its ancestors stay until the final seal at N + K (the rings were sized + K). K = 0: today.
    const uint64_t K = st->graph.maxSealLag;
    for (size_t i = 0; i < st->table->Count(); ++i) {
        const Node& nd = st->table->NodeAt(i);
        if (nd.backend == Backend::RenderOnly && nd.laneVisible)
            continue;
        const uint64_t h = uint64_t(nd.history) + K;
        // A frame that left its history before this graph's first frame was never in this table.
        if (seq >= h && seq - h >= st->firstSeq)
            st->table->At(i).ReleaseThrough(seq - h, releaseFenceValue);
    }
    if (seq >= K)
        st->ring->Drop(seq - K);   // the ring's copy (and its host plane hold) ends with the frame; a running job keeps its own
    NotifyWake();
}

void AnalysisLane::OnFrameDropped(uint64_t seq)
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st || seq < st->firstSeq) {
        if (carried_)
            carried_->EraseSeq(seq);
        if (st && st->ring)
            st->ring->Drop(seq);
        return;
    }
    if (carried_)
        carried_->EraseSeq(seq);
    // Discard before ReleaseThrough so an h == 0, K == 0 head-of-frontier drop marks exact.discardedSeq
    // before ReleaseThrough(seq, lastReleaseFence) inspects SlotOf(seq) (FIX3-D2).
    for (size_t i = 0; i < st->table->Count(); ++i) {
        const Node& nd = st->table->NodeAt(i);
        if (nd.backend == Backend::RenderOnly && nd.laneVisible)
            continue;
        st->table->At(i).Discard(seq);
    }
    if (seq == st->nextExpectedRetire) {
        st->nextExpectedRetire = seq + 1u;
        const uint64_t K = st->graph.maxSealLag;
        for (size_t i = 0; i < st->table->Count(); ++i) {
            const Node& nd = st->table->NodeAt(i);
            if (nd.backend == Backend::RenderOnly && nd.laneVisible)
                continue;
            const uint64_t h = uint64_t(nd.history) + K;
            const uint64_t keep = (std::max)(h, uint64_t(1u));
            if (carried_ && seq > keep)
                carried_->EraseProductThrough(nd.id, seq - keep - 1u);
            if (seq >= h && seq - h >= st->firstSeq)
                st->table->At(i).ReleaseThrough(seq - h, st->lastReleaseFence);
        }
    }
    st->ring->Drop(seq);
    NotifyWake();
}

uint64_t AnalysisLane::NextExpectedRetire() const
{
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    return st ? st->nextExpectedRetire : 0u;
}

void AnalysisLane::OnFrameTiming(uint64_t seq, double slackMs, double renderOnlyMs, bool missed)
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return;
    uint32_t lateNow = 0;
    for (size_t i = 0; i < st->table->Count(); ++i) {
        // A lane too far behind to claim shows as missing (counted only while granted), not late.
        const SlotCounters& c = st->table->At(i).Counters();
        const uint64_t cur = c.late.load(std::memory_order_relaxed);
        const uint64_t curMiss = c.missing.load(std::memory_order_relaxed);
        const uint64_t delta = (cur > st->lateSeen[i] ? cur - st->lateSeen[i] : 0u)
                               + (curMiss > st->missSeen[i] ? curMiss - st->missSeen[i] : 0u);
        st->lateSeen[i] = cur;
        st->missSeen[i] = curMiss;
        if (delta > 0) {
            regulator_.OnLaneLate(st->table->NodeAt(i).id, uint32_t(delta));
            lateNow += uint32_t(delta);
        }
    }
    if (lateRingSize_ > 0) {
        lateRingSum_ -= lateRing_[lateRingPos_];
        lateRing_[lateRingPos_] = lateNow;
        lateRingSum_ += lateNow;
        lateRingPos_ = (lateRingPos_ + 1u) % lateRingSize_;
    }
    regulator_.OnFrame(seq, slackMs, renderOnlyMs, missed);
    if (lateNow > 0)
        st->runner->SetLateSkipBefore(seq + 1u);   // a late lane skips to the next frame now (lowered by sealLag, B3 X1)
    ApplyRegulator(*st);
    DrainRegulatorLedger();
}

void AnalysisLane::OnCut()
{
    if (settings_.mode == LaneSettings::Mode::Off)
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return;
    if (regulatorSheddingEnabled_.load(std::memory_order_acquire))
        regulator_.OnCut();
    ApplyRegulator(*st);
    DrainRegulatorLedger();
}

void AnalysisLane::OnSourceFrame(const SourceFrameView& v)
{
    if (IsOff())
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return;
    st->ring->Store(v);
    st->runner->OnSourceFrame(v.seq);
    NotifyWake();
}

bool AnalysisLane::StepWorker(Backend b, uint32_t budgetUs, const std::atomic<bool>* stop)
{
    if (IsOff())
        return false;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return false;
    const uint32_t budget = budgetUs != 0 ? budgetUs : chunkCapUs_.load(std::memory_order_relaxed);
    // A10 (DESIGN-4K-FEED step 1.3): on the CPU lane thread, P1 always runs ahead of P4 and other CPU products,
    // and StepWorker returns after one progressed slice so a newly arrived P1 preempts P4 on the very next slice.
    if (b == Backend::Cpu) {
        const auto& order = st->workerOrder[size_t(b)];
        for (ProductId id : order) {
            if (id != kP1HalfLuma)
                continue;
            if (stop && stop->load(std::memory_order_acquire))
                return false;
            if (LaneStepProgressed(st->runner->Step(id, budget, true)))
                return true;
            break;
        }
        for (ProductId id : order) {
            if (id == kP1HalfLuma)
                continue;
            if (stop && stop->load(std::memory_order_acquire))
                return false;
            if (LaneStepProgressed(st->runner->Step(id, budget, true)))
                return true;
        }
        return false;
    }
    bool progress = false;
    for (ProductId id : st->workerOrder[size_t(b)]) {
        if (stop && stop->load(std::memory_order_acquire))
            break;
        progress = LaneStepProgressed(st->runner->Step(id, budget, true)) || progress;
    }
    return progress;
}

bool AnalysisLane::WaitWake(uint64_t seen, uint32_t timeoutUs)
{
    std::unique_lock<std::mutex> lock(wakeMutex_);
    return wakeCv_.wait_for(lock, std::chrono::microseconds(timeoutUs),
                            [&]() { return wake_.load(std::memory_order_acquire) != seen; });
}

void AnalysisLane::NotifyWake()
{
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        wake_.fetch_add(1, std::memory_order_release);
    }
    wakeCv_.notify_all();
}

LaneLease AnalysisLane::Lease(ProductId bytesProduct) const
{
    LaneLease l;
    // The counter is read BEFORE the state: an empty lease carries it, so a holder orders it against the states (LaneLeaseNewer).
    l.generation = stateGeneration_.load(std::memory_order_acquire);
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st || !st->table || st->leaseBlocked.load(std::memory_order_acquire))
        return l;
    l.hold = st;
    l.carried = carried_;
    l.table = st->table.get();
    l.indicator = st->indHold ? st->indHold.get() : st->indicator;
    l.generation = st->generation;
    const int i = st->IndexOf(bytesProduct);
    if (i >= 0 && size_t(i) < st->bufs.size() && st->bufs[size_t(i)])
        l.bytes = st->bufs[size_t(i)].get();
    return l;
}

VpLaneProducts::WalkSource AnalysisLane::EffectiveWalk() const
{
    return VpLaneProducts::EffectiveWalk(settings_.walk, P4Available());
}

std::vector<std::string> AnalysisLane::StatusLines() const
{
    std::vector<std::string> out;
    if (settings_.mode == LaneSettings::Mode::Off) {
        out.push_back("Analysis lane: off");
        return out;
    }
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st) {
        out.push_back(std::string("Analysis lane: unavailable") + (error_.empty() ? "" : " (" + error_ + ")"));
        const uint64_t loopEx = workerLoopExceptions_.load(std::memory_order_relaxed);
        const uint64_t sinkEx = publishedSinkExceptions_.load(std::memory_order_relaxed);
        const uint64_t totalEx = loopEx + sinkEx;
        if (totalEx > 0u) {
            std::string msg = "Analysis: worker exceptions caught " + std::to_string(totalEx)
                            + " (loop " + std::to_string(loopEx)
                            + ", publish callbacks " + std::to_string(sinkEx);
            const std::string lastEx = LastWorkerException();
            if (!lastEx.empty())
                msg += "; last: " + lastEx;
            msg += ")";
            out.push_back(std::move(msg));
        }
        return out;
    }
    out.push_back(settings_.mode == LaneSettings::Mode::Shadow ? "Analysis lane: shadow (results not used)"
                                                                : "Analysis lane: on");
    out.push_back("Analysis products: " + std::to_string(lastAhead_) + " ahead, " + std::to_string(lastInRender_)
                  + " in render, " + std::to_string(regulator_.Dropped().size()) + " dropped");
    if (totalDeclined_ > 0)
        out.push_back("Analysis: " + std::to_string(totalDeclined_) +
                      " product frames unavailable (no producer result and no live fill; the consumer uses its own fallback)");
    out.push_back(std::string("Analysis lead: ") + LeadText(lead_));
    if (st->graph.maxSealLag > 0) {
        // B3 X1 (CHAR GAP-2): per lagged-seal product, how each frame ended; never log-only.
        for (size_t i = 0; i < st->table->Count(); ++i) {
            const Node& n = st->table->NodeAt(i);
            if (n.sealLag == 0)
                continue;
            const SlotCounters& c = st->table->At(i).Counters();
            std::string line = "Analysis seal " + NameOf(*st, n.id) + " (seal lag " + std::to_string(unsigned(n.sealLag)) + "): " +
                               std::to_string(c.sealAhead.load(std::memory_order_relaxed)) + " ahead, " +
                               std::to_string(c.sealLiveFilled.load(std::memory_order_relaxed)) + " live-filled, " +
                               std::to_string(c.sealLate.load(std::memory_order_relaxed)) + " late, " +
                               std::to_string(c.sealAbsent.load(std::memory_order_relaxed)) + " absent";
            const uint64_t rej = c.lateResyncRejected.load(std::memory_order_relaxed);
            const uint64_t ota = c.onTimeAbsent.load(std::memory_order_relaxed);
            const uint64_t unf = c.sealUnfinalised.load(std::memory_order_relaxed);
            if (rej > 0)
                line += " (" + std::to_string(rej) + " rejected by a resync)";
            if (unf > 0)
                line += "; " + std::to_string(unf) + " never finalised (a render frame was skipped)";
            bool sealedLead = false;
            for (size_t k = 0; k < n.inputCount; ++k)
                sealedLead = sealedLead || (n.inputs[k].lead > 0 && n.sealLag >= n.inputs[k].lead);
            if (sealedLead)
                line += "; never ahead (it reads a lead frame sealed at its final seal: late = accepted at the final seal)";
            if (ota > 0)
                line += "; readers found it absent on time x" + std::to_string(ota);
            if (det_)
                line += "; deterministic: final seal only";
            out.push_back(line);
        }
    }
    if (st->graph.sealLagForcedZero)
        out.push_back("Analysis seal: lagged-seal products run at seal lag 0 in this mode (competitive low latency or no lane lead)");
    if (!externalIds_.empty()) {
        std::string names;
        for (ProductId id : externalIds_)
            if (st->IndexOf(id) >= 0)
                names += (names.empty() ? "" : ", ") + NameOf(*st, id);
        if (!names.empty())
            out.push_back("Analysis: products published outside the lane: " + names + "; " + std::to_string(externalDeclined_) +
                          " frame(s) were not published in time (the readers use their own fallback)");
    }
    out.push_back("Analysis level: " + std::to_string(unsigned(regulator_.Level())) + "/"
                  + std::to_string(unsigned(regulator_.MaxLevel())));
    out.push_back(regulator_.SummaryLine());
    out.push_back("Analysis late: " + std::to_string(lateRingSum_) + " per 10 s");
    if (det_)
        out.push_back("Analysis deterministic: " + std::to_string(missedBounds_) + " frames missed the wait bound");
    if (rebuildPending_)
        out.push_back("Analysis: the Indicator changed (new source era); the graph is rebuilt at the next frame");
    if (indicatorRebinds_ > 0)
        out.push_back("Analysis: Indicator rebound x" + std::to_string(indicatorRebinds_) + ", graph rebuilt x" +
                      std::to_string(rebindRebuilds_));
    const uint64_t extSealMisses = externalSealMisses_.load(std::memory_order_relaxed);
    if (extSealMisses > 0)
        out.push_back("Analysis: " + std::to_string(extSealMisses) +
                      " frames reached the lane without the shared seal (not sealed twice)");
    if (stormHold_)
        out.push_back("Analysis: held at T0 by the resync storm (" + std::to_string(stormHoldEngagements_) + " engagements)");
    uint64_t skipped = 0;
    for (size_t i = 0; i < st->table->Count(); ++i)
        skipped += st->runner->Counters(st->table->NodeAt(i).id).skippedDropped.load(std::memory_order_relaxed);
    if (skipped > 0)
        out.push_back("Analysis: " + std::to_string(skipped) + " frames skipped (source gone)");
    uint64_t carried = 0, refused = 0, chainWait = 0, chainWaitSeal = 0, pinWait = 0, storeWait = 0;
    uint64_t renderAssisted = 0, exactReleaseErrors = 0;
    for (size_t i = 0; i < st->table->Count(); ++i) {
        const LaneProductCounters& pc = st->runner->Counters(st->table->NodeAt(i).id);
        carried += pc.chainCarryForward.load(std::memory_order_relaxed);
        refused += pc.chainRefused.load(std::memory_order_relaxed);
        renderAssisted += pc.renderAssisted.load(std::memory_order_relaxed);
        chainWait += st->table->At(i).Counters().chainWaitRejected.load(std::memory_order_relaxed);
        chainWaitSeal += st->table->At(i).Counters().chainWaitUnsealed.load(std::memory_order_relaxed);
        pinWait += st->table->At(i).Counters().writeWaitPinned.load(std::memory_order_relaxed);
        storeWait += st->table->At(i).Counters().storeWaitRejected.load(std::memory_order_relaxed);
        exactReleaseErrors += st->table->At(i).Counters().releaseThroughExactOrderErrors.load(std::memory_order_relaxed);
    }
    uint64_t laterRejected = 0;
    for (size_t i = 0; i < st->table->Count(); ++i)
        laterRejected += st->table->At(i).Counters().leadLaterRejected.load(std::memory_order_relaxed);
    if (laterRejected > 0)
        out.push_back("Analysis: " + std::to_string(laterRejected)
                      + " look-ahead frames were rejected at their own seal after a reader used them");
    if (renderAssisted > 0)
        out.push_back("Analysis: " + std::to_string(renderAssisted)
                      + " in-flight CPU lane jobs completed cooperatively on the render thread");
    if (exactReleaseErrors > 0)
        out.push_back("Analysis: " + std::to_string(exactReleaseErrors)
                      + " slot-release exact-order errors");
    if (carried > 0)
        out.push_back("Analysis: " + std::to_string(carried)
                      + " ordered-chain frames ran in the reduced form (no predecessor result)");
    if (refused > 0)
        out.push_back("Analysis: " + std::to_string(refused) + " out-of-order chain frames refused");
    if (chainWait > 0)
        out.push_back("Analysis: " + std::to_string(chainWait)
                      + " ordered-chain frames waited on a rejected predecessor (its live fill pending, declined or without a buffer)");
    if (chainWaitSeal > 0)
        out.push_back("Analysis: " + std::to_string(chainWaitSeal)
                      + " ordered-chain frames waited for the predecessor's seal (a chain job pins only a sealed or live predecessor)");
    if (storeWait > 0)
        out.push_back("Analysis: " + std::to_string(storeWait)
                      + " single-store / held-state reader frames waited on a rejected store frame (a store has no live fill: the reader's lane job does not run for that frame and the render makes it in its declared reduced form, or it is unavailable)");
    if (!st->graph.leadChainWarning.empty())
        out.push_back("Analysis warning: " + st->graph.leadChainWarning);
    if (pinWait > 0)
        out.push_back("Analysis: " + std::to_string(pinWait)
                      + " lane jobs waited for a late reader to release their slot (single-store products wait on a lag-1 reader)");
    const GapReport& gt = st->gap.Totals();
    if (gt.capNoFit > 0)
        out.push_back("Analysis: " + std::to_string(gt.capNoFit) + " lane chunks deferred (too big for the chunk cap)");
    if (gt.laneStarvedGaps > 0)
        out.push_back("Analysis: lane compute got no time in " + std::to_string(gt.laneStarvedGaps) + " idle gaps");
    if (regulator_.SuppressedStepDowns() > 0)
        out.push_back("Analysis: " + std::to_string(regulator_.SuppressedStepDowns())
                      + " source changes ignored (already stepped down in this window)");
    const std::string notice = regulator_.Notice();
    if (!notice.empty())
        out.push_back("Analysis: " + notice);
    if (!st->plan.notice.empty())
        out.push_back("Analysis: " + st->plan.notice);
    const uint64_t planMovedN = planMovedRebuilds_.load(std::memory_order_relaxed);
    if (planMovedN > 0)
        out.push_back("Analysis: lane state rebuilt " + std::to_string(planMovedN)
                      + " time(s) on a kept graph because its VRAM plan moved (last at frame "
                      + std::to_string(planMovedLastSeq_.load(std::memory_order_relaxed))
                      + "; a reconfigure, not a resync)");
    const uint64_t usersN = usersReplans_.load(std::memory_order_relaxed);
    if (usersN > 0)
        out.push_back("Analysis: other VRAM users re-planned " + std::to_string(usersN)
                      + " time(s) on a kept lane state (the lane's own products unchanged)");
    const uint64_t loopEx = workerLoopExceptions_.load(std::memory_order_relaxed);
    const uint64_t sinkEx = publishedSinkExceptions_.load(std::memory_order_relaxed);
    const uint64_t totalEx = loopEx + sinkEx;
    if (totalEx > 0u) {
        std::string msg = "Analysis: worker exceptions caught " + std::to_string(totalEx)
                        + " (loop " + std::to_string(loopEx)
                        + ", publish callbacks " + std::to_string(sinkEx);
        const std::string lastEx = LastWorkerException();
        if (!lastEx.empty())
            msg += "; last: " + lastEx;
        msg += ")";
        out.push_back(std::move(msg));
    }
    return out;
}

void AnalysisLane::NoteWorkerException(Backend b, const char* what) noexcept
{
    const uint64_t count = workerLoopExceptions_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const char* msg = (what != nullptr && what[0] != '\0') ? what : "unknown exception";
    const char* backendName = (b == Backend::Ofa) ? "OFA" : (b == Backend::Cpu ? "CPU" : "GPU");
    try {
        {
            std::lock_guard<std::mutex> lock(workerExceptionMutex_);
            lastWorkerException_ = std::string(backendName) + " worker: " + msg;
        }
        if ((count & (count - 1u)) == 0u) {
            DebugLog::Log("AnalysisLane: caught %s worker exception #%llu: %s",
                backendName, static_cast<unsigned long long>(count), msg);
        }
    } catch (...) {
    }
}

void AnalysisLane::NotePublishedSinkException(ProductId id, uint64_t seq, const char* what) noexcept
{
    const uint64_t count = publishedSinkExceptions_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const char* msg = (what != nullptr && what[0] != '\0') ? what : "unknown exception";
    try {
        {
            std::lock_guard<std::mutex> lock(workerExceptionMutex_);
            lastWorkerException_ = "publish callback (product " + std::to_string(unsigned(id))
                                 + ", seq " + std::to_string(seq) + "): " + msg;
        }
        if ((count & (count - 1u)) == 0u) {
            DebugLog::Log("AnalysisLane: caught publish-callback exception #%llu (product=%u, seq=%llu): %s",
                static_cast<unsigned long long>(count),
                static_cast<unsigned>(id),
                static_cast<unsigned long long>(seq),
                msg);
        }
    } catch (...) {
    }
}

std::string AnalysisLane::LastWorkerException() const
{
    std::lock_guard<std::mutex> lock(workerExceptionMutex_);
    return lastWorkerException_;
}

std::vector<FallbackCatalog::Decision> AnalysisLane::Fallbacks() const
{
    std::vector<FallbackCatalog::Decision> out;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (settings_.mode != LaneSettings::Mode::Off && !st && !error_.empty()) {
        out.push_back(FallbackCatalog::Engaged("analysis_lane", "unavailable: " + error_));
    } else if (!st) {
        out.push_back(FallbackCatalog::Released("analysis_lane"));
    } else {
        std::vector<std::string> dropped;
        std::vector<std::string> forced;
        for (ProductId id : regulator_.Dropped())
            dropped.push_back(NameOf(*st, id));
        for (ProductId id : regulator_.ForcedLiveIds())
            forced.push_back(NameOf(*st, id));
        out.push_back(FallbackCatalog::AnalysisLane(dropped, forced, regulator_.PinnedAtMinimum(),
                                                     regulator_.T0InRender() || st->plan.t0OverBudget));
        if (!st->graph.leadChainWarning.empty())   // appended only when engaged (a WARNING, not a reject): the list keeps its shape otherwise
            out.push_back(FallbackCatalog::SkeletonLeadChain(st->graph.leadChainWarning));
        if (st->graph.sealLagForcedZero) {   // B3 X1: appended only when engaged (no product of the catalog declares a lag today)
            std::vector<std::string> zeroed;
            for (size_t i = 0; i < st->table->Count(); ++i) {
                const Node& n = st->table->NodeAt(i);
                if (n.declaredSealLag > 0 && n.sealLag == 0)
                    zeroed.push_back(NameOf(*st, n.id));
            }
            out.push_back(FallbackCatalog::AnalysisSealLagZero(zeroed));
        }
    }
    out.push_back(FallbackCatalog::AnalysisLaneDeterminism(st && det_ ? missedBounds_ : 0u));
    out.push_back(FallbackCatalog::SourceStatsWalk(settings_.walk == VpLaneProducts::WalkSource::Lane,
                                                    !P4Available()));
    const uint64_t extSealMisses = externalSealMisses_.load(std::memory_order_relaxed);
    if (extSealMisses != 0u)
    {
        const uint64_t curMiss = lastFrameUnsealed_.load(std::memory_order_acquire)
            ? extSealMisses
            : 0u;
        out.push_back(FallbackCatalog::ResyncSeal(curMiss, 0u));   // explicit Engaged OR Released: zero orphan IDs
    }
    return out;
}

bool AnalysisLane::P4Available() const
{
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    return settings_.mode != LaneSettings::Mode::Off && st && st->graph.Has(kP4SourceStats)
           && regulator_.StateOf(kP4SourceStats) != ProductState::Dropped;
}

std::string AnalysisLane::NameOf(const LaneState& st, ProductId id)
{
    const int i = st.IndexOf(id);
    if (i >= 0 && !st.info[size_t(i)].name.empty())
        return st.info[size_t(i)].name;
    return "product " + std::to_string(unsigned(id));
}

void AnalysisLane::Clear()
{
    if (const std::shared_ptr<LaneState> cur = std::atomic_load(&state_)) {
        if (cur->runner) {
            cur->runner->QuiesceAndDisableAll();
            cur->runner->CancelRemainingInFlight();
        }
    }
    stateGeneration_.fetch_add(1, std::memory_order_acq_rel);
    std::atomic_store(&state_, std::shared_ptr<LaneState>());
    renderState_.reset();
    VramUsers::Instance().SetGovernorAttached(this, false);
    VramUsers::Instance().ClearGovernorPlan(this);
    haveRenderSeq_ = false;   // the next render frame sets the ahead edge again (ReadOf, RunAheadNow)
    renderSeq_ = 0;
    owner_ = GraphOwner();
    regProducts_.clear();
    regulator_.Configure(regProducts_, 1.0, false);
    ledgerCursor_ = 0;
    governor_ = VramGovernor();
    historyCaps_.clear();
    det_ = false;
    observedOnce_ = false;
    waitValid_ = false;
    lastFrameUnsealed_.store(false, std::memory_order_release);
    missedBounds_ = 0;
    lastAhead_ = lastInRender_ = lastDeclined_ = 0;
    totalAhead_ = totalInRender_ = totalDeclined_ = 0;
    p1Ahead_ = p1InRender_ = 0;
    p4Ahead_ = p4InRender_ = 0;
    p1p4LiveFillMaxUs_ = 0;
    lateRing_.clear();
    lateRingSize_ = 0;
    lateRingPos_ = 0;
    lateRingSum_ = 0;
    lead_ = LeadState::Ok;
    if (carried_)
        carried_->Clear();
    ClearSameSeqCpu();
}

