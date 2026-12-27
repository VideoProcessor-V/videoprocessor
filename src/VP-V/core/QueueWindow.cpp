// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "QueueWindow.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <string>
#include <vector>

namespace VpSkeleton {

const char* Token(AheadBinding b)
{
    switch (b) {
    case AheadBinding::NoConsumer: return "no active ahead consumer";
    case AheadBinding::Consumer: return "consumer";
    case AheadBinding::Ceiling: return "ceiling";
    case AheadBinding::Queue: return "queue";
    case AheadBinding::Budget: return "budget";
    }
    return "?";
}

QueueWindow DeriveWindow(const QueueWindowTerms& t, uint64_t current, uint64_t epoch)
{
    const uint16_t R = (t.wired & QueueWindowTerms::kRenderAhead) ? t.renderAhead : uint16_t(0);
    const uint16_t P = (t.wired & QueueWindowTerms::kPresentLag) ? t.presentLag : uint16_t(0);
    const uint16_t H = (t.wired & QueueWindowTerms::kHistory) ? t.history : uint16_t(0);
    const uint16_t L = (t.wired & QueueWindowTerms::kLaneLead) ? t.laneLead : uint16_t(0);
    const uint16_t W = (t.wired & QueueWindowTerms::kLookAhead) ? t.lookAheadWalk : uint16_t(0);
    QueueWindow w;
    w.current = current;
    w.history = H;
    w.renderAhead = R;
    w.back = Sat16(uint32_t(H) + uint32_t(Max16(R, P)));
    w.ahead = Sat16(QueueFrames(0, L, W));
    // amendment 3: the computed depth, its binding term named.
    if (!(t.wired & QueueWindowTerms::kAheadNeed) || t.aheadNeed == 0) {
        w.aheadCompute = 0;
        w.aheadBinding = AheadBinding::NoConsumer;
    } else {
        uint16_t c = t.aheadNeed;
        AheadBinding b = AheadBinding::Consumer;
        if (kAheadCeiling < c) {
            c = kAheadCeiling;
            b = AheadBinding::Ceiling;
        }
        if (w.ahead < c) {
            c = w.ahead;
            b = AheadBinding::Queue;
        }
        w.aheadCompute = c;
        w.aheadBinding = b;
        w.aheadBy = t.aheadNeedBy != nullptr ? t.aheadNeedBy : "";
    }
    w.presentKnown = (t.wired & QueueWindowTerms::kPresentLag) != 0;
    w.presented = w.presentKnown && current >= P ? current - P : 0;
    w.epoch = epoch;
    w.wired = t.wired;
    return w;
}

uint16_t HistoryTermOf(const Graph* g, uint16_t fillHistory)
{
    uint32_t lag = 0;
    uint32_t sealLag = 0;
    if (g != nullptr) {
        for (const Node& n : g->nodes)
            for (uint8_t i = 0; i < n.inputCount && i < n.inputs.size(); ++i)
                if (n.inputs[i].lag > lag)
                    lag = n.inputs[i].lag;
        sealLag = g->maxSealLag;
    }
    const uint32_t edge = lag > fillHistory ? lag : fillHistory;
    return Sat16(edge + sealLag);
}

std::string NotFed(uint8_t wired)
{
    std::string out;
    auto add = [&out](const char* n) { out += (out.empty() ? "" : ", ") + std::string(n); };
    if (!(wired & QueueWindowTerms::kRenderAhead)) add("render-ahead depth");
    if (!(wired & QueueWindowTerms::kPresentLag)) add("present facts");
    if (!(wired & QueueWindowTerms::kHistory)) add("history");
    if (!(wired & QueueWindowTerms::kLaneLead)) add("lane lead");
    if (!(wired & QueueWindowTerms::kLookAhead)) add("look-ahead walk");
    if (!(wired & QueueWindowTerms::kAheadNeed)) add("ahead consumers");
    return out;
}

std::string AheadComputeText(const QueueWindow& w)
{
    std::string by;
    if (w.aheadBinding == AheadBinding::NoConsumer)
        by = Token(AheadBinding::NoConsumer);
    else
        by = std::string("by ") + (w.aheadBy != nullptr && w.aheadBy[0] ? w.aheadBy : "consumer");
    std::string bind;
    if (w.aheadBinding == AheadBinding::Ceiling)
        bind = "; ceiling " + std::to_string(kAheadCeiling);
    else if (w.aheadBinding == AheadBinding::Queue)
        bind = "; queue";
    else if (w.aheadBinding == AheadBinding::Budget)
        bind = "; budget";
    return "ahead compute " + std::to_string(w.aheadCompute) + " (" + by + bind + ")";
}

AheadDemand MaxAheadNeed(const std::vector<AheadDemand>& active)
{
    AheadDemand best;
    for (const AheadDemand& d : active)
        if (d.need > best.need)
            best = d;
    return best;
}

void SetAheadConsumers(QueueWindowTerms& t, const std::vector<AheadDemand>& active)
{
    const AheadDemand d = MaxAheadNeed(active);
    t.aheadNeed = d.need;
    t.aheadNeedBy = d.consumer != nullptr ? d.consumer : "";
    t.wired = uint8_t(t.wired | QueueWindowTerms::kAheadNeed);
}

PlanAheadFeed PlanAheadFeedOf(const QueueWindow& w, const std::vector<AheadDemand>& active)
{
    PlanAheadFeed f;
    for (const AheadDemand& d : active)
        if (d.need > 0)
            f.activeConsumers.push_back(d);
    f.queueAheadFrames = w.ahead;
    f.aheadComputeLimit = w.aheadCompute;
    return f;
}

uint16_t AheadComputeLimitOf(const PlanAheadFeed& f)
{
    uint16_t need = MaxAheadNeed(f.activeConsumers).need;
    if (need > f.aheadCeiling)
        need = f.aheadCeiling;
    return need < f.queueAheadFrames ? need : f.queueAheadFrames;
}

std::string WindowText(const QueueWindowTerms& t, const QueueWindow& w)
{
    auto term = [&t](uint8_t bit, uint16_t v) { return (t.wired & bit) ? std::to_string(v) : std::string("not fed"); };
    return "memo window: back " + std::to_string(w.back) + " (render-ahead " + term(QueueWindowTerms::kRenderAhead, t.renderAhead)
           + ", presented lag " + term(QueueWindowTerms::kPresentLag, t.presentLag) + ", history "
           + term(QueueWindowTerms::kHistory, t.history) + "), ahead " + std::to_string(w.ahead) + " (lane lead "
           + term(QueueWindowTerms::kLaneLead, t.laneLead) + ", look-ahead " + term(QueueWindowTerms::kLookAhead, t.lookAheadWalk)
           + "), frames " + std::to_string(w.Frames()) + "; " + AheadComputeText(w);
}

void WindowPeak::Sample(uint64_t nowUs, uint16_t v)
{
    while (!samples_.empty() && samples_.back().v <= v)
        samples_.pop_back();
    samples_.push_back(S{ nowUs, v });
    Expire(nowUs);
}

uint16_t WindowPeak::Value(uint64_t nowUs)
{
    Expire(nowUs);
    return samples_.empty() ? uint16_t(0) : samples_.front().v;
}

void WindowPeak::Expire(uint64_t nowUs)
{
    while (samples_.size() > 1 && nowUs > samples_.front().us && nowUs - samples_.front().us > windowUs_)
        samples_.pop_front();
}

void QueueWindowBoard::Publish(const QueueWindow& w)
{
    const uint64_t v = version_.load(std::memory_order_relaxed);
    version_.store(v + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    current_.store(w.current, std::memory_order_relaxed);
    back_.store(w.back, std::memory_order_relaxed);
    ahead_.store(w.ahead, std::memory_order_relaxed);
    history_.store(w.history, std::memory_order_relaxed);
    renderAhead_.store(w.renderAhead, std::memory_order_relaxed);
    aheadCompute_.store(w.aheadCompute, std::memory_order_relaxed);
    aheadBinding_.store(uint8_t(w.aheadBinding), std::memory_order_relaxed);
    presented_.store(w.presentKnown ? w.presented + 1u : 0u, std::memory_order_relaxed);
    epoch_.store(w.epoch, std::memory_order_relaxed);
    wired_.store(w.wired, std::memory_order_relaxed);
    version_.store(v + 2u, std::memory_order_release);
    published_.store(true, std::memory_order_release);
}

bool QueueWindowBoard::Read(QueueWindow* out) const
{
    if (!published_.load(std::memory_order_acquire) || out == nullptr)
        return false;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t v0 = version_.load(std::memory_order_acquire);
        if (v0 & 1u)
            continue;
        QueueWindow w;
        w.current = current_.load(std::memory_order_relaxed);
        w.back = back_.load(std::memory_order_relaxed);
        w.ahead = ahead_.load(std::memory_order_relaxed);
        w.history = history_.load(std::memory_order_relaxed);
        w.renderAhead = renderAhead_.load(std::memory_order_relaxed);
        w.aheadCompute = aheadCompute_.load(std::memory_order_relaxed);
        w.aheadBinding = AheadBinding(aheadBinding_.load(std::memory_order_relaxed));
        const uint64_t p = presented_.load(std::memory_order_relaxed);
        w.presentKnown = p != 0;
        w.presented = p != 0 ? p - 1u : 0u;
        w.epoch = epoch_.load(std::memory_order_relaxed);
        w.wired = wired_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version_.load(std::memory_order_relaxed) == v0) {
            *out = w;
            return true;
        }
    }
    return false;
}

const char* Token(JobClass c)
{
    switch (c) {
    case JobClass::Unpack: return "unpack";
    case JobClass::Fill: return "fill";
    case JobClass::Derived: return "derived";
    case JobClass::Slice: return "slice";
    case JobClass::Core: return "core";
    }
    return "?";
}

uint16_t AheadComputeAfterShorterQueue(const QueueWindow& w, int framesGivenUp)
{
    const int left = int(w.ahead) - (framesGivenUp > 0 ? framesGivenUp : 0);
    const uint16_t queued = left > 0 ? uint16_t(left) : uint16_t(0);
    return w.aheadCompute < queued ? w.aheadCompute : queued;
}

const char* Token(AheadStep s)
{
    switch (s) {
    case AheadStep::None: return "full ahead depth";
    case AheadStep::ReduceEarlyProducts: return "fewer products computed early";
    case AheadStep::FewerFramesAhead: return "fewer frames ahead";
    case AheadStep::ShorterQueue: return "shorter queue (total delay unchanged)";
    case AheadStep::AtLatencyFloor: return "ahead work limited by VRAM at the queue floor";
    }
    return "?";
}

bool AheadPlan::Has(uint16_t id, uint64_t variantHash, uint16_t* d) const
{
    const Entry* any = nullptr;
    for (const Entry& e : depth)
        if (e.id == id) {
            if (e.variantHash == variantHash) {
                if (d != nullptr)
                    *d = e.depth;
                return true;
            }
            if (e.variantHash == 0)
                any = &e;
        }
    if (any != nullptr && d != nullptr)
        *d = any->depth;
    return any != nullptr;
}

uint64_t AheadBytes(const AheadNeed& n, const std::vector<uint16_t>& depth)
{
    uint64_t b = 0;
    for (size_t i = 0; i < n.costs.size(); ++i) {
        const uint16_t back = n.costs[i].hasOwnBack ? n.costs[i].backFrames : n.window.back;
        const uint64_t aheadPerFrame = n.costs[i].aheadBytesPerFrame > 0u
            ? n.costs[i].aheadBytesPerFrame
            : n.costs[i].bytesPerFrame;
        b += n.costs[i].bytesPerFrame * (1u + uint64_t(back)) + aheadPerFrame * uint64_t(depth[i]);
    }
    return b;
}

std::vector<AheadPlan> AheadLadderStates(const AheadNeed& n)
{
    std::vector<AheadPlan> states;
    const uint16_t A = n.window.aheadCompute;   // amendment 3: the plan starts at the computed depth, never the whole queue
    std::vector<uint16_t> depth(n.costs.size(), A);
    uint16_t cap = A;
    DelayBudget::Plan queue = n.budgetFed ? DelayBudget::Compute(n.budget) : DelayBudget::Plan();
    const int startFrames = queue.queueFrames;
    std::string why;   // on the floor line: why S-C was not (or no longer) available
    auto push = [&](AheadStep s) {
        AheadPlan p;
        p.step = s;
        p.queue = queue;
        p.aheadCap = cap;
        for (size_t i = 0; i < n.costs.size(); ++i)
            p.depth.push_back(AheadPlan::Entry{ n.costs[i].id, n.costs[i].variant.Hash(), depth[i] });
        p.bytes = AheadBytes(n, depth);
        p.line = std::string("memo ahead plan: ") + Token(s) + " (queue "
                 + (queue.feasible ? std::to_string(queue.queueFrames) + " frame(s), padding " + std::to_string(int(queue.paddingMs + 0.5)) + " ms"
                                   : std::string("delay budget not fed"))
                 + ", ahead compute " + std::to_string(cap) + " of " + std::to_string(A) + ", need " + std::to_string(p.bytes >> 20)
                 + " MiB of " + std::to_string(n.grantBytes >> 20) + " MiB" + (s == AheadStep::AtLatencyFloor && !why.empty() ? "; " + why : "")
                 + ")";
        states.push_back(p);
    };
    push(AheadStep::None);
    for (JobClass cls : { JobClass::Fill, JobClass::Derived, JobClass::Slice })   // the shed order, written out (never enum values)
        for (size_t i = 0; i < n.costs.size(); ++i)
            if (n.costs[i].cls == cls && !n.costs[i].stepDownFrameByFrame && depth[i] != 0) {
                depth[i] = 0;
                push(AheadStep::ReduceEarlyProducts);
            }
    for (uint16_t d = A; d > 0; --d) {
        bool changed = false;
        for (size_t i = 0; i < n.costs.size(); ++i)
            if ((KeepsDeclaredDepth(n.costs[i].cls) || n.costs[i].stepDownFrameByFrame)
                && depth[i] >= d && uint32_t(d) - 1u >= n.costs[i].declaredDepth) {
                depth[i] = uint16_t(d - 1u);
                changed = true;
            }
        if (changed)
            push(AheadStep::FewerFramesAhead);
    }
    if (n.mode != QueueMode::Normal)
        why = "games / competitive queue: no shorter queue";
    else if (!n.budgetFed || !queue.feasible)
        why = "no shorter queue: delay budget not fed";
    else {
        const LowerQueueStep lower = n.lowerQueueStep ? n.lowerQueueStep : LowerQueueStep(DelayBudget::NextLowerQueueFrames);
        DelayBudget::Plan next;
        while (lower(n.budget, queue.queueFrames, &next) && next.feasible && next.queueFrames < queue.queueFrames) {
            queue = next;
            cap = AheadComputeAfterShorterQueue(n.window, startFrames - queue.queueFrames);
            for (uint16_t& d : depth)
                if (d > cap)
                    d = cap;
            push(AheadStep::ShorterQueue);
        }
        why = "queue at the delay budget's minimum";
    }
    push(AheadStep::AtLatencyFloor);
    return states;
}

AheadPlan PlanAheadLadder(const AheadNeed& n)
{
    const std::vector<AheadPlan> states = AheadLadderStates(n);
    for (const AheadPlan& p : states)
        if (p.step != AheadStep::AtLatencyFloor && p.bytes <= n.grantBytes)
            return p;
    return states.back();
}

QueueWindow WithAheadPlan(QueueWindow w, const AheadPlan& p)
{
    uint16_t deepest = 0;
    for (const AheadPlan::Entry& e : p.depth)
        if (e.depth > deepest)
            deepest = e.depth;
    if (p.aheadCap < deepest)
        deepest = p.aheadCap;
    if (!p.depth.empty() && deepest < w.aheadCompute) {
        w.aheadCompute = deepest;
        w.aheadBinding = AheadBinding::Budget;
    }
    return w;
}

std::vector<uint64_t> AheadLevels(const AheadNeed& n)
{
    std::vector<uint64_t> levels;
    for (const AheadPlan& p : AheadLadderStates(n))
        if (levels.empty() || p.bytes < levels.back())
            levels.push_back(p.bytes);
    return levels;
}

}  // namespace VpSkeleton
