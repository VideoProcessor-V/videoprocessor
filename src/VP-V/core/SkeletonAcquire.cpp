// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line non-template bodies of VpSkeleton::OwnerGpuContext and VpSkeleton::SkeletonMemo (see SkeletonAcquire.h).
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/DelayBudget.h>

#include <chrono>
#include <exception>
#include <new>
#include <thread>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace VpSkeleton {

namespace {

// COR-11: stack-allocated aligned-storage RAII holder for OwnerGpuContext (strict C++14, zero heap allocation).
struct StackOwnerGpuContext {
    alignas(OwnerGpuContext) unsigned char storage[sizeof(OwnerGpuContext)];
    OwnerGpuContext* ptr = nullptr;

    StackOwnerGpuContext() = default;
    StackOwnerGpuContext(const StackOwnerGpuContext&) = delete;
    StackOwnerGpuContext& operator=(const StackOwnerGpuContext&) = delete;
    ~StackOwnerGpuContext()
    {
        if (ptr != nullptr)
            ptr->~OwnerGpuContext();
    }

    OwnerGpuContext* Emplace(IOwnerGpuDevice* device, uint64_t grantBytes)
    {
        if (ptr != nullptr) {
            ptr->~OwnerGpuContext();
            ptr = nullptr;
        }
        ptr = ::new (static_cast<void*>(storage)) OwnerGpuContext(device, grantBytes);
        return ptr;
    }

    explicit operator bool() const { return ptr != nullptr; }
    OwnerGpuContext* operator->() const { return ptr; }
};

// Retention rank matching AheadLadderStates' explicit shed order (QueueWindow.cpp: Fill, Derived, Slice; Core/Unpack never shed)
// and SchedulerContract.h (Unpack precedes Core). Never assume raw JobClass enum ordering.
int ClassRank(JobClass c)
{
    switch (c) {
    case JobClass::Fill: return 0;
    case JobClass::Derived: return 1;
    case JobClass::Slice: return 2;
    case JobClass::Core: return 3;
    case JobClass::Unpack: return 4;
    }
    return 0;
}

bool HigherPriorityClass(JobClass a, JobClass b)
{
    return ClassRank(a) > ClassRank(b);
}

}  // namespace

bool OwnerGpuContext::Allocate(const TexShape& shape, GpuMemoHandle& out, std::string& why)
{
    out = GpuMemoHandle();
    const uint64_t bytes = ShapeBytes(shape);
    if (!open_) {
        why = "the GPU context is used after its fill returned";
    } else if (device_ == nullptr) {
        why = "no skeleton GPU device";
    } else if (bytes == 0) {
        why = "an empty texture shape";
    } else if (used_ > grant_ || bytes > grant_ - used_) {
        overGrant_ = true;
        why = "a texture of " + std::to_string(bytes) + " bytes would pass the fill's reserve (" + std::to_string(used_) + " of "
              + std::to_string(grant_) + " used; OwnerFill::reserveBytes)";
    } else if (device_->CreateOwnerTexture(shape, out, why)) {
        out.bytes = bytes;
        used_ += bytes;
        ++made_;
        return true;
    }
    out = GpuMemoHandle();
    ++refused_;
    lastRefusal_ = why;
    return false;
}

const char* Token(AcquireCause c)
{
    switch (c) {
    case AcquireCause::None: return "none";
    case AcquireCause::NoOwnerFill: return "no owner fill";
    case AcquireCause::NoGpuDispatcher: return "no GPU dispatcher";
    case AcquireCause::OwnerDeclined: return "owner fill declined";
    case AcquireCause::RegulatorDropped: return "dropped by the regulator";
    case AcquireCause::FrameReleased: return "frame released";
    case AcquireCause::VariantUndeclared: return "variant not served by the owner";
    case AcquireCause::OverBudget: return "VRAM ledger grant exceeded";
    case AcquireCause::NoLedgerGrant: return "no VRAM ledger grant";
    case AcquireCause::LanePending: return "lane live fill pending";
    case AcquireCause::LaneFailed: return "lane live fill failed";
    case AcquireCause::NoGpuHandle: return "lane GPU texture not reachable";
    case AcquireCause::Reentrant: return "owner fill asked for its own product";
    case AcquireCause::WrongThread: return "asked off the render thread";
    case AcquireCause::NotQueued: return "frame not in the queue yet";
    case AcquireCause::NotPlannedAhead: return "not planned this far ahead (made at its render)";
    case AcquireCause::PresentsStalled: return "presents stalled: no work ahead until they move";
    case AcquireCause::ReadbackPending: return "readback pending";
    case AcquireCause::CauseCount: break;
    }
    return "?";
}

SkeletonMemo::~SkeletonMemo()
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (auto& kv : memo_)
            drop.push_back(kv.second);
        memo_.clear();
        for (auto& e : retired_)
            drop.push_back(e);
        retired_.clear();
    }
}

bool SkeletonMemo::UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit)
{
    std::lock_guard<std::mutex> g(mutex_);
    if (unit != OwnerUnitOf(id))
        return false;
    const uint32_t k = OwnerKey(id, form);
    bool removed = owners_.erase(k) != 0;
    for (auto it = variantOwners_.begin(); it != variantOwners_.end();) {
        if (it->first.baseKey == k) {
            it = variantOwners_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed)
        RefreshHasAheadDemandsLocked();
    return removed;
}

void SkeletonMemo::BindLane(LaneSlotSource src, std::map<std::pair<ProductId, AcquireForm>, OwnerFill> fills)
{
    std::lock_guard<std::mutex> g(mutex_);
    lane_ = std::move(src);
    laneOwners_.clear();
    for (auto& kv : fills)
        if (!OwnerUnitOf(kv.first.first).empty())
            laneOwners_[OwnerKey(kv.first.first, kv.first.second)] = std::move(kv.second);
    ++laneBinds_;
    RefreshHasAheadDemandsLocked();
}

bool SkeletonMemo::UnbindLane(const void* token)
{
    std::lock_guard<std::mutex> g(mutex_);
    if (token == nullptr || lane_.token != token) return false;
    lane_ = LaneSlotSource();
    laneOwners_.clear();
    RefreshHasAheadDemandsLocked();
    return true;
}

std::vector<uint64_t> SkeletonMemo::GpuNeedLevels(QueueMode mode, const DelayBudget::Inputs* budget) const
{
    std::lock_guard<std::mutex> g(mutex_);
    // The memo's OWN window: before the first SetWindow there is none, so the render frame only (nothing ahead).
    QueueWindow own = window_;
    if (!windowSet_) {
        own.ahead = ahead_;
        own.aheadCompute = 0;
    }
    AheadNeed n = AheadNeedLocked(own, mode, budget, true);
    return AheadLevels(n);
}

uint64_t SkeletonMemo::GpuNeedLevelsInto(std::vector<uint64_t>& out) const
{
    std::lock_guard<std::mutex> g(mutex_);
    QueueWindow own = window_;
    if (!windowSet_) {
        own.ahead = ahead_;
        own.aheadCompute = 0;
    }
    FillAheadNeedLocked(needScratch_, own, QueueMode::Normal, nullptr, true);
    // The ladder's levels depend on exactly: window.back, window.aheadCompute and each cost's id / form / bytes / class / declared depth
    // (mode Normal and no budget: no S-C step). FNV-1a over those.
    uint64_t sig = 0xCBF29CE484222325ull;
    const auto mix = [&sig](uint64_t v) { sig = (sig ^ v) * 0x100000001B3ull; };
    mix(needScratch_.window.back);
    mix(needScratch_.window.aheadCompute);
    mix(needScratch_.costs.size());
    for (const AheadCost& c : needScratch_.costs) {
        mix(c.id);
        mix(c.form);
        mix(c.bytesPerFrame);
        mix(c.aheadBytesPerFrame);
        mix(c.stepDownFrameByFrame ? 1u : 0u);
        mix(uint64_t(c.cls));
        mix(c.declaredDepth);
        mix(c.hasOwnBack ? 1u : 0u);
        mix(c.backFrames);
    }
    if (!needCached_ || sig != needSig_) {
        needLevels_ = AheadLevels(needScratch_);
        needSig_ = sig;
        needCached_ = true;
        ++needVersion_;
    }
    out.assign(needLevels_.begin(), needLevels_.end());
    return needVersion_;
}

uint64_t SkeletonMemo::GpuNeedBytes() const
{
    const std::vector<uint64_t> levels = GpuNeedLevels();
    return levels.empty() ? 0u : levels.front();
}

void SkeletonMemo::ReleaseGpuSpots()
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        ReleaseIfLocked([](const Entry& e) { return e.gpuForm && e.state != Entry::Filling; }, drop);
        for (auto it = retired_.begin(); it != retired_.end();) {
            if ((*it)->gpuForm) {
                drop.push_back(*it);
                it = retired_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = stale_.begin(); it != stale_.end();) {
            if ((*it)->gpuForm) {
                drop.push_back(*it);
                it = stale_.erase(it);
            } else {
                ++it;
            }
        }
    }
    drop.clear();   // outside the lock: the texture keep-alives run here
}

void SkeletonMemo::SetWindow(const QueueWindow& w)
{
    std::lock_guard<std::mutex> g(mutex_);
    keepFrames_ = w.back;
    ahead_ = w.ahead;
    history_ = w.history;
    // presented_ only moves forward (NotePresented feeds the exact value, the window an older peak-based one: audit SHOULD 8),
    // except when the window's numbering went back (a restart after a discontinuity). A window without present facts leaves
    // what NotePresented delivered; when only earlier WINDOWS delivered them, the facts lapse with the window (design s4
    // MEMO-T4: present facts not fed -> the render-seq edge, and the status line says so).
    if (w.presentKnown) {
        const bool restarted = haveSealed_ && w.current < lastSeal_;
        if (!presentKnown_ || restarted || w.presented > presented_)
            presented_ = w.presented;
        presentKnown_ = true;
    } else if (!presentNoted_) {
        presentKnown_ = false;
    }
    windowSet_ = true;
    window_ = w;
    stalledAcrossBump_ = false;
}

void SkeletonMemo::NotePresented(uint64_t seq)
{
    std::lock_guard<std::mutex> g(mutex_);
    if (!presentKnown_ || seq > presented_)
        presented_ = seq;
    presentKnown_ = true;
    presentNoted_ = true;
    stalledAcrossBump_ = false;
}

void SkeletonMemo::ResetPresented()
{
    std::lock_guard<std::mutex> g(mutex_);
    presented_ = 0;
    presentKnown_ = false;
    presentNoted_ = false;
    stalledAcrossBump_ = false;
    droppedSeqs_.clear();
}

void SkeletonMemo::Discard(uint64_t seq)
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (auto& kv : memo_) {
            if (kv.second->seq == seq && kv.second->state == Entry::Ready)
                ++counters_[kv.second->id].discarded;
            else if (kv.second->seq == seq && kv.second->state == Entry::Filling)
                discardedInFlightKeys_.insert(kv.first);   // B6 L-1: block redundant second fill while discarded fill is in flight
        }
        ReleaseIfLocked([seq](const Entry& e) { return e.seq == seq; }, drop);
        RetireCompletedLocked(drop);
    }
    drop.clear();
}

void SkeletonMemo::DiscardDropped(uint64_t seq)
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        if (seq != 0) {
            droppedSeqs_.insert(seq);
            while (droppedSeqs_.size() > kMaxViewRecords)
                droppedSeqs_.erase(droppedSeqs_.begin());   // ordered by seq: bounded like viewRecords_, never unbounded growth
        }
        for (auto& kv : memo_) {
            if (kv.second->seq == seq && kv.second->state == Entry::Ready)
                ++counters_[kv.second->id].discarded;
            else if (kv.second->seq == seq && kv.second->state == Entry::Filling)
                discardedInFlightKeys_.insert(kv.first);
        }
        ReleaseIfLocked([seq](const Entry& e) { return e.seq == seq; }, drop);
        RetireCompletedLocked(drop);
    }
    drop.clear();
}

bool SkeletonMemo::IsDropped(uint64_t seq) const
{
    if (seq == 0)
        return false;
    std::lock_guard<std::mutex> g(mutex_);
    return droppedSeqs_.count(seq) != 0;
}

void SkeletonMemo::ClearDropped()
{
    std::lock_guard<std::mutex> g(mutex_);
    droppedSeqs_.clear();
}

const char* SkeletonMemo::InvalidateToken(InvalidateCause c)
{
    switch (c) {
    case InvalidateCause::Flush: return "flush";
    case InvalidateCause::Reset: return "reset";
    case InvalidateCause::LiveQueueReset: return "live queue reset";
    case InvalidateCause::Discontinuity: return "discontinuity";
    case InvalidateCause::Gap: return "gap";
    case InvalidateCause::FormatChange: return "format change";
    case InvalidateCause::Count: break;
    }
    return "?";
}

void SkeletonMemo::BumpEpoch(InvalidateCause cause)
{
    std::lock_guard<std::mutex> g(mutex_);
    if (cause < InvalidateCause::Count)
        ++invalidations_[size_t(cause)];
    if (!bumpedThisInterval_) {
        bumpedThisInterval_ = true;
        ++discontinuities_;
        invalidatedKeys_.clear();   // only this interval's discontinuity keys are a recompute "after invalidation"
    }
    for (const auto& kv : memo_)
        if (kv.second->state == Entry::Ready && kv.second->epoch == epoch_)
            invalidatedKeys_.insert(kv.first);
    ++epoch_;
    epochAtomic_.fetch_add(1, std::memory_order_release);
    discardedInFlightKeys_.clear();
    droppedSeqs_.clear();
    frameSplitForms_.clear();
    fillsPerFrame_.clear();         // the new epoch measures its own occupancy (r2 MUST-1)
    haveReleased_ = false;          // the numbering may restart after a discontinuity: nothing older is refused
    releasedThrough_ = 0;
    numberingMayRestart_ = true;    // the next seal may go back without releasing this epoch's fills
    stalledAcrossBump_ = stalledAcrossBump_ || (windowSet_ && haveSealed_ && IsPresentsStalledLocked());   // audit MUST 4: keep PresentsStalled until next seal/window/present
    presented_ = 0;                 // POD1-H3: sequence numbering may restart; drop stale monotonic presented_
    presentKnown_ = false;
    presentNoted_ = false;
    lastCause_.clear();
    lastCauseSeq_.clear();
    lastCauseRetryableAhead_.clear();
    lastCauseEmpty_.store(true, std::memory_order_release);
}

AheadNeed SkeletonMemo::MakeAheadNeed(const QueueWindow& w, QueueMode mode, const DelayBudget::Inputs* budget) const
{
    std::lock_guard<std::mutex> g(mutex_);
    return AheadNeedLocked(w, mode, budget, false);
}

AheadNeed SkeletonMemo::AheadNeedLocked(const QueueWindow& w, QueueMode mode, const DelayBudget::Inputs* budget, bool gpuOnly) const
{
    AheadNeed n;
    FillAheadNeedLocked(n, w, mode, budget, gpuOnly);
    return n;
}

void SkeletonMemo::FillAheadNeedLocked(AheadNeed& n, const QueueWindow& w, QueueMode mode, const DelayBudget::Inputs* budget, bool gpuOnly) const
{
    n.window = w;
    n.grantBytes = gpuGranted_ ? gpuBudget_ : 0u;
    n.heldBytes = gpuBytes_;
    n.mode = mode;
    n.costs.clear();
    n.budgetFed = false;
    if (budget != nullptr) {
        n.budget = *budget;
        n.budgetFed = true;
    }
    const uint16_t baseBack = n.window.back > keepFrames_ ? n.window.back : uint16_t(keepFrames_);
    uint16_t back = baseBack;
    ForEachMergedOwnerWithBypassLocked([&](uint32_t ownerKey, const OwnerFill& f, const OwnerFill* bypass) {
        const bool gpu = (ownerKey & 1u) != 0u;
        if (gpu && f.view && !f.hybridViewOrOwned)
            return;   // 0 bytes
        AheadCost c;
        c.id = uint16_t(ownerKey >> 1);
        c.form = gpu ? uint8_t(1) : uint8_t(0);
        const auto m = measuredBytes_.find(ownerKey);
        const uint64_t measured = m != measuredBytes_.end() ? m->second : 0u;
        if (gpu && f.hybridViewOrOwned && measured == 0 && f.reserveBytes == 0)
            return;   // view-only until an owned ahead plane is measured or reserved
        if (gpu) {
            // One frame's spot holds EVERY GPU result of this product held at once: a product keyed per picture (the edge
            // map's stage ordinals, CB-18 SHOULD-2) holds several in one render frame, each against its own reserve. The count
            // is MEASURED (the most fills one render frame has held at once in this epoch, 1 before any), never a fixed
            // constant; a cadence repeat re-renders after a seal released the earlier results, so it does not add (r2 MUST-1).
            const uint64_t perFill = measured > f.reserveBytes ? measured : f.reserveBytes;
            const auto fp = fillsPerFrame_.find(ownerKey);
            const uint64_t fills = fp != fillsPerFrame_.end() && fp->second > 1u ? uint64_t(fp->second) : 1u;
            c.bytesPerFrame = perFill * fills;
            c.aheadBytesPerFrame = f.aheadReserveBytes;
            c.stepDownFrameByFrame = f.stepDownFrameByFrame;
            c.measured = measured != 0;
            const uint16_t ownHist = static_cast<uint16_t>(f.DeclaredHistory());
            c.backFrames = baseBack > ownHist ? baseBack : ownHist;
            c.hasOwnBack = true;
            if (ownHist > back)
                back = ownHist;
        } else {
            if (gpuOnly || measured == 0)
                return;   // a CPU fill costs no VRAM; one that never ran costs nothing known yet
            c.measured = true;
        }
        const uint16_t primaryDepth = (f.aheadDepth > 0 && (!f.aheadActive || f.aheadActive(host_))) ? f.aheadDepth : uint16_t(0);
        const uint16_t bypassDepth = (bypass != nullptr && bypass->aheadDepth > 0 && (!bypass->aheadActive || bypass->aheadActive(host_))) ? bypass->aheadDepth : uint16_t(0);
        if (bypassDepth > primaryDepth || (bypassDepth > 0 && bypassDepth == primaryDepth && HigherPriorityClass(bypass->jobClass, f.jobClass))) {
            c.cls = bypass->jobClass;
            c.declaredDepth = bypassDepth;
        } else {
            c.cls = f.jobClass;
            c.declaredDepth = primaryDepth;
        }
        n.costs.push_back(c);
    });
    if (gpuOnly)
        n.window.back = back;
}

uint16_t SkeletonMemo::DeclaredFillHistory() const
{
    std::lock_guard<std::mutex> g(mutex_);
    uint16_t h = 0;
    ForEachMergedOwnerWithBypassLocked([&h](uint32_t, const OwnerFill& f, const OwnerFill* bypass) {
        if (f.DeclaredHistory() > h)
            h = f.DeclaredHistory();
        if (bypass != nullptr && bypass->DeclaredHistory() > h)
            h = bypass->DeclaredHistory();
    });
    return h;
}

std::vector<SkeletonMemo::AheadDemand> SkeletonMemo::ActiveAheadDemands() const
{
    std::lock_guard<std::mutex> g(mutex_);
    std::vector<AheadDemand> out;
    auto effectiveDepth = [this](const OwnerFill& f) -> uint16_t {
        if (f.aheadDepth == 0)
            return 0;
        if (f.aheadActive && !f.aheadActive(host_))
            return 0;
        return f.aheadAsked > f.aheadDepth ? f.aheadAsked : f.aheadDepth;
    };
    ForEachMergedOwnerWithBypassLocked([&out, &effectiveDepth](uint32_t ownerKey, const OwnerFill& f, const OwnerFill* bypass) {
        const uint16_t primaryDepth = effectiveDepth(f);
        const uint16_t bypassDepth = bypass != nullptr ? effectiveDepth(*bypass) : uint16_t(0);
        if (primaryDepth == 0 && bypassDepth == 0)
            return;
        const bool useBypass = bypassDepth > primaryDepth
            || (bypassDepth > 0 && bypassDepth == primaryDepth && HigherPriorityClass(bypass->jobClass, f.jobClass));
        const OwnerFill& winner = useBypass ? *bypass : f;
        AheadDemand d;
        d.id = uint16_t(ownerKey >> 1);
        d.form = (ownerKey & 1u) != 0u ? uint8_t(1) : uint8_t(0);
        d.depth = useBypass ? bypassDepth : primaryDepth;
        d.cls = winner.jobClass;
        d.by = winner.aheadBy;
        out.push_back(d);
    });
    return out;
}

bool SkeletonMemo::WouldAdmitAhead(ProductId id, uint64_t seq, const VariantKey& v) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Gpu), v);
    if (ow == nullptr)
        ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
    AcquireCause cause = AcquireCause::None;
    return CheckAheadAdmittedLocked(id, seq, v.Canonical(ow != nullptr ? ow->defaults : VariantKey()), cause);
}

void SkeletonMemo::SetNames(const Registry* reg)
{
    std::lock_guard<std::mutex> g(mutex_);
    names_.clear();
    if (reg != nullptr)
        for (const ProductDecl& d : reg->All())
            if (d.token != nullptr && d.token[0] != 0)
                names_[d.id] = d.token;
}

AcquireResult SkeletonMemo::Acquire(ProductId id, uint64_t seq, AcquireForm form, const VariantKey& vIn, bool laneAheadTried)
{
    std::unique_lock<std::mutex> lk(mutex_);
    const uint32_t ownerKey = OwnerKey(id, form);
    const OwnerFill* ow = OwnerLocked(ownerKey, vIn);
    const VariantKey v = vIn.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const Key key{ id, seq, uint8_t(form), v };
    const bool renderThread = OnRenderThreadLocked();
    const bool declaredRenderThread = OnDeclaredRenderThreadLocked();

    // Re-entrancy: an owner fill on this thread asking THIS memo for the key it is filling would wait for itself.
    for (const FillingKey& k : FillingOnThisThread())
        if (k.memo == this && !(k.key < key) && !(key < k.key))
            return Fail(counters_[id], id, seq, AcquireCause::Reentrant);

    // GPU forms are render thread (their textures and fences are the render GPU device's).
    if (form == AcquireForm::Gpu && !declaredRenderThread)
        return Fail(counters_[id], id, seq, AcquireCause::WrongThread);

    if (seq != 0 && droppedSeqs_.count(seq) != 0)
        return Fail(counters_[id], id, seq, AcquireCause::FrameReleased);

    // G2 (a'): off the render thread, a lane CPU product's PUBLISHED bytes (copied out through its lease).
    if (v.IsDefault() && !renderThread && form == AcquireForm::Cpu && lane_.copyPublished) {
        std::shared_ptr<std::vector<uint8_t>> copy = std::make_shared<std::vector<uint8_t>>();
        const auto fn = lane_.copyPublished;
        const uint64_t waitEpoch = epochAtomic_.load(std::memory_order_acquire);
        lk.unlock();   // the copy runs outside the lock (a lease read: any thread)
        LaneSlotSource::State s = fn(id, seq, copy.get());
        if (s == LaneSlotSource::State::Pending) {
            // Off-render-thread CPU read raced with an active AnalysisLane worker writing this slot
            // (Claimed/Writing): wait briefly unlocked (up to DelayBudget::kProcessingAllowanceMs = 8 ms,
            // matching P1CpuFill.cpp) so the caller adopts the published bytes with zero duplicate compute
            // and zero spurious LanePending skips. Exit immediately if epoch/Clear advances or seq is dropped.
            const auto waitAllowance = std::chrono::microseconds(
                static_cast<int64_t>(DelayBudget::kProcessingAllowanceMs * 1000.0));
            const auto deadline = std::chrono::steady_clock::now() + waitAllowance;
            // L2: progressive backoff derived from DelayBudget::kProcessingAllowanceMs (8 ms):
            // yield kWaitMaxYieldIters (16) times, then double from allowance/32 (250 us) up to
            // allowance/4 (2 ms). Skip sleep_for when remaining < kOsTimerMinSleepUs (1 ms) so the
            // OS timer never oversleeps past deadline.
            const auto initSleepStep = waitAllowance / DelayBudget::kWaitBackoffInitDivisor;
            const auto maxSleepStep = waitAllowance / DelayBudget::kWaitBackoffMaxDivisor;
            const auto minSleep = std::chrono::microseconds(DelayBudget::kOsTimerMinSleepUs);
            auto sleepStep = initSleepStep;
            uint32_t waitIter = 0u;
            while (s == LaneSlotSource::State::Pending
                && epochAtomic_.load(std::memory_order_acquire) == waitEpoch) {
                if (seq != 0) {
                    std::lock_guard<std::mutex> dg(mutex_);
                    if (droppedSeqs_.count(seq) != 0)
                        break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    break;
                const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
                if (remaining.count() <= 0)
                    break;
                if (waitIter < DelayBudget::kWaitMaxYieldIters || remaining < minSleep) {
                    std::this_thread::yield();
                } else {
                    const auto step = (sleepStep < remaining) ? sleepStep : remaining;
                    std::this_thread::sleep_for(step);
                    const auto doubled = sleepStep * 2;
                    sleepStep = (doubled < maxSleepStep) ? doubled : maxSleepStep;
                }
                ++waitIter;
                copy->clear();
                s = fn(id, seq, copy.get());
            }
        }
        lk.lock();
        if (seq != 0 && droppedSeqs_.count(seq) != 0)
            return Fail(counters_[id], id, seq, AcquireCause::FrameReleased);
        if (s == LaneSlotSource::State::Present && !copy->empty()) {
            ++counters_[id].reusedLaneCopy;
            AcquireResult r;
            r.status = AcquireStatus::Reused;
            r.source = AcquireSource::LaneSlot;
            r.cpu = copy->data();
            r.cpuBytes = copy->size();
            r.pin = copy;
            ServedIfAtOrAfter(id, seq);
            return r;
        }
        const auto curIt = memo_.find(key);
        const bool hasCurrentMemo = curIt != memo_.end()
            && curIt->second->epoch == epoch_ && !curIt->second->orphaned;
        if (s == LaneSlotSource::State::Pending && !hasCurrentMemo)
            return Fail(counters_[id], id, seq, AcquireCause::LanePending);
        if (s == LaneSlotSource::State::Released && !hasCurrentMemo)
            return Fail(counters_[id], id, seq, AcquireCause::FrameReleased);
        ow = OwnerLocked(ownerKey, v);   // re-read after the unlock (a bind may have changed it)
    }
    AcquireCounters& c = counters_[id];

    // G2 (a): the lane's slot (default variant, or a variant matching the lane's layout), render thread.
    if ((v.IsDefault() || (lane_.matchesVariant && lane_.matchesVariant(id, v))) && renderThread && lane_.read) {
        LaneSlotSource::Read rd;
        const LaneSlotSource::State s = lane_.read(id, seq, form, &rd);
        if (s == LaneSlotSource::State::Present) {
            ++c.reusedLane;
            AcquireResult r;
            r.status = AcquireStatus::Reused;
            r.source = AcquireSource::LaneSlot;
            r.cpu = rd.cpu;
            r.cpuBytes = rd.cpuBytes;
            r.gpu = rd.gpu;
            r.pin = rd.pin;
            ServedIfAtOrAfter(id, seq);
            return r;
        }
        if (v.IsDefault() && s == LaneSlotSource::State::Pending)
            return Fail(c, id, seq, AcquireCause::LanePending);
        if (v.IsDefault() && s == LaneSlotSource::State::Failed)
            return Fail(c, id, seq, AcquireCause::LaneFailed);
        if (v.IsDefault() && s == LaneSlotSource::State::NoHandle)
            return Fail(c, id, seq, AcquireCause::NoGpuHandle);
    }

    // G2 (b): the memo spot (a kept spot of a released frame included); a fill in flight is waited for (computed once).
    for (;;) {
        auto it = memo_.find(key);
        if (it != memo_.end() && it->second->epoch != epoch_ && it->second->state != Entry::Filling) {
            // A spot of an older epoch (a discontinuity since): absent for every reader. Its bytes go at the next seal.
            EvictStaleLocked(it);
            it = memo_.end();
        }
        if (it == memo_.end() && (ReleasedForOwnerLocked(seq, ow) || discardedInFlightKeys_.count(key) != 0 || (seq != 0 && droppedSeqs_.count(seq) != 0)))
            return Fail(c, id, seq, AcquireCause::FrameReleased);   // a released, dropped, or in-flight-discarded frame is never recomputed (lane slots above stay readable)
        if (it != memo_.end()) {
            const std::shared_ptr<Entry> e = it->second;
            if (e->state == Entry::Filling) {
                // Cycle by key across threads: the fill we would wait for is (transitively) waiting for a fill of ours.
                if (WaitWouldCycleLocked(e))
                    return Fail(c, id, seq, AcquireCause::Reentrant);
                const std::thread::id self = std::this_thread::get_id();
                waitingOn_[self] = e;
                cv_.wait(lk, [&e]() { return e->state != Entry::Filling; });
                waitingOn_.erase(self);
                if (e->orphaned)
                    return Fail(c, id, seq, AcquireCause::FrameReleased);
                if (e->epoch != epoch_) {
                    const auto cur = memo_.find(key);
                    if (cur != memo_.end() && cur->second == e)
                        EvictStaleLocked(cur);
                    ow = OwnerLocked(ownerKey, v);   // re-read after unlock during cv_.wait
                    continue;
                }
            }
            if (e->state == Entry::Ready) {
                ++c.reusedMemo;
                if (e->ahead && !e->aheadReuseCounted && haveSealed_ && seq <= lastSeal_) {
                    ++c.aheadReused;   // an ahead fill reused once its frame renders (or later): the same spot
                    e->aheadReuseCounted = true;
                }
                ServedIfAtOrAfter(id, seq);   // POD1-H6: clear stale lastCause_ on G2(b) cache hit only when seq >= failed seq
                return ResultOf(e, AcquireStatus::Reused);
            }
            // Declined for this frame: the same cause, the owner is not asked twice for one frame.
            AcquireResult failed = Fail(c, id, seq, e->cause == AcquireCause::None ? AcquireCause::OwnerDeclined : e->cause);
            if (!e->declineReason.empty())
                lastCause_[id] += " (" + e->declineReason + ")";
            return failed;
        }
        break;
    }

    // Admission (design s2.3): a fill for a frame beyond the queue window is refused, never run.
    AcquireCause aheadCause = AcquireCause::None;
    if (!CheckAheadAdmittedLocked(id, seq, v, aheadCause))
        return Fail(c, id, seq, aheadCause);
    if (renderThread && lane_.dropped && lane_.dropped(id))
        return Fail(c, id, seq, AcquireCause::RegulatorDropped);
    // F24 / F142: FillOff sheds unprotected optional JobClass::Fill owner fills, but NEVER sheds zero-copy views
    // (kRebasedPlanes, kP13SourceRing) or any fill protected by an active reader (protectedFillIds_ or live aheadActive).
    const bool fillProtected = id == kRebasedPlanes || id == kP13SourceRing
        || protectedFillIds_.count(id) != 0
        || (ow != nullptr && ow->aheadActive && ow->aheadActive(host_));
    if (!optionalFillsAllowed_ && ow != nullptr && ow->jobClass == JobClass::Fill && !fillProtected)
        return Fail(c, id, seq, AcquireCause::RegulatorDropped);
    // QKP slice C: a lane product AHEAD of the render frame (admitted above) is made by the lane's own claim, not twice.
    if (renderThread && v.IsDefault() && form == AcquireForm::Cpu && !laneAheadTried && lane_.aheadNow && lane_.read && haveSealed_ && seq > lastSeal_) {
        const auto ahead = lane_.aheadNow;
        lk.unlock();   // the lane runs its compute outside the memo lock (the lane's inputs may Acquire)
        const LaneSlotSource::AheadNowResult ar = ahead(id, seq);
        lk.lock();
        if (seq != 0 && droppedSeqs_.count(seq) != 0)
            return Fail(c, id, seq, AcquireCause::FrameReleased);
        if (ar.kind == LaneSlotSource::AheadNow::Claimed)
            return Fail(c, id, seq, AcquireCause::LanePending);
        if (ar.kind == LaneSlotSource::AheadNow::Declined && ar.ownerMayFill) {
            // C5-SKREDS (get-or-compute, OD 11-12 17:26 / 11-13 13:34): the lane cannot make it in its slots now, the owner fill may
            // (its inputs got-or-computed through this Acquire chain). As NotNode below: the lock was released, so start over with
            // the lane not asked again; with no owner fill of the key the lane's decline stands (visible, named).
            const OwnerFill* owNow = OwnerLocked(OwnerKey(id, form), v);
            if (owNow != nullptr && owNow->fill) {
                lk.unlock();
                return Acquire(id, seq, form, vIn, true);
            }
        }
        if (ar.kind == LaneSlotSource::AheadNow::Declined) {
            AcquireResult r = Fail(c, id, seq, AcquireCause::OwnerDeclined);
            if (ar.why != nullptr && ar.why[0] != '\0')
                lastCause_[id] += std::string(": ") + ar.why;
            return r;
        }
        if (ar.kind == LaneSlotSource::AheadNow::Ran) {
            LaneSlotSource::Read rd;
            // The lock was released: a lane unbind in that window leaves no read (the render thread owns UnbindLane / BindLane).
            if (lane_.read && lane_.read(id, seq, form, &rd) == LaneSlotSource::State::Present) {
                ++c.laneAheadMade;
                ++c.reusedLane;
                AcquireResult r;
                r.status = AcquireStatus::Reused;
                r.source = AcquireSource::LaneSlot;
                r.cpu = rd.cpu;
                r.cpuBytes = rd.cpuBytes;
                r.pin = rd.pin;
                ServedIfAtOrAfter(id, seq);
                return r;
            }
            return Fail(c, id, seq, AcquireCause::LanePending);   // told Ran but the slot is not readable yet: visible, retried
        }
        // NotNode: not a lane product. The lock was released, so the owner and the memo may have changed (an unbind erased the
        // owner map node; another thread inserted this key): start over through the normal path with the lane not asked again.
        lk.unlock();
        return Acquire(id, seq, form, vIn, true);
    }
    if (ow == nullptr || !ow->fill) {
        AcquireResult r = Fail(c, id, seq, AcquireCause::NoOwnerFill);
        if (IsReservedProduct(id))   // a fixed-table id whose product has not landed: say so, not just "no owner fill"
            lastCause_[id] += std::string(": reserved product id ") + ReservedProductName(id) + " (not landed, no owner)";
        return r;
    }
    // Review Point 4 (F183): range_unstamped (0) must never be treated as "unknown but equal" on range-sensitive products.
    // Enforce visibly whenever the owner explicitly requires range stamping, for kComposedVectors (id 34), or whenever a
    // range-sensitive product caller stamps F183 axes (planeForm / splitLaw) without stamping limited/full range.
    const bool rangeSensitiveF183 =
        ow->requireRangeStamp
        || id == kComposedVectors
        || ((id == kP10GrainSplit || id == kP10cGrainSplitChroma || id == kP13SourceRing)
            && (v.Axes() & (VariantKey::kAxisPlaneForm | VariantKey::kAxisSplitLaw)) != 0u);
    if (rangeSensitiveF183 && v.range == kRangeUnstamped) {
        AcquireResult r = Fail(c, id, seq, AcquireCause::VariantUndeclared);
        lastCause_[id] += ": range_unstamped";
        return r;
    }
    if ((v.Axes() & ~ow->variantAxes) != 0u || v.precision == kPrecisionFloat16)  // float16 is not 12-bit safe: every owner declines it, visibly (N2)
        return Fail(c, id, seq, AcquireCause::VariantUndeclared);
    if (ow->renderThreadOnly && !declaredRenderThread) {
        const auto baseIt = (v.IsDefault() && haveSealed_ && (!windowSet_ || seq > window_.current) && seq > lastSeal_)
            ? owners_.find(ownerKey) : owners_.end();
        if (baseIt != owners_.end() && baseIt->second.fill && !baseIt->second.renderThreadOnly
            && baseIt->second.canFillOffThread && baseIt->second.canFillOffThread(host_, seq)) {
            ow = &baseIt->second;
        } else {
            return Fail(c, id, seq, AcquireCause::WrongThread);
        }
    } else if (ow->renderThreadOnly && declaredRenderThread && laneAheadTried
        && v.IsDefault() && haveSealed_ && (!windowSet_ || seq > window_.current) && seq > lastSeal_) {
        const auto baseIt = owners_.find(ownerKey);
        if (baseIt != owners_.end() && baseIt->second.fill && !baseIt->second.renderThreadOnly
            && baseIt->second.canFillOffThread && baseIt->second.canFillOffThread(host_, seq)) {
            ow = &baseIt->second;
        }
    }
    uint64_t reserve = 0;
    const bool allowViewOnly = ow->view || ow->hybridViewOrOwned;
    if (form == AcquireForm::Gpu && !allowViewOnly) {
        if (!gpuPresent_)
            return Fail(c, id, seq, AcquireCause::NoGpuDispatcher);
        if (!gpuGranted_)
            return Fail(c, id, seq, AcquireCause::NoLedgerGrant);
        reserve = ow->reserveFor ? ow->reserveFor(v) : ow->reserveBytes;
        if (gpuBytes_ > gpuBudget_ || reserve > gpuBudget_ - gpuBytes_)
            return Fail(c, id, seq, AcquireCause::OverBudget);
    }
    const bool hybridCanAlloc = form == AcquireForm::Gpu && ow->hybridViewOrOwned && gpuPresent_ && gpuGranted_ && gpuDevice_ != nullptr;
    const uint64_t hybridAvail = (hybridCanAlloc && gpuBudget_ > gpuBytes_) ? (gpuBudget_ - gpuBytes_) : 0u;

    // G3: the owner fills it once, outside the lock (other keys proceed; readers of this key wait on the entry).
    const std::shared_ptr<Entry> e = std::make_shared<Entry>();
    e->state = Entry::Filling;
    e->seq = seq;
    e->id = id;
    e->gpuForm = form == AcquireForm::Gpu;
    e->filler = std::this_thread::get_id();
    e->frameScoped = ow->frameScoped;
    e->keep = ow->DeclaredHistory();
    e->ahead = haveSealed_ && seq > lastSeal_;
    e->epoch = epoch_;
    e->reserved = reserve;
    memo_[key] = e;
    gpuBytes_ += reserve;
    struct FillingEntryGuard {
        SkeletonMemo& memo;
        std::unique_lock<std::mutex>& lk;
        const Key& key;
        const std::shared_ptr<Entry>& entry;
        bool pushedFillingThread;
        bool armed;

        FillingEntryGuard(SkeletonMemo& m, std::unique_lock<std::mutex>& lock, const Key& k,
            const std::shared_ptr<Entry>& eRef) noexcept
            : memo(m), lk(lock), key(k), entry(eRef), pushedFillingThread(false), armed(true)
        {
        }
        FillingEntryGuard(const FillingEntryGuard&) = delete;
        FillingEntryGuard& operator=(const FillingEntryGuard&) = delete;

        void Disarm() noexcept { armed = false; }

        ~FillingEntryGuard() noexcept
        {
            if (!armed)
                return;
            if (pushedFillingThread) {
                auto& stack = FillingOnThisThread();
                if (!stack.empty() && stack.back().memo == &memo && !(stack.back().key < key) && !(key < stack.back().key))
                    stack.pop_back();
            }
            const bool ownedBefore = lk.owns_lock();
            if (!ownedBefore)
                lk.lock();
            if (entry->state != Entry::Ready) {
                if (!entry->orphaned) {
                    if (entry->gpuForm)
                        memo.gpuBytes_ -= entry->reserved;
                    entry->reserved = 0;
                }
                if (entry->state == Entry::Filling) {
                    entry->state = Entry::Declined;
                    entry->cause = (entry->orphaned || entry->epoch != memo.epoch_)
                        ? AcquireCause::FrameReleased
                        : AcquireCause::OwnerDeclined;
                }
                const auto self = memo.memo_.find(key);
                if (self != memo.memo_.end() && self->second == entry)
                    memo.memo_.erase(self);
            }
            memo.cv_.notify_all();
            if (!ownedBefore)
                lk.unlock();
        }
    } fillingGuard(*this, lk, key, e);
    ++c.ownerFillCalls;
    void* const acquireCaller = _ReturnAddress();
    const std::string acquireUnitName = ComputeOnce::Enabled() ? ("acquire:" + NameOfLocked(id)) : std::string();
    const OwnerFill fill = *ow;   // a copy: a replacement / an unbind during the fill does not invalidate it
    IOwnerGpuDevice* const gpuDevice = gpuDevice_;
    const void* const memoHost = host_;
    lk.unlock();
    OwnerFillRequest req;
    req.host = memoHost;
    req.id = id;
    req.seq = seq;
    req.form = form;
    req.variant = v;
    // R2 / COR-11: the one sanctioned GPU context (stack-allocated, zero heap alloc), for a non-view GPU fill
    // (or a hybrid fill when GPU + grant are active).
    StackOwnerGpuContext gpuContext;
    if (form == AcquireForm::Gpu && !fill.view && !fill.hybridViewOrOwned) {
        req.gpu = gpuContext.Emplace(gpuDevice, reserve);
    } else if (hybridCanAlloc) {
        req.gpu = gpuContext.Emplace(gpuDevice, hybridAvail);
    }
    OwnerFillOutput out;
    bool ok = false;
    FillingOnThisThread().push_back(FillingKey{ this, key });
    fillingGuard.pushedFillingThread = true;
    try {
        ok = fill.fill(req, *this, out);
    } catch (const std::exception& e) {
        ok = false;   // a throwing fill is a decline (counted, visible), never a stuck Filling entry
        out.pending = false;
        out.retryableDecline = false;
        if (out.declineReason.empty()) {
            try { out.declineReason = std::string("owner fill threw exception: ") + (e.what() ? e.what() : ""); } catch (...) {}
        }
    } catch (...) {
        ok = false;   // a throwing fill is a decline (counted, visible), never a stuck Filling entry
        out.pending = false;
        out.retryableDecline = false;
        if (out.declineReason.empty()) {
            try { out.declineReason = "owner fill threw exception"; } catch (...) {}
        }
    }
    FillingOnThisThread().pop_back();
    fillingGuard.pushedFillingThread = false;
    if (gpuContext)
        gpuContext->Close();   // a kept pointer gets nothing after the fill
    if (!ok && gpuContext && gpuContext->Refused() != 0 && out.declineReason.empty())
        out.declineReason = gpuContext->LastRefusal();   // a refused allocation is worded with the decline
    if (ok && form == AcquireForm::Cpu && out.bytes.empty()) { ok = false; out.pending = false; out.retryableDecline = false; }
    if (ok && form == AcquireForm::Gpu && !out.gpu.Valid()) { ok = false; out.pending = false; out.retryableDecline = false; }
    if (ok && fill.view && !fill.hybridViewOrOwned && out.gpu.bytes != 0) { ok = false; out.pending = false; out.retryableDecline = false; }
    lk.lock();
    AcquireCounters& c2 = counters_[id];
    if (gpuContext) {
        c2.gpuAllocMade += gpuContext->Made();
        c2.gpuAllocBytes += gpuContext->Used();
        c2.gpuAllocRefused += gpuContext->Refused();
    }
    AcquireCause cause = AcquireCause::None;
    if (!ok) {
        cause = out.lanePending ? AcquireCause::LanePending
              : (out.pending ? AcquireCause::ReadbackPending
              : (out.declineCause != AcquireCause::None ? out.declineCause
              : ((gpuContext && gpuContext->OverGrant())
                 ? AcquireCause::OverBudget : AcquireCause::OwnerDeclined)));
    }
    // W23-SK-M1: if the memo invalidated / bumped epoch / discarded this entry while the fill ran unlocked,
    // refuse the stale result cleanly (never publish stale epoch data, never increment filledAtRead, never call Served).
    const bool staleEpochFill = (e->epoch != epoch_);
    if (e->orphaned || staleEpochFill) {
        cause = AcquireCause::FrameReleased;
        if (out.declineReason.empty())
            out.declineReason = "frame invalidated while filling";
    }
    if (ok && cause == AcquireCause::None && form == AcquireForm::Gpu && !e->orphaned && out.gpu.bytes > 0) {
        if (!gpuGranted_)
            cause = AcquireCause::NoLedgerGrant;
        else if (out.gpu.bytes > e->reserved && gpuBytes_ - e->reserved + out.gpu.bytes > gpuBudget_)
            cause = AcquireCause::OverBudget;
    }
    if (!e->orphaned) {
        gpuBytes_ -= e->reserved;
        e->reserved = 0;
    }
    if (cause != AcquireCause::None) {
        e->state = Entry::Declined;
        e->cause = cause;
        e->declineReason = out.declineReason;
        const bool isMemoryCause = (cause == AcquireCause::OverBudget
            || cause == AcquireCause::NoLedgerGrant
            || cause == AcquireCause::NotPlannedAhead);
        const bool nonLatchedRetryable =
            cause == AcquireCause::ReadbackPending
            || cause == AcquireCause::LanePending
            || cause == AcquireCause::PresentsStalled
            || (cause == AcquireCause::OwnerDeclined && out.retryableDecline)
            || (isMemoryCause && (e->ahead || out.retryableDecline));
        if (nonLatchedRetryable) {
            // Non-latched async readback pending (S#1 / R1), retryable OwnerDeclined (P1-08), or retryable/ahead
            // memory refusal (Must-Fix #1): erase from memo_ BEFORE notifying waiters so concurrent waiters see
            // the cause while subsequent Acquire calls retry cleanly.
            const auto self = memo_.find(key);
            if (self != memo_.end() && self->second == e)
                memo_.erase(self);
        }
        cv_.notify_all();
        fillingGuard.Disarm();
        if (cause == AcquireCause::OverBudget && e->ahead && !e->orphaned) {
            // The s2.7 safety net: an AHEAD fill measured above its reserve is a plan miss. Its key is not kept declined, so the
            // frame is made at its own render; nothing already attached to a queued frame is released.
            ++c2.planMiss;
            const auto self = memo_.find(key);
            if (self != memo_.end() && self->second == e)
                memo_.erase(self);
            measuredBytes_[OwnerKey(id, form)] = out.gpu.bytes > measuredBytes_[OwnerKey(id, form)] ? out.gpu.bytes
                                                                                                    : measuredBytes_[OwnerKey(id, form)];
        }
        const std::string reason = out.declineReason;
        lk.unlock();
        out = OwnerFillOutput();   // released outside the lock
        lk.lock();
        if (staleEpochFill || e->epoch != epoch_) {
            AcquireResult staleFailed;
            staleFailed.source = AcquireSource::None;
            staleFailed.cause = AcquireCause::FrameReleased;
            return staleFailed;
        }
        AcquireResult failed = Fail(counters_[id], id, seq, cause);
        if (!reason.empty())
            lastCause_[id] += " (" + reason + ")";
        if (nonLatchedRetryable && e->ahead)
            lastCauseRetryableAhead_[id] = true;
        return failed;
    }
    {
        uint64_t& mb = measuredBytes_[OwnerKey(id, form)];   // the measured size, for AheadNeed (the cost ledger's input)
        const uint64_t got = form == AcquireForm::Gpu ? out.gpu.bytes : uint64_t(out.bytes.size());
        if (got > mb)
            mb = got;
        if (form == AcquireForm::Gpu && !e->orphaned) {
            // The measured fills one render frame HOLDS (AheadNeed's multiplier): the live results of this (product, form)
            // for `seq` in this epoch at this moment, this fill included (still Filling here). Results a seal released
            // (frame-scoped spots: a cadence repeat's earlier render of the seq) are no longer in the memo, so a repeat
            // render never adds to the count (r2 MUST-1).
            // COR-11: Key::operator< sorts lexicographically by (id, seq, form, variant) and VariantKey{} is the
            // unsigned all-zero minimum, so all GPU variants of (id, seq) form a contiguous range from lower_bound(lo).
            uint32_t held = 0;
            const Key lo{ id, seq, uint8_t(AcquireForm::Gpu), VariantKey() };
            for (auto it = memo_.lower_bound(lo);
                 it != memo_.end() && it->first.id == id && it->first.seq == seq && it->first.form == uint8_t(AcquireForm::Gpu);
                 ++it) {
                const Entry& x = *it->second;
                if (!x.orphaned && x.epoch == epoch_ && x.state != Entry::Declined)
                    ++held;
            }
            uint32_t& most = fillsPerFrame_[OwnerKey(id, form)];
            if (held > most)
                most = held;
        }
    }
    if (out.scope != OwnerFillOutput::Scope::FillDefault) {
        e->frameScoped = out.scope == OwnerFillOutput::Scope::Frame;   // per-result lifetime (design s2.3)
        e->releaseAfterRender = out.scope == OwnerFillOutput::Scope::AheadUntilRender;
    }
    // A zero-work view fill: a frame-scoped GPU view that allocated nothing and names the resource it views.
    const bool zeroWorkView = form == AcquireForm::Gpu && out.gpu.bytes == 0 && out.gpu.resource != nullptr
                           && (!gpuContext || gpuContext->Made() == 0) && e->frameScoped;
    const void* const viewedResource = out.gpu.resource;
    e->bytes = std::move(out.bytes);
    e->gpu = std::move(out.gpu);
    if (!e->orphaned) {
        if (e->gpuForm) {
            e->reserved = e->gpu.bytes;
            gpuBytes_ += e->gpu.bytes;
        }
        cpuBytes_ += e->bytes.size();
    }
    e->state = Entry::Ready;
    ++c2.filledAtRead;
    if (e->ahead)
        ++c2.aheadFilled;
    const bool invalidatedRecompute = !invalidatedKeys_.empty() && invalidatedKeys_.erase(key) != 0;
    if (invalidatedRecompute)
        ++c2.invalidatedRecompute;   // the frame was computed before the invalidation: counted apart
    cv_.notify_all();
    fillingGuard.Disarm();
    ServedIfAtOrAfter(id, seq);
    if (!acquireUnitName.empty() && NoteThisFillLocked(key, zeroWorkView, viewedResource, e->epoch))
        NoteAcquireFill(acquireUnitName, seq, form, v, acquireCaller);   // compute-once detector 2 (B1 fold-in): recorded only when filled
    return ResultOf(e, AcquireStatus::FilledAtRead);
}

void SkeletonMemo::NoteGpuRead(const AcquireResult& r, uint64_t fence)
{
    if (r.source != AcquireSource::Memo || !r.pin)
        return;
    std::lock_guard<std::mutex> g(mutex_);
    Entry* e = const_cast<Entry*>(static_cast<const Entry*>(r.pin.get()));
    if (fence > e->readFence)
        e->readFence = fence;
}

bool SkeletonMemo::CopyPublished(ProductId id, uint64_t seq, uint8_t* dst, size_t n, VariantKey v) const
{
    std::unique_lock<std::mutex> lk(mutex_);
    for (;;) {
        const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
        const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
        const auto it = memo_.find(Key{ id, seq, uint8_t(AcquireForm::Cpu), cv });
        if (it == memo_.end())
            return false;
        const std::shared_ptr<Entry> e = it->second;
        if (e->state == Entry::Filling) {
            if (e->waitingOnLane || WaitWouldCycleLocked(e, /*breakOnLaneWait=*/true))
                return false;
            const std::thread::id self = std::this_thread::get_id();
            waitingOn_[self] = e;
            cv_.wait(lk, [this, &e]() {
                return e->state != Entry::Filling || e->waitingOnLane
                    || WaitWouldCycleLocked(e, /*breakOnLaneWait=*/true);
            });
            waitingOn_.erase(self);
            if (e->state == Entry::Filling
                && (e->waitingOnLane || WaitWouldCycleLocked(e, /*breakOnLaneWait=*/true)))
                return false;
            continue;
        }
        if (e->state != Entry::Ready || e->epoch != epoch_
            || e->bytes.size() != n || dst == nullptr)
            return false;
        std::memcpy(dst, e->bytes.data(), n);
        return true;
    }
}

bool SkeletonMemo::TryCopyPublished(ProductId id, uint64_t seq, uint8_t* dst, size_t n, VariantKey v) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
    const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const auto it = memo_.find(Key{ id, seq, uint8_t(AcquireForm::Cpu), cv });
    if (it == memo_.end())
        return false;
    const std::shared_ptr<Entry> e = it->second;
    if (e->state != Entry::Ready || e->epoch != epoch_
        || e->bytes.size() != n || dst == nullptr)
        return false;
    std::memcpy(dst, e->bytes.data(), n);
    return true;
}

void SkeletonMemo::LaneWaitGuard::Release()
{
    if (memo_ == nullptr || !entryPin_)
        return;
    {
        std::lock_guard<std::mutex> g(memo_->mutex_);
        Entry* e = static_cast<Entry*>(entryPin_.get());
        e->waitingOnLane = false;
    }
    entryPin_.reset();
    memo_ = nullptr;
}

SkeletonMemo::LaneWaitGuard SkeletonMemo::EnterLaneWait(ProductId id, uint64_t seq, AcquireForm form, VariantKey v)
{
    std::shared_ptr<Entry> found;
    {
        std::lock_guard<std::mutex> g(mutex_);
        const OwnerFill* ow = OwnerLocked(OwnerKey(id, form), v);
        const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
        const auto it = memo_.find(Key{ id, seq, uint8_t(form), cv });
        if (it != memo_.end() && it->second->state == Entry::Filling
            && it->second->filler == std::this_thread::get_id()) {
            found = it->second;
            found->waitingOnLane = true;
            cv_.notify_all();
        }
    }
    return found ? LaneWaitGuard(this, std::static_pointer_cast<void>(found)) : LaneWaitGuard();
}

bool SkeletonMemo::HasLaneWaiter(ProductId id, uint64_t seq, AcquireForm form, VariantKey v) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const OwnerFill* ow = OwnerLocked(OwnerKey(id, form), v);
    const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const auto it = memo_.find(Key{ id, seq, uint8_t(form), cv });
    return it != memo_.end() && it->second->state == Entry::Filling && it->second->waitingOnLane;
}

size_t SkeletonMemo::CopyPublishedPrefix(
    ProductId id, uint64_t seq, uint8_t* dst, size_t maxBytes,
    VariantKey v, size_t* outTotalBytes) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
    const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const auto it = memo_.find(Key{ id, seq, uint8_t(AcquireForm::Cpu), cv });
    if (it == memo_.end() || it->second->state != Entry::Ready || it->second->epoch != epoch_
        || it->second->bytes.empty() || dst == nullptr || maxBytes == 0)
        return 0;
    const size_t total = it->second->bytes.size();
    if (outTotalBytes)
        *outTotalBytes = total;
    const size_t toCopy = total < maxBytes ? total : maxBytes;
    std::memcpy(dst, it->second->bytes.data(), toCopy);
    return toCopy;
}

AcquireResult SkeletonMemo::TryReadPublishedCpu(ProductId id, uint64_t seq, VariantKey vIn) const
{
    std::unique_lock<std::mutex> lk(mutex_);
    const uint32_t ownerKey = OwnerKey(id, AcquireForm::Cpu);
    const OwnerFill* ow = OwnerLocked(ownerKey, vIn);
    const VariantKey v = vIn.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const Key key{ id, seq, uint8_t(AcquireForm::Cpu), v };

    const auto it = memo_.find(key);
    if (it != memo_.end() && it->second->state == Entry::Ready && it->second->epoch == epoch_) {
        const_cast<SkeletonMemo*>(this)->ServedIfAtOrAfter(id, seq);   // clear stale lastCause_ only when seq >= failed seq
        return ResultOf(it->second, AcquireStatus::Reused);
    }

    const bool renderThread = OnRenderThreadLocked();
    if (renderThread && (v.IsDefault() || (lane_.matchesVariant && lane_.matchesVariant(id, v))) && lane_.read) {
        LaneSlotSource::Read rd;
        if (lane_.read(id, seq, AcquireForm::Cpu, &rd) == LaneSlotSource::State::Present && rd.cpu != nullptr && rd.cpuBytes > 0) {
            AcquireResult r;
            r.status = AcquireStatus::Reused;
            r.source = AcquireSource::LaneSlot;
            r.cpu = rd.cpu;
            r.cpuBytes = rd.cpuBytes;
            r.pin = rd.pin;
            const_cast<SkeletonMemo*>(this)->ServedIfAtOrAfter(id, seq);   // clear stale lastCause_ only when seq >= failed seq
            return r;
        }
    } else if (!renderThread && v.IsDefault() && lane_.copyPublished) {
        std::shared_ptr<std::vector<uint8_t>> copy = std::make_shared<std::vector<uint8_t>>();
        const auto fn = lane_.copyPublished;
        lk.unlock();
        const LaneSlotSource::State s = fn(id, seq, copy.get());
        if (s == LaneSlotSource::State::Present && !copy->empty()) {
            AcquireResult r;
            r.status = AcquireStatus::Reused;
            r.source = AcquireSource::LaneSlot;
            r.cpu = copy->data();
            r.cpuBytes = copy->size();
            r.pin = copy;
            lk.lock();
            const_cast<SkeletonMemo*>(this)->ServedIfAtOrAfter(id, seq);   // clear stale lastCause_ only when seq >= failed seq
            return r;
        }
    }
    return AcquireResult();
}

AcquireResult SkeletonMemo::TryReadPublishedGpu(ProductId id, uint64_t seq, VariantKey vIn) const
{
    std::unique_lock<std::mutex> lk(mutex_);
    const uint32_t ownerKey = OwnerKey(id, AcquireForm::Gpu);
    const OwnerFill* ow = OwnerLocked(ownerKey, vIn);
    const VariantKey v = vIn.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const Key key{ id, seq, uint8_t(AcquireForm::Gpu), v };
    const auto it = memo_.find(key);
    if (it != memo_.end() && it->second->state == Entry::Ready && it->second->epoch == epoch_) {
        const_cast<SkeletonMemo*>(this)->ServedIfAtOrAfter(id, seq);   // parity with TryReadPublishedCpu: clear stale lastCause_ on GPU hit
        return ResultOf(it->second, AcquireStatus::Reused);
    }
    if (OnRenderThreadLocked() && (v.IsDefault() || (lane_.matchesVariant && lane_.matchesVariant(id, v))) && lane_.read) {
        LaneSlotSource::Read rd;
        if (lane_.read(id, seq, AcquireForm::Gpu, &rd) == LaneSlotSource::State::Present && rd.gpu.Valid()) {
            AcquireResult r;
            r.status = AcquireStatus::Reused;
            r.source = AcquireSource::LaneSlot;
            r.gpu = rd.gpu;
            r.pin = rd.pin;
            const_cast<SkeletonMemo*>(this)->ServedIfAtOrAfter(id, seq);   // parity with TryReadPublishedCpu: clear stale lastCause_ on lane GPU hit
            return r;
        }
    }
    return AcquireResult();
}

bool SkeletonMemo::HasReadyCpu(ProductId id, uint64_t seq, VariantKey v, size_t* outBytes) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
    const VariantKey cv = v.Canonical(ow != nullptr ? ow->defaults : VariantKey());
    const auto it = memo_.find(Key{ id, seq, uint8_t(AcquireForm::Cpu), cv });
    const bool ok = it != memo_.end() && it->second->state == Entry::Ready && it->second->epoch == epoch_;
    if (ok && outBytes) *outBytes = it->second->bytes.size();
    return ok;
}

void SkeletonMemo::NoteAcquireFill(const std::string& unit, uint64_t seq, AcquireForm form, const VariantKey& v, const void* caller)
{
    const int64_t a = int64_t(form) + 1;
    const int64_t variantHash = static_cast<int64_t>(v.Canonical().Hash());
    ComputeOnce::Note(unit.c_str(), int64_t(seq), ComputeOnce::Variant(a, variantHash), nullptr, caller);
}

// A zero-work view of the same resource, in the same epoch, for one key is a re-publication across a frame-scope
// boundary, not a computation, so it is not noted. A view of a different resource (a second upload) is still noted.
bool SkeletonMemo::NoteThisFillLocked(const Key& key, bool zeroWorkView, const void* resource, uint64_t epoch)
{
    if (!zeroWorkView)
        return true;
    const auto it = viewRecords_.find(key);
    if (it != viewRecords_.end() && it->second.resource == resource && it->second.epoch == epoch)
        return false;
    viewRecords_[key] = ViewRecord{ resource, epoch };
    while (viewRecords_.size() > kMaxViewRecords)
        viewRecords_.erase(viewRecords_.begin());   // the map is ordered by (id, seq, ...): bounded, never unbounded growth
    return true;
}

void SkeletonMemo::OnSeal(uint64_t seq)
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        if (haveSealed_ && seq < lastSeal_) {
            if (!numberingMayRestart_) {
                ReleaseIfLocked([](const Entry&) { return true; }, drop);   // the old numbering: nothing kept, nothing refused
                haveReleased_ = false;
                releasedThrough_ = 0;
            }
            viewRecords_.clear();   // the old numbering: no view record can match a new frame
            droppedSeqs_.clear();   // the old numbering: no dropped tombstone can match a new frame
            frameSplitForms_.clear();
            presented_ = 0;   // POD1-H3: backward sequence restart invalidates monotonic presented_
            presentKnown_ = false;
            presentNoted_ = false;
        }
        for (auto vr = viewRecords_.begin(); vr != viewRecords_.end();) {   // older frames cannot be re-acquired
            if (vr->first.seq < seq)
                vr = viewRecords_.erase(vr);
            else
                ++vr;
        }
        numberingMayRestart_ = false;   // after a BumpEpoch the older epoch's spots go below; this epoch's fills stay
        stalledAcrossBump_ = false;
        haveSealed_ = true;
        lastSeal_ = seq;
        ++seals_;
        // Single fused pass: previous frame-scoped views, older-epoch spots (BumpEpoch), and frames below the queue edge.
        const uint64_t ep = epoch_;
        const uint64_t edge = EdgeLocked(seq, 0);
        ReleaseIfLocked([this, seq, ep, edge](const Entry& e) {
            return e.frameScoped || e.epoch != ep
                || (e.releaseAfterRender ? (e.seq < seq) : (edge > 0 && e.seq < EdgeLocked(seq, e.keep)));
        }, drop);
        bumpedThisInterval_ = false;
        // POD1-M2: stale GPU entries with incomplete read fences must defer through retired_, never drop immediately.
        if (!stale_.empty()) {
            const uint64_t done = fenceCompleted_ ? fenceCompleted_() : 0u;
            for (auto& s : stale_) {
                if (s && s->gpuForm && s->state == Entry::Ready && s->readFence > done)
                    retired_.push_back(std::move(s));
                else
                    drop.push_back(std::move(s));
            }
            stale_.clear();
        }
        if (edge > 0) {
            if (!haveReleased_ || edge - 1u > releasedThrough_)
                releasedThrough_ = edge - 1u;
            haveReleased_ = true;
            for (auto dk = discardedInFlightKeys_.begin(); dk != discardedInFlightKeys_.end();)
            {
                if (dk->seq <= releasedThrough_)
                    dk = discardedInFlightKeys_.erase(dk);
                else
                    ++dk;
            }
            for (auto ds = droppedSeqs_.begin(); ds != droppedSeqs_.end();)
            {
                if (*ds <= releasedThrough_)
                    ds = droppedSeqs_.erase(ds);
                else
                    ++ds;
            }
            for (auto sf = frameSplitForms_.begin(); sf != frameSplitForms_.end();)
            {
                if (sf->first <= releasedThrough_)
                    sf = frameSplitForms_.erase(sf);
                else
                    ++sf;
            }
        }
        // Expire transient ahead-only retryable lastCause_ once the probed frame has reached render and sealed,
        // so an ahead probe that later ran via another path (e.g. CPU tap fallback) never lingers as a zombie fallback.
        for (auto ra = lastCauseRetryableAhead_.begin(); ra != lastCauseRetryableAhead_.end();) {
            const auto sit = lastCauseSeq_.find(ra->first);
            if (ra->second && (sit == lastCauseSeq_.end() || sit->second <= seq)) {
                const ProductId pid = ra->first;
                ra = lastCauseRetryableAhead_.erase(ra);
                lastCause_.erase(pid);
                lastCauseSeq_.erase(pid);
            } else {
                ++ra;
            }
        }
        if (lastCause_.empty())
            lastCauseEmpty_.store(true, std::memory_order_release);
        RetireCompletedLocked(drop);
    }
    drop.clear();
}

void SkeletonMemo::Clear()
{
    std::vector<std::shared_ptr<Entry>> drop;
    {
        std::lock_guard<std::mutex> g(mutex_);
        ReleaseIfLocked([](const Entry&) { return true; }, drop);
        viewRecords_.clear();
        if (!stale_.empty()) {
            const uint64_t done = fenceCompleted_ ? fenceCompleted_() : 0u;
            for (auto& s : stale_) {
                if (s && s->gpuForm && s->state == Entry::Ready && s->readFence > done)
                    retired_.push_back(std::move(s));
                else
                    drop.push_back(std::move(s));
            }
            stale_.clear();
        }
        discardedInFlightKeys_.clear();
        droppedSeqs_.clear();
        frameSplitForms_.clear();
        mixedPairFallbacks_ = 0;
        ++epoch_;
        epochAtomic_.fetch_add(1, std::memory_order_release);
        RetireCompletedLocked(drop);
        fillsPerFrame_.clear();   // a new graph measures its own occupancy (r2 MUST-1)
        haveReleased_ = false;
        releasedThrough_ = 0;
        haveSealed_ = false;
        presented_ = 0;   // POD1-H3: reset presented tracking on Clear()
        presentKnown_ = false;
        presentNoted_ = false;
        stalledAcrossBump_ = false;
        lastCause_.clear();
        lastCauseSeq_.clear();
        lastCauseEmpty_.store(true, std::memory_order_release);
    }
    drop.clear();
}

std::vector<std::string> SkeletonMemo::StatusLines() const
{
    std::lock_guard<std::mutex> g(mutex_);
    std::vector<std::string> lines;
    if (gpuForgotten_ != 0)
        lines.push_back("skeleton acquire: " + std::to_string(gpuForgotten_) + " owner GPU texture(s) (" + std::to_string(gpuForgottenBytes_)
                        + " bytes) were still pinned when the GPU device went: left to the device's teardown");
    for (const auto& kv : counters_) {
        const AcquireCounters& c = kv.second;
        std::string l = "skeleton acquire: " + NameOfLocked(kv.first) + " " + std::to_string(c.reusedLane + c.reusedMemo)
                        + " reused (lane " + std::to_string(c.reusedLane) + ", memo " + std::to_string(c.reusedMemo) + "), "
                        + std::to_string(c.filledAtRead) + " filled at read, " + std::to_string(c.Unavailable())
                        + " unavailable";
        if (c.planMiss != 0)
            l += "; plan miss " + std::to_string(c.planMiss);
        if (c.gpuAllocMade != 0 || c.gpuAllocRefused != 0)
            l += "; gpu textures made " + std::to_string(c.gpuAllocMade) + " (" + std::to_string(c.gpuAllocBytes)
                 + " bytes), refused " + std::to_string(c.gpuAllocRefused);
        if (c.aheadFilled != 0 || c.aheadReused != 0 || c.invalidatedRecompute != 0 || c.discarded != 0)
            l += "; ahead fills " + std::to_string(c.aheadFilled) + ", ahead reused " + std::to_string(c.aheadReused)
                 + ", recomputed after invalidation " + std::to_string(c.invalidatedRecompute) + ", discarded "
                 + std::to_string(c.discarded);
        if (c.sealComputed != 0 || c.sealReused != 0 || c.reusedLaneCopy != 0)
            l += "; seal computed " + std::to_string(c.sealComputed) + ", seal reused " + std::to_string(c.sealReused)
                 + ", copied off thread " + std::to_string(c.reusedLaneCopy);
        if (c.laneAheadMade != 0 || c.sealComputedReduced != 0 || c.workerReused != 0)
            l += "; lane frames: made ahead " + std::to_string(c.laneAheadMade) + ", seal computed reduced "
                 + std::to_string(c.sealComputedReduced) + ", worker reused " + std::to_string(c.workerReused);
        for (size_t k = 1; k < size_t(AcquireCause::CauseCount); ++k)
            if (c.unavailable[k] != 0)
                l += std::string("; ") + Token(AcquireCause(k)) + " " + std::to_string(c.unavailable[k]);
        lines.push_back(l);
    }
    if (planSet_ && !plan_.line.empty())
        lines.push_back("skeleton acquire: " + plan_.line);
    if (windowSet_)
        lines.push_back("skeleton acquire: window back " + std::to_string(keepFrames_) + ", ahead " + std::to_string(ahead_)
                        + ", history " + std::to_string(history_) + ", frames " + std::to_string(window_.Frames()) + ", epoch "
                        + std::to_string(epoch_) + (presentKnown_ ? ", presented " + std::to_string(presented_) : ", present facts not fed")
                        + (window_.wired != QueueWindowTerms::kAll ? "; not fed: " + NotFed(window_.wired) : std::string())
                        + "; " + AheadComputeText(window_));
    {
        std::string inv;
        for (size_t k = 0; k < size_t(InvalidateCause::Count); ++k)
            if (invalidations_[k] != 0)
                inv += std::string(inv.empty() ? "" : ", ") + InvalidateToken(InvalidateCause(k)) + " " + std::to_string(invalidations_[k]);
        if (!inv.empty())
            lines.push_back("skeleton acquire: invalidated (" + inv + ")");
    }
    if (!retired_.empty())
        lines.push_back("skeleton acquire: " + std::to_string(retired_.size()) + " released GPU spot(s) held for a pending read fence"
                        + (fenceCompleted_ ? "" : " (no fence completion source: held until teardown)"));
    if (kReservedProductCount != 0)
    {
        std::string reserved;
        for (ProductId r : kReservedProductIds)
            reserved += (reserved.empty() ? "" : ", ") + std::to_string(unsigned(r)) + " " + ReservedProductName(r);
        lines.push_back("skeleton acquire: reserved product ids (no owner yet): " + reserved);
    }
    if (refusals_ != 0)
        lines.push_back("skeleton acquire: owner registrations refused " + std::to_string(refusals_) + " (" + refusalText_ + ")");
    if (mixedPairFallbacks_ != 0)
        lines.push_back("skeleton acquire: mixed_pair_fallback_to_single " + std::to_string(mixedPairFallbacks_));
    return lines;
}

FrameSplitForm SkeletonMemo::LatchFrameSplitForm(uint64_t seq, uint8_t splitLaw, const char* fallbackReason)
{
    std::lock_guard<std::mutex> g(mutex_);
    const auto it = frameSplitForms_.find(seq);
    if (it != frameSplitForms_.end())
        return it->second;
    FrameSplitForm f;
    f.seq = seq;
    f.splitLaw = (splitLaw == kSplitLawMulti) ? kSplitLawMulti : kSplitLawSingle;
    f.fallbackReason = (fallbackReason != nullptr) ? fallbackReason : "";
    frameSplitForms_[seq] = f;
    while (frameSplitForms_.size() > kMaxViewRecords)
        frameSplitForms_.erase(frameSplitForms_.begin());
    return f;
}

FrameSplitForm SkeletonMemo::FrameSplitFormOf(uint64_t seq, bool* latchedOut) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const auto it = frameSplitForms_.find(seq);
    if (it != frameSplitForms_.end()) {
        if (latchedOut != nullptr)
            *latchedOut = true;
        return it->second;
    }
    if (latchedOut != nullptr)
        *latchedOut = false;
    FrameSplitForm def;
    def.seq = seq;
    def.splitLaw = kSplitLawSingle;
    def.fallbackReason = "";
    return def;
}

namespace
{
    inline bool IsAsciiDigit(char c)
    {
        return c >= '0' && c <= '9';
    }

    inline bool IsAsciiWordChar(char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_';
    }

    inline bool ConsumeSeqToken(const std::string& raw, size_t pos, size_t& afterOut)
    {
        if (pos >= raw.size() || !IsAsciiDigit(raw[pos]))
            return false;
        size_t j = pos;
        while (j < raw.size() && IsAsciiDigit(raw[j]))
            ++j;
        if (j < raw.size()) {
            if (IsAsciiWordChar(raw[j]))
                return false;
            if ((raw[j] == '.' || raw[j] == ':') && j + 1 < raw.size() && IsAsciiDigit(raw[j + 1]))
                return false;
        }
        afterOut = j;
        return true;
    }

    std::string StripPerFrameSeqTokens(const std::string& raw)
    {
        std::string out;
        out.reserve(raw.size());
        size_t i = 0;
        while (i < raw.size()) {
            size_t after = 0;
            if (raw.compare(i, 8, ", frame ") == 0 && ConsumeSeqToken(raw, i + 8, after)) {
                i = after;
                continue;
            }
            const bool atWordStart = (i == 0 || !IsAsciiWordChar(raw[i - 1]));
            if (atWordStart) {
                if (raw.compare(i, 10, "for frame ") == 0 && ConsumeSeqToken(raw, i + 10, after)) {
                    out += "for frame";
                    i = after;
                    continue;
                }
                if (raw.compare(i, 9, "of frame ") == 0 && ConsumeSeqToken(raw, i + 9, after)) {
                    out += "of frame";
                    i = after;
                    continue;
                }
                if (raw.compare(i, 17, "for source frame ") == 0 && ConsumeSeqToken(raw, i + 17, after)) {
                    out += "for source frame";
                    i = after;
                    continue;
                }
                if (raw.compare(i, 9, "at frame ") == 0 && ConsumeSeqToken(raw, i + 9, after)) {
                    out += "at frame";
                    i = after;
                    continue;
                }
                if (raw.compare(i, 13, "for sequence ") == 0 && ConsumeSeqToken(raw, i + 13, after)) {
                    out += "for sequence";
                    i = after;
                    continue;
                }
                size_t afterFrom = 0;
                size_t afterTo = 0;
                if (raw.compare(i, 5, "pair ") == 0
                    && ConsumeSeqToken(raw, i + 5, afterFrom)
                    && raw.compare(afterFrom, 4, " -> ") == 0
                    && ConsumeSeqToken(raw, afterFrom + 4, afterTo)) {
                    out += "pair";
                    i = afterTo;
                    continue;
                }
                if (raw.compare(i, 17, "confirmed cut at ") == 0 && ConsumeSeqToken(raw, i + 17, after)) {
                    out += "confirmed cut";
                    i = after;
                    continue;
                }
            }
            out.push_back(raw[i++]);
        }
        return out;
    }
}

std::vector<FallbackCatalog::Decision> SkeletonMemo::Decisions() const
{
    std::lock_guard<std::mutex> g(mutex_);
    std::vector<FallbackCatalog::Decision> out;
    for (const auto& kv : lastCause_) {
        FallbackCatalog::Decision d;
        d.id = kFallbackPrefix + NameOfLocked(kv.first);
        d.engaged = true;
        d.reason = StripPerFrameSeqTokens(kv.second);
        out.push_back(d);
    }
    return out;
}

std::string SkeletonMemo::LastCause(ProductId id) const
{
    std::lock_guard<std::mutex> g(mutex_);
    const auto it = lastCause_.find(id);
    return it == lastCause_.end() ? std::string() : it->second;
}

std::string SkeletonMemo::LastFallbackCause(ProductId id) const
{
    return StripPerFrameSeqTokens(LastCause(id));
}

bool SkeletonMemo::WaitWouldCycleLocked(const std::shared_ptr<Entry>& e, bool breakOnLaneWait) const
{
    const std::thread::id self = std::this_thread::get_id();
    const Entry* cur = e.get();
    for (size_t hops = 0; cur != nullptr && cur->state == Entry::Filling && hops <= waitingOn_.size(); ++hops) {
        if (cur->filler == self || (breakOnLaneWait && cur->waitingOnLane))
            return true;
        const auto w = waitingOn_.find(cur->filler);
        if (w == waitingOn_.end())
            return false;
        cur = w->second.get();
    }
    return false;
}

std::vector<SkeletonMemo::FillingKey>& SkeletonMemo::FillingOnThisThread()
{
    static thread_local std::vector<FillingKey> keys;
    return keys;
}

uint64_t SkeletonMemo::EdgeLocked(uint64_t seq, uint8_t entryKeep) const
{
    const uint64_t back = keepFrames_ > entryKeep ? keepFrames_ : entryKeep;
    uint64_t edge = seq >= back ? seq - back : 0u;
    if (presentKnown_) {
        const uint64_t hist = history_ > entryKeep ? history_ : entryKeep;
        const uint64_t pe = presented_ >= hist ? presented_ - hist : 0u;
        if (pe < edge)
            edge = pe;   // a frame not yet presented (minus its history readers) is still in the queue
    }
    return edge;
}

bool SkeletonMemo::ReleasedForOwnerLocked(uint64_t seq, const OwnerFill* ow) const
{
    if (!haveReleased_ || seq > releasedThrough_)
        return false;
    const uint8_t keep = ow != nullptr ? ow->DeclaredHistory() : uint8_t(0);
    if (keep == 0u || !haveSealed_)
        return true;
    return seq < EdgeLocked(lastSeal_, keep);
}

const OwnerFill* SkeletonMemo::OwnerLocked(uint32_t k, const VariantKey& v) const
{
    const auto vo = variantOwners_.find(VariantOwnerKey{ k, v.param0 });
    if (vo != variantOwners_.end())
        return &vo->second;
    const auto l = laneOwners_.find(k);
    if (l != laneOwners_.end())
        return &l->second;
    const auto m = owners_.find(k);
    return m != owners_.end() ? &m->second : nullptr;
}

void SkeletonMemo::RefreshHasAheadDemandsLocked()
{
    bool uncond = false;
    bool cond = false;
    auto note = [&uncond, &cond](const OwnerFill& f) {
        if (f.aheadDepth == 0)
            return;
        if (f.aheadActive)
            cond = true;
        else
            uncond = true;
    };
    ForEachMergedOwnerWithBypassLocked([&note](uint32_t, const OwnerFill& f, const OwnerFill* bypass) {
        note(f);
        if (bypass != nullptr)
            note(*bypass);
    });
    hasAheadDemands_.store(uncond, std::memory_order_release);
    hasConditionalAhead_.store(cond, std::memory_order_release);
}

SkeletonMemo::Registration SkeletonMemo::Register(ProductId id, AcquireForm form, const std::string& unit, OwnerFill fill, bool replace)
{
    std::lock_guard<std::mutex> g(mutex_);
    const std::string owner = OwnerUnitOf(id);
    const std::string what = NameOfLocked(id) + " (" + Token(form) + ") by " + unit;
    if (owner.empty()) {
        ++refusals_;
        refusalText_ = what + ": not in the product catalog";
        return Registration::NotInCatalog;
    }
    if (unit != owner) {
        ++refusals_;
        refusalText_ = what + ": owned by " + owner;
        return Registration::NotOwner;
    }
    if (fill.defaults.stage != 0) {
        ++refusals_;
        refusalText_ = what + ": an owner's own form is the source planes (stage 0)";
        return Registration::BadDefaults;
    }
    const uint32_t k = OwnerKey(id, form);
    bool had = false;
    if (fill.hasRequiredParam0) {
        const VariantOwnerKey vk{ k, fill.requiredParam0 };
        had = variantOwners_.count(vk) != 0;
        if (had && !replace) {
            ++refusals_;
            refusalText_ = what + ": already registered (replace explicitly)";
            return Registration::AlreadyRegistered;
        }
        variantOwners_[vk] = std::move(fill);
    } else {
        had = owners_.count(k) != 0;
        if (had && !replace) {
            ++refusals_;
            refusalText_ = what + ": already registered (replace explicitly)";
            return Registration::AlreadyRegistered;
        }
        owners_[k] = std::move(fill);
    }
    RefreshHasAheadDemandsLocked();
    return had ? Registration::Replaced : Registration::Registered;
}

AcquireResult SkeletonMemo::ResultOf(const std::shared_ptr<Entry>& e, AcquireStatus st)
{
    AcquireResult r;
    r.status = st;
    r.source = AcquireSource::Memo;
    if (!e->bytes.empty()) {
        r.cpu = e->bytes.data();
        r.cpuBytes = e->bytes.size();
    }
    r.gpu = e->gpu;
    r.pin = std::shared_ptr<const void>(e, e.get());
    return r;
}

std::string SkeletonMemo::NameOfLocked(ProductId id) const
{
    const auto it = names_.find(id);
    if (it == names_.end() && IsReservedProduct(id))
        return std::string(ReservedProductName(id));   // the plain token: also the stable Fallbacks id suffix
    return it != names_.end() ? it->second : "product " + std::to_string(id);
}

AcquireResult SkeletonMemo::Fail(AcquireCounters& c, ProductId id, uint64_t seq, AcquireCause cause)
{
    ++c.unavailable[size_t(cause)];
    lastCause_[id] = std::string(Token(cause)) + ", frame " + std::to_string(seq);
    lastCauseSeq_[id] = seq;
    lastCauseRetryableAhead_.erase(id);
    lastCauseEmpty_.store(false, std::memory_order_release);
    AcquireResult r;
    r.status = AcquireStatus::Unavailable;
    r.cause = cause;
    return r;
}

bool SkeletonMemo::IsPresentsStalledLocked() const
{
    return presentKnown_ && lastSeal_ > presented_
        && lastSeal_ - presented_ > uint64_t(window_.history) + uint64_t(window_.renderAhead) + 1u + uint64_t(ahead_);
}

bool SkeletonMemo::AheadCutByBudget(ProductId id, uint64_t seq, VariantKey vIn) const
{
    std::lock_guard<std::mutex> g(mutex_);
    if (!haveSealed_ || seq <= lastSeal_)
        return false;
    if (planSet_) {
        const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Gpu), vIn);
        if (ow == nullptr)
            ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), vIn);
        const VariantKey v = vIn.Canonical(ow != nullptr ? ow->defaults : VariantKey());
        uint16_t d = 0;
        if (plan_.Has(uint16_t(id), v.Hash(), &d) && seq - lastSeal_ > uint64_t(d)) {
            if (d < window_.aheadCompute)
                return true;
        }
    }
    return windowSet_ && window_.aheadBinding == AheadBinding::Budget
        && seq > lastSeal_ + uint64_t(window_.aheadCompute);
}

bool SkeletonMemo::CheckAheadAdmittedLocked(ProductId id, uint64_t seq, const VariantKey& v, AcquireCause& causeOut) const
{
    causeOut = AcquireCause::None;
    if (windowSet_ && haveSealed_ && seq > lastSeal_ + uint64_t(ahead_)) {
        causeOut = AcquireCause::NotQueued;
        return false;
    }
    if (windowSet_ && haveSealed_ && seq > lastSeal_ + uint64_t(window_.aheadCompute)) {
        causeOut = AcquireCause::NotPlannedAhead;
        return false;
    }
    if (planSet_ && haveSealed_ && seq > lastSeal_) {
        uint16_t d = 0;
        if (plan_.Has(uint16_t(id), v.Hash(), &d) && seq - lastSeal_ > uint64_t(d)) {
            causeOut = AcquireCause::NotPlannedAhead;
            return false;
        }
    }
    if (windowSet_ && haveSealed_ && seq > lastSeal_ && (stalledAcrossBump_ || IsPresentsStalledLocked())) {
        causeOut = AcquireCause::PresentsStalled;
        return false;
    }
    return true;
}

void SkeletonMemo::EvictStaleLocked(std::map<Key, std::shared_ptr<Entry>>::iterator it)
{
    Entry& e = *it->second;
    if (!e.orphaned) {
        if (e.gpuForm)
            gpuBytes_ -= e.reserved;
        else
            cpuBytes_ -= e.bytes.size();
        e.reserved = 0;
        e.orphaned = true;
    }
    stale_.push_back(it->second);
    memo_.erase(it);
}

void SkeletonMemo::RetireCompletedLocked(std::vector<std::shared_ptr<Entry>>& drop)
{
    if (retired_.empty())
        return;
    const uint64_t done = fenceCompleted_ ? fenceCompleted_() : 0u;   // no completion source: a noted read is never assumed done
    for (auto it = retired_.begin(); it != retired_.end();) {
        if ((*it)->readFence <= done) {
            drop.push_back(*it);
            it = retired_.erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace VpSkeleton
