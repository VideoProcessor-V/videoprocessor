// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside namespace VpSkeleton by AnalysisLane.cpp (single TU).
#pragma once

// ---------------------------------------------------------------------------------------------
// AnalysisLane
// ---------------------------------------------------------------------------------------------

constexpr unsigned AnalysisLane::kAheadInputDepth;
constexpr size_t AnalysisLane::kFailedKept;

AnalysisLane::AnalysisLane(VpIndicator::Indicator* indicator, std::function<uint64_t()> nowUs)
    : ind_(indicator), indEra_(indicator != nullptr ? indicator->Era() : 0u), nowUs_(std::move(nowUs)),
      carried_(std::make_shared<CarriedCpuCache>())
{
}

AnalysisLane::AnalysisLane(std::shared_ptr<VpIndicator::Indicator> indicator, std::function<uint64_t()> nowUs)
    : ind_(indicator.get()), indEra_(indicator ? indicator->Era() : 0u), indHandle_(std::move(indicator)),
      nowUs_(std::move(nowUs)), carried_(std::make_shared<CarriedCpuCache>())
{
}

AnalysisLane::~AnalysisLane()
{
    VramUsers::Instance().SetGovernorAttached(this, false);
    VramUsers::Instance().ClearGovernorPlan(this);
}

uint64_t AnalysisLane::Generation() const
{
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    return st ? st->generation : 0;
}

void AnalysisLane::ClearCarried()
{
    if (carried_)
        carried_->Clear();
    ClearSameSeqCpu();
}

void AnalysisLane::BindIndicator(const std::shared_ptr<VpIndicator::Indicator>& indicator)
{
    // The same Indicator is the same ERA (eras are process-unique), never the same address: a freed
    // Indicator's address may be reused by the next era's.
    const uint32_t era = indicator ? indicator->Era() : 0u;
    if (era == indEra_ && (era != 0 || ind_ == nullptr)) {
        indHandle_ = indicator;   // the same Indicator: only adopt the shared handle, nothing to rebuild
        ind_ = indicator.get();
        return;
    }
    indHandle_ = indicator;
    ind_ = indicator.get();
    indEra_ = era;
    observedOnce_ = false;
    waitValid_ = false;
    ++indicatorRebinds_;
    if (carried_)
        carried_->Clear();
    ClearSameSeqCpu();
    // The built graph, ring slots and runner belong to the previous Indicator's era: their stamps
    // can no longer match. The next OnRenderStart rebuilds them from the last Configure inputs
    // (RebuildOnRebind); until then the status says so (never a silent in-render fallback).
    if (std::atomic_load(&state_))
        rebuildPending_ = true;
}

void AnalysisLane::OnSealed(uint64_t seq, VpIndicator::CounterMask changed)
{
    const VpIndicator::CounterMask hardResyncMask =
        VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kGraph);
    if (observedOnce_ && changed != 0 &&
        ((changed & hardResyncMask) != 0 || regulatorSheddingEnabled_.load(std::memory_order_acquire)))
        regulator_.OnIndicatorChange(changed);   // the first observation is not a change
    observedOnce_ = true;
    sealedSeq_ = seq;
    haveSealedSeq_ = true;
    ApplyStorm();
}

void AnalysisLane::SetStormHold(bool held)
{
    if (held && !stormHold_) {
        ++stormHoldEngagements_;
        stormEdgePending_ = true;   // the engagement itself is traced once, even when already at T0
    }
    stormHold_ = held;
}

void AnalysisLane::RegisterProducer(ILaneProducer* p)
{
    if (p == nullptr)
        return;
    assert(workersRunning_.load(std::memory_order_acquire) == 0 && "RegisterProducer after the lane threads started");
    producers_.push_back(p);
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (st) {
        st->runner->Register(p);
        ApplyRegulator(*st);
    }
}

bool AnalysisLane::HasProducer(const ILaneProducer* p) const
{
    return std::find(producers_.begin(), producers_.end(), p) != producers_.end();
}

void AnalysisLane::SetWorkersRunning(bool running)
{
    workersRunning_.store(running ? 1 : 0, std::memory_order_release);
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (st && st->runner)
        st->runner->SetAsyncCpuWorkers(running);
}

std::vector<ProductId> AnalysisLane::CpuLiveProducts() const
{
    std::vector<ProductId> ids;
    for (const auto& kv : cpuLive_)
        ids.push_back(kv.first);
    return ids;
}

AnalysisLane::AheadRunResult AnalysisLane::RunAheadNowAt(ProductId id, uint64_t seq, unsigned depth)
{
    AheadRunResult out;
    LaneState* st = renderState_.get();
    if (st == nullptr || ind_ == nullptr) {
        out.why = "no lane graph";
        return out;
    }
    // "Ahead" is relative to the render frame (the last OnRenderStart). Configure already holds the graph, but before the first
    // seal there is no render frame: ReadOf could not read a Published slot made now (its ahead edge is unset), so a Ran here
    // would break "the caller reads it through ReadOf". NotNode: the memo's own owner fill path, as with no graph.
    if (!haveRenderSeq_) {
        out.why = "no render frame sealed yet";
        return out;
    }
    const int idx = st->IndexOf(id);
    if (idx < 0) {
        out.why = "not a lane product";
        return out;
    }
    const Node& n = st->graph.nodes[size_t(idx)];
    out.kind = AheadRun::Declined;
    if ((ind_ != nullptr && ind_->HandedOver()) || rebuildPending_ || st->indicator != ind_) {
        out.why = "awaiting discontinuity graph rebuild";
        return out;
    }
    if (n.backend != Backend::Cpu) {
        out.why = "lane GPU ahead: not at a GPU-legal phase";
        ++aheadGpuNotLegal_;
        return out;
    }
    for (ProductId e : externalIds_)
        if (e == id) {
            out.why = "published outside the lane";
            return out;
        }
    if (regulator_.StateOf(id) == ProductState::Dropped) {
        out.why = "dropped by the regulator";
        return out;
    }
    if (n.orderedChain) {
        out.why = "ordered chain: the lane worker makes it";
        return out;
    }
    if (cpuLive_.find(id) == cpuLive_.end() || !st->bufs[size_t(idx)]) {
        out.why = "no lane compute registered";
        return out;
    }
    if (seq < st->firstSeq) {
        out.why = "before the lane's first frame";
        return out;
    }
    if (deferAheadOnDiscontinuity_ && st->discontinuityMask != 0u && st->builtStamp.era != 0u) {
        const VpIndicator::Stamp cur = ind_->StampOf(seq);
        if (ind_->HandedOver() || !SameDiscontinuityStamp(st->builtStamp, cur, st->discontinuityMask)) {
            out.why = "awaiting discontinuity graph rebuild";
            return out;
        }
    }
    if (!optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(id)) {
        out.why = "shed by OverloadArbiter (FillOff)";
        return out;
    }
    SlotSet& set = st->table->At(size_t(idx));
    // The inputs are pinned BEFORE the claim (a claim abandoned for a missing input would leave the frame Stale for the worker).
    Header scratch;
    LaneInputs pins;
    // countWaits false: this is the render thread; the wait dedupe entries belong to the lane worker, which counts the wait once.
    if (!st->table->LaneAncestors(id, seq, scratch, pins, /*countWaits*/ false)) {
        // C5-SKREDS: the missing ahead CPU lane inputs are made first (their own claims), then the pins are tried once more.
        bool madeInput = false;
        bool anyInputForbidsOwner = false;
        if (depth < kAheadInputDepth) {
            for (size_t k = 0; k < n.inputCount; ++k) {
                const InputRef& in = n.inputs[k];
                uint64_t aseq = 0;
                if (in.product == id || !InputSeq(in, seq, &aseq) || aseq <= renderSeq_)
                    continue;   // the product itself, or a render / sealed frame: never made here
                Backend ib = Backend::Cpu;
                if (!IsNode(in.product, &ib) || ib != Backend::Cpu)
                    continue;
                const AheadRunResult ir = RunAheadNowAt(in.product, aseq, depth + 1u);
                if (ir.kind == AheadRun::Claimed) {
                    out.kind = AheadRun::Claimed;   // a worker is writing the input right now: LanePending (visible, no wait)
                    out.why = "a lane worker is making an input";
                    return out;
                }
                if (ir.kind == AheadRun::Declined && !ir.ownerMayFill)
                    anyInputForbidsOwner = true;
                madeInput = madeInput || ir.kind == AheadRun::Ran;
            }
        }
        if (!madeInput || !st->table->LaneAncestors(id, seq, scratch, pins, /*countWaits*/ false)) {
            out.why = "an input is not published yet";
            out.ownerMayFill = !anyInputForbidsOwner;
            return out;
        }
    }
    if (ind_ != nullptr && ind_->HandedOver()) {
        pins.Unpin();
        out.why = "awaiting discontinuity graph rebuild";
        return out;
    }
    const VpIndicator::Stamp runStamp = ind_ ? ind_->StampOf(seq) : VpIndicator::Stamp{};
    if (ind_ != nullptr && ind_->HandedOver()) {
        pins.Unpin();
        out.why = "awaiting discontinuity graph rebuild";
        return out;
    }
    if (deferAheadOnDiscontinuity_ && ind_ != nullptr && st->discontinuityMask != 0u && st->builtStamp.era != 0u
        && !SameDiscontinuityStamp(st->builtStamp, runStamp, st->discontinuityMask)) {
        pins.Unpin();
        out.why = "awaiting discontinuity graph rebuild";
        return out;
    }
    if (ind_ != nullptr && runStamp.ancient) {
        pins.Unpin();
        out.why = "frame stamp is ancient";
        out.ownerMayFill = true;
        return out;
    }
    // Slice 1 HIGH-2: verify every pinned input's honoured stamp matches runStamp (for same-frame)
    // or Indicator::StampOf(pins.seqs[k]) (for Published / other-frame) under the input node's reads mask.
    if (ind_ != nullptr) {
        for (size_t k = 0; k < pins.count; ++k) {
            const SlotSet* inSet = pins.sets[k];
            if (inSet == nullptr)
                continue;
            const int inIdx = st->IndexOf(inSet->Product());
            if (inIdx < 0)
                continue;
            const PublishedSlotView pv = inSet->PublishedViewOf(pins.seqs[k]);
            if (!pv.present || !pv.hasStamp) {
                pins.Unpin();
                out.why = "an input stamp is stale";
                return out;
            }
            const bool sameFrame = pins.seqs[k] == seq;
            const VpIndicator::Stamp expect = (sameFrame && pv.state != SlotState::Published)
                ? runStamp
                : ind_->StampOf(pins.seqs[k]);
            if (ind_->HandedOver()) {
                pins.Unpin();
                out.why = "awaiting discontinuity graph rebuild";
                return out;
            }
            const VpIndicator::CounterMask inMask = st->graph.nodes[size_t(inIdx)].reads;
            if (!VpIndicator::SameOrStartupFullOnly(ind_, pins.seqs[k], pv.honoured, expect, inMask)
                || (sameFrame && !VpIndicator::SameOrStartupFullOnly(ind_, seq, pv.honoured, runStamp, inMask))) {
                pins.Unpin();
                out.why = "an input stamp is stale";
                return out;
            }
        }
    }
    LaneTicket t;
    const ClaimResult cr = set.Claim(seq, Provenance::AheadLane, ~uint64_t(0), &t);
    if (cr == ClaimResult::TooEarly || cr == ClaimResult::ReleasePending || cr == ClaimResult::OutOfRange) {
        pins.Unpin();
        out.why = "beyond the lane's slots";   // design s9.4 a: not LanePending (no worker will ever have it)
        out.ownerMayFill = cr != ClaimResult::OutOfRange;   // inside the window the memo's own spot may hold it (e.g. via offered P1 CPU source)
        ++aheadBeyondSlots_;
        return out;
    }
    if (cr == ClaimResult::Stale) {
        pins.Unpin();
        if (ind_ != nullptr && ind_->HandedOver()) {
            out.why = "awaiting discontinuity graph rebuild";
            return out;
        }
        const SlotState ss = set.StateOf(seq);
        if (ss == SlotState::Claimed || ss == SlotState::Writing) {
            out.kind = AheadRun::Claimed;   // a worker owns it right now
            out.why = "a lane worker is making it";
            ++aheadClaimedByWorker_;
            return out;
        }
        if (HasContent(ss)) {
            if (ss == SlotState::Published && ind_ != nullptr) {
                const ReadInfo ri = set.Read(seq, true);
                const VpIndicator::Stamp cur = ind_->StampOf(seq);
                if (ind_->HandedOver()) {
                    out.why = "awaiting discontinuity graph rebuild";
                    return out;
                }
                if (ri.header == nullptr || !VpIndicator::SameFor(ri.header->honoured, cur, n.reads)) {
                    out.why = "published slot stamp is stale";
                    return out;
                }
            }
            if (ind_ != nullptr && ind_->HandedOver()) {
                out.why = "awaiting discontinuity graph rebuild";
                return out;
            }
            out.kind = AheadRun::Ran;   // already made (worker or an earlier call): reused
            out.why = "already in its slot";
            ++aheadAlreadyMade_;
            return out;
        }
        out.why = "the frame left the lane's slots";
        return out;
    }
    Header& hdr = set.LaneHeader(t);
    if (!set.Writable(t)) {
        pins.Unpin();
        set.Unclaim(t);
        out.why = "slot still pinned by a reader of the previous frame";
        return out;
    }
    // When frame_analysis_store=off and only lag-0 consumers raised the lane, st->ring does not hold ahead sources:
    // unclaim cleanly (without poisoning the slot to Abandoned) and allow the module's CPU owner fill to run.
    if (n.inputCount == 0 && !st->ring->Find(seq, nullptr)) {
        pins.Unpin();
        set.Unclaim(t);
        out.why = "the frame's source is not held";
        out.ownerMayFill = true;
        return out;
    }
    hdr.ancestors = scratch.ancestors;
    hdr.ancestorCount = scratch.ancestorCount;
    hdr.chainReduced = scratch.chainReduced;
    hdr.reads = scratch.reads;
    hdr.honoured = runStamp;   // frozen stamp verified against pinned inputs before Claim
    hdr.costUs = 0;
    if (ind_ != nullptr && ind_->HandedOver()) {
        pins.Unpin();
        set.Unclaim(t);
        out.why = "awaiting discontinuity graph rebuild";
        return out;
    }
    if (!set.StartWriting(t)) {
        pins.Unpin();
        LaneTicket a = t;
        set.Abandon(a);
        out.why = "the seal took the frame first";
        return out;
    }
    uint8_t* dst = st->bufs[size_t(idx)]->Ring(size_t(t.slot));
    const size_t bytes = st->bufs[size_t(idx)]->Bytes();
    const uint64_t t0 = nowUs_ ? nowUs_() : 0u;
    const bool adopted = (workerAdopt_ && workerAdopt_(id, seq, dst, bytes)) || CopyCarriedCpu(id, seq, dst, bytes);
    bool ok = adopted;
    if (!adopted) {
        const ::ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(id));   // compute-once: the ahead job's frame
        ok = RunCpuLive(*st, n, seq, 0u, dst, bytes, InputResolver(), /*allowPublishedInputs=*/true);
        if (ok)
            VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(id))).c_str(), seq, ::ComputeOnce::Variant(0));   // compute-once: the ahead live compute (recorded only when computed)
    }
    const uint64_t t1 = nowUs_ ? nowUs_() : t0;
    if (!ok) {
        const bool held = st->ring->Find(seq, nullptr);
        pins.Unpin();
        LaneTicket a = t;
        set.Abandon(a);
        out.why = held ? "the fill refused" : "the frame's source is not held";
        out.ownerMayFill = !held;
        return out;
    }
    std::shared_ptr<const std::vector<uint8_t>> carriedBytes;
    VpIndicator::Stamp carriedHonoured{};
    VpIndicator::CounterMask carriedMask = 0;
    const bool discMoved = ind_ != nullptr && st->discontinuityMask != 0u && st->builtStamp.era != 0u
        && !SameDiscontinuityStamp(st->builtStamp, hdr.honoured, n.reads & st->discontinuityMask);
    if (!adopted && !discMoved && carried_ && ind_ != nullptr && !ind_->HandedOver() && !rebuildPending_
        && st->indicator == ind_ && !hdr.honoured.ancient && CanCachePreSealCpuNode(*st, n) && !RegulatorDropped(id)) {
        carriedBytes = std::make_shared<const std::vector<uint8_t>>(dst, dst + bytes);
        carriedHonoured = hdr.honoured;
        carriedMask = n.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
    }
    if (set.LaneContinue(t))
        set.LaneHeader(t).costUs = t1 > t0 ? uint32_t(t1 - t0) : 0u;
    set.MarkRenderMade(seq);   // before the Publish: a worker that sees the slot taken finds the mark
    const PublishResult pr = set.Publish(t);
    pins.Unpin();
    if (pr != PublishResult::Published) {
        set.ClearRenderMade(seq);   // not made by the render after all: no reuse may be counted for it (audit S3)
        out.why = "the seal took the frame first";
        return out;
    }
    if (carriedBytes && !carriedHonoured.ancient && !SlotBlocksCarried(set, seq) && carried_
        && !rebuildPending_ && st->indicator == ind_ && !RegulatorDropped(id)) {
        bool stampOk = true;
        if (ind_ != nullptr) {
            const VpIndicator::Stamp cur = ind_->StampOf(seq);
            stampOk = !ind_->HandedOver() && VpIndicator::SameFor(carriedHonoured, cur, carriedMask);
        }
        if (stampOk)
            carried_->Put(id, seq, std::move(carriedBytes), carriedHonoured, carriedMask);
    }
    ++aheadMadeByRender_;
    out.kind = AheadRun::Ran;
    out.why = "made now";
    return out;
}

std::shared_ptr<const GovernorPlan> AnalysisLane::CurrentGovernorPlan() const
{
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return std::shared_ptr<const GovernorPlan>();
    const std::shared_ptr<const UsersPlan> up = std::atomic_load(&usersPlan_);
    if (up && up->generation == st->generation)
        return std::shared_ptr<const GovernorPlan>(up, &up->plan);
    return std::shared_ptr<const GovernorPlan>(st, &st->plan.governor);
}

bool AnalysisLane::IsNode(ProductId id, Backend* backend) const
{
    const LaneState* st = renderState_.get();
    if (st == nullptr)
        return false;
    const int idx = st->IndexOf(id);
    if (idx < 0)
        return false;
    if (backend != nullptr)
        *backend = st->graph.nodes[size_t(idx)].backend;
    return true;
}

bool AnalysisLane::RegulatorDropped(ProductId id) const
{
    return regulator_.StateOf(id) == ProductState::Dropped || (!optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(id));
}

size_t AnalysisLane::CpuBytesOf(ProductId id) const
{
    const LaneState* st = renderState_.get();
    if (st == nullptr)
        return 0;
    const int idx = st->IndexOf(id);
    return idx < 0 || !st->bufs[size_t(idx)] ? size_t(0) : st->bufs[size_t(idx)]->Bytes();
}

bool AnalysisLane::ComputeCpuOwnerForm(ProductId id, uint64_t seq, uint8_t* dst, size_t n, const InputResolver& inputOf)
{
    const LaneState* st = renderState_.get();
    if (st == nullptr || dst == nullptr)
        return false;
    const int idx = st->IndexOf(id);
    if (idx < 0 || !st->bufs[size_t(idx)] || n != st->bufs[size_t(idx)]->Bytes())
        return false;
    const Node& node = st->graph.nodes[size_t(idx)];
    SlotSet& set = st->table->At(size_t(idx));
    auto isIndOk = [&]() -> bool {
        return !rebuildPending_ && st->indicator == ind_ && (ind_ == nullptr || !ind_->HandedOver());
    };
    if (!isIndOk())
        return false;
    if (!RegulatorDropped(id) && !SlotBlocksCarried(set, seq) && CopyCarriedCpu(id, seq, dst, n))
        return true;

    bool ownerFormActive = false;
    bool ownerFormSucceeded = false;
    VpIndicator::Stamp ownerFormStamp{};
    VpIndicator::CounterMask ownerFormMask = 0;
    struct OwnerFormGuard {
        LaneRunner* runner;
        ProductId id;
        uint64_t seq;
        bool* active;
        bool* succeeded;
        VpIndicator::Stamp* stamp;
        VpIndicator::CounterMask* mask;
        OwnerFormGuard(LaneRunner* r, ProductId p, uint64_t s, bool* a, bool* ok,
                       VpIndicator::Stamp* stp, VpIndicator::CounterMask* m)
            : runner(r), id(p), seq(s), active(a), succeeded(ok), stamp(stp), mask(m)
        {
        }
        ~OwnerFormGuard()
        {
            if (runner != nullptr && active != nullptr && *active)
                runner->EndOwnerForm(id, seq, succeeded != nullptr && *succeeded,
                                     stamp != nullptr ? *stamp : VpIndicator::Stamp(),
                                     mask != nullptr ? *mask : VpIndicator::CounterMask(0));
        }
    } ownerGuard(st->runner.get(), id, seq, &ownerFormActive, &ownerFormSucceeded, &ownerFormStamp, &ownerFormMask);

    auto tryReadPublished = [&]() -> bool {
        if (!isIndOk())
            return false;
        bool copied = false;
        const PublishedRead pr = ReadPublishedBytes(set, *st->bufs[size_t(idx)], seq,
            [dst, n, &copied](const uint8_t* p, size_t bytes) {
                if (bytes == n) {
                    std::copy_n(p, n, dst);
                    copied = true;
                }
            },
            ind_, node.reads);
        return pr == PublishedRead::Copied && copied;
    };

    if (st->runner) {
        LaneRunner::OwnerFormClaim claim = st->runner->BeginOwnerFormOrTakeOver(id, seq);
        if (claim == LaneRunner::OwnerFormClaim::InFlightFailed)
            return false;
        if (claim == LaneRunner::OwnerFormClaim::TookOverPublished) {
            if (tryReadPublished())
                return true;
            if (!isIndOk())
                return false;
            claim = st->runner->BeginOwnerFormOrTakeOver(id, seq);
            if (claim == LaneRunner::OwnerFormClaim::InFlightFailed)
                return false;
            if (claim == LaneRunner::OwnerFormClaim::TookOverPublished)
                return tryReadPublished();
        }
        ownerFormActive = true;
    }

    if (!isIndOk())
        return false;
    if (node.sealLag == 0 && !node.orderedChain && tryReadPublished())
        return true;

    bool isExternal = false;
    for (ProductId e : externalIds_)
        if (e == id) {
            isExternal = true;
            break;
        }
    const VpIndicator::CounterMask carryMask = node.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
    const VpIndicator::Stamp liveStamp = ind_ != nullptr ? ind_->StampOf(seq) : VpIndicator::Stamp{};
    if (!isIndOk())
        return false;
    ownerFormStamp = liveStamp;
    ownerFormMask = carryMask;
    const bool canCache = (carried_ != nullptr && ind_ != nullptr
                           && haveRenderSeq_ && seq >= st->firstSeq && !isExternal
                           && !SlotBlocksCarriedWrite(set, seq) && CanCachePreSealCpuNode(*st, node) && !RegulatorDropped(id));
    const bool stampCacheable = canCache && !liveStamp.ancient
        && !(st->discontinuityMask != 0u && st->builtStamp.era != 0u
             && !SameDiscontinuityStamp(st->builtStamp, liveStamp, node.reads & st->discontinuityMask));
    bool anyInputMissing = false;
    const InputResolver wrappedInputOf = [&inputOf, &anyInputMissing](ProductId pid, uint64_t aseq, size_t bytes) -> const uint8_t* {
        if (!inputOf) {
            anyInputMissing = true;
            return nullptr;
        }
        const uint8_t* p = inputOf(pid, aseq, bytes);
        if (p == nullptr)
            anyInputMissing = true;
        return p;
    };
    const bool shedOptional = !optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(id);
    const ::ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(id));   // compute-once: the owner form's frame (req.seq)
    if (!RegulatorDropped(id) && !shedOptional && FindSameSeqCpu(id, seq, st->generation, liveStamp, dst, n)) {
        ownerFormSucceeded = true;
        return true;
    }
    const bool ok = RunCpuLive(*st, st->graph.nodes[size_t(idx)], seq, 0u, dst, n, wrappedInputOf,
                               /*allowPublishedInputs=*/false);
    if (ok)
        VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(id))).c_str(), seq, ::ComputeOnce::Variant(0));   // compute-once: the Acquire CPU owner form (recorded only when computed)
    // Record ownerFormSucceeded BEFORE checking !isIndOk() so ~OwnerFormGuard() always records
    // ownerFormDoneSeqs for a RunCpuLive that already executed (and fired U*/lane:*). PrepareJob
    // abandons safely even when doneFresh is false, preventing duplicate U6 + lane:5 on handover/rebind.
    ownerFormSucceeded = ok;
    if (!isIndOk())
        return false;
    const VpIndicator::Stamp afterStamp = ind_ != nullptr ? ind_->StampOf(seq) : liveStamp;
    const bool afterStampOk = (ind_ == nullptr)
        || (isIndOk() && VpIndicator::SameFor(liveStamp, afterStamp, carryMask));
    const bool shedOptionalAfter = !optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(id);
    std::shared_ptr<const std::vector<uint8_t>> computedBytes;
    if (ok && !anyInputMissing && !liveStamp.ancient && afterStampOk && !RegulatorDropped(id) && !shedOptionalAfter) {
        computedBytes = std::make_shared<const std::vector<uint8_t>>(dst, dst + n);
        PutSameSeqCpu(id, seq, st->generation, liveStamp, carryMask, computedBytes);
    }
    bool storedInCarried = false;
    if (ok && stampCacheable && !anyInputMissing && afterStampOk
        && !RegulatorDropped(id) && !SlotBlocksCarriedWrite(set, seq)) {
        carried_->Put(id, seq, computedBytes ? computedBytes : std::make_shared<const std::vector<uint8_t>>(dst, dst + n), liveStamp, carryMask);
        storedInCarried = true;
    }
    return ok;
}

bool AnalysisLane::FindSameSeqCpu(ProductId id, uint64_t seq, uint64_t stateGen,
                                  const VpIndicator::Stamp& curStamp, uint8_t* dst, size_t n) const
{
    if (dst == nullptr || n == 0u || stateGen == 0u)
        return false;
    std::shared_ptr<const std::vector<uint8_t>> hit;
    {
        std::lock_guard<std::mutex> lock(sameSeqCacheMutex_);
        for (size_t i = 0; i < kSameSeqCacheCap; ++i) {
            const SameSeqCpuEntry& e = sameSeqCache_[i];
            if (e.bytes && e.id == id && e.seq == seq && e.stateGen == stateGen
                && e.bytes->size() == n
                && VpIndicator::SameFor(e.stamp, curStamp, e.mask)) {
                hit = e.bytes;
                break;
            }
        }
    }
    if (!hit)
        return false;
    std::copy_n(hit->data(), n, dst);
    return true;
}

void AnalysisLane::PutSameSeqCpu(ProductId id, uint64_t seq, uint64_t stateGen,
                                 const VpIndicator::Stamp& stamp, VpIndicator::CounterMask mask,
                                 std::shared_ptr<const std::vector<uint8_t>> bytes)
{
    if (!bytes || stateGen == 0u)
        return;
    std::lock_guard<std::mutex> lock(sameSeqCacheMutex_);
    for (size_t i = 0; i < kSameSeqCacheCap; ++i) {
        SameSeqCpuEntry& e = sameSeqCache_[i];
        if (e.bytes && e.id == id && e.seq == seq && e.stateGen == stateGen) {
            e.stamp = stamp;
            e.mask = mask;
            e.bytes = std::move(bytes);
            return;
        }
    }
    SameSeqCpuEntry& slot = sameSeqCache_[sameSeqCacheHead_ % kSameSeqCacheCap];
    sameSeqCacheHead_ = (sameSeqCacheHead_ + 1u) % kSameSeqCacheCap;
    slot.id = id;
    slot.seq = seq;
    slot.stateGen = stateGen;
    slot.stamp = stamp;
    slot.mask = mask;
    slot.bytes = std::move(bytes);
}

void AnalysisLane::EraseSameSeqCpu(ProductId id)
{
    std::lock_guard<std::mutex> lock(sameSeqCacheMutex_);
    for (SameSeqCpuEntry& e : sameSeqCache_) {
        if (e.bytes && e.id == id)
            e = SameSeqCpuEntry{};
    }
}

void AnalysisLane::ClearSameSeqCpu()
{
    std::lock_guard<std::mutex> lock(sameSeqCacheMutex_);
    for (SameSeqCpuEntry& e : sameSeqCache_) {
        e = SameSeqCpuEntry{};
    }
    sameSeqCacheHead_ = 0;
}

void AnalysisLane::SetOptionalFillProducts(std::vector<ProductId> ids)
{
    optionalFillIds_ = std::move(ids);
    if (renderState_)
        ApplyRegulator(*renderState_);
}

void AnalysisLane::SetOptionalFillsAllowed(bool allowed)
{
    const bool prev = optionalFillsAllowed_.exchange(allowed, std::memory_order_acq_rel);
    if (!allowed) {
        for (ProductId id : optionalFillIds_) {
            if (carried_)
                carried_->EraseProduct(id);
            EraseSameSeqCpu(id);
        }
    }
    if (prev != allowed && renderState_)
        ApplyRegulator(*renderState_);
}

uint32_t AnalysisLane::Configure(const LaneSettings& s, const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                                 const GraphSettings& gsIn, const CardProfile& card, const TierInput& tier, uint64_t fromSeq,
                                 bool hostDeterministic, uint64_t workerSkipBefore)
{
    // Budget-governed history: the depths the governor granted (a previous plan) ride with the graph settings so a
    // repeated Configure by a host that knows nothing of them keeps the same graph (no rebuild flapping).
    GraphSettings gs = gsIn;
    if (gs.historyCaps.empty())
        gs.historyCaps = historyCaps_;
    settings_ = s;
    mode_.store(uint8_t(s.mode), std::memory_order_release);
    if (s.mode != LaneSettings::Mode::Off) {
        // The inputs of the last Configure, kept so an Indicator rebind can rebuild (RebuildOnRebind).
        // `cfg` may alias the previously saved copy (the rebuild passes a local copy, so it does not).
        cfg_.reset(new SavedConfig{ reg, consumers, gs, card, tier, hostDeterministic });
    }
    const bool wasRebindPending = rebuildPending_;
    rebuildPending_ = false;
    if (s.mode == LaneSettings::Mode::Off || ind_ == nullptr) {
        Clear();
        error_ = s.mode == LaneSettings::Mode::Off ? "" : "no indicator";
        return 0;
    }
    const bool det = s.deterministic == LaneSettings::Det::Auto ? hostDeterministic
                                                                 : s.deterministic == LaneSettings::Det::On;
    const bool detChanged = det != det_;
    det_ = det;

    // Budget-governed history: plan the grant BEFORE the graph is (re)built, on a trial graph and a copy of the governor
    // (the headroom state is stepped only by the real Update in BuildState), so one Configure builds one graph and
    // advances the graph counter once. Re-planned on every Configure: the grant recovers when memory frees.
    {
        bool governed = false;
        for (const ProductDecl& d : reg.All())
            governed = governed || d.historyFloor != kHistoryFixed;
        if (governed) {
            const Graph trial = BuildGraph(reg, consumers, gs);
            if (trial.valid) {
                VramGovernor probe = governor_;
                gs.historyCaps = probe.Update(reg, trial, card, tier).historyCaps;
            }
        }
        historyCaps_ = gs.historyCaps;
    }
    const VpIndicator::Stamp stamp = ind_->StampOf(fromSeq);
    const uint32_t reasons = owner_.Update(reg, consumers, gs, stamp, ind_, fromSeq);
    const std::shared_ptr<LaneState> cur = std::atomic_load(&state_);
    const Graph& g = owner_.Current();
    if (!g.valid) {
        if (cur && cur->runner) {
            cur->runner->QuiesceAndDisableAll();
            cur->runner->CancelRemainingInFlight();
        }
        error_ = g.ErrorText();
        if (carried_)
            carried_->Clear();
        ClearSameSeqCpu();
        stateGeneration_.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_store(&state_, std::shared_ptr<LaneState>());
        renderState_.reset();
        VramUsers::Instance().SetGovernorAttached(this, false);
        VramUsers::Instance().ClearGovernorPlan(this);
        return reasons;
    }
    // A look-ahead input (lead > 0) is sealed by the K1 rule (SlotTable::Check, stamp source set in BuildState).
    error_.clear();
    periodMs_ = tier.framePeriodMs;
    chunkCapUs_.store(GapScheduler::DerivedChunkCapUs(tier.framePeriodMs, s.chunkUs), std::memory_order_relaxed);

    // GF-P2b MUST-4 (2) (lead ruling, replaces GV's shared-LaneState publish: a LaneState owns its ring / table / bufs / runner and
    // the runner's callbacks hold the raw state pointer, so a second state sharing them is unsafe): the graph is kept, but the VRAM
    // plan of that graph may have moved (a new card reading, a new other-user such as the memo's raised GPU need). A PROBE on a copy
    // of the governor plans the kept graph with this card / tier.
    // - The lane's OWN decisions equal (every product's grant / tier / history depth, the product users' grants, the history caps,
    //   the over-budget flags): the state is kept as before (never mutated). If only the OTHER users' grants moved (the memo,
    //   the optical-flow engines, ...: ids below kUserProductBase), the probe's governor plan is published as the current users
    //   plan (CurrentGovernorPlan; the lane's products are unaffected), counted UsersReplans and shown.
    // - The lane's own decisions moved: fall through to BuildState on the SAME graph (the capsMismatch check stays). An ordinary
    //   reconfigure, not a resync: a new state generation (leases re-lease), failed_ re-keyed by the state pointer at the next
    //   OnRenderStart, ahead claims and render-made marks of the old tables gone (the next ask makes the frame once again), the
    //   ring's frames carried over, nothing outside the lane told (no vector-validity or resync event). Counted (PlanMovedRebuilds)
    //   and shown on the lane status lines.
    VramUsers::Instance().SetGovernorAttached(this, true, host_);
    bool planMoved = false;
    if (!forceCleanNoCarry_ && reasons == 0 && cur) {
        VramGovernor probe = governor_;
        const TierPlan& probed = probe.Update(reg, cur->graph, card, tier);
        planMoved = !SameLaneDecisions(probed, cur->plan);
        if (planMoved) {
            planMovedLastSeq_.store(fromSeq, std::memory_order_relaxed);
            planMovedRebuilds_.fetch_add(1, std::memory_order_relaxed);
        } else {
            governor_ = probe;
            const std::shared_ptr<const GovernorPlan> users = CurrentGovernorPlan();
            if (!users || !SameUserGrants(probed.governor, *users)) {
                std::shared_ptr<UsersPlan> up = std::make_shared<UsersPlan>();
                up->generation = cur->generation;
                up->plan = probed.governor;
                std::atomic_store(&usersPlan_, std::shared_ptr<const UsersPlan>(up));
                usersReplans_.fetch_add(1, std::memory_order_relaxed);
                VramUsers::Instance().SetGovernorPlan(this, CurrentGovernorPlan(), host_);
            }
        }
    }
    if (!forceCleanNoCarry_ && reasons == 0 && cur && !planMoved) {
        cur->gap.SetChunkCapUs(ChunkCapUs());
        if (detChanged) {
            ConfigureRegulator();
            ApplyRegulator(*cur);   // the regulator's states changed under the kept graph
        }
        renderState_ = cur;
        return 0;
    }

    std::shared_ptr<LaneState> st = BuildState(reg, consumers, gs, card, tier, fromSeq, workerSkipBefore, stamp);
    if (!st->capsMismatch.empty()) {
        // The graph was sized for the trial's history grant but the real plan grants otherwise: the memory plan
        // does not describe the rings. Fail closed and visibly (Analysis lane unavailable + the Fallbacks entry).
        if (cur && cur->runner) {
            cur->runner->QuiesceAndDisableAll();
            cur->runner->CancelRemainingInFlight();
        }
        error_ = st->capsMismatch;
        if (carried_)
            carried_->Clear();
        ClearSameSeqCpu();
        stateGeneration_.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_store(&state_, std::shared_ptr<LaneState>());
        renderState_.reset();
        VramUsers::Instance().SetGovernorAttached(this, false);
        VramUsers::Instance().ClearGovernorPlan(this);
        return reasons;
    }
    // Regulator products from the new graph.
    if (wasRebindPending && reasons != 0u)
        ++rebindRebuilds_;
    ConfigureRegulatorFor(*st, reg, consumers, gs, card, tier);
    if ((reasons & kRebuildFull) != 0u)
        regulator_.OnIndicatorChange(VpIndicator::Bit(VpIndicator::kFull));
    if (stormHold_) {
        stormEdgePending_ = true;
        ApplyStorm();
    }
    lateRingSize_ = periodMs_ > 0.0 ? size_t((std::max)(1.0, 10000.0 / periodMs_ + 0.5)) : size_t(0);
    lateRing_.assign(lateRingSize_, 0u);
    lateRingPos_ = 0;
    lateRingSum_ = 0;

    if (cur) {
        // Quiesce any superseded runner (e.g. RebuildOnRebind without Stop()) before carrying
        // or swapping state_ so no worker starts a new Begin() on `cur` concurrently with `st`.
        if (cur->runner)
            cur->runner->QuiesceAndDisableAll();
        st->ring->CopyFrom(*cur->ring);
    }
    // Apply regulator/FillOff grants onto `st` BEFORE carrying or publishing `state_`, then keep
    // `st->runner` paused until post-swap `cur->ring` drain completes so no worker on `st` can
    // race regulator shedding, Pass-2 carry, or `cur->ring` frame drain.
    ApplyRegulator(*st);
    if (st->runner)
        st->runner->QuiesceAndDisableAll();
    // Include kRebuildSettings | kRebuildAxis when discontinuity deferral is active: CarryCpuFrom
    // and ComputeCpuOwnerForm enforce CanCarryCpuNode + node.reads, while CarryGpuFrom enforces
    // CanCarryGpuNode + TransitiveReadsMask (excluding RenderOnly views) + LaneAncestors, so any
    // affected node is rejected while unaffected P1/P4/P10/P11/P12 slots carry cleanly.
    const uint32_t kCarryReasonsBase = kRebuildQueue | kRebuildCard | kRebuildConsumers | kRebuildHistory | kRebuildFull;
    const uint32_t kCarryReasons = deferAheadOnDiscontinuity_
        ? (kCarryReasonsBase | kRebuildSettings | kRebuildAxis)
        : kCarryReasonsBase;
    const bool mayCarryCpu = !forceCleanNoCarry_ && cur && (reasons & ~kCarryReasons) == 0u;
    if (mayCarryCpu && cur->runner && cur->table) {
        for (size_t ci = 0; ci < cur->table->Count(); ++ci) {
            const Node& cn = cur->table->NodeAt(ci);
            if (RegulatorDropped(cn.id) || !CanCarryCpuNode(cur->graph, st->graph, cn.id) || !cur->bufs[ci])
                continue;
            const SlotSet& cset = cur->table->At(ci);
            for (uint16_t k = 0; k < cset.Ring(); ++k) {
                const VpAncestry::SlotView v = cset.ViewAt(k);
                const SlotState ss = v.present ? cset.StateOf(v.seq) : SlotState::Empty;
                if (v.present && !v.lanePublished && !v.valid && (ss == SlotState::Writing || ss == SlotState::Claimed))
                    cur->runner->TakeOverCpuInFlight(cn.id, v.seq);
            }
        }
    }
    if (cur && cur->runner)
        cur->runner->CancelRemainingInFlight();
    if (mayCarryCpu) {
        CarryCpuFrom(*cur, *st, fromSeq);
        CarryGpuFrom(*cur, *st, fromSeq);
    } else if (carried_) {
        carried_->Clear();
    }
    ClearSameSeqCpu();
    // Preserve stamped (seq, honoured) workerBegan / ownerFormDone history across any same-dims,
    // same-era rebuild (not forced clean): real content/settings/kFull invalidations still trigger
    // recomputation via the preserved honoured stamp, while non-content graph rebuilds never duplicate.
    if (!forceCleanNoCarry_ && cur && cur->runner && st->runner
        && cur->indicator == st->indicator
        && cur->graph.settings.dims.width == st->graph.settings.dims.width
        && cur->graph.settings.dims.height == st->graph.settings.dims.height) {
        st->runner->CarryHistoryFrom(*cur->runner);
    }
    st->runner->SetAsyncCpuWorkers(workersRunning_.load(std::memory_order_acquire) != 0);
    NotifyNewest(*st);
    std::atomic_store(&state_, st);
    VramUsers::Instance().SetGovernorPlan(this, CurrentGovernorPlan(), host_);
    if (cur) {   // drain frames stored in the old ring during the swap while st->runner is paused
        st->ring->CopyFrom(*cur->ring);
        NotifyNewest(*st);
        cur->ring->Clear();   // the new ring carries the frames: the host pool is not held twice
    }
    renderState_ = st;
    ApplyRegulator(*st);   // un-pause regulated-laned products on st->runner
    waitValid_ = false;
    NotifyWake();
    return reasons;
}

uint32_t AnalysisLane::RebuildCleanWithoutCarry(const LaneSettings& s, const Registry& reg,
                                                const std::vector<ConsumerDecl>& consumers,
                                                const GraphSettings& gs, const CardProfile& card, const TierInput& tier,
                                                uint64_t fromSeq, bool hostDeterministic, uint64_t workerSkipBefore)
{
    if (carried_)
        carried_->Clear();
    ClearSameSeqCpu();
    if (const std::shared_ptr<LaneState> cur = std::atomic_load(&state_))
        cur->leaseBlocked.store(true, std::memory_order_release);
    const VramGovernor savedGovernor = governor_;
    struct FlagGuard {
        bool& flag;
        explicit FlagGuard(bool& f) : flag(f) { flag = true; }
        ~FlagGuard() { flag = false; }
    } guard(forceCleanNoCarry_);
    const uint32_t reasons = Configure(s, reg, consumers, gs, card, tier, fromSeq, hostDeterministic, workerSkipBefore);
    governor_ = savedGovernor;
    return reasons;
}

