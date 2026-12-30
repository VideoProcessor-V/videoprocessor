// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line non-template bodies of VpSkeleton::SlotSet, VramGovernor planners, and MakeMotionMatcherVramUser.
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>

#include <cmath>
#include <deque>

namespace VpSkeleton {

// Precondition: must be called only on a freshly constructed SlotSet (before any Claim/Seal).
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
    const uint64_t slotIdx = uint64_t(size_t(&s - slots_.data()));
    const uint64_t upToSeq = limit - ring_;
    const bool hasTarget = upToSeq >= slotIdx;
    uint64_t targetBiased = 0;
    if (hasTarget) {
        const uint64_t rem = upToSeq % uint64_t(ring_);
        const uint64_t delta = (rem >= slotIdx) ? (rem - slotIdx) : (rem + uint64_t(ring_) - slotIdx);
        const uint64_t highestRetiredSeq = upToSeq - delta;
        targetBiased = Biased(highestRetiredSeq);
    }
    for (;;) {
        uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.state == SlotState::Empty || w.state == SlotState::Released || w.state == SlotState::ReleasedLaneOwned) {
            if (!hasTarget || w.seq >= targetBiased)
                return false;
            SlotWord next = w;
            next.seq = targetBiased;
            next.prov = Provenance::None;
            // seq_cst: pairs with Claim/PinRef when advancing a lagging free slot past a dropped revolution.
            if (!s.word.compare_exchange_strong(raw, Pack(next), std::memory_order_seq_cst,
                                                std::memory_order_acquire))
                continue;
            return false;
        }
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
            if (hasTarget && next.seq < targetBiased)
                next.seq = targetBiased;
            break;
        case SlotState::LiveLaneOwned:
        case SlotState::RejectedLaneOwned:
            next.state = SlotState::ReleasedLaneOwned;
            if (hasTarget && next.seq < targetBiased)
                next.seq = targetBiased;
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
    if (seq > kSlotSeqMask - ring_)
        return PublishedSlotView{};
    const uint16_t idx = SlotOf(seq);
    const Slot& s = slots_[idx];
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t raw = s.word.load(std::memory_order_acquire);
        const SlotWord w = Unpack(raw);
        if (w.seq != Biased(seq) || !HasContent(w.state))
            return PublishedSlotView{};
        PublishedSlotView v;
        v.present = true;
        v.seq = seq;
        v.gen = w.gen;
        v.state = w.state;
        const AtomicStamp* pubStamp = nullptr;
        const bool lane = UsesLaneHeader(w.state);
        if (lane) {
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
        std::atomic_thread_fence(std::memory_order_acq_rel);
        const uint64_t cgenAfter = lane
            ? s.laneCgen.load(std::memory_order_acquire)
            : s.liveCgen.load(std::memory_order_acquire);
        if (cgenAfter == v.cgen && s.word.load(std::memory_order_acquire) == raw) {
            v.hasStamp = true;
            return v;
        }
    }
    return PublishedSlotView{};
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
        t += CostBytes(in.users[i], level[i]);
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
    // CB-B-4: a user held at its last level (holdLevel) starts there and is never a shed candidate below.
    for (size_t i = 0; i < in.users.size(); ++i)
        if (in.users[i].holdLevel != VramUser::kNoHold && !in.users[i].levels.empty())
            level[i] = in.users[i].holdLevel < in.users[i].levels.size() ? in.users[i].holdLevel : in.users[i].levels.size() - 1;
    auto total = [&]() {
        uint64_t t = in.transientBytes;
        for (size_t i = 0; i < in.users.size(); ++i)
            t += CostBytes(in.users[i], level[i]);
        return t;
    };
    // Deterministic shed rank: tier (T2 first), lossless step before lossy step, shed order, id.
    auto stepIsLosslessAt = [&](size_t idx, size_t lvl) -> bool {
        const VramUser& u = in.users[idx];
        return u.losslessSteps > 0 ? (lvl < size_t(u.losslessSteps)) : u.lossless;
    };
    auto stepBefore = [&](size_t a, size_t lvlA, size_t b, size_t lvlB) -> bool {
        const VramUser& x = in.users[a];
        const VramUser& y = in.users[b];
        if (x.tier != y.tier)
            return uint8_t(x.tier) > uint8_t(y.tier);
        const bool lx = stepIsLosslessAt(a, lvlA);
        const bool ly = stepIsLosslessAt(b, lvlB);
        if (lx != ly)
            return lx;
        if (x.shedOrder != y.shedOrder)
            return x.shedOrder < y.shedOrder;
        return x.id < y.id;
    };
    auto before = [&](size_t a, size_t b) {
        return stepBefore(a, level[a], b, level[b]);
    };
    uint64_t t = total();
    while (t > plan.budgetBytes) {
        size_t pick = in.users.size();
        for (size_t i = 0; i < in.users.size(); ++i) {
            if (level[i] + 1 >= in.users[i].levels.size())
                continue;   // at its minimum (or fixed)
            if (in.users[i].holdLevel != VramUser::kNoHold)
                continue;   // CB-B-4: held at its current level while it still holds a shortfall
            if (pick == in.users.size() || before(i, pick))
                pick = i;
        }
        if (pick == in.users.size())
            break;
        ++level[pick];
        ++plan.steps;
        t = total();
    }
    // P1-06: allow held CB-B-4 users to recover step-by-step once budget pressure clears,
    // strictly ordered by recovery priority so lower-tier users never recover ahead of a reduced higher-priority peer.
    while (t <= plan.budgetBytes) {
        size_t pick = in.users.size();
        for (size_t i = 0; i < in.users.size(); ++i) {
            if (in.users[i].holdLevel == VramUser::kNoHold || level[i] == 0)
                continue;
            const size_t nextLvl = level[i] - 1;
            const uint64_t curCost = CostBytes(in.users[i], level[i]);
            const uint64_t nextCost = CostBytes(in.users[i], nextLvl);
            if (t - curCost + nextCost > plan.budgetBytes)
                continue;
            bool higherPeerReduced = false;
            for (size_t j = 0; j < in.users.size(); ++j) {
                if (j == i || level[j] == 0)
                    continue;
                if (stepBefore(i, nextLvl, j, level[j] - 1)) {
                    higherPeerReduced = true;
                    break;
                }
            }
            if (higherPeerReduced)
                continue;
            if (pick == in.users.size() || stepBefore(pick, level[pick] - 1, i, nextLvl))
                pick = i;
        }
        if (pick == in.users.size())
            break;
        --level[pick];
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
            if (a.id == n.id && a.bytesPerBuffer > 0)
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
    auto mergeVramUsers = [](const VramUser& prev, const VramUser& u) -> VramUser {
        VramUser merged = u;
        if (uint8_t(prev.tier) < uint8_t(merged.tier))
            merged.tier = prev.tier;
        const uint8_t kAllLossless = 255u;
        const bool prevMulti = prev.levels.size() > 1;
        const bool curMulti = u.levels.size() > 1;
        const uint8_t effPrev = (prev.lossless || !prevMulti) ? kAllLossless : prev.losslessSteps;
        const uint8_t effCur = (merged.lossless || !curMulti) ? kAllLossless : merged.losslessSteps;
        const uint8_t effMin = (std::min)(effPrev, effCur);
        merged.lossless = (effMin == kAllLossless) && (prevMulti || curMulti || prev.lossless || u.lossless);
        merged.losslessSteps = merged.lossless ? 0u : (effMin == kAllLossless ? 0u : effMin);
        if (prev.shedOrder > merged.shedOrder)
            merged.shedOrder = prev.shedOrder;
        merged.heldBytes = prev.heldBytes + u.heldBytes;
        if (prev.holdLevel != VramUser::kNoHold)
            merged.holdLevel = merged.holdLevel == VramUser::kNoHold ? prev.holdLevel : (std::min)(prev.holdLevel, merged.holdLevel);
        const size_t maxLevels = (std::max)(prev.levels.size(), u.levels.size());
        merged.levels.resize(maxLevels);
        for (size_t k = 0; k < maxLevels; ++k)
            merged.levels[k] = LevelBytes(prev, k) + LevelBytes(u, k);
        if (prev.levelText.size() > merged.levelText.size())
            merged.levelText = prev.levelText;
        return merged;
    };
    GovernorInput gi; gi.card = card; gi.ownUsageBytes = in.ownUsageBytes; gi.transientBytes = in.transientBytes;
    gi.headroom = in.headroom;
    for (const VramUser& ou : in.otherUsers) {
        int existingOther = -1;
        for (size_t k = 0; k < gi.users.size(); ++k)
            if (gi.users[k].id == ou.id) { existingOther = int(k); break; }
        if (existingOther >= 0)
            gi.users[size_t(existingOther)] = mergeVramUsers(gi.users[size_t(existingOther)], ou);
        else
            gi.users.push_back(ou);
    }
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
            if (canLane[i] && ringB[i] > 0 && u.lossless)
                u.losslessSteps = 1;   // step 0 -> 1 drops the lane ring losslessly; steps >= 1 lose history (lossy)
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
            const VramUser prev = gi.users[size_t(existing)];
            VramUser merged = u;
            if (uint8_t(prev.tier) < uint8_t(merged.tier))
                merged.tier = prev.tier;
            const uint8_t kAllLossless = 255u;
            const bool prevMulti = prev.levels.size() > 1;
            const bool curMulti = u.levels.size() > 1;
            const uint8_t effPrev = (prev.lossless || !prevMulti) ? kAllLossless : prev.losslessSteps;
            const uint8_t effCur = (merged.lossless || !curMulti) ? kAllLossless : merged.losslessSteps;
            const uint8_t effMin = (std::min)(effPrev, effCur);
            merged.lossless = (effMin == kAllLossless) && (prevMulti || curMulti || prev.lossless || u.lossless);
            merged.losslessSteps = merged.lossless ? 0u : (effMin == kAllLossless ? 0u : effMin);
            if (prev.shedOrder > merged.shedOrder)
                merged.shedOrder = prev.shedOrder;
            merged.heldBytes = prev.heldBytes + u.heldBytes;
            if (prev.holdLevel != VramUser::kNoHold)
                merged.holdLevel = merged.holdLevel == VramUser::kNoHold ? prev.holdLevel : (std::min)(prev.holdLevel, merged.holdLevel);
            const size_t maxLevels = (std::max)(prev.levels.size(), u.levels.size());
            merged.levels.resize(maxLevels);
            for (size_t k = 0; k < maxLevels; ++k)
                merged.levels[k] = LevelBytes(prev, k) + LevelBytes(u, k);
            if (prev.levelText.size() > merged.levelText.size())
                merged.levelText = prev.levelText;
            gi.users[size_t(existing)] = merged;
            userOf[i] = existing;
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
            if (n.inputs[k].lag != 0 || n.inputs[k].lead != 0)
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

constexpr size_t SlotSet::kRenderMadeMarks;

const char* Token(SlotState s)
{
    switch (s) {
    case SlotState::Empty: return "empty";
    case SlotState::Writing: return "writing";
    case SlotState::Published: return "published";
    case SlotState::Sealed: return "sealed";
    case SlotState::Abandoned: return "abandoned";
    case SlotState::Rejected: return "rejected";
    case SlotState::RejectedLaneOwned: return "rejected_lane_owned";
    case SlotState::Live: return "live";
    case SlotState::LiveLaneOwned: return "live_lane_owned";
    case SlotState::Released: return "released";
    case SlotState::ReleasedLaneOwned: return "released_lane_owned";
    case SlotState::Claimed: return "claimed";
    }
    return "?";
}

const char* Token(SealReason r)
{
    switch (r) {
    case SealReason::Accepted: return "accepted";
    case SealReason::LaneLate: return "lane_late";
    case SealReason::LaneMissing: return "lane_missing";
    case SealReason::InRenderOnly: return "in_render_only";
    case SealReason::StampMismatch: return "stamp_mismatch";
    case SealReason::AncientStamp: return "ancient_stamp";
    case SealReason::SpanBroken: return "span_broken";
    case SealReason::AncestryIncomplete: return "ancestry_incomplete";
    case SealReason::AncestorGone: return "ancestor_gone";
    case SealReason::AncestorReplaced: return "ancestor_replaced";
    case SealReason::AncestorInvalid: return "ancestor_invalid";
    case SealReason::Overrun: return "overrun";
    case SealReason::OrderError: return "order_error";
    case SealReason::AlreadySealed: return "already_sealed";
    case SealReason::NoLiveBuffer: return "no_live_buffer";
    case SealReason::FillDeclined: return "fill_declined";
    case SealReason::InputMissing: return "input_missing";
    case SealReason::AwaitingFinalSeal: return "awaiting_final_seal";
    }
    return "?";
}

SlotSet::SlotSet(ProductId product, uint16_t ring, uint16_t livePool)
    : product_(product)
    , ring_(ring == 0 ? 1 : ring)
    , livePool_(livePool)   // 0 = lane-only: no live fill (a single-store product, ProductDecl::singletonStore)
    , slots_(ring_)
    , liveOwner_(livePool_, 0)
    , livePins_(livePool_)
{
    for (std::atomic<uint32_t>& pin : livePins_)
        pin.store(0, std::memory_order_relaxed);
    for (std::atomic<uint64_t>& m : renderMade_)
        m.store(0, std::memory_order_relaxed);
    for (uint16_t i = 0; i < ring_; ++i) {
        SlotWord w;
        w.seq = i;   // = biased(i - ring): frame i is the slot's first claimable frame
        slots_[i].word.store(Pack(w), std::memory_order_relaxed);
    }
}

void SlotSet::ClearRenderMade(uint64_t seq)
{
    uint64_t expected = seq + 1u;
    renderMade_[size_t(seq % kRenderMadeMarks)].compare_exchange_strong(expected, 0u, std::memory_order_acq_rel, std::memory_order_acquire);
}

SlotState SlotSet::StateOf(uint64_t seq) const
{
    const SlotWord w = WordFor(seq);
    return w.seq == Biased(seq) ? w.state : SlotState::Empty;
}

bool SlotSet::Writable(const LaneTicket& t) const
{
    return t.valid && slots_[t.slot].pins.load(std::memory_order_seq_cst) == 0;
}

bool SlotSet::LaneContinue(const LaneTicket& t) const
{
    if (!t.valid)
        return false;
    const SlotWord w = Unpack(slots_[t.slot].word.load(std::memory_order_acquire));
    return w.seq == Biased(t.seq) && w.gen == t.gen
           && (w.state == SlotState::Claimed || w.state == SlotState::Writing);
}

void SlotSet::Unpin(uint64_t seq, int liveIndex)
{
    if (liveIndex >= 0 && size_t(liveIndex) < livePins_.size())
        livePins_[size_t(liveIndex)].fetch_sub(1, std::memory_order_release);
    slots_[SlotOf(seq)].pins.fetch_sub(1, std::memory_order_release);
}

void SlotSet::CancelLive(uint64_t seq)
{
    Slot& s = slots_[SlotOf(seq)];
    if (s.liveIndex >= 0 && liveOwner_[size_t(s.liveIndex)] == Biased(seq)) {
        liveOwner_[size_t(s.liveIndex)] = 0;
        s.liveIndex = -1;
    }
}

bool SlotSet::RejectedAwaitingLive(uint64_t seq) const
{
    const SlotWord w = Unpack(slots_[SlotOf(seq)].word.load(std::memory_order_acquire));
    return w.seq == Biased(seq) && (w.state == SlotState::Rejected || w.state == SlotState::RejectedLaneOwned);
}

bool SlotSet::PublishedAwaitingSeal(uint64_t seq) const
{
    const SlotWord w = Unpack(slots_[SlotOf(seq)].word.load(std::memory_order_acquire));
    return w.seq == Biased(seq) && w.state == SlotState::Published;
}

SlotSet::Absence SlotSet::AbsenceOf(uint64_t seq) const
{
    const Slot& s = slots_[SlotOf(seq)];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq != Biased(seq))
        return Absence::Absent;
    switch (w.state) {
    case SlotState::Empty:
    case SlotState::Abandoned:
    case SlotState::Released:
    case SlotState::ReleasedLaneOwned:
        return Absence::Absent;
    default:
        return Absence::Transient;
    }
}

VpAncestry::SlotView SlotSet::ViewAt(uint16_t slotIndex) const
{
    VpAncestry::SlotView v;
    if (slotIndex >= ring_)
        return v;
    const Slot& s = slots_[slotIndex];
    const SlotWord w = Unpack(s.word.load(std::memory_order_acquire));
    if (w.seq < ring_ || w.state == SlotState::Empty || w.state == SlotState::Released
        || w.state == SlotState::ReleasedLaneOwned)
        return v;   // never used, or released: gone
    v.present = true;
    v.seq = w.seq - ring_;
    if (UsesLaneHeader(w.state))
        v.cgen = s.laneHdr.cgen;
    else if (UsesLiveHeader(w.state))
        v.cgen = s.liveHdr.cgen;
    else
        v.cgen = 0u;
    v.valid = ValidForRender(w.state);
    v.lanePublished = w.state == SlotState::Published;
    return v;
}

uint32_t SlotSet::NewCgen(Slot& s)
{
    uint32_t g = s.cgenCounter.fetch_add(1, std::memory_order_relaxed) + 1u;
    while (g == 0)
        g = s.cgenCounter.fetch_add(1, std::memory_order_relaxed) + 1u;
    return g;
}

void LaneInputs::Unpin()
{
    for (size_t i = 0; i < count; ++i)
        if (sets[i])
            sets[i]->Unpin(seqs[i], liveIndex[i]);
    count = 0;
}

SlotTable::SlotTable(const Graph& g) : nodes_(g.nodes)
{
    sets_.reserve(nodes_.size());
    size_t maxRing = 1;
    for (const Node& n : nodes_) {
        sets_.emplace_back(new SlotSet(n.id, n.ring, n.livePool));
        if (n.ring > maxRing)
            maxRing = n.ring;
    }
    sealed_.resize(maxRing + 1);
    results_.resize(nodes_.size());
    leadMark_.resize(nodes_.size());
    for (const Node& n : nodes_)
        if (n.sealLag > maxSealLag_)
            maxSealLag_ = n.sealLag;
    if (maxSealLag_ > 0) {   // B3 X1: only a graph with a lagged-seal product allocates these
        lagResults_.resize(nodes_.size());
        pendingMark_.resize(nodes_.size());
        for (size_t i = 0; i < nodes_.size(); ++i)
            pendingMark_[i].assign(size_t(nodes_[i].ring == 0 ? 1 : nodes_[i].ring), 0u);
    }
    chainWaitSeen_.assign(nodes_.size(), 0u);
    chainWaitUnsealedSeen_.assign(nodes_.size(), 0u);
    storeWaitSeen_.assign(nodes_.size() * kMaxInputs, 0u);
    pendingLead_.reserve(kMaxInputs);   // the Check in flight pushes at most one entry per input: no allocation on the render thread
    for (size_t i = 0; i < nodes_.size(); ++i)
        leadMark_[i].assign(size_t(nodes_[i].ring == 0 ? 1 : nodes_[i].ring), 0u);
}

SlotTable::~SlotTable()
{
    for (SlotSet* s : sets_)
        delete s;
}

SlotSet* SlotTable::Find(ProductId id)
{
    for (size_t i = 0; i < nodes_.size(); ++i)
        if (nodes_[i].id == id)
            return sets_[i];
    return nullptr;
}

const Node* SlotTable::NodeOf(ProductId id) const
{
    for (const Node& n : nodes_)
        if (n.id == id)
            return &n;
    return nullptr;
}

bool SlotTable::LaneAncestors(ProductId id, uint64_t seq, Header& hdr, LaneInputs& pins, bool countWaits)
{
    pins.count = 0;
    const Node* n = NodeOf(id);
    if (!n)
        return false;
    hdr.ancestorCount = 0;
    hdr.chainReduced = false;
    for (size_t k = 0; k < n->inputCount; ++k) {
        const InputRef& in = n->inputs[k];
        SlotSet* set = Find(in.product);
        AncestorRef ref;
        int live = -1;
        uint64_t aseq = 0;
        const bool haveSeq = InputSeq(in, seq, &aseq);
        // Zero-copy externally-owned RenderOnly views (e.g. kP13SourceRing, kRebasedPlanes) carry no SlotSet buffer
        // and are never sealed in SlotTable (read via SkeletonMemo / tap ring rather than SlotSet pins).
        const Node* srcNode = NodeOf(in.product);
        if (srcNode && srcNode->backend == Backend::RenderOnly && srcNode->laneVisible) {
            if (!haveSeq) {
                pins.Unpin();
                hdr.ancestorCount = 0;
                hdr.chainReduced = false;
                return false;
            }
            AncestorRef viewRef;
            viewRef.productId = in.product;
            viewRef.seq = aseq;
            pins.sets[pins.count] = nullptr;   // positional: no pin, nothing to unpin
            pins.seqs[pins.count] = viewRef.seq;
            pins.liveIndex[pins.count] = -1;
            ++pins.count;
            hdr.ancestors[k] = viewRef;
            hdr.ancestorCount = uint8_t(k + 1);
            continue;
        }
        // Ordered chain: the self input at lag >= 1 is optional. Absent (chain start, a predecessor that never
        // published, a skipped range) it is NOT waited for (our own lane finished frame seq-1 before this job
        // began: it will never appear): the job carries forward in its declared reduced form.
        // The chain pins only a RENDER-VALID predecessor (Sealed / Live): a Published-unsealed one could still be
        // rejected and live-filled at its seal, which would replace the ancestor this job recorded and make every
        // later frame fail with AncestorReplaced (a permanent per-frame live fill). It counts as Transient: the job waits.
        const bool chainSelf = n->orderedChain && in.product == id && in.lag > 0;
        if (!set || !haveSeq || !set->PinRef(aseq, &ref, &live, chainSelf)) {
            if (chainSelf && set && (!haveSeq || set->AbsenceOf(aseq) == SlotSet::Absence::Absent)) {
                AncestorRef empty;
                empty.productId = in.product;
                empty.seq = haveSeq ? aseq : 0;
                pins.sets[pins.count] = nullptr;   // positional: no pin, nothing to unpin
                pins.seqs[pins.count] = empty.seq;
                pins.liveIndex[pins.count] = -1;
                ++pins.count;
                hdr.ancestors[k] = empty;
                hdr.ancestorCount = uint8_t(k + 1);
                hdr.chainReduced = true;
                continue;
            }
            if (countWaits && chainSelf && set && haveSeq) {
                // Waiting on a Rejected predecessor: it waits for the live fill (which may decline or find no live
                // buffer: then it never comes and this chain stalls until the frame is released). Or on a Published
                // one whose seal has not run. Counted once per frame, not per poll: the entries are private to this
                // product's lane thread.
                const int ni = IndexOfNode(id);
                if (ni >= 0 && set->RejectedAwaitingLive(aseq)) {
                    if (chainWaitSeen_[size_t(ni)] != seq + 1u) {
                        chainWaitSeen_[size_t(ni)] = seq + 1u;
                        set->MutableCounters().chainWaitRejected.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (ni >= 0 && set->PublishedAwaitingSeal(aseq)) {
                    if (chainWaitUnsealedSeen_[size_t(ni)] != seq + 1u) {
                        chainWaitUnsealedSeen_[size_t(ni)] = seq + 1u;
                        set->MutableCounters().chainWaitUnsealed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (countWaits && !chainSelf && set && haveSeq) {
                // A reader of a SINGLE-STORE or HELD-STATE product (P14 / P14g: livePool 0) whose frame is Rejected (the seal refused it or the writer made none): it has no live pool, so the
                // frame never gets content and the reader's lane job does not run for that frame (this call returns false; the render makes
                // the reader live in its declared reduced form, or it is unavailable). Counted once per reader frame AND per store input (not
                // per poll) on the store's set, so the wait is visible (status line "single-store / held-state reader frames waited ...").
                const Node* src = NodeOf(in.product);
                const int ni = IndexOfNode(id);
                if (src && (src->singletonStore || src->heldState) && ni >= 0 && set->RejectedAwaitingLive(aseq)) {
                    uint64_t& seen = storeWaitSeen_[size_t(ni) * kMaxInputs + k];
                    if (seen != seq + 1u) {
                        seen = seq + 1u;
                        set->MutableCounters().storeWaitRejected.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            pins.Unpin();
            hdr.ancestorCount = 0;
            hdr.chainReduced = false;
            return false;
        }
        pins.sets[pins.count] = set;
        pins.seqs[pins.count] = aseq;
        pins.liveIndex[pins.count] = live;
        ++pins.count;
        hdr.ancestors[k] = ref;
        hdr.ancestorCount = uint8_t(k + 1);
    }
    hdr.reads = n->reads;
    return true;
}

bool SlotTable::SealedStamp(uint64_t seq, VpIndicator::Stamp* out) const
{
    const SealedRecord& r = sealed_[size_t(seq % sealed_.size())];
    if (!r.set || r.seq != seq)
        return false;
    if (out)
        *out = r.stamp;
    return true;
}

void SlotTable::ReleaseAfter(uint64_t seq, uint64_t releaseValue)
{
    for (size_t i = 0; i < nodes_.size(); ++i) {
        if (nodes_[i].backend == Backend::RenderOnly && nodes_[i].laneVisible)
            continue;
        // B3 X1: with a lagged-seal product every release runs maxSealLag frames later (a frame and its ancestors stay until its
        // final seal; Graph::maxSealLag sized the rings for it). 0 = today.
        const uint64_t h = uint64_t(nodes_[i].history) + maxSealLag_;
        if (seq >= h)
            sets_[i]->Release(seq - h, releaseValue);
    }
}

int SlotTable::IndexOfNode(ProductId id) const
{
    for (size_t i = 0; i < nodes_.size(); ++i)
        if (nodes_[i].id == id)
            return int(i);
    return -1;
}

void SlotTable::MarkLeadAccepted(const InputRef& in, uint64_t seq)
{
    const int j = IndexOfNode(in.product);
    if (j < 0)
        return;
    if (nodes_[size_t(j)].backend == Backend::RenderOnly && nodes_[size_t(j)].laneVisible)
        return;
    const uint64_t a = seq + in.lead;
    leadMark_[size_t(j)][size_t(sets_[size_t(j)]->SlotOf(a))] = a + 1u;
}

SealReason SlotTable::LeadStampReason(ProductId product, uint64_t aseq)
{
    SlotSet* src = Find(product);
    const Node* an = NodeOf(product);
    VpIndicator::Stamp honoured;
    if (!stampOf_ || !src || !an || !src->HonouredOf(aseq, &honoured))
        return SealReason::AncestryIncomplete;
    const VpIndicator::Stamp want = stampOf_(aseq);
    if (want.ancient || honoured.ancient)
        return SealReason::AncientStamp;
    if (!VpIndicator::SameOrStartupFullOnly(indicator_, aseq, honoured, want, an->reads))
        return SealReason::StampMismatch;
    return SealReason::Accepted;
}

SealReason SlotTable::Check(const Node& n, uint64_t seq, const VpIndicator::Stamp& stampN, const Header& h)
{
    pendingLead_.clear();
    pendingChain_ = false;
    if (stampN.ancient || h.honoured.ancient)
        return SealReason::AncientStamp;
    if (h.seq != seq || h.cgen == 0)
        return SealReason::OrderError;
    if (!VpIndicator::SameOrStartupFullOnly(indicator_, seq, h.honoured, stampN, n.reads))
        return SealReason::StampMismatch;
    if (h.ancestorCount != n.inputCount)
        return SealReason::AncestryIncomplete;
    for (size_t k = 0; k < n.inputCount; ++k) {
        const InputRef& in = n.inputs[k];
        const AncestorRef& ref = h.ancestors[k];
        // Ordered chain carry-forward: the job declared its self lag input absent (Header::chainReduced) and
        // recorded an empty ancestor: accepted (visible in the counters), nothing to validate.
        if (h.chainReduced && n.orderedChain && in.product == n.id && in.lag > 0 && ref.productId == in.product
            && ref.cgen == 0) {
            // Carry-forward is only for a truly absent predecessor: if frame N-1 has valid content by now (sealed or
            // live-filled), the reduced result is rejected and the frame is made in full by the live fill.
            uint64_t pseq = 0;
            if (InputSeq(in, seq, &pseq)) {
                SlotSet* self = Find(n.id);
                const VpAncestry::SlotView pv = self->ViewAt(self->SlotOf(pseq));
                if (pv.present && pv.seq == pseq && (pv.valid || pv.lanePublished))
                    return SealReason::AncestryIncomplete;
            }
            pendingChain_ = true;
            continue;
        }
        uint64_t aseq = 0;
        if (!InputSeq(in, seq, &aseq) || ref.productId != in.product || ref.seq != aseq)
            return SealReason::AncestryIncomplete;
        // Zero-copy externally-owned RenderOnly views (e.g. kP13SourceRing, kRebasedPlanes) are never sealed in SlotTable.
        const Node* srcNode = NodeOf(in.product);
        if (srcNode && srcNode->backend == Backend::RenderOnly && srcNode->laneVisible) {
            if (ref.cgen != 0 || ref.slotIndex != 0)
                return SealReason::AncestryIncomplete;
            if (in.lead > 0) {
                if (!stampOf_)
                    return SealReason::AncestryIncomplete;
                const VpIndicator::Stamp want = stampOf_(ref.seq);
                if (want.ancient)
                    return SealReason::AncientStamp;
            }
            if (in.lag > 0 && n.spanMask != 0) {
                VpIndicator::Stamp past;
                if (!SealedStamp(ref.seq, &past)) {
                    if (SlotSet* srcSet = Find(ref.productId))
                        srcSet->MutableCounters().spanUnknown.fetch_add(1, std::memory_order_relaxed);
                    return SealReason::AncestorGone;
                }
                if (!VpIndicator::SameFor(past, stampN, n.spanMask))
                    return SealReason::SpanBroken;
            }
            continue;
        }
        SlotSet* src = Find(ref.productId);
        if (!src || ref.slotIndex != src->SlotOf(ref.seq))
            return SealReason::AncestryIncomplete;
        const VpAncestry::SlotView v = src->ViewAt(ref.slotIndex);
        if (!v.present || v.seq != ref.seq)
            return SealReason::AncestorGone;
        if (v.cgen != ref.cgen)
            return v.cgen == 0 ? SealReason::AncestorInvalid : SealReason::AncestorReplaced;
        if (in.lead > 0 && n.sealLag >= in.lead) {
            // B3 X1: the final seal of a reader whose seal lag covers the lead: the lead ancestor was sealed at its own frame
            // (before this seal), so it must be render-valid (Sealed / Live); a Published-only one is not accepted.
            if (!v.valid)
                return SealReason::AncestorInvalid;
            continue;
        }
        if (in.lead > 0) {
            // K1: the lead ancestor needs a result (Published is enough) computed under the stamp of ITS frame.
            if (!v.valid && !v.lanePublished)
                return SealReason::AncestorInvalid;
            const SealReason lr = LeadStampReason(ref.productId, ref.seq);
            if (lr != SealReason::Accepted)
                return lr;
            pendingLead_.push_back(ref.productId);
            continue;
        }
        if (!v.valid)
            return SealReason::AncestorInvalid;
        if (in.lag > 0 && n.spanMask != 0) {
            VpIndicator::Stamp past;
            if (!SealedStamp(ref.seq, &past)) {
                src->MutableCounters().spanUnknown.fetch_add(1, std::memory_order_relaxed);
                return SealReason::AncestorGone;
            }
            if (!VpIndicator::SameFor(past, stampN, n.spanMask))
                return SealReason::SpanBroken;
        }
    }
    return SealReason::Accepted;
}

CpuBuffers::CpuBuffers(const Node& n)
    : bytes_(size_t(n.bufferBytes))
    , ring_(size_t(n.ring) * size_t(n.bufferBytes))
    , live_(size_t(n.livePool) * size_t(n.bufferBytes))
{
}

} // namespace VpSkeleton
