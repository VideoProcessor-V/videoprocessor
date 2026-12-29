// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside namespace VpSkeleton by AnalysisLane.cpp (single TU).
#pragma once

bool AnalysisLane::CanCarryCpuNode(const Graph& oldG, const Graph& newG, ProductId id, unsigned depth) const
{
    if (depth > kMaxInputs)
        return false;
    const Node* cn = oldG.Find(id);
    const Node* nn = newG.Find(id);
    if (cn == nullptr || nn == nullptr)
        return false;
    if (cn->backend != Backend::Cpu || nn->backend != Backend::Cpu)
        return false;
    if (cn->bufferBytes != nn->bufferBytes)
        return false;
    if (cn->orderedChain || nn->orderedChain || cn->heldState || nn->heldState
        || cn->singletonStore || nn->singletonStore || cn->lead != 0 || nn->lead != 0
        || cn->sealLag != 0 || nn->sealLag != 0 || cn->spanMask != 0 || nn->spanMask != 0)
        return false;
    if (cpuLive_.find(id) == cpuLive_.end())
        return false;
    if (std::find(externalIds_.begin(), externalIds_.end(), id) != externalIds_.end())
        return false;
    if (cn->reads != nn->reads || cn->inputCount != nn->inputCount)
        return false;
    for (size_t i = 0; i < cn->inputCount; ++i) {
        if (cn->inputs[i].product != nn->inputs[i].product
            || cn->inputs[i].lag != 0 || nn->inputs[i].lag != 0
            || cn->inputs[i].lead != 0 || nn->inputs[i].lead != 0)
            return false;
        const Node* cIn = oldG.Find(cn->inputs[i].product);
        const Node* nIn = newG.Find(nn->inputs[i].product);
        if (cIn == nullptr)
            return false;
        if (cIn->backend == Backend::RenderOnly && cIn->laneVisible) {
            if (!nIn || nIn->backend != Backend::RenderOnly || !nIn->laneVisible || cIn->reads != nIn->reads)
                return false;
            continue;
        }
        if ((cIn->reads & ~cn->reads & ~VpIndicator::Bit(VpIndicator::kGraph)) != 0u)
            return false;
        if (!CanCarryCpuNode(oldG, newG, cn->inputs[i].product, depth + 1u))
            return false;
    }
    return true;
}

bool AnalysisLane::AncestorsAvailableForCarry(const LaneState& newSt, const Node& nn, uint64_t seq) const
{
    if (!newSt.table)
        return false;
    for (size_t i = 0; i < nn.inputCount; ++i) {
        const ProductId inId = nn.inputs[i].product;
        uint64_t inSeq = 0;
        if (!InputSeq(nn.inputs[i], seq, &inSeq))
            return false;
        const int inIdx = newSt.IndexOf(inId);
        if (inIdx < 0)
            return false;
        const Node& inNode = newSt.table->NodeAt(size_t(inIdx));
        if (inNode.backend == Backend::RenderOnly && inNode.laneVisible)
            continue;
        if (HasContent(newSt.table->At(size_t(inIdx)).StateOf(inSeq)))
            continue;
        if (carried_ && size_t(inIdx) < newSt.bufs.size() && newSt.bufs[size_t(inIdx)]
            && carried_->Find(inId, inSeq, newSt.bufs[size_t(inIdx)]->Bytes(), ind_) != nullptr)
            continue;
        return false;
    }
    return true;
}

void AnalysisLane::CarryCpuFrom(const LaneState& oldSt, LaneState& newSt, uint64_t fromSeq)
{
    if (!oldSt.table || !newSt.table || !carried_)
        return;
    if ((ind_ != nullptr && ind_->HandedOver()) || rebuildPending_) {
        carried_->Clear();
        ClearSameSeqCpu();
        return;
    }
    std::vector<uint8_t> tmp;
    for (size_t ci = 0; ci < oldSt.table->Count(); ++ci) {
        const Node& cn = oldSt.table->NodeAt(ci);
        if (RegulatorDropped(cn.id) || !CanCarryCpuNode(oldSt.graph, newSt.graph, cn.id) || !oldSt.bufs[ci]) {
            carried_->EraseProduct(cn.id);
            EraseSameSeqCpu(cn.id);
            continue;
        }
        const int ni = newSt.IndexOf(cn.id);
        if (ni < 0 || !newSt.bufs[size_t(ni)] || newSt.bufs[size_t(ni)]->Bytes() != oldSt.bufs[ci]->Bytes()) {
            carried_->EraseProduct(cn.id);
            EraseSameSeqCpu(cn.id);
            continue;
        }
        const Node& nn = newSt.table->NodeAt(size_t(ni));
        SlotSet& newSet = newSt.table->At(size_t(ni));
        // kGraph was just advanced by GraphOwner::Update for this non-discontinuity rebuild; check every other
        // honoured counter (kFull, kContinuity, kSettings*, era, ancient) so a discontinuity never leaks stale bytes.
        const VpIndicator::CounterMask carryMask = cn.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
        const uint64_t keepHistory = (std::max)(uint64_t(nn.history) + uint64_t(newSt.graph.maxSealLag), uint64_t(1u));
        const SlotSet& cset = oldSt.table->At(ci);
        if (oldSt.runner) {
            for (uint16_t k = 0; k < cset.Ring(); ++k) {
                const VpAncestry::SlotView v = cset.ViewAt(k);
                const SlotState ss = v.present ? cset.StateOf(v.seq) : SlotState::Empty;
                if (v.present && !v.lanePublished && !v.valid && (ss == SlotState::Writing || ss == SlotState::Claimed))
                    oldSt.runner->TakeOverCpuInFlight(cn.id, v.seq);
            }
        }
        for (uint16_t k = 0; k < cset.Ring(); ++k) {
            const VpAncestry::SlotView v = cset.ViewAt(k);
            if (!v.present || !(v.lanePublished || v.valid))
                continue;
            if (v.seq < fromSeq && v.seq + keepHistory < fromSeq)
                continue;
            const ReadInfo ri = cset.Read(v.seq, true);
            const VpIndicator::Stamp curStamp = ind_ != nullptr ? ind_->StampOf(v.seq) : VpIndicator::Stamp();
            const bool oldBuildMoved = ind_ != nullptr && oldSt.builtStamp.era != 0u && oldSt.discontinuityMask != 0u
                && !SameDiscontinuityStamp(oldSt.builtStamp, curStamp, cn.reads & oldSt.discontinuityMask)
                && !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, oldSt.builtStamp, curStamp, cn.reads & oldSt.discontinuityMask);
            if (ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ri.header->honoured.era != 0u && ind_ == nullptr)
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient
                    || !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, ri.header->honoured, curStamp, carryMask)))) {
                carried_->Erase(cn.id, v.seq);
                continue;
            }
            tmp.clear();
            const PublishedRead pr = ReadPublishedBytes(cset, *oldSt.bufs[ci], v.seq, [&tmp](const uint8_t* p, size_t n) {
                tmp.assign(p, p + n);
            }, ind_, carryMask);
            if (pr != PublishedRead::Copied || tmp.size() != oldSt.bufs[ci]->Bytes())
                continue;
            bool publishedInNew = false;
            bool ancestorsOk = true;
            if (v.seq >= fromSeq) {
                Header scratch;
                LaneInputs pins;
                ancestorsOk = nn.inputCount == 0
                    || newSt.table->LaneAncestors(nn.id, v.seq, scratch, pins, /*countWaits=*/false);
                if (ancestorsOk) {
                    LaneTicket t;
                    const ClaimResult cr = newSet.Claim(v.seq, Provenance::AheadLane, ~uint64_t(0), &t);
                    if (cr == ClaimResult::Claimed) {
                        if (newSet.Writable(t) && newSet.StartWriting(t)) {
                            Header& hdr = newSet.LaneHeader(t);
                            hdr.ancestors = scratch.ancestors;
                            hdr.ancestorCount = scratch.ancestorCount;
                            hdr.chainReduced = scratch.chainReduced;
                            hdr.reads = nn.reads;
                            hdr.honoured = curStamp;
                            hdr.costUs = 0;
                            std::copy_n(tmp.data(), tmp.size(), newSt.bufs[size_t(ni)]->Ring(size_t(t.slot)));
                            const bool wasRenderMade = cset.RenderMade(v.seq);
                            if (wasRenderMade)
                                newSet.MarkRenderMade(v.seq);
                            publishedInNew = newSet.Publish(t) == PublishResult::Published;
                            if (!publishedInNew && wasRenderMade)
                                newSet.ClearRenderMade(v.seq);
                        } else {
                            newSet.Unclaim(t);
                        }
                    } else if (cr == ClaimResult::Stale) {
                        publishedInNew = HasContent(newSet.StateOf(v.seq));
                    }
                    pins.Unpin();
                }
            }
            if (!publishedInNew) {
                if (v.seq < fromSeq || ancestorsOk || AncestorsAvailableForCarry(newSt, nn, v.seq))
                    carried_->Put(cn.id, v.seq, std::make_shared<const std::vector<uint8_t>>(tmp), curStamp, carryMask);
                else
                    carried_->Erase(cn.id, v.seq);
            }
        }
    }
}

void AnalysisLane::SeedCarriedCpuFrom(const AnalysisLane& prev, uint64_t fromSeq)
{
    if (this == &prev)
        return;
    const std::shared_ptr<LaneState> oldSt = prev.State();
    const std::shared_ptr<LaneState> newSt = renderState_;
    if (!oldSt || !newSt || !oldSt->table || !newSt->table || !carried_)
        return;
    if ((ind_ != nullptr && ind_->HandedOver()) || rebuildPending_) {
        carried_->Clear();
        ClearSameSeqCpu();
        return;
    }
    if (oldSt->graph.settings.dims.width != newSt->graph.settings.dims.width
        || oldSt->graph.settings.dims.height != newSt->graph.settings.dims.height)
        return;
    if (oldSt->indicator != ind_)
        return;

    if (oldSt->ring && newSt->ring) {
        newSt->ring->CopyFrom(*oldSt->ring);
        NotifyNewest(*newSt);
    }
    if (oldSt->runner && newSt->runner)
        newSt->runner->CarryHistoryFrom(*oldSt->runner);

    std::vector<std::pair<std::pair<ProductId, uint64_t>, CarriedCpuEntry>> entries;
    if (prev.carried_)
        prev.carried_->Snapshot(entries);

    std::vector<uint8_t> tmp;
    for (size_t ci = 0; ci < oldSt->table->Count(); ++ci) {
        const Node& cn = oldSt->table->NodeAt(ci);
        const bool prevExternal = std::find(prev.externalIds_.begin(), prev.externalIds_.end(), cn.id) != prev.externalIds_.end();
        if (RegulatorDropped(cn.id) || prev.RegulatorDropped(cn.id) || prevExternal
            || !CanCarryCpuNode(oldSt->graph, newSt->graph, cn.id) || !oldSt->bufs[ci])
            continue;
        const int ni = newSt->IndexOf(cn.id);
        if (ni < 0 || !newSt->bufs[size_t(ni)] || newSt->bufs[size_t(ni)]->Bytes() != oldSt->bufs[ci]->Bytes())
            continue;
        const Node& nn = newSt->table->NodeAt(size_t(ni));
        SlotSet& newSet = newSt->table->At(size_t(ni));
        const SlotSet& cset = oldSt->table->At(ci);
        const VpIndicator::CounterMask carryMask = cn.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
        const uint64_t keepHistory = (std::max)(uint64_t(nn.history) + uint64_t(newSt->graph.maxSealLag), uint64_t(1u));
        const size_t nBytes = newSt->bufs[size_t(ni)]->Bytes();

        // 1) Take over any mid-chunk CPU job and carry valid slots from oldSt->table in topological order.
        if (oldSt->runner) {
            for (uint16_t k = 0; k < cset.Ring(); ++k) {
                const VpAncestry::SlotView v = cset.ViewAt(k);
                const SlotState ss = v.present ? cset.StateOf(v.seq) : SlotState::Empty;
                if (v.present && !v.lanePublished && !v.valid && (ss == SlotState::Writing || ss == SlotState::Claimed))
                    oldSt->runner->TakeOverCpuInFlight(cn.id, v.seq);
            }
        }
        for (uint16_t k = 0; k < cset.Ring(); ++k) {
            const VpAncestry::SlotView v = cset.ViewAt(k);
            if (!v.present || !(v.lanePublished || v.valid))
                continue;
            if (v.seq < fromSeq && v.seq + keepHistory < fromSeq)
                continue;
            const ReadInfo ri = cset.Read(v.seq, true);
            const VpIndicator::Stamp curStamp = ind_ != nullptr ? ind_->StampOf(v.seq) : VpIndicator::Stamp();
            const bool oldBuildMoved = ind_ != nullptr && oldSt->builtStamp.era != 0u && oldSt->discontinuityMask != 0u
                && !SameDiscontinuityStamp(oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask)
                && !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask);
            if (ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ri.header->honoured.era != 0u && ind_ == nullptr)
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient
                    || !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, ri.header->honoured, curStamp, carryMask))))
                continue;
            tmp.clear();
            const PublishedRead pr = ReadPublishedBytes(cset, *oldSt->bufs[ci], v.seq, [&tmp](const uint8_t* p, size_t n) {
                tmp.assign(p, p + n);
            }, ind_, carryMask);
            if (pr != PublishedRead::Copied || tmp.size() != nBytes)
                continue;
            bool publishedInNew = false;
            bool ancestorsOk = true;
            if (v.seq >= fromSeq) {
                Header scratch;
                LaneInputs pins;
                ancestorsOk = nn.inputCount == 0
                    || newSt->table->LaneAncestors(nn.id, v.seq, scratch, pins, /*countWaits=*/false);
                if (ancestorsOk) {
                    LaneTicket t;
                    const ClaimResult cr = newSet.Claim(v.seq, Provenance::AheadLane, ~uint64_t(0), &t);
                    if (cr == ClaimResult::Claimed) {
                        if (newSet.Writable(t) && newSet.StartWriting(t)) {
                            Header& hdr = newSet.LaneHeader(t);
                            hdr.ancestors = scratch.ancestors;
                            hdr.ancestorCount = scratch.ancestorCount;
                            hdr.chainReduced = scratch.chainReduced;
                            hdr.reads = nn.reads;
                            hdr.honoured = curStamp;
                            hdr.costUs = 0;
                            std::copy_n(tmp.data(), nBytes, newSt->bufs[size_t(ni)]->Ring(size_t(t.slot)));
                            const bool wasRenderMade = cset.RenderMade(v.seq);
                            if (wasRenderMade)
                                newSet.MarkRenderMade(v.seq);
                            publishedInNew = newSet.Publish(t) == PublishResult::Published;
                            if (!publishedInNew && wasRenderMade)
                                newSet.ClearRenderMade(v.seq);
                        } else {
                            newSet.Unclaim(t);
                        }
                    } else if (cr == ClaimResult::Stale) {
                        publishedInNew = HasContent(newSet.StateOf(v.seq));
                    }
                    pins.Unpin();
                }
            }
            if (!publishedInNew && (v.seq < fromSeq || ancestorsOk || AncestorsAvailableForCarry(*newSt, nn, v.seq)))
                carried_->Put(cn.id, v.seq, std::make_shared<const std::vector<uint8_t>>(tmp), curStamp, carryMask);
        }

        // 2) Carry prev.carried_ entries for the SAME node before advancing to dependent nodes (e.g. P1 before P4).
        for (const auto& kv : entries) {
            if (kv.first.first != cn.id)
                continue;
            const uint64_t s = kv.first.second;
            const CarriedCpuEntry& ce = kv.second;
            if (!ce.bytes || ce.bytes->size() != nBytes || ce.honoured.ancient)
                continue;
            if (s < fromSeq && s + keepHistory < fromSeq)
                continue;
            if (SlotBlocksCarried(cset, s))
                continue;
            const ReadInfo curRi = cset.Read(s, true);
            if (curRi.header != nullptr && curRi.header->prov == Provenance::LiveFallback)
                continue;
            if (ce.honoured.era != 0u && ind_ == nullptr)
                continue;
            const VpIndicator::Stamp curStamp = ind_ != nullptr ? ind_->StampOf(s) : ce.honoured;
            const bool oldBuildMoved = ind_ != nullptr && oldSt->builtStamp.era != 0u && oldSt->discontinuityMask != 0u
                && !SameDiscontinuityStamp(oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask)
                && !VpIndicator::SameOrStartupFullOnly(ind_, s, oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask);
            const VpIndicator::CounterMask effMask = carryMask | ce.carryMask;
            if (oldBuildMoved
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient
                    || !VpIndicator::SameOrStartupFullOnly(ind_, s, ce.honoured, curStamp, effMask))))
                continue;
            if (HasContent(newSet.StateOf(s)))
                continue;
            bool publishedInNew = false;
            bool ancestorsOk = true;
            if (s >= fromSeq) {
                Header scratch;
                LaneInputs pins;
                ancestorsOk = nn.inputCount == 0
                    || newSt->table->LaneAncestors(nn.id, s, scratch, pins, /*countWaits=*/false);
                if (ancestorsOk) {
                    LaneTicket t;
                    const ClaimResult cr = newSet.Claim(s, Provenance::AheadLane, ~uint64_t(0), &t);
                    if (cr == ClaimResult::Claimed) {
                        if (newSet.Writable(t) && newSet.StartWriting(t)) {
                            Header& hdr = newSet.LaneHeader(t);
                            hdr.ancestors = scratch.ancestors;
                            hdr.ancestorCount = scratch.ancestorCount;
                            hdr.chainReduced = scratch.chainReduced;
                            hdr.reads = nn.reads;
                            hdr.honoured = curStamp;
                            hdr.costUs = 0;
                            std::copy_n(ce.bytes->data(), nBytes, newSt->bufs[size_t(ni)]->Ring(size_t(t.slot)));
                            const bool wasRenderMade = cset.RenderMade(s);
                            if (wasRenderMade)
                                newSet.MarkRenderMade(s);
                            publishedInNew = newSet.Publish(t) == PublishResult::Published;
                            if (!publishedInNew && wasRenderMade)
                                newSet.ClearRenderMade(s);
                        } else {
                            newSet.Unclaim(t);
                        }
                    } else if (cr == ClaimResult::Stale) {
                        publishedInNew = HasContent(newSet.StateOf(s));
                    }
                    pins.Unpin();
                }
            }
            if (!publishedInNew && (s < fromSeq || ancestorsOk || AncestorsAvailableForCarry(*newSt, nn, s))
                && !carried_->Find(cn.id, s, nBytes, ind_))
                carried_->Put(cn.id, s, ce.bytes, curStamp, effMask);
        }
    }
}

bool AnalysisLane::HasInFlightGpuJob() const
{
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st || !st->runner)
        return false;
    for (const Node& n : st->graph.nodes) {
        if (n.backend == Backend::GpuCompute && st->runner->HasActiveJob(n.id))
            return true;
    }
    return false;
}

std::vector<std::pair<ProductId, uint64_t>> AnalysisLane::TakePendingGpuCarry()
{
    std::vector<std::pair<ProductId, uint64_t>> out;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (st && !st->gpuCarried.empty())
        out.swap(st->gpuCarried);
    return out;
}

void AnalysisLane::InvalidateCarriedGpu(const std::vector<std::pair<ProductId, uint64_t>>& uncarried)
{
    if (uncarried.empty())
        return;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return;
    if (pendingState_ != st.get()) {
        failed_.clear();
        pendingState_ = st.get();
    }
    for (const auto& item : uncarried)
        MarkFailed(item.first, item.second);
}

bool AnalysisLane::CanCarryGpuNode(const Graph& oldG, const Graph& newG, ProductId id, unsigned depth) const
{
    if (depth > kMaxInputs)
        return false;
    const Node* cn = oldG.Find(id);
    const Node* nn = newG.Find(id);
    if (cn == nullptr || nn == nullptr)
        return false;
    if (cn->backend != Backend::GpuCompute || nn->backend != Backend::GpuCompute)
        return false;
    if (std::find(externalIds_.begin(), externalIds_.end(), id) != externalIds_.end())
        return false;
    if (id == kP11RegionBlockStats) {
        if ((!oldG.Has(kCodingEvidence) && newG.Has(kCodingEvidence))
            || (!(oldG.Has(kQualityPattern) || oldG.Has(kQualityPatternCausal))
                && (newG.Has(kQualityPattern) || newG.Has(kQualityPatternCausal))))
            return false;
    }
    if (cn->bufferBytes != nn->bufferBytes)
        return false;
    if (cn->orderedChain || nn->orderedChain || cn->heldState || nn->heldState
        || cn->singletonStore || nn->singletonStore || cn->lead != 0 || nn->lead != 0
        || cn->sealLag != 0 || nn->sealLag != 0 || cn->spanMask != 0 || nn->spanMask != 0)
        return false;
    if (cn->reads != nn->reads || cn->inputCount != nn->inputCount)
        return false;
    for (size_t i = 0; i < cn->inputCount; ++i) {
        if (cn->inputs[i].product != nn->inputs[i].product
            || cn->inputs[i].lag != 0 || nn->inputs[i].lag != 0
            || cn->inputs[i].lead != 0 || nn->inputs[i].lead != 0)
            return false;
        const Node* cIn = oldG.Find(cn->inputs[i].product);
        if (cIn == nullptr)
            return false;
        if (cIn->backend == Backend::RenderOnly && cIn->laneVisible) {
            const Node* nIn = newG.Find(nn->inputs[i].product);
            if (!nIn || nIn->backend != Backend::RenderOnly || !nIn->laneVisible || cIn->reads != nIn->reads)
                return false;
            continue;
        }
        const bool inOk = cIn->backend == Backend::Cpu
            ? CanCarryCpuNode(oldG, newG, cn->inputs[i].product, depth + 1u)
            : CanCarryGpuNode(oldG, newG, cn->inputs[i].product, depth + 1u);
        if (!inOk)
            return false;
    }
    return true;
}

namespace {

VpIndicator::CounterMask TransitiveReadsMask(const Graph& g, ProductId id, unsigned depth = 0)
{
    if (depth > kMaxInputs)
        return VpIndicator::kAllCounters;
    const Node* n = g.Find(id);
    if (n == nullptr || n->inputCount > kMaxInputs)
        return VpIndicator::kAllCounters;
    VpIndicator::CounterMask mask = n->reads;
    for (size_t i = 0; i < n->inputCount; ++i) {
        const Node* in = g.Find(n->inputs[i].product);
        if (in == nullptr) {
            mask |= VpIndicator::kAllCounters;
            continue;
        }
        // Zero-copy RenderOnly && laneVisible views (kP13SourceRing, kRebasedPlanes) carry no SlotSet
        // and are declared on P10/P11 only for stage > 0 owner fills; never pollute stage-0 lane GPU
        // products with their kContinuity / kRebase* / kSettingsRebase counters.
        if (in->backend == Backend::RenderOnly && in->laneVisible)
            continue;
        mask |= TransitiveReadsMask(g, in->id, depth + 1u);
    }
    return mask;
}

} // namespace

void AnalysisLane::CarryGpuFrom(const LaneState& oldSt, LaneState& newSt, uint64_t fromSeq)
{
    if (!oldSt.table || !newSt.table)
        return;
    if ((ind_ != nullptr && ind_->HandedOver()) || rebuildPending_)
        return;
    for (size_t ci = 0; ci < oldSt.table->Count(); ++ci) {
        const Node& cn = oldSt.table->NodeAt(ci);
        if (RegulatorDropped(cn.id))
            continue;
        if (dispatcher_ != nullptr && !dispatcher_->SupportsProduct(cn.id))
            continue;
        if (!CanCarryGpuNode(oldSt.graph, newSt.graph, cn.id))
            continue;
        if (!oldSt.plan.Laned(cn.id) || !newSt.plan.Laned(cn.id))
            continue;
        const int ni = newSt.IndexOf(cn.id);
        if (ni < 0)
            continue;
        const Node& nn = newSt.table->NodeAt(size_t(ni));
        SlotSet& newSet = newSt.table->At(size_t(ni));
        // CarryGpuFrom publishes directly into newSt.table (never CarriedCpuCache) after verifying
        // LaneAncestors in topological order. Validate the transitive union of cn and its ancestors'
        // reads masks so products like P12 (whose input P11 reads kSettingsMotion) still carry cleanly
        // across unrelated rebuilds while rejecting whenever any ancestor's counter moved.
        const VpIndicator::CounterMask effectiveReads = TransitiveReadsMask(oldSt.graph, cn.id);
        const VpIndicator::CounterMask carryMask = effectiveReads & ~VpIndicator::Bit(VpIndicator::kGraph);
        const SlotSet& cset = oldSt.table->At(ci);
        for (uint16_t k = 0; k < cset.Ring(); ++k) {
            const VpAncestry::SlotView v = cset.ViewAt(k);
            if (!v.present || !(v.lanePublished || v.valid) || v.seq < fromSeq
                || (pendingState_ == &oldSt && IsFailed(cn.id, v.seq)))
                continue;
            const ReadInfo ri = cset.Read(v.seq, true);
            const VpIndicator::Stamp curStamp = ind_ != nullptr ? ind_->StampOf(v.seq) : VpIndicator::Stamp();
            const bool oldBuildMoved = ind_ != nullptr && oldSt.builtStamp.era != 0u && oldSt.discontinuityMask != 0u
                && !SameDiscontinuityStamp(oldSt.builtStamp, curStamp, effectiveReads & oldSt.discontinuityMask)
                && !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, oldSt.builtStamp, curStamp, effectiveReads & oldSt.discontinuityMask);
            if (ri.kind != ReadInfo::Ring || ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient
                    || !VpIndicator::SameOrStartupFullOnly(ind_, v.seq, ri.header->honoured, curStamp, carryMask))))
                continue;
            Header scratch;
            LaneInputs pins;
            const bool ancestorsOk = nn.inputCount == 0
                || newSt.table->LaneAncestors(nn.id, v.seq, scratch, pins, /*countWaits=*/false);
            if (ancestorsOk) {
                LaneTicket t;
                const ClaimResult cr = newSet.Claim(v.seq, Provenance::AheadLane, ~uint64_t(0), &t);
                if (cr == ClaimResult::Claimed) {
                    if (newSet.Writable(t) && newSet.StartWriting(t)) {
                        Header& hdr = newSet.LaneHeader(t);
                        hdr.ancestors = scratch.ancestors;
                        hdr.ancestorCount = scratch.ancestorCount;
                        hdr.chainReduced = scratch.chainReduced;
                        hdr.reads = nn.reads;
                        hdr.honoured = curStamp;
                        hdr.costUs = 0;
                        if (newSet.Publish(t) == PublishResult::Published)
                            newSt.gpuCarried.emplace_back(cn.id, v.seq);
                    } else {
                        newSet.Unclaim(t);
                    }
                }
                pins.Unpin();
            }
        }
    }
}

bool AnalysisLane::CopyCarriedCpu(ProductId id, uint64_t seq, uint8_t* dst, size_t n)
{
    return carried_ && carried_->CopyTo(id, seq, dst, n, ind_);
}

void AnalysisLane::PruneCarriedCpu(uint64_t sealedSeq, const LaneState& st)
{
    if (!carried_ || !st.table)
        return;
    carried_->Prune(sealedSeq, [&st](ProductId id) -> uint64_t {
        const int idx = st.IndexOf(id);
        if (idx < 0)
            return 0u;
        return (std::max)(uint64_t(st.table->NodeAt(size_t(idx)).history) + uint64_t(st.graph.maxSealLag), uint64_t(1u));
    });
}

void AnalysisLane::NotifyNewest(LaneState& st)
{
    uint64_t n = 0;
    if (st.ring->Newest(&n))
        st.runner->OnSourceFrame(n);
}

bool AnalysisLane::NeedsDiscontinuityRebuild(uint64_t seq) const
{
    const LaneState* st = renderState_.get();
    if (st == nullptr || ind_ == nullptr)
        return false;
    if (ind_->HandedOver() || st->indicator != ind_)
        return true;
    if (st->discontinuityMask == 0u || st->builtStamp.era == 0u)
        return false;
    const VpIndicator::Stamp cur = ind_->StampOf(seq);
    if (ind_->HandedOver())
        return true;
    return !SameDiscontinuityStamp(st->builtStamp, cur, st->discontinuityMask);
}

std::shared_ptr<LaneState> AnalysisLane::BuildState(const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                                                    const GraphSettings& gs, const CardProfile& card, const TierInput& tier,
                                                    uint64_t fromSeq, uint64_t workerSkipBefore,
                                                    const VpIndicator::Stamp& builtStamp)
{
    (void)consumers;
    std::shared_ptr<LaneState> st = std::make_shared<LaneState>();
    st->graph = owner_.Current();
    st->builtStamp = builtStamp;
    // Topology/plane/settings rebuild mask only: a pure kFull / Seek leaves graph topology unchanged
    // and is handled in-place by stamp/span invalidation and OnSealed's ConservativeFloor without
    // tearing down LaneState or wiping Regulator telemetry.
    st->discontinuityMask = VpIndicator::Bit(VpIndicator::kSettingsAnalysis)
                            | VpIndicator::Bit(VpIndicator::kSettingsMotion)
                            | VpIndicator::Bit(VpIndicator::kSettingsRebase)
                            | VpIndicator::Bit(VpIndicator::kSettingsOutput);
    if (st->graph.hasRebasedPlane)
        st->discontinuityMask |= VpIndicator::Bit(VpIndicator::kRebaseH) | VpIndicator::Bit(VpIndicator::kRebaseV);
    st->firstSeq = fromSeq;
    st->nextExpectedRetire = fromSeq;
    st->generation = stateGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1u;
    st->ring.reset(new LaneSourceRing((std::max)(size_t(st->graph.framesInFlight), size_t(4u))));
    st->table.reset(new SlotTable(st->graph));
    st->table->SeedFrom(fromSeq);
    assert(st->table->Valid());
    {
        const VpIndicator::Indicator* ind = ind_;   // the K1 seal of lead ancestors needs the stamp of frame N+k
        st->table->SetStampSource([ind](uint64_t q) { return ind->StampOf(q); });
        st->table->SetIndicator(ind);
    }
    ProductId maxId = 0;
    for (const Node& n : st->graph.nodes)
        maxId = (std::max)(maxId, n.id);
    st->indexOfId.assign(st->graph.nodes.empty() ? size_t(0) : size_t(maxId) + 1u, -1);
    for (size_t i = 0; i < st->graph.nodes.size(); ++i) {
        const Node& n = st->graph.nodes[i];
        st->indexOfId[n.id] = int(i);
        st->bufs.emplace_back(n.backend == Backend::Cpu ? new CpuBuffers(n) : nullptr);
        LaneNodeInfo info;
        const ProductDecl& d = reg.Get(n.id);
        info.sourceFrame = d.sourceFrame;
        info.identical = d.variants == Variants::Identical;
        info.name = d.name != nullptr ? d.name : "";
        st->info.push_back(info);
    }
    st->lateSeen.assign(st->graph.nodes.size(), 0u);
    st->missSeen.assign(st->graph.nodes.size(), 0u);

    st->plan = governor_.Update(reg, st->graph, card, tier);
    // The graph was built with the trial probe's history caps (Configure); the real plan must grant the same: a cheap
    // equality check (the caps are short, sorted by id) so the rings and the memory plan cannot silently disagree.
    if (st->plan.historyCaps != gs.historyCaps)
        st->capsMismatch = "the history grant changed between the trial plan and the real plan (graph sized for another grant)";
    ApplyLaneGrants(st->plan, *st->table);

    st->indHold = indHandle_;
    st->indicator = ind_;
    st->runner.reset(new LaneRunner(*st->table, ind_, nowUs_));
    LaneState* sp = st.get();
    st->runner->SetBuffers(
        [sp](ProductId p, int slot) -> uint8_t* {
            const int i = sp->IndexOf(p);
            return i >= 0 && sp->bufs[size_t(i)] ? sp->bufs[size_t(i)]->Ring(size_t(slot)) : nullptr;
        },
        [sp](ProductId p, uint64_t seq, int live) -> const uint8_t* {
            const int i = sp->IndexOf(p);
            if (i < 0 || !sp->bufs[size_t(i)])
                return nullptr;
            return live >= 0 ? sp->bufs[size_t(i)]->Live(size_t(live))
                             : sp->bufs[size_t(i)]->Ring(size_t(sp->table->At(size_t(i)).SlotOf(seq)));
        },
        [sp](ProductId p) -> size_t {
            const int i = sp->IndexOf(p);
            return i >= 0 ? size_t(sp->graph.nodes[size_t(i)].bufferBytes) : size_t(0);
        });
    st->runner->SetSources([sp](uint64_t seq, SourceFrameView* out) { return sp->ring->Find(seq, out); });
    st->runner->SetReleaseCompleted([this](ProductId id) -> uint64_t {
        return releaseCompleted_ ? releaseCompleted_(id) : ~uint64_t(0);
    });
    st->runner->SetWorkerReusedSink([this](ProductId id) {
        if (workerReusedSink_)
            workerReusedSink_(id);
    });
    if (waitSlotSink_) {
        const LaneRunner::WaitSlotSink sink = waitSlotSink_;
        st->runner->SetWaitSlotSink(sink);
    }
    if (publishedSink_) {
        const LaneRunner::PublishedSink sink = publishedSink_;
        st->runner->SetPublishedSink(sink);
    }
    st->runner->SetSinkExceptionHandler([this](ProductId id, uint64_t seq, const char* what) {
        NotePublishedSinkException(id, seq, what);
    });
    const std::shared_ptr<CarriedCpuCache> carried = carried_;
    st->runner->SetAdopt([sp, carried, this](ProductId id, uint64_t seq, uint8_t* dst, size_t n) {
        const VpIndicator::Indicator* ind = sp->indHold ? sp->indHold.get() : sp->indicator;
        if (ind != nullptr && ind->HandedOver())
            return false;
        if (workerAdopt_ && workerAdopt_(id, seq, dst, n))
            return true;
        return carried && carried->CopyTo(id, seq, dst, n, ind);
    });
    st->runner->SetCarriedAdopt([sp, carried](ProductId id, uint64_t seq, uint8_t* dst, size_t n) {
        const VpIndicator::Indicator* ind = sp->indHold ? sp->indHold.get() : sp->indicator;
        if (!carried || (ind != nullptr && ind->HandedOver()))
            return false;
        return carried->CopyTo(id, seq, dst, n, ind);
    });
    st->runner->SetCarriedAdoptedSink([this](ProductId id) {
        if (workerAdoptedSink_)
            workerAdoptedSink_(id);
    });
    for (ILaneProducer* p : producers_)
        st->runner->Register(p);
    for (size_t i = 0; i < st->graph.nodes.size(); ++i) {
        const Node& n = st->graph.nodes[i];
        st->runner->SetReadsSource(n.id, st->info[i].sourceFrame);
        // A product without a producer has no lane: in-render-only, never counted missing.
        const bool laned = st->plan.Laned(n.id) && (n.backend == Backend::RenderOnly || st->runner->HasProducer(n.id));
        st->runner->SetLaned(n.id, laned);
        st->table->At(i).SetLaneGranted(laned);
    }
    st->runner->SetAsyncCpuWorkers(workersRunning_.load(std::memory_order_acquire) != 0);
    st->runner->SetSkipBefore(workerSkipBefore != 0 ? workerSkipBefore : fromSeq);
    if (deferAheadOnDiscontinuity_)
        st->runner->SetDiscontinuityGuard(st->builtStamp, st->discontinuityMask);

    // Worker order: tier, then topological, per backend.
    const Tier tiers[3] = { Tier::T0, Tier::T1, Tier::T2 };
    for (Tier t : tiers)
        for (const Node& n : st->graph.nodes)
            if (n.tier == t && n.backend != Backend::RenderOnly)
                st->workerOrder[size_t(n.backend)].push_back(n.id);

    // The render-thread gap works: lane GPU-compute products.
    st->gap.SetChunkCapUs(ChunkCapUs());
    for (size_t i = 0; i < st->graph.nodes.size(); ++i) {
        const Node& n = st->graph.nodes[i];
        if (n.backend != Backend::GpuCompute)
            continue;
        const double heavy = RenderMsOf(reg.Get(n.id), st->graph, card, tier.measured);
        st->gapWorks.emplace_back(new LaneComputeGapWork(st->runner.get(), n.id, n.tier, heavy, nowUs_));
        st->gap.Add(st->gapWorks.back().get());
    }
    return st;
}

void AnalysisLane::ConfigureRegulatorFor(const LaneState& st, const Registry& reg, const std::vector<ConsumerDecl>& consumers,
                                         const GraphSettings& gs, const CardProfile& card, const TierInput& tier)
{
    const size_t n = st.graph.nodes.size();
    std::vector<std::vector<bool>> directReduced(n);   // per node: each direct consumer's hasReducedMode
    std::vector<std::vector<size_t>> dependents(n);
    for (const ConsumerDecl& c : consumers)
        for (size_t k = 0; k < c.count && k < kMaxConsumes; ++k) {
            const int i = st.IndexOf(Resolve(reg, c.consumes[k].product, gs.ofaPresent));
            if (i >= 0)
                directReduced[size_t(i)].push_back(c.hasReducedMode);
        }
    for (size_t m = 0; m < n; ++m)
        for (size_t k = 0; k < st.graph.nodes[m].inputCount; ++k) {
            const int i = st.IndexOf(st.graph.nodes[m].inputs[k].product);
            if (i >= 0)
                dependents[size_t(i)].push_back(m);
        }
    // reducedMode: every direct consumer and every dependent product may run reduced (greatest fixpoint).
    std::vector<char> reduced(n, 1);
    for (size_t pass = 0; pass <= n; ++pass) {
        bool changed = false;
        for (size_t i = 0; i < n; ++i) {
            bool r = !directReduced[i].empty() || !dependents[i].empty();
            for (bool b : directReduced[i])
                r = r && b;
            for (size_t d : dependents[i])
                r = r && reduced[d] != 0;
            if ((r ? 1 : 0) != reduced[i]) {
                reduced[i] = r ? 1 : 0;
                changed = true;
            }
        }
        if (!changed)
            break;
    }
    regProducts_.clear();
    for (size_t i = 0; i < n; ++i) {
        const Node& nd = st.graph.nodes[i];
        if (nd.backend == Backend::RenderOnly || !st.runner->HasProducer(nd.id))
            continue;   // no lane to shed: an in-render-only product is never the regulator's to drop
        RegProduct p;
        p.id = nd.id;
        p.tier = nd.tier;
        p.identical = st.info[i].identical;
        p.reducedMode = reduced[i] != 0;
        p.inRenderMs = RenderMsOf(reg.Get(nd.id), st.graph, card, tier.measured);
        regProducts_.push_back(p);
    }
    ConfigureRegulator();
}

void AnalysisLane::ConfigureRegulator()
{
    regulator_.Configure(regProducts_, periodMs_, det_);
    ledgerCursor_ = 0;
}

void AnalysisLane::DrainRegulatorLedger()
{
    const uint64_t total = regulator_.TraceTotal();
    if (total == ledgerCursor_)
        return;
    if (total < ledgerCursor_)
        ledgerCursor_ = 0;   // the regulator was configured again
    RegTrace buf[Regulator::kTraceCapacity];
    uint64_t lost = 0;
    const size_t n = regulator_.TracesSince(ledgerCursor_, buf, Regulator::kTraceCapacity, lost);
    if (lost > 0)
        DebugLog::Log("Regulator ledger: %llu actions not logged (ring overflow)", (unsigned long long)lost);
    for (size_t i = 0; i < n; ++i)
        DebugLog::Log("%s", RegLedgerLine(buf[i]).c_str());
    ledgerCursor_ = total;
}

bool AnalysisLane::SameGrant(const UserGrant& x, const UserGrant& y)
{
    return x.id == y.id && x.level == y.level && x.bytes == y.bytes && x.shed == y.shed;
}

bool AnalysisLane::SameLaneDecisions(const TierPlan& a, const TierPlan& b)
{
    if (a.entries.size() != b.entries.size() || a.historyCaps != b.historyCaps || a.t0OverBudget != b.t0OverBudget
        || a.liveOverBudget != b.liveOverBudget)
        return false;
    for (size_t i = 0; i < a.entries.size(); ++i) {
        const TierEntry& x = a.entries[i];
        const TierEntry& y = b.entries[i];
        if (x.id != y.id || x.grant != y.grant || x.tier != y.tier || x.historyGranted != y.historyGranted)
            return false;
    }
    std::vector<const UserGrant*> pa, pb;
    for (const UserGrant& g : a.governor.grants)
        if (g.id >= kUserProductBase)
            pa.push_back(&g);
    for (const UserGrant& g : b.governor.grants)
        if (g.id >= kUserProductBase)
            pb.push_back(&g);
    if (pa.size() != pb.size())
        return false;
    for (size_t i = 0; i < pa.size(); ++i)
        if (!SameGrant(*pa[i], *pb[i]))
            return false;
    return true;
}

bool AnalysisLane::SameUserGrants(const GovernorPlan& a, const GovernorPlan& b)
{
    if (a.grants.size() != b.grants.size())
        return false;
    for (size_t i = 0; i < a.grants.size(); ++i)
        if (!SameGrant(a.grants[i], b.grants[i]))
            return false;
    return true;
}

bool AnalysisLane::IsOptionalFill(ProductId id) const
{
    for (ProductId f : optionalFillIds_)
        if (f == id)
            return true;
    return false;
}

void AnalysisLane::ApplyRegulator(LaneState& st)
{
    const bool fillsAllowed = optionalFillsAllowed_.load(std::memory_order_acquire);
    for (size_t i = 0; i < st.graph.nodes.size(); ++i) {
        const Node& n = st.graph.nodes[i];
        if (n.backend == Backend::RenderOnly)
            continue;
        const ProductState ps = regulator_.StateOf(n.id);
        const bool shedOptional = !fillsAllowed && IsOptionalFill(n.id);
        if (ps == ProductState::Dropped || shedOptional) {
            if (carried_)
                carried_->EraseProduct(n.id);
            EraseSameSeqCpu(n.id);
        }
        const bool laned = !shedOptional && st.plan.Laned(n.id) && st.runner->HasProducer(n.id)
                           && (ps == ProductState::Laned || ps == ProductState::ForcedLive);
        st.runner->SetLaned(n.id, laned);
        st.table->At(i).SetLaneGranted(laned);
    }
}

bool AnalysisLane::RunCpuLive(const LaneState& st, const Node& n, uint64_t seq, uint32_t missing, uint8_t* dst, size_t bytes,
                              const InputResolver& inputOf, bool allowPublishedInputs) const
{
    const auto it = cpuLive_.find(n.id);
    if (it == cpuLive_.end())
        return false;
    struct PinnedInput {
        SlotSet* set = nullptr;
        uint64_t seq = 0;
        int live = -1;
    };
    struct PinnedInputsGuard {
        std::array<PinnedInput, kMaxInputs> items{};
        size_t count = 0;
        ~PinnedInputsGuard()
        {
            for (size_t i = 0; i < count; ++i)
                if (items[i].set)
                    items[i].set->Unpin(items[i].seq, items[i].live);
        }
    } pins;

    std::array<const uint8_t*, kMaxInputs> in{};
    for (size_t k = 0; k < n.inputCount && k < in.size(); ++k) {
        if (((missing >> k) & 1u) != 0)
            continue;
        const int j = st.IndexOf(n.inputs[k].product);
        uint64_t aseq = 0;
        if (j < 0 || !st.bufs[size_t(j)] || !InputSeq(n.inputs[k], seq, &aseq))
            continue;
        SlotSet& set = st.table->At(size_t(j));
        const bool allowPub = n.inputs[k].lead > 0 || allowPublishedInputs;   // a lead reads the published result; so does an AHEAD run (allowPublishedInputs): its lag-0 input is Published, not yet Sealed (GEM SK-LANE-AHEAD)
        AncestorRef ref{};
        int liveIdx = -1;
        if (set.PinRef(aseq, &ref, &liveIdx, !allowPub)) {
            pins.items[pins.count++] = PinnedInput{ &set, aseq, liveIdx };
            in[k] = liveIdx >= 0 ? st.bufs[size_t(j)]->Live(size_t(liveIdx))
                                 : st.bufs[size_t(j)]->Ring(size_t(ref.slotIndex));
        } else if (inputOf) {
            in[k] = inputOf(n.inputs[k].product, aseq, st.bufs[size_t(j)]->Bytes());
        }
    }
    SourceFrameView view;
    // Always pin keepAlive via Find() so a concurrent Store() overwrite or Drop() cannot free
    // the source luma plane while a live CPU compute (e.g. HalfLumaRows) reads it.
    const bool haveView = st.ring->Find(seq, &view);
    return it->second(n, haveView ? &view : nullptr, in, dst, bytes);
}

bool AnalysisLane::LiveFillOf(LaneState& st, const Node& n, uint64_t seq, int live, Header& hdr, uint32_t missing)
{
    const int idx = st.IndexOf(n.id);
    if (idx < 0)
        return false;
    bool isExternal = false;
    for (ProductId e : externalIds_)
        if (e == n.id) {
            isExternal = true;
            break;
        }
    const uint64_t t0 = nowUs_ ? nowUs_() : 0u;
    bool ok = false;
    if (isExternal) {
        // X2: external products may provide a seal-time live fill (e.g. P8 from a sealed P7); null / declined stays visibly declined.
        if (externalLiveFill_)
            ok = externalLiveFill_(n, seq, live, hdr, missing);
        if (!ok) {
            ++externalDeclined_;   // published outside the lane or not at all: never a GPU / CPU fill of the lane's
            return false;
        }
    } else if (n.backend == Backend::Cpu) {
        if (cpuLive_.find(n.id) == cpuLive_.end() || !st.bufs[size_t(idx)])
            return false;
        uint8_t* dst = st.bufs[size_t(idx)]->Live(size_t(live));
        const size_t bytes = st.bufs[size_t(idx)]->Bytes();
        const SealReason sealReason = st.table->CurrentSealReason();
        const bool mayReusePreSeal = (missing == 0)
            && (sealReason == SealReason::LaneMissing
                || sealReason == SealReason::LaneLate
                || sealReason == SealReason::InRenderOnly);
        if (!mayReusePreSeal && carried_)
            carried_->Erase(n.id, seq);
        const bool indValid = ind_ == nullptr || (!ind_->HandedOver() && st.indicator == ind_);
        const VpIndicator::CounterMask carryMask = n.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
        const bool shedOptional = !optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(n.id);
        // B1: an Acquire reader published it already (the same law, all inputs): check publishedLookup_ / carried_
        // FIRST so published-table reuse is always attributed to sealReusedPublished_. Fall back to the leaf-locked
        // same-(id, seq, stateGen, stamp) cache only when pre-seal reuse is unavailable (e.g., across discMoved /
        // rebuildPending_ on the same LaneState generation), counted separately in sealReusedSameSeq_.
        if (mayReusePreSeal && indValid && !rebuildPending_
            && ((publishedLookup_ && publishedLookup_(n.id, seq, dst, bytes))
                || (!RegulatorDropped(n.id) && CopyCarriedCpu(n.id, seq, dst, bytes)))) {
            ++sealReusedPublished_;
            ok = true;
        } else if (missing == 0 && indValid && !hdr.honoured.ancient && !RegulatorDropped(n.id) && !shedOptional
            && FindSameSeqCpu(n.id, seq, st.generation, hdr.honoured, dst, bytes)) {
            ++sealReusedSameSeq_;
            ok = true;
        } else {
            const ::ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(n.id));
            ok = RunCpuLive(st, n, seq, missing, dst, bytes, InputResolver());
            if (ok) {
                if (mayReusePreSeal && indValid && !rebuildPending_ && sealComputedSink_)
                    sealComputedSink_(n.id);
                VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(n.id))).c_str(), seq, ::ComputeOnce::Variant(0));   // compute-once: the seal live compute (recorded only when computed)
                const bool afterIndValid = ind_ == nullptr
                    || (!ind_->HandedOver() && st.indicator == ind_
                        && VpIndicator::SameFor(hdr.honoured, ind_->StampOf(seq), carryMask));
                const bool shedOptionalAfter = !optionalFillsAllowed_.load(std::memory_order_acquire) && IsOptionalFill(n.id);
                std::shared_ptr<const std::vector<uint8_t>> liveBytes;
                if (missing == 0 && indValid && afterIndValid && !hdr.honoured.ancient && !RegulatorDropped(n.id) && !shedOptionalAfter) {
                    liveBytes = std::make_shared<const std::vector<uint8_t>>(dst, dst + bytes);
                    PutSameSeqCpu(n.id, seq, st.generation, hdr.honoured, carryMask, liveBytes);
                }
                // Bug 4A (A2 hidden U3 copy fix): retain live-filled CPU bytes in carried_ so off-thread readers
                // (e.g. MotionAhead::Producer across a backlog flush after the 2-slot Live pool recycles) hit CarriedCpu
                // instead of missing into a private U3 recompute.
                const bool discMoved = ind_ != nullptr && st.discontinuityMask != 0u && st.builtStamp.era != 0u
                    && !SameDiscontinuityStamp(st.builtStamp, hdr.honoured, n.reads & st.discontinuityMask);
                if (missing == 0 && !discMoved && carried_ && CanCachePreSealCpuNode(st, n) && !RegulatorDropped(n.id)
                    && !hdr.honoured.ancient && indValid && afterIndValid && !rebuildPending_) {
                    carried_->Put(n.id, seq, liveBytes ? liveBytes : std::make_shared<const std::vector<uint8_t>>(dst, dst + bytes),
                                  hdr.honoured, carryMask);
                }
            }
            if (ok && missing != 0) {
                ++sealComputedReduced_;
                if (sealReducedSink_)
                    sealReducedSink_(n.id);
            }
        }
    } else if (liveFill_) {
        ok = liveFill_(n, seq, live, hdr, missing);
    } else if (dispatcher_ != nullptr && n.backend == Backend::GpuCompute && dispatcher_->SupportsProduct(n.id)) {
        if (gpuLiveDeferred_) {
            // 70b G0: reserve only; RunDeferredLive records it at Entrance (no GPU work before the render lock).
            LivePending e;
            e.id = n.id;
            e.seq = seq;
            e.live = live;
            e.hdr = hdr;
            e.missing = missing;
            livePending_.push_back(e);
            ok = true;
        } else {
            ok = dispatcher_->DispatchLive(n, seq, live, hdr, missing);
        }
    }
    if (ok && nowUs_) {
        const uint64_t t1 = nowUs_();
        const uint64_t dt = t1 > t0 ? t1 - t0 : 0u;
        if (hdr.costUs == 0)
            hdr.costUs = dt > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(dt);
    }
    return ok;
}

void AnalysisLane::MarkFailed(ProductId id, uint64_t seq)
{
    if (IsFailed(id, seq))
        return;
    if (failed_.size() >= kFailedKept)
        failed_.erase(failed_.begin());
    failed_.push_back(std::make_pair(id, seq));
}

bool AnalysisLane::IsFailed(ProductId id, uint64_t seq) const
{
    for (const std::pair<ProductId, uint64_t>& f : failed_)
        if (f.first == id && f.second == seq)
            return true;
    return false;
}

void AnalysisLane::RebuildOnRebind(uint64_t seq)
{
    rebuildPending_ = false;
    if (!cfg_)
        return;
    const SavedConfig c = *cfg_;
    const uint64_t skipBefore = workersRunning_.load(std::memory_order_acquire) != 0 ? (seq + 1u) : seq;
    const uint32_t reasons = Configure(settings_, c.reg, c.consumers, c.gs, c.card, c.tier, seq, c.hostDet, skipBefore);
    if (reasons != 0u)
        ++rebindRebuilds_;
    // SK-10: no storm re-application here. Configure (above) already re-derives the regulator for the new graph and floors it at T0
    // again for a storm hold in force (its own stormEdgePending_ / ApplyStorm block), so a second application in the same frame
    // traced the ConservativeFloor twice. When Configure kept the graph (nothing to rebuild) the regulator is unchanged and the
    // hold from OnSealed still stands.
}

void AnalysisLane::ApplyStorm()
{
    if (!stormHold_)
        return;
    if (regulatorSheddingEnabled_.load(std::memory_order_acquire) &&
        (stormEdgePending_ || regulator_.LaneLevel() > regulator_.T0StepCount())) {
        stormEdgePending_ = false;
        regulator_.OnIndicatorChange(VpIndicator::Bit(VpIndicator::kFull));
    }
}

