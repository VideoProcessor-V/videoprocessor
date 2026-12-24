// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside namespace VpSkeleton by AnalysisLane.cpp (single TU).
#pragma once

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
        if (ind->HandedOver()
            || !VpIndicator::SameOrStartupFullOnly(ind, seq, it->second.honoured, cur, it->second.carryMask))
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

