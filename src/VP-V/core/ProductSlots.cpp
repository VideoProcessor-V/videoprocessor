// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line non-template bodies of VpSkeleton::SlotSet, VramGovernor planners, and MakeMotionMatcherVramUser.
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>

#include <cmath>
#include <deque>

namespace VpSkeleton {

void SlotSet::SeedFrom(uint64_t fromSeq)
{
    if (fromSeq == 0 || fromSeq > kSlotSeqMask - ring_)
        return;
    for (uint16_t k = 0; k < ring_; ++k) {
        const uint64_t first = fromSeq + uint64_t(k);
        SlotWord w;
        w.seq = first;   // = biased(first - ring): frame `first` is this slot's first claimable frame
        slots_[SlotOf(first)].word.store(Pack(w), std::memory_order_relaxed);
    }
}

void SlotTable::SeedFrom(uint64_t fromSeq)
{
    if (fromSeq == 0)
        return;
    for (SlotSet* s : sets_)
        s->SeedFrom(fromSeq);
}

ClaimResult SlotSet::Claim(uint64_t seq, Provenance prov, uint64_t completedRelease, LaneTicket* out)
{
    if (seq > kSlotSeqMask - ring_)
        return ClaimResult::OutOfRange;
    const uint16_t idx = SlotOf(seq);
    Slot& s = slots_[idx];
    const uint64_t mine = Biased(seq);
    const uint64_t prev = mine - ring_;
    uint64_t raw = s.word.load(std::memory_order_acquire);
    const SlotWord w = Unpack(raw);
    if (w.seq >= mine)
        return ClaimResult::Stale;
    if (w.seq < prev)
        return ClaimResult::TooEarly;
    if (w.state == SlotState::Released) {
        if (s.releaseValue.load(std::memory_order_acquire) > completedRelease)
            return ClaimResult::ReleasePending;
    } else if (w.state != SlotState::Empty) {
        return ClaimResult::TooEarly;
    }
    SlotWord next;
    next.seq = mine;
    next.gen = uint16_t(w.gen + 1u);
    next.state = SlotState::Claimed;
    next.prov = prov;
    // seq_cst: pairs with PinRef's fetch_add + load (Dekker) so a pinned reader is seen.
    if (!s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_seq_cst, std::memory_order_acquire)) {
        const SlotWord now = Unpack(raw);
        return now.seq >= mine ? ClaimResult::Stale : ClaimResult::TooEarly;
    }
    counters_.claims.fetch_add(1, std::memory_order_relaxed);
    if (out) {
        out->seq = seq;
        out->slot = idx;
        out->gen = next.gen;
        out->prov = prov;
        out->valid = true;
        out->priorState = w.state;
        out->priorSeq = w.seq;
    }
    return ClaimResult::Claimed;
}

bool SlotSet::StartWriting(const LaneTicket& t)
{
    if (!t.valid)
        return false;
    Slot& s = slots_[t.slot];
    SlotWord expect;
    expect.seq = Biased(t.seq);
    expect.gen = t.gen;
    expect.state = SlotState::Claimed;
    expect.prov = t.prov;
    SlotWord next = expect;
    next.state = SlotState::Writing;
    uint64_t raw = Pack(expect);
    return s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel, std::memory_order_acquire);
}

bool SlotSet::Unclaim(LaneTicket& t)
{
    if (!t.valid)
        return false;
    Slot& s = slots_[t.slot];
    SlotWord expect;
    expect.seq = Biased(t.seq);
    expect.gen = t.gen;
    expect.state = SlotState::Claimed;
    expect.prov = t.prov;
    SlotWord next;
    next.seq = t.priorSeq;
    next.gen = uint16_t(t.gen + 1u);
    next.state = t.priorState;
    next.prov = Provenance::None;
    uint64_t raw = Pack(expect);
    if (s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel, std::memory_order_acquire)) {
        t.valid = false;
        return true;
    }
    Ack(t);
    return false;
}

PublishResult SlotSet::Publish(LaneTicket& t, uint64_t producerSignal, uint64_t producerCompleted)
{
    if (!t.valid)
        return PublishResult::BadTicket;
    if (producerCompleted < producerSignal)
        return PublishResult::NotComplete;
    Slot& s = slots_[t.slot];
    uint64_t raw = s.word.load(std::memory_order_acquire);
    const SlotWord w = Unpack(raw);
    if (w.seq != Biased(t.seq) || w.gen != t.gen
        || (w.state != SlotState::Writing && w.state != SlotState::Claimed)) {
        // Rejected (or a stale/copied ticket): never touch the header of the slot's current
        // tenant. The render only reads laneHdr in Published/Sealed, which this ticket cannot be.
        counters_.lateDiscards.fetch_add(1, std::memory_order_relaxed);
        Ack(t);
        return PublishResult::Late;
    }
    const uint32_t cgen = NewCgen(s);
    s.laneHdr.seq = t.seq;
    s.laneHdr.prov = t.prov;
    s.laneHdr.cgen = cgen;
    s.laneStampPub.era.store(s.laneHdr.honoured.era, std::memory_order_relaxed);
    s.laneStampPub.ancient.store(s.laneHdr.honoured.ancient ? uint8_t(1) : uint8_t(0), std::memory_order_relaxed);
    s.laneStampPub.reads.store(s.laneHdr.reads, std::memory_order_relaxed);
    for (size_t i = 0; i < size_t(VpIndicator::kCounterCount); ++i)
        s.laneStampPub.v[i].store(s.laneHdr.honoured.v[i], std::memory_order_relaxed);
    s.laneCgen.store(cgen, std::memory_order_release);
    s.producerValue.store(producerSignal, std::memory_order_relaxed);
    SlotWord expect = w;
    SlotWord next = expect;
    next.state = SlotState::Published;
    raw = Pack(expect);
    if (s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel, std::memory_order_acquire)) {
        counters_.published.fetch_add(1, std::memory_order_relaxed);
        t.valid = false;
        return PublishResult::Published;
    }
    counters_.lateDiscards.fetch_add(1, std::memory_order_relaxed);
    Ack(t);
    return PublishResult::Late;
}

bool SlotSet::Abandon(LaneTicket& t, uint64_t producerSignal, uint64_t producerCompleted)
{
    if (!t.valid)
        return true;
    if (producerCompleted < producerSignal)
        return false;
    counters_.abandoned.fetch_add(1, std::memory_order_relaxed);
    Ack(t);
    return true;
}

bool SlotSet::PinRef(uint64_t seq, AncestorRef* out, int* liveIndex, bool renderValidOnly)
{
    if (seq > kSlotSeqMask - ring_)
        return false;
    const uint16_t idx = SlotOf(seq);
    Slot& s = slots_[idx];
    for (int attempt = 0; attempt < 4; ++attempt) {
        // seq_cst pin + load: pairs with the seq_cst claim CAS (Writable) and the seq_cst release
        // CAS + pin load in BeginLive (Dekker): either the writer sees the pin or we see its word.
        s.pins.fetch_add(1, std::memory_order_seq_cst);
        const uint64_t raw = s.word.load(std::memory_order_seq_cst);
        const SlotWord w = Unpack(raw);
        if (w.seq != Biased(seq) || !HasContent(w.state) || (renderValidOnly && !ValidForRender(w.state))) {
            s.pins.fetch_sub(1, std::memory_order_release);
            return false;
        }
        const bool lane = UsesLaneHeader(w.state);
        const uint32_t cgen = lane ? s.laneCgen.load(std::memory_order_relaxed)
                                   : s.liveCgen.load(std::memory_order_relaxed);
        const int live = lane ? -1 : int(s.liveIndexPub.load(std::memory_order_relaxed));
        if (live >= 0)
            livePins_[size_t(live)].fetch_add(1, std::memory_order_seq_cst);
        if (s.word.load(std::memory_order_seq_cst) != raw) {
            // Changed under us (Published -> Sealed keeps the content; try again).
            if (live >= 0)
                livePins_[size_t(live)].fetch_sub(1, std::memory_order_release);
            s.pins.fetch_sub(1, std::memory_order_release);
            continue;
        }
        if (out) {
            out->productId = product_;
            out->slotIndex = idx;
            out->seq = seq;
            out->cgen = cgen;
            out->prov = w.prov;
        }
        if (liveIndex)
            *liveIndex = live;
        return true;
    }
    counters_.pinGiveUps.fetch_add(1, std::memory_order_relaxed);
    return false;
}

int SlotSet::BeginLive(uint64_t seq)
{
    Slot& s = slots_[SlotOf(seq)];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq != Biased(seq)
        || !(w.state == SlotState::Rejected || w.state == SlotState::RejectedLaneOwned
             || w.state == SlotState::Sealed)) {
        counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }
    if (s.liveIndex >= 0 && liveOwner_[size_t(s.liveIndex)] == Biased(seq))
        return s.liveIndex;
    bool pinnedSkip = false;
    for (size_t i = 0; i < liveOwner_.size(); ++i) {
        if (liveOwner_[i] != 0)
            continue;
        // A lane reader may still read this buffer's previous frame (PinRef): never reuse it
        // under the pin (seq_cst: pairs with PinRef, see Release).
        if (livePins_[i].load(std::memory_order_seq_cst) != 0) {
            pinnedSkip = true;
            continue;
        }
        liveOwner_[i] = Biased(seq);
        s.liveIndex = int16_t(i);
        return int(i);
    }
    if (pinnedSkip)
        counters_.pinnedLiveSkips.fetch_add(1, std::memory_order_relaxed);
    counters_.noLiveBuffer.fetch_add(1, std::memory_order_relaxed);
    return -1;
}

bool SlotSet::CommitLive(uint64_t seq, const Header& hdr)
{
    Slot& s = slots_[SlotOf(seq)];
    if (s.liveIndex < 0 || liveOwner_[size_t(s.liveIndex)] != Biased(seq)) {
        counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.seq != Biased(seq)) {
            counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        SlotWord next = w;
        if (w.state == SlotState::Rejected || w.state == SlotState::Sealed)
            next.state = SlotState::Live;
        else if (w.state == SlotState::RejectedLaneOwned)
            next.state = SlotState::LiveLaneOwned;
        else {
            counters_.refusedRelive.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        next.prov = hdr.prov == Provenance::LiveFallback ? Provenance::LiveFallback : Provenance::LiveRender;
        // liveHdr is render-only; its cgen is published to lane readers through liveCgen,
        // stored before the releasing CAS below.
        s.liveHdr = hdr;
        s.liveHdr.seq = seq;
        s.liveHdr.prov = next.prov;
        const uint32_t cgen = NewCgen(s);
        s.liveHdr.cgen = cgen;
        s.liveStampPub.era.store(s.liveHdr.honoured.era, std::memory_order_relaxed);
        s.liveStampPub.ancient.store(s.liveHdr.honoured.ancient ? uint8_t(1) : uint8_t(0), std::memory_order_relaxed);
        s.liveStampPub.reads.store(s.liveHdr.reads, std::memory_order_relaxed);
        for (size_t i = 0; i < size_t(VpIndicator::kCounterCount); ++i)
            s.liveStampPub.v[i].store(s.liveHdr.honoured.v[i], std::memory_order_relaxed);
        s.liveCgen.store(cgen, std::memory_order_release);
        s.liveIndexPub.store(s.liveIndex, std::memory_order_release);
        if (!s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel,
                                            std::memory_order_acquire))
            continue;   // the lane acknowledged meanwhile
        counters_.live.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
}

bool SlotSet::Release(uint64_t seq, uint64_t releaseValue)
{
    Slot& s = slots_[SlotOf(seq)];
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.seq != Biased(seq)) {
            counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        SlotWord next = w;
        switch (w.state) {
        case SlotState::Sealed:
        case SlotState::Live:
        case SlotState::Rejected:
            // Render fence values only grow: keeping the larger one also covers an older tenant's
            // pending reads (and a sealed result refilled live). Published by the CAS.
            if (releaseValue > s.releaseValue.load(std::memory_order_relaxed))
                s.releaseValue.store(releaseValue, std::memory_order_relaxed);
            next.state = SlotState::Released;
            break;
        case SlotState::LiveLaneOwned:
        case SlotState::RejectedLaneOwned:
            next.state = SlotState::ReleasedLaneOwned;
            break;
        default:
            counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        next.prov = Provenance::None;
        // seq_cst: a lane PinRef either sees this release (and fails) or BeginLive sees its pin.
        if (!s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_seq_cst,
                                            std::memory_order_acquire))
            continue;
        if (s.liveIndex >= 0 && liveOwner_[size_t(s.liveIndex)] == Biased(seq)) {
            liveOwner_[size_t(s.liveIndex)] = 0;
            s.liveIndex = -1;
        }
        return true;
    }
}

uint32_t SlotSet::ReleaseThrough(uint64_t upToSeq, uint64_t releaseValue)
{
    if (upToSeq > kSlotSeqMask - ring_) {
        counters_.releaseThroughExactOrderErrors.fetch_add(1, std::memory_order_relaxed);
        return 0u;
    }
    if (hasReleasedThrough_ && upToSeq <= releasedThrough_) {
        counters_.releaseThroughExactOrderErrors.fetch_add(1, std::memory_order_relaxed);
        return 0u;
    }
    Slot& exact = slots_[SlotOf(upToSeq)];
    const uint64_t exactBiased = Biased(upToSeq);
    const SlotWord ew = Unpack(exact.word.load(std::memory_order_acquire));
    const bool exactRenderHeld =
        ew.seq == exactBiased
        && (ew.state == SlotState::Sealed || ew.state == SlotState::Live || ew.state == SlotState::Rejected
            || ew.state == SlotState::LiveLaneOwned || ew.state == SlotState::RejectedLaneOwned);
    const bool exactDiscarded = (exact.discardedSeq == exactBiased);
    if (!exactRenderHeld && !exactDiscarded)
        counters_.releaseThroughExactOrderErrors.fetch_add(1, std::memory_order_relaxed);
    const uint64_t limit = Biased(upToSeq);
    uint32_t released = 0;
    const bool fullScan = !hasReleasedThrough_ || (upToSeq - releasedThrough_) >= uint64_t(ring_);
    if (fullScan) {
        for (size_t i = 0; i < ring_; ++i)
            if (ReleaseSlotIfThrough(slots_[i], limit, releaseValue))
                ++released;
    } else {
        const uint64_t lo = releasedThrough_ + 1u;
        for (uint64_t s = lo; s <= upToSeq; ++s)
            if (ReleaseSlotIfThrough(slots_[SlotOf(s)], limit, releaseValue))
                ++released;
    }
    releasedThrough_ = upToSeq;
    hasReleasedThrough_ = true;
    return released;
}

bool SlotSet::Discard(uint64_t seq)
{
    Slot& s = slots_[SlotOf(seq)];
    const uint64_t mine = Biased(seq);
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        SlotWord next = w;
        next.seq = mine;
        next.prov = Provenance::None;
        if (w.seq > mine) {
            counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        switch (w.state) {
        case SlotState::Claimed:
        case SlotState::Writing:
        case SlotState::ReleasedLaneOwned:
            next.state = SlotState::ReleasedLaneOwned;
            break;
        case SlotState::Published:
        case SlotState::Abandoned:
            next.state = SlotState::Released;
            break;
        case SlotState::Empty:
        case SlotState::Released:
            if (w.seq == mine) {
                counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            next.state = SlotState::Released;
            break;
        default:
            if (w.seq == mine)
                counters_.orderErrors.fetch_add(1, std::memory_order_relaxed);   // already sealed
            else
                counters_.overruns.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel, std::memory_order_acquire)) {
            s.discardedSeq = mine;
            return true;
        }
    }
}

bool SlotSet::ReleaseSlotIfThrough(Slot& s, uint64_t limit, uint64_t releaseValue)
{
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.seq < ring_ || w.seq > limit)
            return false;
        SlotWord next = w;
        bool renderHeld = true;
        switch (w.state) {
        case SlotState::Sealed:
        case SlotState::Live:
        case SlotState::Rejected:
            if (releaseValue > s.releaseValue.load(std::memory_order_relaxed))
                s.releaseValue.store(releaseValue, std::memory_order_relaxed);
            next.state = SlotState::Released;
            break;
        case SlotState::LiveLaneOwned:
        case SlotState::RejectedLaneOwned:
            next.state = SlotState::ReleasedLaneOwned;
            break;
        default:
            renderHeld = false;
            break;
        }
        if (!renderHeld)
            return false;
        next.prov = Provenance::None;
        // seq_cst: a lane PinRef either sees this release (and fails) or BeginLive sees its pin.
        if (!s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_seq_cst,
                                            std::memory_order_acquire))
            continue;
        if (s.liveIndex >= 0 && liveOwner_[size_t(s.liveIndex)] == w.seq) {
            liveOwner_[size_t(s.liveIndex)] = 0;
            s.liveIndex = -1;
        }
        return true;
    }
}

bool SlotSet::HonouredOf(uint64_t seq, VpIndicator::Stamp* out) const
{
    const Slot& s = slots_[SlotOf(seq)];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq != Biased(seq) || !HasContent(w.state))
        return false;
    if (out)
        *out = UsesLaneHeader(w.state) ? s.laneHdr.honoured : s.liveHdr.honoured;
    return true;
}

ReadInfo SlotSet::Read(uint64_t seq, bool allowPublished) const
{
    ReadInfo r;
    const uint16_t idx = SlotOf(seq);
    const Slot& s = slots_[idx];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq != Biased(seq))
        return r;
    if (w.state == SlotState::Sealed || (allowPublished && w.state == SlotState::Published)) {
        r.kind = ReadInfo::Ring;
        r.index = idx;
        r.waitValue = s.producerValue.load(std::memory_order_relaxed);
        r.header = &s.laneHdr;
    } else if (UsesLiveHeader(w.state)) {
        r.kind = ReadInfo::Live;
        r.index = s.liveIndex;
        r.header = &s.liveHdr;
    }
    return r;
}

PublishedSlotView SlotSet::PublishedViewOf(uint64_t seq) const
{
    PublishedSlotView v;
    if (seq > kSlotSeqMask - ring_)
        return v;
    const uint16_t idx = SlotOf(seq);
    const Slot& s = slots_[idx];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq != Biased(seq) || !HasContent(w.state))
        return v;
    v.present = true;
    v.seq = seq;
    v.gen = w.gen;
    v.state = w.state;
    const AtomicStamp* pubStamp = nullptr;
    if (UsesLaneHeader(w.state)) {
        v.index = int(idx);
        v.cgen = s.laneCgen.load(std::memory_order_acquire);
        pubStamp = &s.laneStampPub;
    } else {
        v.index = int(s.liveIndexPub.load(std::memory_order_acquire));
        v.cgen = s.liveCgen.load(std::memory_order_acquire);
        pubStamp = &s.liveStampPub;
    }
    v.honoured.era = pubStamp->era.load(std::memory_order_relaxed);
    v.honoured.ancient = pubStamp->ancient.load(std::memory_order_relaxed) != 0;
    v.reads = pubStamp->reads.load(std::memory_order_relaxed);
    for (size_t i = 0; i < size_t(VpIndicator::kCounterCount); ++i)
        v.honoured.v[i] = pubStamp->v[i].load(std::memory_order_relaxed);
    v.hasStamp = true;
    return v;
}

void SlotSet::Ack(LaneTicket& t)
{
    Slot& s = slots_[t.slot];
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.gen != t.gen)
            break;
        SlotWord next = w;
        if ((w.state == SlotState::Claimed || w.state == SlotState::Writing) && w.seq == Biased(t.seq))
            next.state = SlotState::Abandoned;
        else if (w.state == SlotState::RejectedLaneOwned)
            next.state = SlotState::Rejected;
        else if (w.state == SlotState::LiveLaneOwned)
            next.state = SlotState::Live;
        else if (w.state == SlotState::ReleasedLaneOwned)
            next.state = SlotState::Empty;
        else
            break;
        if (s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_acq_rel, std::memory_order_acquire))
            break;
    }
    t.valid = false;
}

VramUser MakeMotionMatcherVramUser(Dims dims, int ringDepth)
{
    VramUser u;
    u.id = kUserMotionMatcher;
    u.name = VramUserName(kUserMotionMatcher);
    u.tier = Tier::T1;
    u.lossless = false;

    const bool valid = dims.width > 0 && dims.height > 0 && ringDepth > 0;
    const uint64_t depth = valid ? static_cast<uint64_t>(ringDepth) : 0u;
    constexpr uint8_t kMatcherBlockShift = 4;   // 16x16 source blocks (Products.h P3, LaneAheadPolicy.h kExtraGridCellPx)
    constexpr uint8_t kRefinedBlockShift = 3;   // 8x8 source blocks (Products.h kRefinedField AddTerm(rf, 3, 8))
    constexpr uint64_t kBlockTexelBytes = 8u;   // 8 B/block (P3/P3b 4-ch motion+conf+flags; P3r vector+conf+flags)
    const uint64_t p3SlotBytes = valid ? CellsAt(dims, kMatcherBlockShift) * kBlockTexelBytes : 0u;
    const uint64_t p3bSlotBytes = valid ? CellsAt(dims, kMatcherBlockShift) * kBlockTexelBytes : 0u;
    const uint64_t p3rSlotBytes = valid ? CellsAt(dims, kRefinedBlockShift) * kBlockTexelBytes : 0u;

    u.levels.push_back(depth * (p3SlotBytes + p3bSlotBytes + p3rSlotBytes));
    u.levels.push_back(p3SlotBytes);
    u.levels.push_back(0u);
    u.levelText.push_back(nullptr);
    u.levelText.push_back("reduced to ring 1 (P3b/P3r and ahead ring shed)");
    u.levelText.push_back("released (motion matcher GPU ring off)");
    return u;
}

void FinishGovernorPlan(const GovernorInput& in, const std::vector<size_t>& level, GovernorPlan& plan)
{
    plan.grants.clear();
    plan.lines.clear();
    uint64_t t = in.transientBytes;
    for (size_t i = 0; i < in.users.size(); ++i)
        t += LevelBytes(in.users[i], level[i]);
    plan.totalBytes = t;
    plan.fits = t <= plan.budgetBytes;
    for (size_t i = 0; i < in.users.size(); ++i) {
        const VramUser& u = in.users[i];
        UserGrant g;
        g.id = u.id;
        g.name = u.name;
        g.tier = u.tier;
        g.level = level[i];
        g.bytes = LevelBytes(u, level[i]);
        g.reduced = level[i] > 0;
        g.shed = g.reduced && g.bytes == 0;
        plan.grants.push_back(g);
        if (g.reduced) {
            std::string line = std::string("Video memory: ") + u.name;
            if (level[i] < u.levelText.size() && u.levelText[level[i]] != nullptr)
                line += std::string(" ") + u.levelText[level[i]];
            else
                line += g.shed ? " off" : " reduced";
            line += " (not enough free video memory)";
            plan.lines.push_back(line);
        }
    }
    if (!plan.fits)
        plan.lines.push_back("Video memory: over budget even at minimum settings");
}

GovernorPlan PlanVram(const GovernorInput& in, std::vector<size_t>* levels)
{
    GovernorPlan plan;
    plan.budgetBytes = GovernorBudget(in.card, in.ownUsageBytes, in.headroom);
    std::vector<size_t> level(in.users.size(), 0);
    auto total = [&]() {
        uint64_t t = in.transientBytes;
        for (size_t i = 0; i < in.users.size(); ++i)
            t += LevelBytes(in.users[i], level[i]);
        return t;
    };
    // Deterministic shed rank: tier (T2 first), lossless before lossy, shed order, id.
    auto before = [&](size_t a, size_t b) {
        const VramUser& x = in.users[a];
        const VramUser& y = in.users[b];
        if (x.tier != y.tier)
            return uint8_t(x.tier) > uint8_t(y.tier);
        if (x.lossless != y.lossless)
            return x.lossless;
        if (x.shedOrder != y.shedOrder)
            return x.shedOrder < y.shedOrder;
        return x.id < y.id;
    };
    uint64_t t = total();
    while (t > plan.budgetBytes) {
        size_t pick = in.users.size();
        for (size_t i = 0; i < in.users.size(); ++i) {
            if (level[i] + 1 >= in.users[i].levels.size())
                continue;   // at its minimum (or fixed)
            if (pick == in.users.size() || before(i, pick))
                pick = i;
        }
        if (pick == in.users.size())
            break;
        ++level[pick];
        ++plan.steps;
        t = total();
    }
    FinishGovernorPlan(in, level, plan);
    if (levels)
        *levels = level;
    return plan;
}

double RenderMsOf(const ProductDecl& d, const Graph& g, const CardProfile& card,
                  const std::vector<MeasuredCost>& measured)
{
    for (const MeasuredCost& m : measured)
        if (m.id == d.id)
            return m.renderMs;
    const double pixels = double(g.settings.dims.width) * double(g.settings.dims.height);
    const double scale = pixels > 0.0 ? pixels / kReferencePixels : 0.0;
    if (d.backend == Backend::Ofa && card.ofaMsPerPairRef > 0.0)
        return card.ofaMsPerPairRef * scale;
    const double compute = card.computeScale > 0.0 ? card.computeScale : 1.0;
    return double(d.refRenderMs) * scale / (d.backend == Backend::Cpu ? 1.0 : compute);
}

TierPlan PlanTiers(const Registry& reg, const Graph& g, const CardProfile& card, const TierInput& in)
{
    TierPlan plan;
    // HIGH #5: fail closed on NaN, +/-Inf, or negative bandwidths; only exact 0.0 readbackGBps inherits finite positive uploadGBps.
    const bool validUpload = std::isfinite(card.uploadGBps) && card.uploadGBps > 0.0;
    const double uploadBytesPerMs = validUpload ? card.uploadGBps * 1.0e6 : 0.0;
    double effReadbackGBps = 0.0;
    if (std::isfinite(card.readbackGBps)) {
        if (card.readbackGBps > 0.0)
            effReadbackGBps = card.readbackGBps;
        else if (card.readbackGBps == 0.0 && validUpload)
            effReadbackGBps = card.uploadGBps;
    }
    const double readbackBytesPerMs = effReadbackGBps > 0.0 ? effReadbackGBps * 1.0e6 : 0.0;

    // One entry per node (graph order = topological).
    std::vector<TierEntry> all;
    std::vector<char> canLane;
    all.reserve(g.nodes.size());
    // Per node: the bytes the governor counts (the actual ones where the product reports them).
    std::vector<uint64_t> bufB(g.nodes.size()), ringB(g.nodes.size()), liveB(g.nodes.size());
    for (size_t i = 0; i < g.nodes.size(); ++i) {
        const Node& n = g.nodes[i];
        bufB[i] = n.bufferBytes;
        for (const ActualBuffer& a : in.actual)
            if (a.id == n.id)
                bufB[i] = a.bytesPerBuffer;
        ringB[i] = n.backend == Backend::RenderOnly ? 0 : bufB[i] * n.ring;
        liveB[i] = bufB[i] * n.livePool;
    }
    for (size_t gi_ = 0; gi_ < g.nodes.size(); ++gi_) {
        const Node& n = g.nodes[gi_];
        const ProductDecl& d = reg.Get(n.id);
        TierEntry e;
        e.id = n.id;
        e.tier = n.tier;
        e.backend = n.backend;
        e.residency = ResidencyFor(d, bufB[gi_]);
        e.extraBytes = ringB[gi_];
        double saved = RenderMsOf(d, g, card, in.measured);
        if (e.residency == Residency::SystemRam) {
            saved -= uploadBytesPerMs > 0.0 ? double(bufB[gi_]) / uploadBytesPerMs : saved;
            if (n.backend != Backend::Cpu)
                saved -= readbackBytesPerMs > 0.0 ? double(bufB[gi_]) / readbackBytesPerMs : saved;
        }
        e.msSaved = saved > 0.0 ? saved : 0.0;
        const double mb = double(e.extraBytes) / (1024.0 * 1024.0);
        e.msPerMB = mb > 0.0 ? e.msSaved / mb : e.msSaved * 1.0e9;   // free items rank first
        if (n.backend == Backend::Ofa) {
            plan.ofaUsed = true;
            if (!card.ofaPresent)
                plan.ofaFits = false;   // the graph was built for an engine this card lacks
            if (in.framePeriodMs > 0.0) {
                plan.ofaLoad = RenderMsOf(d, g, card, std::vector<MeasuredCost>()) / in.framePeriodMs;
                plan.ofaFits = plan.ofaFits && plan.ofaLoad <= 1.0;
            }
        }
        if (n.backend == Backend::RenderOnly || e.residency == Residency::Transient)
            e.why = GrantWhy::RenderOnly;   // a Transient product has no ring: the arena user counts it
        else if (e.tier != Tier::T0 && e.msSaved <= 0.0)
            e.why = GrantWhy::NoGain;
        else
            e.why = GrantWhy::Granted;
        canLane.push_back(e.why == GrantWhy::Granted ? 1 : 0);
        all.push_back(e);
    }

    // Shed order among the products of one tier: T0 readers first (reverse topological); T1/T2 the
    // lowest ms saved per MB first, ties by id.
    std::vector<uint8_t> shed(all.size(), 0);
    for (Tier t : { Tier::T0, Tier::T1, Tier::T2 }) {
        std::vector<size_t> idx;
        for (size_t i = 0; i < all.size(); ++i)
            if (all[i].tier == t)
                idx.push_back(i);
        if (t == Tier::T0)
            std::reverse(idx.begin(), idx.end());
        else
            std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
                if (all[a].msPerMB != all[b].msPerMB)
                    return all[a].msPerMB < all[b].msPerMB;
                return all[a].id < all[b].id;
            });
        for (size_t r = 0; r < idx.size(); ++r)
            shed[idx[r]] = uint8_t(r > 255 ? 255 : r);
    }

    // The governor input: every other user, then the VRAM products.
    GovernorInput gi; gi.card = card; gi.ownUsageBytes = in.ownUsageBytes; gi.transientBytes = in.transientBytes;
    gi.headroom = in.headroom; gi.users = in.otherUsers;
    std::vector<int> userOf(all.size(), -1);
    std::vector<size_t> inRenderLevel(all.size(), 0);   // the level that is the identical in-render form (full history)
    std::vector<std::vector<uint8_t>> levelHistory(all.size());   // governed products: granted depth per level
    std::deque<std::string> texts;                                   // level wording with the depths (stable addresses)
    for (size_t i = 0; i < all.size(); ++i) {
        const Node& n = g.nodes[i];
        all[i].historyFull = n.historyFull;
        all[i].historyGranted = n.historyFull;
        if (all[i].residency != Residency::Vram)
            continue;
        VramUser u; u.id = uint16_t(kUserProductBase + n.id); u.name = reg.Get(n.id).name;
        u.tier = n.tier; u.shedOrder = shed[i];
        // The lane-drop level keeps the picture only when the product can be RECOMPUTED in the render (identical result). A single-store
        // product has no live fill: its lane-drop level is "not kept", i.e. its readers lose the store and run their own visible fallback,
        // a reduced (non-identical) mode, so it must not rank as lossless (S2: it used to be shed before lossy products of its tier by
        // the lossless-first rule although dropping it changes the picture).
        u.lossless = !(n.singletonStore || n.heldState);
        // Budget-governed history: every depth is a level, sized from the graph's per-depth base (ring and live pool
        // both hold `history` frames). Order: the lossless lane drop first, then history steps (lossy, memory only).
        const bool governed = n.historyMin < n.historyFull;
        const uint64_t ringBase = ringB[i] > 0 ? bufB[i] * uint64_t(n.ring > n.history ? n.ring - n.history : 0u) : 0u;
        const uint64_t liveBase = bufB[i] * uint64_t(n.livePool > n.history ? n.livePool - n.history : 0u);
        const uint64_t ringAt = ringB[i] > 0 && governed ? ringBase + bufB[i] * n.historyFull : ringB[i];
        const uint64_t liveAt = governed ? liveBase + bufB[i] * n.historyFull : liveB[i];
        u.levels.push_back((canLane[i] ? ringAt : 0) + liveAt);
        u.levelText.push_back(nullptr);
        levelHistory[i].push_back(n.historyFull);
        if (canLane[i] && ringB[i] > 0) {
            u.levels.push_back(liveAt);
            // A single-store or held-state product has no live pool (liveAt is 0): dropping its lane drops the store / record, never an in-render form.
            u.levelText.push_back((n.singletonStore || n.heldState) ? "not kept (no live fill: its readers use their own fallback)"
                                                   : "computed in the render (no look-ahead)");
            levelHistory[i].push_back(n.historyFull);
            inRenderLevel[i] = 1;
        }
        if (governed) {
            u.lossless = false;   // its last steps lose history (a reduced, non-identical mode)
            for (unsigned h = unsigned(n.historyFull); h-- > unsigned(n.historyMin);) {
                u.levels.push_back(liveBase + bufB[i] * h);
                texts.push_back(std::string("keeps ") + std::to_string(h) + " of " + std::to_string(unsigned(n.historyFull))
                                + " past frames of history");
                u.levelText.push_back(texts.back().c_str());
                levelHistory[i].push_back(uint8_t(h));
            }
        }
        int existing = -1;
        for (size_t k = 0; k < gi.users.size(); ++k)
            if (gi.users[k].id == u.id) { existing = int(k); break; }
        if (existing >= 0) {
            const uint64_t extra = LevelBytes(gi.users[size_t(existing)], 0);
            for (uint64_t& b : u.levels) b += extra;
            gi.users[size_t(existing)] = u; userOf[i] = existing;
        } else {
            userOf[i] = int(gi.users.size()); gi.users.push_back(u); }
    }
    std::vector<size_t> level;
    plan.governor = PlanVram(gi, &level);

    // System RAM products: against free system RAM.
    uint64_t systemBytes = 0;
    for (size_t i = 0; i < all.size(); ++i)
        if (all[i].residency == Residency::SystemRam)
            systemBytes += liveB[i];
    for (size_t i = 0; i < all.size(); ++i) {
        TierEntry& e = all[i];
        if (e.why != GrantWhy::Granted)
            continue;
        if (e.residency == Residency::SystemRam) {
            if (systemBytes + e.extraBytes <= card.systemRamFreeBytes) {
                systemBytes += e.extraBytes;
                e.grant = Grant::Lane;
            } else {
                e.why = GrantWhy::OverBudget;
            }
        } else if (level[size_t(userOf[i])] == 0) {
            e.grant = Grant::Lane;
        } else {
            e.why = GrantWhy::OverBudget;
        }
    }
    // A lane product whose same-frame input is in the render goes in the render too (topological
    // order, so this settles in one pass); its lane memory is freed.
    bool changed = false;
    for (size_t i = 0; i < all.size(); ++i) {
        TierEntry& e = all[i];
        if (e.grant != Grant::Lane)
            continue;
        const Node& n = g.nodes[i];
        for (size_t k = 0; k < n.inputCount; ++k) {
            if (n.inputs[k].lag != 0)
                continue;
            const int j = g.IndexOf(n.inputs[k].product);
            if (j >= 0 && g.nodes[size_t(j)].laneVisible)
                continue;   // a view the lane reads too (the source ring): not an in-render input
            if (j >= 0 && all[size_t(j)].grant != Grant::Lane) {
                e.grant = Grant::InRender;
                e.why = GrantWhy::InputInRender;
                if (userOf[i] >= 0 && inRenderLevel[i] > 0 && gi.users[size_t(userOf[i])].levels.size() > inRenderLevel[i]) {
                    level[size_t(userOf[i])] = inRenderLevel[i];   // never a history step
                    changed = true;
                } else if (e.residency == Residency::SystemRam) {
                    systemBytes -= e.extraBytes;
                }
                break;
            }
        }
    }
    if (changed) {
        FinishGovernorPlan(gi, level, plan.governor);
        // An input-in-render product is not "short of memory": keep its status off the memory lines.
        std::vector<std::string> lines;
        for (const std::string& l : plan.governor.lines) {
            bool keep = true;
            for (size_t i = 0; i < all.size(); ++i)
                if (all[i].why == GrantWhy::InputInRender && userOf[i] >= 0
                    && l.find(std::string("Video memory: ") + gi.users[size_t(userOf[i])].name + " ") == 0)
                    keep = false;
            if (keep)
                lines.push_back(l);
        }
        plan.governor.lines = lines;
    }

    // Granted history depths (governed products only) and the caps the host feeds back into the graph.
    for (size_t i = 0; i < all.size(); ++i) {
        if (userOf[i] < 0 || levelHistory[i].empty())
            continue;
        const size_t l = level[size_t(userOf[i])];
        const uint8_t h = levelHistory[i][l < levelHistory[i].size() ? l : levelHistory[i].size() - 1];
        all[i].historyGranted = h;
        all[i].historyReduced = h < all[i].historyFull;
        if (all[i].historyReduced) {
            HistoryCap c;
            c.id = all[i].id;
            c.history = h;
            plan.historyCaps.push_back(c);
        }
    }
    std::sort(plan.historyCaps.begin(), plan.historyCaps.end(),
              [](const HistoryCap& a, const HistoryCap& b) { return a.id < b.id; });

    plan.budgetBytes = plan.governor.budgetBytes;
    plan.vramBytes = plan.governor.totalBytes;
    plan.systemRamBytes = systemBytes;
    plan.liveOverBudget = !plan.governor.fits;
    for (const TierEntry& e : all)
        if (e.tier == Tier::T0 && e.why == GrantWhy::OverBudget)
            plan.t0OverBudget = true;

    // Entries in grant order: T0 topological, then T1 and T2 by ms per MB, best first.
    for (const TierEntry& e : all)
        if (e.tier == Tier::T0)
            plan.entries.push_back(e);
    for (Tier t : { Tier::T1, Tier::T2 }) {
        std::vector<TierEntry> tier;
        for (const TierEntry& e : all)
            if (e.tier == t)
                tier.push_back(e);
        std::stable_sort(tier.begin(), tier.end(), [](const TierEntry& a, const TierEntry& b) {
            if (a.msPerMB != b.msPerMB)
                return a.msPerMB > b.msPerMB;
            return a.id < b.id;
        });
        for (const TierEntry& e : tier)
            plan.entries.push_back(e);
    }

    // Plain-language notice (no silent fallbacks): the governor's lines plus the engine load.
    std::string notice;
    auto add = [&notice](const std::string& s) {
        if (!notice.empty())
            notice += "; ";
        notice += s;
    };
    if (plan.t0OverBudget)
        add("Analysis memory: essential analysis runs in the render (not enough free video memory)");
    for (const std::string& l : plan.governor.lines)
        add(l);
    if (plan.ofaUsed && !plan.ofaFits)
        add("Vector engine slower than the frame rate: reduced engine settings needed");
    plan.notice = notice;
    return plan;
}

} // namespace VpSkeleton
