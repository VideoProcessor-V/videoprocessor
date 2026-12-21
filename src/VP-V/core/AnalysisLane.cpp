// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "AnalysisLaneInternal.h"
#include "VramUsers.h"

#include <DebugLog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "LaneRunnerImpl.inl"

namespace VpSkeleton {

LaneState::~LaneState() = default;

// ---------------------------------------------------------------------------------------------
// LaneSettings
// ---------------------------------------------------------------------------------------------

bool LaneSettings::Parse(const char* key, const char* value)
{
    if (key == nullptr)
        return false;
    const char* v = value != nullptr ? value : "";
    if (EqI(key, "analysis_lane")) {
        if (EqI(v, "off")) mode = Mode::Off;
        else if (EqI(v, "shadow")) mode = Mode::Shadow;
        else if (EqI(v, "on")) mode = Mode::On;
        else return false;
        return true;
    }
    if (EqI(key, "analysis_lane_chunk_us")) {
        uint32_t n = 0;
        if (!ParseUInt(v, 4000000u, &n))
            return false;
        chunkUs = n;
        return true;
    }
    if (EqI(key, "analysis_lane_deterministic")) {
        if (EqI(v, "auto")) deterministic = Det::Auto;
        else if (EqI(v, "on")) deterministic = Det::On;
        else if (EqI(v, "off")) deterministic = Det::Off;
        else return false;
        return true;
    }
    if (EqI(key, "analysis_lane_test_wait_ms")) {
        uint32_t n = 0;
        if (!ParseUInt(v, 4000000u, &n))
            return false;
        testWaitUs = n * 1000u;
        return true;
    }
    if (EqI(key, "source_stats_walk")) {
        if (EqI(v, "original")) walk = VpLaneProducts::WalkSource::Original;
        else if (EqI(v, "lane")) walk = VpLaneProducts::WalkSource::Lane;
        else return false;
        return true;
    }
    return false;
}

bool LaneSettings::EqI(const char* a, const char* b)
{
    for (;; ++a, ++b) {
        char x = *a;
        char y = *b;
        if (x >= 'A' && x <= 'Z') x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = char(y - 'A' + 'a');
        if (x != y)
            return false;
        if (x == '\0')
            return true;
    }
}

bool LaneSettings::ParseUInt(const char* s, uint32_t maxValue, uint32_t* out)
{
    if (*s == '\0')
        return false;
    uint64_t n = 0;
    for (; *s != '\0'; ++s) {
        if (*s < '0' || *s > '9')
            return false;
        n = n * 10u + uint64_t(*s - '0');
        if (n > maxValue)
            return false;
    }
    *out = uint32_t(n);
    return true;
}

// ---------------------------------------------------------------------------------------------
// LaneSourceRing
// ---------------------------------------------------------------------------------------------

constexpr uint64_t LaneSourceRing::kInvalid;

LaneSourceRing::LaneSourceRing(size_t capacity)
    : cap_(capacity < 2 ? size_t(2) : capacity)
    , views_(cap_)
    , has_(cap_, 0)
    , mirror_(cap_)
{
    for (Mirror& m : mirror_)
        m.seq.store(kInvalid, std::memory_order_relaxed);
}

void LaneSourceRing::Store(const SourceFrameView& v)
{
    const size_t slot = size_t(v.seq % cap_);
    SourceFrameView displaced;   // declared before the lock: destroyed after it is released
    std::lock_guard<std::mutex> lock(mutex_);   // the mirror writes are under it too: one writer at a time
    displaced = std::move(views_[slot]);
    views_[slot] = v;
    has_[slot] = 1;
    if (!any_ || v.seq > newest_) {
        newest_ = v.seq;
        any_ = true;
    }
    Mirror& m = mirror_[slot];
    m.seq.store(kInvalid, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    m.luma.store(reinterpret_cast<uintptr_t>(v.luma), std::memory_order_relaxed);
    m.width.store(v.width, std::memory_order_relaxed);
    m.height.store(v.height, std::memory_order_relaxed);
    m.stride.store(v.strideSamples, std::memory_order_relaxed);
    m.shift.store(v.msbShift, std::memory_order_relaxed);
    m.seq.store(v.seq, std::memory_order_release);
}

void LaneSourceRing::Drop(uint64_t seq)
{
    SourceFrameView displaced;   // destroyed after the lock is released (see LOCK ORDER)
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t slot = size_t(seq % cap_);
    if (has_[slot] == 0 || views_[slot].seq != seq)
        return;
    mirror_[slot].seq.store(kInvalid, std::memory_order_release);
    displaced = std::move(views_[slot]);
    views_[slot] = SourceFrameView();
    has_[slot] = 0;
}

void LaneSourceRing::Clear()
{
    std::vector<SourceFrameView> displaced;
    std::lock_guard<std::mutex> lock(mutex_);
    displaced.reserve(cap_);
    for (size_t i = 0; i < cap_; ++i) {
        if (has_[i] == 0)
            continue;
        mirror_[i].seq.store(kInvalid, std::memory_order_release);
        displaced.push_back(std::move(views_[i]));
        views_[i] = SourceFrameView();
        has_[i] = 0;
    }
    any_ = false;
}

bool LaneSourceRing::Find(uint64_t seq, SourceFrameView* out) const
{
    SourceFrameView copy;   // the copy is taken under the lock; *out (and its old keepAlive) is touched after it
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t slot = size_t(seq % cap_);
        if (has_[slot] == 0 || views_[slot].seq != seq)
            return false;
        if (out)
            copy = views_[slot];
    }
    if (out)
        *out = std::move(copy);
    return true;
}

bool LaneSourceRing::TryGet(uint64_t seq, SourceFrameView* out) const
{
    return Find(seq, out);
}

bool LaneSourceRing::Newest(uint64_t* out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!any_)
        return false;
    if (out)
        *out = newest_;
    return true;
}

void LaneSourceRing::CopyFrom(const LaneSourceRing& other)
{
    std::vector<SourceFrameView> snap;
    {
        std::lock_guard<std::mutex> lock(other.mutex_);
        for (size_t i = 0; i < other.cap_; ++i)
            if (other.has_[i] != 0)
                snap.push_back(other.views_[i]);
    }
    std::sort(snap.begin(), snap.end(),
              [](const SourceFrameView& a, const SourceFrameView& b) { return a.seq < b.seq; });
    for (const SourceFrameView& v : snap)
        Store(v);
}

namespace {

bool CanCachePreSealCpuNode(const LaneState& st, const Node& n, unsigned depth = 0)
{
    if (depth > kMaxInputs)
        return false;
    if (n.backend != Backend::Cpu || n.orderedChain || n.heldState || n.singletonStore
        || n.lead != 0 || n.spanMask != 0 || n.sealLag != 0)
        return false;
    if (n.inputCount > kMaxInputs)
        return false;
    for (size_t i = 0; i < n.inputCount; ++i) {
        if (n.inputs[i].lag != 0 || n.inputs[i].lead != 0)
            return false;
        const int inIdx = st.IndexOf(n.inputs[i].product);
        if (inIdx < 0)
            return false;
        const Node& inNode = st.graph.nodes[size_t(inIdx)];
        if ((inNode.reads & ~n.reads & ~VpIndicator::Bit(VpIndicator::kGraph)) != 0u)
            return false;
        if (!CanCachePreSealCpuNode(st, inNode, depth + 1u))
            return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// CarriedCpuCache
// ---------------------------------------------------------------------------------------------

void CarriedCpuCache::Put(ProductId id, uint64_t seq, std::shared_ptr<const std::vector<uint8_t>> bytes,
                          const VpIndicator::Stamp& honoured, VpIndicator::CounterMask carryMask)
{
    if (!bytes || bytes->empty() || honoured.ancient)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    map_[std::make_pair(id, seq)] = CarriedCpuEntry{ std::move(bytes), honoured, carryMask };
}

std::shared_ptr<const std::vector<uint8_t>> CarriedCpuCache::Find(ProductId id, uint64_t seq, size_t expectedBytes,
                                                                  const VpIndicator::Indicator* ind) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(std::make_pair(id, seq));
    if (it == map_.end() || !it->second.bytes || it->second.bytes->size() != expectedBytes)
        return std::shared_ptr<const std::vector<uint8_t>>();
    if (it->second.honoured.ancient)
        return std::shared_ptr<const std::vector<uint8_t>>();
    if (it->second.honoured.era != 0u && ind == nullptr)
        return std::shared_ptr<const std::vector<uint8_t>>();
    if (ind != nullptr) {
        const VpIndicator::Stamp cur = ind->StampOf(seq);
        if (ind->HandedOver() || !VpIndicator::SameFor(it->second.honoured, cur, it->second.carryMask))
            return std::shared_ptr<const std::vector<uint8_t>>();
    }
    return it->second.bytes;
}

bool CarriedCpuCache::Copy(ProductId id, uint64_t seq, size_t expectedBytes, std::vector<uint8_t>* out,
                           const VpIndicator::Indicator* ind) const
{
    if (out == nullptr || expectedBytes == 0)
        return false;
    const std::shared_ptr<const std::vector<uint8_t>> b = Find(id, seq, expectedBytes, ind);
    if (!b)
        return false;
    out->assign(b->begin(), b->end());
    return true;
}

bool CarriedCpuCache::CopyTo(ProductId id, uint64_t seq, uint8_t* dst, size_t n,
                             const VpIndicator::Indicator* ind) const
{
    if (dst == nullptr || n == 0)
        return false;
    const std::shared_ptr<const std::vector<uint8_t>> b = Find(id, seq, n, ind);
    if (!b)
        return false;
    std::copy_n(b->data(), n, dst);
    return true;
}

void CarriedCpuCache::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    map_.clear();
}

void CarriedCpuCache::Erase(ProductId id, uint64_t seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    map_.erase(std::make_pair(id, seq));
}

void CarriedCpuCache::EraseProduct(ProductId id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = map_.lower_bound(std::make_pair(id, uint64_t(0)));
         it != map_.end() && it->first.first == id;) {
        it = map_.erase(it);
    }
}

void CarriedCpuCache::EraseProductThrough(ProductId id, uint64_t upToSeq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = map_.lower_bound(std::make_pair(id, uint64_t(0)));
         it != map_.end() && it->first.first == id && it->first.second <= upToSeq;) {
        it = map_.erase(it);
    }
}

void CarriedCpuCache::EraseSeq(uint64_t seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.second == seq)
            it = map_.erase(it);
        else
            ++it;
    }
}

void CarriedCpuCache::Snapshot(std::vector<std::pair<std::pair<ProductId, uint64_t>, CarriedCpuEntry>>& out) const
{
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    out.reserve(map_.size());
    for (const auto& kv : map_)
        out.push_back(kv);
}

// ---------------------------------------------------------------------------------------------
// Published engine helpers
// ---------------------------------------------------------------------------------------------

PublishedRead ReadPublishedEngine8(const LaneLease& lease, uint64_t seq, Dims src, uint8_t* out)
{
    const uint32_t hw = VpLaneProducts::HalfDim(src.width);
    const uint32_t hh = VpLaneProducts::HalfDim(src.height);
    if (out == nullptr || hw == 0 || hh == 0)
        return PublishedRead::Absent;
    return ReadPublishedBytes(lease, kP1HalfLuma, seq, VpLaneProducts::HalfLumaBytes(src),
                              [hw, hh, out](const uint8_t* bytes, size_t) {
                                  VpLaneProducts::Engine8Half(reinterpret_cast<const uint16_t*>(bytes), hw, hh, out);
                              });
}

PublishedEngine8Fn PublishedEngine8Of(LaneLeaseSource leases)
{
    return [leases](uint64_t seq, uint32_t width, uint32_t height, uint8_t* out) {
        if (!leases)
            return PublishedRead::Absent;
        const LaneLease lease = leases();
        return ReadPublishedEngine8(lease, seq, Dims{ width, height }, out);
    };
}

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
            if (!VpIndicator::SameFor(pv.honoured, expect, inMask)
                || (sameFrame && !VpIndicator::SameFor(pv.honoured, runStamp, inMask))) {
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
    const ::ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(id));   // compute-once: the owner form's frame (req.seq)
    const bool ok = RunCpuLive(*st, st->graph.nodes[size_t(idx)], seq, 0u, dst, n, wrappedInputOf,
                               /*allowPublishedInputs=*/false);
    if (ok)
        VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(id))).c_str(), seq, ::ComputeOnce::Variant(0));   // compute-once: the Acquire CPU owner form (recorded only when computed)
    if (!isIndOk())
        return false;
    bool storedInCarried = false;
    if (ok && stampCacheable && !anyInputMissing) {
        const VpIndicator::Stamp afterStamp = ind_->StampOf(seq);
        if (isIndOk() && !RegulatorDropped(id) && !SlotBlocksCarriedWrite(set, seq)
            && VpIndicator::SameFor(liveStamp, afterStamp, carryMask)) {
            carried_->Put(id, seq, std::make_shared<const std::vector<uint8_t>>(dst, dst + n), liveStamp, carryMask);
            storedInCarried = true;
        }
    }
    ownerFormSucceeded = storedInCarried;
    return ok;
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
    if (!allowed && carried_) {
        for (ProductId id : optionalFillIds_)
            carried_->EraseProduct(id);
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
        stateGeneration_.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_store(&state_, std::shared_ptr<LaneState>());
        renderState_.reset();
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
                VramUsers::Instance().SetGovernorPlan(this, CurrentGovernorPlan());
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
        stateGeneration_.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_store(&state_, std::shared_ptr<LaneState>());
        renderState_.reset();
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
    st->runner->SetAsyncCpuWorkers(workersRunning_.load(std::memory_order_acquire) != 0);
    NotifyNewest(*st);
    std::atomic_store(&state_, st);
    VramUsers::Instance().SetGovernorPlan(this, CurrentGovernorPlan());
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
        if (!haveSealedSeq_ || sealedSeq_ != seq)
            ++externalSealMisses_;
    } else {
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
        return LiveFillOf(*sp, n, s, live, hdr, missing);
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
            const int ri = st->IndexOf(r.id);
            if (ri >= 0 && st->table->At(size_t(ri)).RenderMade(seq)) {
                ++aheadSealReused_;   // design s9.4 b: the seal of a frame RunAheadNow made accepts it, computes nothing
                ++sealReusedPublished_;   // s9.4 b "counted sealReused": the Acquire's (ahead) publication reused by the seal; AheadSealReused is its share
            }
        }
        if (r.liveFilled)
            ++lastInRender_;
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
        const bool ok = (missing == e.missing || n.missingInputForm)
                        && dispatcher_->DispatchLive(n, seq, e.live, e.hdr, missing);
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
    const ReadInfo ri = set.Read(seq, ahead);
    bool indStillValid = (ind_ == nullptr || (!ind_->HandedOver() && st->indicator == ind_)) && !rebuildPending_;
    if (ahead && liveIndex < 0 && ri.header != nullptr && set.StateOf(seq) == SlotState::Published) {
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

bool AnalysisLane::StepWorker(Backend b, uint32_t budgetUs)
{
    if (IsOff())
        return false;
    const std::shared_ptr<LaneState> st = std::atomic_load(&state_);
    if (!st)
        return false;
    const uint32_t budget = budgetUs != 0 ? budgetUs : chunkCapUs_.load(std::memory_order_relaxed);
    bool progress = false;
    for (ProductId id : st->workerOrder[size_t(b)])
        progress = LaneStepProgressed(st->runner->Step(id, budget, true)) || progress;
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
    if (externalSealMisses_ > 0)
        out.push_back("Analysis: " + std::to_string(externalSealMisses_) +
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
    return out;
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
    if (externalSealMisses_ != 0)   // appended only when engaged: the list keeps its shape otherwise
        out.push_back(FallbackCatalog::ResyncSeal(externalSealMisses_, 0u));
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
    missedBounds_ = 0;
    lastAhead_ = lastInRender_ = lastDeclined_ = 0;
    totalAhead_ = totalInRender_ = totalDeclined_ = 0;
    lateRing_.clear();
    lateRingSize_ = 0;
    lateRingPos_ = 0;
    lateRingSum_ = 0;
    lead_ = LeadState::Ok;
    if (carried_)
        carried_->Clear();
}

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
        return;
    }
    std::vector<uint8_t> tmp;
    for (size_t ci = 0; ci < oldSt.table->Count(); ++ci) {
        const Node& cn = oldSt.table->NodeAt(ci);
        if (RegulatorDropped(cn.id) || !CanCarryCpuNode(oldSt.graph, newSt.graph, cn.id) || !oldSt.bufs[ci]) {
            carried_->EraseProduct(cn.id);
            continue;
        }
        const int ni = newSt.IndexOf(cn.id);
        if (ni < 0 || !newSt.bufs[size_t(ni)] || newSt.bufs[size_t(ni)]->Bytes() != oldSt.bufs[ci]->Bytes()) {
            carried_->EraseProduct(cn.id);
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
                && !SameDiscontinuityStamp(oldSt.builtStamp, curStamp, cn.reads & oldSt.discontinuityMask);
            if (ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ri.header->honoured.era != 0u && ind_ == nullptr)
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient || !VpIndicator::SameFor(ri.header->honoured, curStamp, carryMask)))) {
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
                && !SameDiscontinuityStamp(oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask);
            if (ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ri.header->honoured.era != 0u && ind_ == nullptr)
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient || !VpIndicator::SameFor(ri.header->honoured, curStamp, carryMask))))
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
                && !SameDiscontinuityStamp(oldSt->builtStamp, curStamp, cn.reads & oldSt->discontinuityMask);
            const VpIndicator::CounterMask effMask = carryMask | ce.carryMask;
            if (oldBuildMoved
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient || !VpIndicator::SameFor(ce.honoured, curStamp, effMask))))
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
                && !SameDiscontinuityStamp(oldSt.builtStamp, curStamp, effectiveReads & oldSt.discontinuityMask);
            if (ri.kind != ReadInfo::Ring || ri.header == nullptr || ri.header->prov == Provenance::LiveFallback || oldBuildMoved
                || (ind_ != nullptr && (ind_->HandedOver() || curStamp.ancient || !VpIndicator::SameFor(ri.header->honoured, curStamp, carryMask))))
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
        if ((ps == ProductState::Dropped || shedOptional) && carried_)
            carried_->EraseProduct(n.id);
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
        // B1: an Acquire reader published it already (the same law, all inputs): reused, not recomputed. Only when no input is
        // missing at the seal: a missing-input form is a different result and is computed by the law itself.
        if (mayReusePreSeal && indValid && !rebuildPending_
            && ((publishedLookup_ && publishedLookup_(n.id, seq, dst, bytes))
                || (!RegulatorDropped(n.id) && CopyCarriedCpu(n.id, seq, dst, bytes)))) {
            ++sealReusedPublished_;
            ok = true;
        } else {
            const ::ComputeOnce::FrameScope frameScope(static_cast<int64_t>(seq), "lane", static_cast<int64_t>(n.id));
            ok = RunCpuLive(st, n, seq, missing, dst, bytes, InputResolver());
            if (ok) {
                if (mayReusePreSeal && indValid && !rebuildPending_ && sealComputedSink_)
                    sealComputedSink_(n.id);
                VPV_COMPUTE_ONCE_AT(("lane:" + std::to_string(int(n.id))).c_str(), seq, ::ComputeOnce::Variant(0));   // compute-once: the seal live compute (recorded only when computed)
                // Bug 4A (A2 hidden U3 copy fix): retain live-filled CPU bytes in carried_ so off-thread readers
                // (e.g. MotionAhead::Producer across a backlog flush after the 2-slot Live pool recycles) hit CarriedCpu
                // instead of missing into a private U3 recompute.
                const bool discMoved = ind_ != nullptr && st.discontinuityMask != 0u && st.builtStamp.era != 0u
                    && !SameDiscontinuityStamp(st.builtStamp, hdr.honoured, n.reads & st.discontinuityMask);
                if (missing == 0 && !discMoved && carried_ && CanCachePreSealCpuNode(st, n) && !RegulatorDropped(n.id)
                    && !hdr.honoured.ancient && indValid && !rebuildPending_) {
                    const VpIndicator::CounterMask carryMask = n.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
                    carried_->Put(n.id, seq, std::make_shared<const std::vector<uint8_t>>(dst, dst + bytes), hdr.honoured, carryMask);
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

// ---------------------------------------------------------------------------------------------
// LaneWorkerThreads
// ---------------------------------------------------------------------------------------------

bool LaneWorkerThreads::Start()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (running_.load(std::memory_order_acquire) || !lane_.Active())
        return false;
    stop_.store(false, std::memory_order_release);
    lane_.SetWorkersRunning(true);
    running_.store(true, std::memory_order_release);
    try {
        threads_.reserve(2);
        threads_.emplace_back([this]() { Loop(Backend::Ofa); });
        threads_.emplace_back([this]() { Loop(Backend::Cpu); });
    } catch (...) {
        stop_.store(true, std::memory_order_release);
        lane_.NotifyWake();
        for (std::thread& t : threads_)
            if (t.joinable())
                t.join();
        threads_.clear();
        running_.store(false, std::memory_order_release);
        lane_.SetWorkersRunning(false);
        throw;
    }
    return true;
}

void LaneWorkerThreads::Stop()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (!running_.load(std::memory_order_acquire))
        return;
    stop_.store(true, std::memory_order_release);
    lane_.NotifyWake();
    for (std::thread& t : threads_)
        if (t.joinable())
            t.join();
    threads_.clear();
    running_.store(false, std::memory_order_release);
    lane_.SetWorkersRunning(false);
}

void LaneWorkerThreads::Loop(Backend b)
{
    while (!stop_.load(std::memory_order_acquire)) {
        const uint64_t seen = lane_.WakeCount();
        if (!lane_.StepWorker(b, 0))
            lane_.WaitWake(seen, 500u);
    }
}

} // namespace VpSkeleton
