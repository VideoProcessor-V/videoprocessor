// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The QUEUE WINDOW: which source frames are still "in the queue" for the skeleton (slice A of lead10/design-queue-keyed-products.md
// s2.2, amendment 2 s9.0 A1-A5). Owner 2026-11-14 08:33 EST: "Skeleton products have to be attached to the specific frame in the
// queue and be available when demanded earlier in the queue. Not all will be computed ahead, but that is what the scheduler is for."
// ONE derived object for the memo (lifetime, admission), the lane claim and the vector-engine lease map; no consumer keeps its own
// constant (coordinator 08:35).
//
// Every term is MEASURED or DERIVED, never configured (00-UNIVERSAL rule 6):
//   R renderAhead    Lifecycle::QueueDepth: frames the render-ahead plan keeps ahead of the present, rounded up
//   P presentLag     render seq - the last presented source seq, the highest sample of the SAME window the lane lead uses
//   H history        the largest input LAG edge onto a memo / lane product + the graph's maxSealLag + the owner fills' declared
//                    historyFrames (HistoryTermOf). NEVER Node::historyFull: record histories reach 223 frames (amendment M2).
//   L laneLead       the ONE published lane lead (the skeleton's min-window, RingSlotBudget-capped value; no second smoothing)
//   W lookAheadWalk  motion_ahead_frames (SettingsApplied): frames the walk covers BEYOND the queue (FramesInFlight.h)
// QueueFrames(R, L, W) = R + L + W is THE queue-frames derivation; QueueFramesFor (Products.h) and FramesInFlight's R + L + W part
// call it (amendment M1: no second, conflicting count).
// back  = H + max(R, P): frames behind the render frame still in the render-ahead / presenter queue, plus the history readers. R is
//         the planned lead of the queue the presenter drains, P what was actually presented (it contains the presents in flight):
//         the same frames, so the max, not the sum.
// ahead = L + W: the frames queued ahead plus the walk beyond them (amendment A1: the sum, max withdrawn).
// Frames() = back + 1 + ahead (the +1 is the frame being sealed; no other margin). An undelivered term is 0 and named "not fed".
// aheadCompute (amendment 3, OWNER question window 2026-11-14 ~09:10 / ~09:15 via the coordinator; supersedes the 11-08 "the lane
// runs the full queue depth"): how far ahead work is COMPUTED, separate from how many frames are QUEUED:
//   aheadCompute = min(max over ACTIVE consumers of their declared ahead need, kAheadCeiling, queue ahead); 0 with no active consumer.
// The queue terms (QueueFrames) and the keep window (the full queue back) do not change; a frame further down the queue is computed
// once when it comes within aheadCompute (get-or-compute-and-publish at that point).
// Pure C++14, no Windows, no GPU API.

#include "AheadCeiling.h"
#include "DelayBudget.h"
#include "ProductGraph.h"
#include "QueueFrames.h"
#include "SchedulerContract.h"
#include "VariantKey.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace VpSkeleton {

// The owner's ceiling on ahead COMPUTE (amendment 3), kAheadCeiling: AheadCeiling.h (one value for the window, S-3a's PlanAhead and the
// motion look-ahead lead). An upper bound, not a target (S-B may plan lower). The only named depth.

// What binds aheadCompute (shown: "ahead compute N (by <consumer>; ceiling 6 | budget | queue)").
enum class AheadBinding : uint8_t { NoConsumer, Consumer, Ceiling, Queue, Budget };

const char* Token(AheadBinding b);

struct QueueWindowTerms {
    enum : uint8_t { kRenderAhead = 1, kPresentLag = 2, kHistory = 4, kLaneLead = 8, kLookAhead = 16, kAheadNeed = 32,
                     kQueue = 31, kAll = 63 };
    uint16_t renderAhead = 0;    // R
    uint16_t presentLag = 0;     // P
    uint16_t history = 0;        // H
    uint16_t laneLead = 0;       // L
    uint16_t lookAheadWalk = 0;  // W
    // The largest ahead need any ACTIVE consumer declared (amendment 3) and who declared it; not wired = no active ahead consumer.
    uint16_t aheadNeed = 0;
    const char* aheadNeedBy = "";
    uint8_t wired = 0;           // the terms delivered
};

struct QueueWindow {
    uint64_t current = 0;        // the render frame the window was derived at
    uint16_t back = 0;           // H + max(R, P)
    uint16_t ahead = 0;          // L + W (frames QUEUED ahead: admission, keep)
    uint16_t aheadCompute = 0;   // min(declared need, kAheadCeiling, ahead): how far ahead work is COMPUTED (amendment 3)
    AheadBinding aheadBinding = AheadBinding::NoConsumer;
    const char* aheadBy = "";    // the binding consumer (when it is the consumer's need)
    uint16_t history = 0;        // H
    uint16_t renderAhead = 0;    // R (the no-present release edge is current - (H + R))
    bool presentKnown = false;   // P was delivered (the presented edge can be used)
    uint64_t presented = 0;      // the last presented source seq (valid when presentKnown)
    uint64_t epoch = 0;          // the invalidation epoch (a discontinuity bumps it)
    uint8_t wired = 0;
    uint32_t Frames() const { return uint32_t(back) + 1u + uint32_t(ahead); }
};

inline uint16_t Max16(uint16_t a, uint16_t b) { return a > b ? a : b; }
inline uint16_t Sat16(uint32_t v) { return v > 0xFFFFu ? uint16_t(0xFFFFu) : uint16_t(v); }

// Undelivered terms read 0 (their floor) and are named by NotFed.
QueueWindow DeriveWindow(const QueueWindowTerms& t, uint64_t current, uint64_t epoch);

// H from a graph (amendment A2): the largest input LAG edge of any node, plus the graph's maxSealLag, plus the owner fills' declared
// history. A product's OWN record history (Node::history / historyFull, up to 223 frames) is not a reader lag and never counts.
// Null graph = no lag edges (the fills' history and nothing else).
uint16_t HistoryTermOf(const Graph* g, uint16_t fillHistory);

// The terms not delivered, for the status lines ("" = all fed).
std::string NotFed(uint8_t wired);

// "ahead compute N (by <consumer>; ceiling 6 | budget | queue)" (amendment 3; Ctrl+Alt+D always, Ctrl+I / Config when a cap binds).
std::string AheadComputeText(const QueueWindow& w);

// The largest declared ahead need of the ACTIVE consumers (amendment 3) and who declared it, for QueueWindowTerms::aheadNeed /
// aheadNeedBy. Empty = no active ahead consumer (need 0).
struct AheadDemand { uint16_t need = 0; const char* consumer = ""; };
AheadDemand MaxAheadNeed(const std::vector<AheadDemand>& active);

// Feeds the ACTIVE consumers' declared needs into the terms (the largest one and who declared it; none = no active ahead consumer).
void SetAheadConsumers(QueueWindowTerms& t, const std::vector<AheadDemand>& active);

// Slice C wiring (lead 11; OD 11-14, design s10): what the window hands S-3a's PlanAhead (removed, owner Q1 2026-12-05; core/AdmissionTable.h AdmissionFacts::
// aheadFeed, this struct itself: no parallel consumer list there), so the scheduler computes the SAME ahead-compute limit as the window:
// the same active consumers with their declared needs, the same queue frames ahead (the window's ahead, the bound DeriveWindow applies)
// and the same ceiling (AheadCeiling.h). The window's own aheadCompute rides along and S-3a's AheadCompute checks both agree before any
// mode or budget step (a difference is drift, shown on its Ctrl+Alt+D line); S-3a's games / competitive zero and its S-B / S-C then only
// lower it, each shown.
// R3 (lead 12): the feed carries BOTH depths, each named for what it is:
//   queueAheadFrames   = L + W, the frames queued ahead (the window's ahead: the bound DeriveWindow applies; not L alone);
//   aheadComputeLimit  = min(max active consumer request, kAheadCeiling 6, queueAheadFrames): how far ahead work is COMPUTED.
struct PlanAheadFeed {
    std::vector<AheadDemand> activeConsumers;   // each active ahead consumer and its declared request (need 0 = not listed)
    uint16_t queueAheadFrames = 0;              // L + W: the frames queued ahead (the window's ahead)
    uint16_t aheadCeiling = kAheadCeiling;      // the one ceiling (never a second copy at the call site)
    uint16_t aheadComputeLimit = 0;             // the window's aheadCompute (before any plan): min(request, ceiling, queue)
};
PlanAheadFeed PlanAheadFeedOf(const QueueWindow& w, const std::vector<AheadDemand>& active);

// The ahead-compute limit applied to a feed (the law S-3a's AheadCompute implements; the wiring's drift check compares the two).
uint16_t AheadComputeLimitOf(const PlanAheadFeed& f);

// True when a cap (ceiling, queue or budget) binds: the Ctrl+I / Config status line is shown (no silent cap).
inline bool AheadComputeCapped(const QueueWindow& w)
{
    return w.aheadBinding == AheadBinding::Ceiling || w.aheadBinding == AheadBinding::Queue || w.aheadBinding == AheadBinding::Budget;
}

// "memo window: back B (render-ahead R, presented lag P, history H), ahead A (lane lead L, look-ahead W), frames F" (not fed named).
std::string WindowText(const QueueWindowTerms& t, const QueueWindow& w);

// The highest sample over the last `windowUs` (the P term: the same window the lane lead's min-window uses, its length passed by the
// caller). A sustained fall is taken once the window has passed; a rise at once. One writer (the render thread).
// Single-threaded (the render thread's Begin). The LAST sample is kept however old: a feed that stops (a stall) keeps its value
// until a new sample arrives, on purpose (the window must not shrink under a stalled present).
class WindowPeak {
public:
    explicit WindowPeak(uint64_t windowUs) : windowUs_(windowUs) {}
    void Sample(uint64_t nowUs, uint16_t v);
    uint16_t Value(uint64_t nowUs);
    bool Any() const { return !samples_.empty(); }
    void Reset() { samples_.clear(); }

private:
    struct S { uint64_t us; uint16_t v; };
    void Expire(uint64_t nowUs);
    uint64_t windowUs_;
    std::deque<S> samples_;   // decreasing values, increasing times
};

// The per-host snapshot the skeleton writes once per Begin and any thread reads (the vector-engine lease map, the scheduler).
// A seqlock over plain fields: a reader never sees a torn window. ONE writer (the render thread's Begin); any number of readers.
class QueueWindowBoard {
public:
    void Publish(const QueueWindow& w);
    // False before the first Publish (or a writer kept it busy): no window rather than a torn one.
    bool Read(QueueWindow* out) const;

private:
    std::atomic<uint64_t> version_{ 0 };
    std::atomic<bool> published_{ false };
    std::atomic<uint64_t> current_{ 0 }, presented_{ 0 }, epoch_{ 0 };
    std::atomic<uint16_t> back_{ 0 }, ahead_{ 0 }, history_{ 0 }, renderAhead_{ 0 }, aheadCompute_{ 0 };
    std::atomic<uint8_t> wired_{ 0 }, aheadBinding_{ 0 };
};

// ---- The S3 admission link (design s2.7, amendment A5; OWNER Q2 2026-11-14, verbatim: "Less compute ahead +/- shorten queue length
// or reduce what's calculated early") ----------------------------------------------------------------------------------------------
// A memory shortage is PLANNED away before frames are demanded, never met by eviction. The memo describes what its ahead work costs
// (SkeletonMemo::MakeAheadNeed); the scheduler's Configure-time admission (S-3a S3) plans the depth per product with THE ladder below
// (S3's PlanAhead, removed owner Q1 2026-12-05, called PlanAheadLadder: one copy of the law); the memo enforces the plan
// (SkeletonMemo::SetAheadPlan: beyond its
// planned depth = AcquireCause::NotPlannedAhead, made at its render) and asks the VRAM ledger for ONE LEVEL PER LADDER STEP
// (SkeletonMemo::GpuNeedLevels), so a short grant gives the largest plan that fits, never 0 (amendment M6).

// The class of an ahead job is the scheduler contract's VpSkeleton::JobClass (core/SchedulerContract.h, IC-2: Unpack, Core, Derived,
// Slice, Fill); there is one enum. The ladder's shed order is written out below, never taken from the enum values: S-A sheds Fill
// first, then Derived, then the ahead part of the TD Slice; Core and Unpack are never shed (R4), they keep at least the depth their
// consumers declared (S-B).
const char* Token(JobClass c);

// Core and Unpack are never shed for memory (SchedulerContract R4): S-B shrinks them only down to their declared depth.
inline bool KeepsDeclaredDepth(JobClass c) { return c == JobClass::Core || c == JobClass::Unpack; }

struct AheadCost {
    uint16_t id = 0;                // ProductId
    uint8_t form = 0;               // AcquireForm (0 CPU, 1 GPU)
    VariantKey variant;             // the variant costed (owner Q3: luma now, chroma when asked are separate costs; audit S11a)
    uint64_t bytesPerFrame = 0;     // GPU bytes one frame's spot holds (declared reserve, or measured when `measured`)
    uint64_t aheadBytesPerFrame = 0;// optional: GPU bytes per AHEAD frame when ahead storage is Compact/smaller (0 = bytesPerFrame)
    double msPerFrame = 0.0;        // compute cost from the cost ledger (0 = unknown)
    bool measured = false;
    JobClass cls = JobClass::Core;
    uint16_t declaredDepth = 0;     // the ahead depth the consumers declared (Core keeps at least this)
    uint16_t backFrames = 0;        // per-product retained history (used when hasOwnBack is true)
    bool hasOwnBack = false;
    bool stepDownFrameByFrame = false; // true: step ahead depth down 4, 3, 2, 1, 0 with Core instead of shedding entire class at once
};

// S-C asks the DELAY BUDGET for its next LOWER ladder step (core/DelayBudget.h is the ONE owner of the queue length, ADR-0020; design
// s2.7 S10): the same budget, so the TOTAL delay is unchanged (the padding makes it up) and look-ahead is lost; never below
// DelayBudget::kMinimumDepth. The ladder never does its own queue arithmetic. False = no lower step. The default is
// DelayBudget::NextLowerQueueFrames; a caller may wrap it (to count or log the steps), never replace the law.
using LowerQueueStep = std::function<bool(const DelayBudget::Inputs& budget, int currentFrames, DelayBudget::Plan* lower)>;

struct AheadNeed {
    QueueWindow window;
    uint64_t grantBytes = 0;          // the memo's VRAM ledger grant
    uint64_t heldBytes = 0;           // GPU bytes held now
    std::vector<AheadCost> costs;
    QueueMode mode = QueueMode::Normal;   // Games / Competitive: S-C is a no-op (their queues are already short), never a raise
    // The delay budget the scheduler plans the queue with (the user's one total delay and the MEASURED rates). Not fed = no S-C
    // step (the floor line says so). The 200 ms AVR-safe tier is its budgetMs: a ceiling the plan never exceeds, never a floor.
    DelayBudget::Inputs budget;
    bool budgetFed = false;
    LowerQueueStep lowerQueueStep;        // null = DelayBudget::NextLowerQueueFrames
};

// The frames ahead left when the queue gives up `framesGivenUp` look-ahead frames (S-C): the window's queued-ahead term loses them,
// so the computed depth is capped by what is still queued. Window arithmetic only; the queue length itself is DelayBudget's.
uint16_t AheadComputeAfterShorterQueue(const QueueWindow& w, int framesGivenUp);

enum class AheadStep : uint8_t { None, ReduceEarlyProducts, FewerFramesAhead, ShorterQueue, AtLatencyFloor };

const char* Token(AheadStep s);

struct AheadPlan {
    struct Entry { uint16_t id; uint64_t variantHash; uint16_t depth; };   // variantHash 0 = every variant of the product
    std::vector<Entry> depth;
    // The delay-budget plan this ahead plan assumes: DelayBudget::Compute(budget), each S-C step DelayBudget's next lower one (its
    // queueFrames, paddingMs: the total stays budgetMs). Not feasible (queueFrames 0) when the budget was not fed.
    DelayBudget::Plan queue;
    uint16_t aheadCap = 0;            // the computed-depth cap: the window's aheadCompute; S-C lowers it with the queue
    AheadStep step = AheadStep::None;
    uint64_t bytes = 0;               // what the plan needs (one ledger level)
    std::string line;                 // the visible line (Ctrl+I, Config status, Ctrl+Alt+D)
    // The planned depth of (id, variant): an exact variant entry, else the product's any-variant entry. False = not planned.
    bool Has(uint16_t id, uint64_t variantHash, uint16_t* d) const;
    bool Has(uint16_t id, uint16_t* d) const { return Has(id, 0, d); }
};

// The bytes a set of depths needs: every frame behind (back), the render frame, and the planned frames ahead.
uint64_t AheadBytes(const AheadNeed& n, const std::vector<uint16_t>& depth);

// Every state of THE step-down ladder, in order (the first is the full window; each later one takes one more step):
//   ReduceEarlyProducts  S-A: Fill products lose their ahead depth one at a time (catalog order), then Derived, then Slice; Core and
//                        Unpack keep their declared depth (memory changes how FAR ahead core is made, never WHETHER);
//   FewerFramesAhead     S-B: the Core / Unpack depth shrinks from the furthest frame inward, down to its declared depth;
//   ShorterQueue         S-C, last, Normal mode only, budget fed: DelayBudget's next lower ladder step (total delay unchanged), the
//                        ahead cap following the shorter queue; never below DelayBudget::kMinimumDepth, never a raise;
//   AtLatencyFloor       the final state when even the floor does not fit (shown; the refusal safety net then applies).
std::vector<AheadPlan> AheadLadderStates(const AheadNeed& n);

// The plan: the first ladder state that fits the grant; else the last (AtLatencyFloor).
AheadPlan PlanAheadLadder(const AheadNeed& n);

// The window as the PLAN leaves it (audit SHOULD 7, no silent cap): when the plan computes fewer frames ahead than the window's
// aheadCompute, aheadCompute is the plan's deepest depth and the binding is Budget ("ahead compute N (...; budget)", shown).
QueueWindow WithAheadPlan(QueueWindow w, const AheadPlan& p);

// One VRAM ledger level per ladder step (distinct byte needs, non-increasing; the governor grants the largest that fits).
std::vector<uint64_t> AheadLevels(const AheadNeed& n);

}  // namespace VpSkeleton
