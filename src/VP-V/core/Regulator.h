// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Indicator.h"
#include "Products.h"
#include "RobustStats.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Skeleton S5: the analysis-lane regulator (design B8, audit 25a 3.8/3.9). Render thread only.
//
// REG-1 (owner 2026-11-11 07:45, doc 91 C; doc 96 s3.1/s3.4 option B): the regulator is ONE overload alarm
// that can switch off only OPTIONAL FILL (IsOptionalFill below: P5, P6, P9, P10c, P12). The FIXED CORE SET
// (P1+P2/P2m, camera P7/P8, P3/P3b/P3r, resync/validity, frame quality P15/P16, P4+P11), every td.* product and
// P10 are never sheddable at any level: they are not steps of the ladder (Sheddable), so no back-off, floor,
// cut or late window can touch them. There is NO optical-flow quality step-down (the former OFA level is
// removed: it would change the vectors every consumer is calibrated to, doc 91 D / doc 96 s3.4 item 2).
// The GapScheduler (ordered lane jobs, transient chunking) is separate and unchanged.
//
// It keeps one number, the LANE level: how many steps of the ladder are granted: every sheddable (= optional
// fill) T0 product, then every T1, then every T2 (given order inside a tier). Level() is that number.
// A product below its lane step is shed: moved into the render when its
// fallback is identical (only with accounting), else dropped when it declares a reduced mode and the
// run is not deterministic, else forced live (it stays laned; the seal live-fills it when late, and
// the cost is charged). Products that may not be shed sit permanently at their full state.
//
// Once per window of frames (derived from the measured period, never a fixed rate) the 5th
// percentile of slack is compared with a margin built from the render-only time spread: below it the
// level halves (once per window), well above it for two windows the level grows by one. Header-only,
// pure C++14, deterministic: same inputs give the same decisions and traces.
namespace VpSkeleton {

enum class ProductState : uint8_t { Laned, MovedToRender, Dropped, ForcedLive };

enum class RegAction : uint8_t {
    None,
    BackOff,
    Grow,
    MoveToRender,
    MoveToLane,
    Drop,
    Restore,
    ForcedLive,
    ConservativeFloor,
    StepDownCut,
    StepDownMinor,
    SkipToNext,
    PinnedMin
};

struct RegProduct {
    ProductId id = kNoProduct;
    Tier tier = Tier::T0;
    bool identical = true;      // Variants::Identical: the in-render fallback gives the same content
    bool reducedMode = false;   // every consumer declares a reduced mode (the product may be dropped)
    double inRenderMs = 0.0;    // measured in-render cost
};

struct RegConfig {
    double windowSeconds = 2.0;
    double k = 2.0;
    double marginMinFrac = 0.02;   // of the frame period
    double hysteresisFrac = 0.05;
    int dwellWindows = 2;
    double backoff = 0.5;
    double emaLongAlpha = 0.1;
};

// REG-1: the optional fill set (doc 91 C 07:45; doc 96 s3.1 row "P5, P6, P9, P10c, P12, long pair" OPTIONAL
// FILL). Everything else is core, TD or held state and is never shed by the regulator. The long pair is a
// motion SERVICE (ProductCatalog.h ServiceProductRows, no ProductId), not a regulator product.
inline bool IsOptionalFill(ProductId id)
{
    return id == kP5MonitorTiles || id == kP6EntranceAhead || id == kP9CameraSmoothed ||
           id == kP10cGrainSplitChroma || id == kP12LightLevel;
}

struct RegTrace {
    uint64_t seq = 0;
    RegAction action = RegAction::None;
    ProductId id = kNoProduct;
    uint16_t level = 0;
    float slackLowMs = 0.f;
    float marginMs = 0.f;
    float predictedDeltaMs = 0.f;
};

// Monitoring only (CF-C REGULATOR): what the regulator has done since Configure, by class. The decisions
// themselves are unchanged.
struct RegCounts {
    uint64_t shed = 0;        // MoveToRender, Drop, ForcedLive
    uint64_t restored = 0;    // MoveToLane, Restore
    uint64_t levelDown = 0;   // BackOff, StepDownCut, StepDownMinor, ConservativeFloor
    uint64_t levelUp = 0;     // Grow
    uint64_t other = 0;       // SkipToNext, PinnedMin
    uint64_t invalidSamples = 0; // non-finite slackMs or renderOnlyMs ignored
};

inline const char* RegActionName(RegAction a)
{
    switch (a) {
        case RegAction::None: return "none";
        case RegAction::BackOff: return "back-off";
        case RegAction::Grow: return "grow";
        case RegAction::MoveToRender: return "moved into the render";
        case RegAction::MoveToLane: return "moved back to the lane";
        case RegAction::Drop: return "dropped";
        case RegAction::Restore: return "restored";
        case RegAction::ForcedLive: return "forced live";
        case RegAction::ConservativeFloor: return "conservative floor";
        case RegAction::StepDownCut: return "step-down at a cut";
        case RegAction::StepDownMinor: return "step-down at a minor change";
        case RegAction::SkipToNext: return "skipped to the next frame";
        case RegAction::PinnedMin: return "pinned at minimum";
    }
    return "none";
}

// One reviewable ledger line per regulator action (logged as it happens by the analysis lane).
inline std::string RegLedgerLine(const RegTrace& t)
{
    char b[160];
    std::snprintf(b, sizeof(b), " level %u slack5 %.2f ms margin %.2f ms delta %.2f ms", unsigned(t.level),
                  double(t.slackLowMs), double(t.marginMs), double(t.predictedDeltaMs));
    std::string out = "Regulator ledger: frame " + std::to_string((unsigned long long)t.seq) + " " +
                      RegActionName(t.action);
    if (t.id != kNoProduct)
        out += " product " + std::to_string(unsigned(t.id));
    return out + b;
}

class Regulator {
public:
    static constexpr size_t kTraceCapacity = 256;

    void Configure(const std::vector<RegProduct>& products, double framePeriodMs, bool deterministic,
                   const RegConfig& cfg = RegConfig())
    {
        cfg_ = cfg;
        det_ = deterministic;
        periodMs_ = framePeriodMs > 0.0 ? framePeriodMs : 1.0;
        items_.clear();
        for (const RegProduct& p : products) {
            Item it;
            it.p = p;
            items_.push_back(it);
        }

        // Ladder: tier order, given order inside a tier; only products that may be shed are steps.
        steps_.clear();
        t0Steps_ = 0;
        const Tier tiers[3] = { Tier::T0, Tier::T1, Tier::T2 };
        for (size_t t = 0; t < 3; ++t) {
            for (size_t i = 0; i < items_.size(); ++i) {
                if (items_[i].p.tier != tiers[t] || !Sheddable(items_[i].p))
                    continue;
                items_[i].step = int(steps_.size());
                steps_.push_back(i);
                if (t == 0)
                    ++t0Steps_;
            }
        }
        stepDownThisWindow_ = false;
        suppressedStepDowns_ = 0;
        laneSteps_ = steps_.size();
        maxLevel_ = uint16_t(laneSteps_);
        lane_ = uint16_t(laneSteps_);

        windowFrames_ = size_t((std::max)(8.0, std::floor(cfg_.windowSeconds * 1000.0 / periodMs_ + 0.5)));
        slack_.clear();
        render_.clear();
        slack_.reserve(windowFrames_);
        render_.reserve(windowFrames_);

        dwell_ = 0;
        ema_ = 0.0;
        emaInit_ = false;
        freeze_ = 0;
        marginMs_ = (std::max)(cfg_.marginMinFrac * periodMs_, 0.0);
        decisionMargin_ = marginMs_;
        lastSlackLow_ = 0.0;
        haveWindow_ = false;
        pinned_ = false;
        lastSeq_ = 0;
        traceCount_ = 0;
        counts_ = RegCounts();
        unfedFrames_ = 0;
    }

    // ---- per frame ------------------------------------------------------------------------------
    void OnFrame(uint64_t seq, double slackMs, double renderOnlyMs, bool deadlineMissed)
    {
        lastSeq_ = seq;
        unfedFrames_ = 0;
        if (windowFrames_ == 0)
            return;
        if (!std::isfinite(slackMs) || !std::isfinite(renderOnlyMs))
        {
            ++counts_.invalidSamples;
            return;
        }
        slack_.push_back(deadlineMissed && slackMs > 0.0 ? 0.0 : slackMs);
        render_.push_back(renderOnlyMs);
        if (slack_.size() >= windowFrames_)
            EndWindow(seq);
    }

    void OnIndicatorChange(VpIndicator::CounterMask changed)
    {
        const VpIndicator::CounterMask hard = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kGraph);
        if ((changed & hard) != 0) {
            if (lane_ > t0Steps_) {
                SetLane(uint16_t(t0Steps_), RegAction::ConservativeFloor, false);
            }
            else
                Trace(RegAction::ConservativeFloor, kNoProduct, 0.f);
        }
        else if ((changed & VpIndicator::Bit(VpIndicator::kContinuity)) != 0)
            StepDown(RegAction::StepDownMinor);
    }

    void OnCut() { StepDown(RegAction::StepDownCut); }

    // B4 S3 (doc 96 section 1 FINDING): a step-down taken WITHOUT the feed (an indicator change, a cut, a storm
    // hold) has no window to recover in, since only EndWindow grows and it needs OnFrame. Called once per
    // rendered frame: a window's worth of frames with no OnFrame and no hold in force counts as one calm window.
    // P6-rest audit S3 (lead decision 2026-11-11): the unfed recovery ramps EXACTLY like the fed path, one lane
    // step per cfg_.dwellWindows calm windows (products restored and traced per step), never a jump to full.
    // A fed regulator resets the count every frame, so its behaviour is unchanged.
    void OnUnfedFrame(bool held)
    {
        if (windowFrames_ == 0)
            return;
        if (held) {
            unfedFrames_ = 0;
            return;
        }
        if (++unfedFrames_ < windowFrames_)
            return;
        unfedFrames_ = 0;
        // Audit SHOULD 1: the once-per-window step-down latch is otherwise cleared only by EndWindow (fed); an unfed window
        // that elapsed is a window too, or every unfed step-down after the first is suppressed forever.
        stepDownThisWindow_ = false;
        pinned_ = false;
        if (lane_ < laneSteps_ && ++dwell_ >= cfg_.dwellWindows) {
            dwell_ = 0;
            SetLane(uint16_t(lane_ + 1), RegAction::Grow, false);
        }
    }
    // Frames since the last OnFrame (B4 S3).
    uint64_t UnfedFrames() const { return unfedFrames_; }

    // Per-window lateness delta of a laned product (from the runner/slot counters).
    void OnLaneLate(ProductId id, uint32_t lateFrames)
    {
        for (Item& it : items_)
            if (it.p.id == id) {
                it.lateFrames += lateFrames;
                return;
            }
    }

    // ---- queries --------------------------------------------------------------------------------
    ProductState StateOf(ProductId id) const
    {
        for (const Item& it : items_)
            if (it.p.id == id)
                return it.state;
        return ProductState::Laned;
    }
    uint16_t Level() const { return lane_; }
    uint16_t LaneLevel() const { return lane_; }
    // Cut / MINOR step-downs ignored because one already happened in this window.
    uint64_t SuppressedStepDowns() const { return suppressedStepDowns_; }
    uint16_t MaxLevel() const { return maxLevel_; }
    double MarginMs() const { return marginMs_; }
    bool PinnedAtMinimum() const { return pinned_; }
    size_t WindowFrames() const { return windowFrames_; }
    size_t T0StepCount() const { return t0Steps_; }

    std::vector<ProductId> Dropped() const { return IdsIn(ProductState::Dropped); }
    std::vector<ProductId> ForcedLiveIds() const { return IdsIn(ProductState::ForcedLive); }
    double ForcedChargedMs() const
    {
        double s = 0.0;
        for (const Item& it : items_)
            if (it.state == ProductState::ForcedLive)
                s += it.p.inRenderMs;
        return s;
    }
    // True while a T0 product runs in the render.
    bool T0InRender() const
    {
        for (const Item& it : items_)
            if (it.p.tier == Tier::T0 && it.state == ProductState::MovedToRender)
                return true;
        return false;
    }

    // Plain language; "" when nothing is reduced.
    std::string Notice() const
    {
        std::string out;
        // CB-B-7: products are named as the catalog names them (the registry's display name, else its token), never by bare number.
        auto list = [](const std::vector<ProductId>& v) {
            std::string s;
            for (size_t i = 0; i < v.size(); ++i)
                s += (i ? ", " : "") + NameOfProduct(v[i]);
            return s;
        };
        std::vector<ProductId> moved = IdsIn(ProductState::MovedToRender);
        const std::vector<ProductId> dropped = Dropped();
        const std::vector<ProductId> forced = ForcedLiveIds();
        if (!dropped.empty())
            out += "reduced: analysis products " + list(dropped) + " dropped";
        if (!moved.empty())
            out += std::string(out.empty() ? "" : "; ") + "moved into the render: products " + list(moved);
        if (!forced.empty()) {
            char b[48];
            std::snprintf(b, sizeof(b), "%.2f", ForcedChargedMs());
            out += std::string(out.empty() ? "" : "; ") + "forced live: products " + list(forced) +
                   ", charged " + b + " ms";
        }
        if (pinned_)
            out += std::string(out.empty() ? "" : "; ") + "analysis at minimum";
        return out;
    }

    // Oldest first; returns the number written.
    size_t Traces(RegTrace* out, size_t max) const
    {
        if (out == nullptr || max == 0)
            return 0;
        const size_t retained = traceCount_ < kTraceCapacity ? size_t(traceCount_) : kTraceCapacity;
        const size_t n = retained < max ? retained : max;
        const uint64_t first = traceCount_ - n;
        for (size_t k = 0; k < n; ++k)
            out[k] = trace_[size_t((first + k) % kTraceCapacity)];
        return n;
    }

    // Every action since Configure, never limited by the trace ring.
    RegCounts Counts() const { return counts_; }

    // Actions recorded since Configure.
    uint64_t TraceTotal() const { return traceCount_; }

    // The actions with index >= cursor that are still in the ring, oldest first; `lost` is the number of actions
    // after the cursor that were already overwritten. Returns the number written.
    size_t TracesSince(uint64_t cursor, RegTrace* out, size_t max, uint64_t& lost) const
    {
        lost = 0;
        if (cursor >= traceCount_)
            return 0;
        const uint64_t oldest = traceCount_ > kTraceCapacity ? traceCount_ - kTraceCapacity : 0;
        uint64_t first = cursor;
        if (first < oldest) {
            lost = oldest - first;
            first = oldest;
        }
        if (out == nullptr || max == 0)
            return 0;
        const uint64_t avail = traceCount_ - first;
        const size_t n = avail < max ? size_t(avail) : max;
        for (size_t k = 0; k < n; ++k)
            out[k] = trace_[size_t((first + k) % kTraceCapacity)];
        return n;
    }

    std::string SummaryLine() const
    {
        if (traceCount_ == 0)
            return "Regulator: active, no actions yet";
        const RegTrace& last = trace_[size_t((traceCount_ - 1) % kTraceCapacity)];
        std::string out = "Regulator: " + std::to_string((unsigned long long)counts_.shed) + " shed, " +
                          std::to_string((unsigned long long)counts_.restored) + " restored, " +
                          std::to_string((unsigned long long)counts_.levelDown) + " level down, " +
                          std::to_string((unsigned long long)counts_.levelUp) + " level up; last: " +
                          RegActionName(last.action) + " ";
        if (last.id != kNoProduct)
            out += "product " + std::to_string(unsigned(last.id)) + " ";
        return out + "at frame " + std::to_string((unsigned long long)last.seq);
    }

private:
    // The catalog name of a product (the plain registry: names do not depend on the period or queue); "product <n>" only for an id the
    // catalog does not declare (never reached for a declared product).
    static std::string NameOfProduct(ProductId id)
    {
        static const Registry reg = SkeletonProducts(false, false, 0.0, 0);
        if (reg.Has(id)) {
            const ProductDecl& d = reg.Get(id);
            if (d.name != nullptr && d.name[0] != '\0')
                return d.name;
            if (d.token != nullptr && d.token[0] != '\0')
                return d.token;
        }
        return "product " + std::to_string(unsigned(id));
    }

    struct Item {
        RegProduct p;
        int step = -1;                       // ladder index, -1: not a step (permanently full)
        ProductState state = ProductState::Laned;
        uint32_t lateFrames = 0;             // this window
        uint32_t lateWindows = 0;            // consecutive late windows
        uint32_t calmWindows = 0;            // consecutive calm windows (while lateShed)
        bool lateShed = false;
    };

    // REG-1: only optional fill may be a ladder step; core, td.* and P10 never are (doc 96 s3.4 option B).
    bool Sheddable(const RegProduct& p) const
    {
        return IsOptionalFill(p.id) && (p.identical || (p.reducedMode && !det_));
    }

    bool IsShed(const Item& it) const
    {
        if (it.step < 0)
            return false;
        return size_t(it.step) >= size_t(lane_) || it.lateShed;
    }

    std::vector<ProductId> IdsIn(ProductState s) const
    {
        std::vector<ProductId> v;
        for (const Item& it : items_)
            if (it.state == s)
                v.push_back(it.p.id);
        std::sort(v.begin(), v.end());
        return v;
    }

    void Trace(RegAction a, ProductId id, float delta)
    {
        RegTrace& t = trace_[size_t(traceCount_ % kTraceCapacity)];
        t.seq = lastSeq_;
        t.action = a;
        t.id = id;
        t.level = Level();
        t.slackLowMs = float(lastSlackLow_);
        t.marginMs = float(decisionMargin_);
        t.predictedDeltaMs = delta;
        ++traceCount_;
        switch (a) {
            case RegAction::MoveToRender:
            case RegAction::Drop:
            case RegAction::ForcedLive:
                ++counts_.shed;
                break;
            case RegAction::MoveToLane:
            case RegAction::Restore:
                ++counts_.restored;
                break;
            case RegAction::BackOff:
            case RegAction::StepDownCut:
            case RegAction::StepDownMinor:
            case RegAction::ConservativeFloor:
                ++counts_.levelDown;
                break;
            case RegAction::Grow:
                ++counts_.levelUp;
                break;
            case RegAction::SkipToNext:
            case RegAction::PinnedMin:
                ++counts_.other;
                break;
            case RegAction::None:
                break;
        }
    }

    void SetLane(uint16_t newLane, RegAction why, bool fresh)
    {
        if (newLane > laneSteps_)
            newLane = uint16_t(laneSteps_);
        const uint16_t old = lane_;
        lane_ = newLane;
        dwell_ = newLane < old ? 0 : dwell_;
        Trace(why, kNoProduct, 0.f);
        Recompute(fresh);
    }

    // A cut or MINOR change: one lane step, at most once per window (frequent slips must not flap drops).
    void StepDown(RegAction why)
    {
        if (stepDownThisWindow_) {
            ++suppressedStepDowns_;
            return;
        }
        stepDownThisWindow_ = true;
        if (lane_ > 0)
            SetLane(uint16_t(lane_ - 1), why, false);
        else
            Trace(why, kNoProduct, 0.f);
    }

    // Derives every product's state from the level (and the late step-downs). The move accounting:
    // a product moved into the render must fit, together with every product already moved, in
    // slackLow - margin of the last window; otherwise it is dropped (reduced mode, non-deterministic)
    // or forced live. `fresh` re-decides every shed product; otherwise only newly shed products are
    // decided and the others keep their state (no churn between windows).
    void Recompute(bool fresh)
    {
        const double budget = haveWindow_ ? lastSlackLow_ - decisionMargin_ : 0.0;
        std::vector<ProductState> next(items_.size(), ProductState::Laned);
        std::vector<bool> undecided(items_.size(), false);
        double cum = 0.0;
        for (size_t i = 0; i < items_.size(); ++i) {
            const Item& it = items_[i];
            if (!IsShed(it))
                continue;
            if (!fresh && it.state != ProductState::Laned) {
                next[i] = it.state;
                if (it.state == ProductState::MovedToRender)
                    cum += it.p.inRenderMs;
            }
            else
                undecided[i] = true;
        }
        // Highest tier (highest step) is decided first: it is moved first, the lowest tier is dropped first.
        for (size_t s = steps_.size(); s-- > 0;) {
            const size_t i = steps_[s];
            if (!undecided[i])
                continue;
            const RegProduct& p = items_[i].p;
            if (p.identical) {
                if (cum + p.inRenderMs <= budget + 1e-9) {
                    next[i] = ProductState::MovedToRender;
                    cum += p.inRenderMs;
                }
                else
                    next[i] = (p.reducedMode && !det_) ? ProductState::Dropped : ProductState::ForcedLive;
            }
            else
                next[i] = ProductState::Dropped;   // sheddable + non-identical implies reducedMode && !det
        }
        for (size_t i = 0; i < items_.size(); ++i) {
            Item& it = items_[i];
            if (it.state == next[i])
                continue;
            const ProductState from = it.state;
            it.state = next[i];
            const float cost = float(it.p.inRenderMs);
            switch (next[i]) {
            case ProductState::MovedToRender: Trace(RegAction::MoveToRender, it.p.id, cost); break;
            case ProductState::Dropped: Trace(RegAction::Drop, it.p.id, 0.f); break;
            case ProductState::ForcedLive: Trace(RegAction::ForcedLive, it.p.id, cost); break;
            case ProductState::Laned:
                if (from == ProductState::MovedToRender)
                    Trace(RegAction::MoveToLane, it.p.id, -cost);
                else
                    Trace(RegAction::Restore, it.p.id, from == ProductState::ForcedLive ? -cost : 0.f);
                break;
            }
        }
    }

    void EndWindow(uint64_t seq)
    {
        lastSeq_ = seq;
        stepDownThisWindow_ = false;
        std::vector<double> s(slack_);
        std::vector<double> r(render_);
        slack_.clear();
        render_.clear();
        // core/RobustStats.h (ND06): the FloorIndex rank rule, sorted[floor(q * (n - 1))], as the private Percentile was.
        const double slackLow = RobustStats::Quantile(s, 0.05, RobustStats::RankRule::FloorIndex);
        const double p50 = RobustStats::Quantile(r, 0.50, RobustStats::RankRule::FloorIndex);
        const double p99 = RobustStats::Quantile(std::move(r), 0.99, RobustStats::RankRule::FloorIndex);
        const double spread = (std::max)(0.0, p99 - p50);

        // Margin from the render-only spread; the long EMA is frozen after a back-off.
        const bool frozen = freeze_ > 0;
        const double cand = emaInit_ ? ema_ + cfg_.emaLongAlpha * (spread - ema_) : spread;
        const double useEma = frozen && emaInit_ ? ema_ : cand;
        const double floorMargin = cfg_.marginMinFrac * periodMs_;
        const double m = (std::max)(floorMargin, cfg_.k * useEma);
        const bool low = slackLow < m;

        haveWindow_ = true;
        lastSlackLow_ = slackLow;
        decisionMargin_ = m;

        if (frozen)
            --freeze_;
        if (low) {
            freeze_ = 1;   // this window and the next do not feed the EMA
            marginMs_ = emaInit_ ? (std::max)(floorMargin, cfg_.k * ema_) : m;
        }
        else if (!frozen) {
            ema_ = cand;
            emaInit_ = true;
            marginMs_ = m;
        }
        else
            marginMs_ = m;

        // Lateness of laned products: skip to N+1 now; a second late window steps that product down.
        bool lateChanged = false;
        for (Item& it : items_) {
            if (it.lateFrames > 0) {
                Trace(RegAction::SkipToNext, it.p.id, 0.f);
                ++it.lateWindows;
                it.calmWindows = 0;
                if (it.lateWindows >= 2 && it.step >= 0 && !it.lateShed) {
                    it.lateShed = true;
                    lateChanged = true;
                }
            }
            else {
                it.lateWindows = 0;
                if (it.lateShed && ++it.calmWindows >= uint32_t(cfg_.dwellWindows < 1 ? 1 : cfg_.dwellWindows)) {
                    it.lateShed = false;
                    it.calmWindows = 0;
                    lateChanged = true;
                }
            }
            it.lateFrames = 0;
        }

        if (low) {
            dwell_ = 0;
            if (lane_ > 0) {
                pinned_ = false;
                SetLane(uint16_t(std::floor(double(lane_) * cfg_.backoff)), RegAction::BackOff, true);
                return;
            }
            if (!pinned_) {
                pinned_ = true;
                Trace(RegAction::PinnedMin, kNoProduct, 0.f);
            }
        }
        else {
            pinned_ = false;
            if (slackLow >= m + cfg_.hysteresisFrac * periodMs_) {
                if (++dwell_ >= cfg_.dwellWindows && Level() < maxLevel_) {
                    dwell_ = 0;
                    SetLane(uint16_t(lane_ + 1), RegAction::Grow, false);
                    if (lateChanged)
                        Recompute(false);
                    return;
                }
            }
            else
                dwell_ = 0;
        }
        if (lateChanged)
            Recompute(false);
    }

    RegConfig cfg_;
    bool det_ = false;
    double periodMs_ = 1.0;
    std::vector<Item> items_;
    std::vector<size_t> steps_;      // ladder: item index per step, lowest first
    size_t laneSteps_ = 0;
    size_t t0Steps_ = 0;
    uint16_t lane_ = 0;              // granted lane steps
    uint16_t maxLevel_ = 0;
    bool stepDownThisWindow_ = false;
    uint64_t suppressedStepDowns_ = 0;
    size_t windowFrames_ = 0;
    std::vector<double> slack_;
    std::vector<double> render_;
    int dwell_ = 0;
    double ema_ = 0.0;
    bool emaInit_ = false;
    int freeze_ = 0;
    double marginMs_ = 0.0;          // the committed margin (frozen across a back-off)
    double decisionMargin_ = 0.0;    // the margin the last decision used
    double lastSlackLow_ = 0.0;
    bool haveWindow_ = false;
    bool pinned_ = false;
    uint64_t lastSeq_ = 0;
    std::array<RegTrace, kTraceCapacity> trace_{};
    uint64_t traceCount_ = 0;
    RegCounts counts_;
    uint64_t unfedFrames_ = 0;   // rendered frames since the last OnFrame (B4 S3)
};

} // namespace VpSkeleton
