// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// NOTE (owner Q1, 2026-12-05): Admit / PlanAhead / Result and their helpers were never wired and are REMOVED; the description below is the design
// history of that table. What remains: AdmissionFacts, LatencyMode, ClassOf, TdOn, DemandFromGraph, CostMark.
// S-3a S3 (lead9/brief-S-3a-scheduler.md s4 S3; refs/122 S3; doc 91 C :79): the Configure-time admission table. Once per Configure (and per
// latency-mode change; never per window, doc 96 s3.1) it decides, from MEASURED ledger costs and the measured source rate: the class of each
// product, which products are admitted, and the TD slice ms the slot declares (SpareHost::SetBudget(budget, sliceMs) / SlotBudgetFeed::
// SetDeclaredSliceMs). Pure: S3 wiring (Config status / Ctrl+I lines through the existing VP-V status rows) waits for S2 on integ.
//
// Decisions (provenance, rule 17):
//  - FIXED CORE SET never shed for time: P1 + P2 (P2m), P7 / P8, P3, resync/validity, P15 / P16, P4 + P11 (doc 91 C :79, owner 2026-11-11 07:45).
//    Core is admitted even when its measured cost exceeds the budget (the overload arbiter, core/OverloadOrder.h, then steps visibly).
//  - Optional fill (P5, P6, P9, P10c, P12-as-job, long pair) admitted ONCE at Configure from the ledger (doc 91 C :79); an UNMEASURED optional
//    product is not admitted and says "not measured" (S3-T4; rule 5).
//  - P10 (grain split) is optional fill until <= 2 ms at 4K is proven, then core (doc 91 C :119 D7; coordinator 2026-11-14 08:22 via lead 10, Q4).
//  - TD's products (td.*, Slice class) are filled on ACTIVE-CONSUMER DEMAND only (owner correction 2026-11-15; present = the run-time graph
//    of the active consumers, DemandFromGraph). TD ON: the TD slice's own jobs, admitted with the slice and costed inside it; never optional
//    fill, never in the FillOff list, never shed (owner OD:391 2026-11-11 07:45 "never core, never TD"; 115 #47 / #59). TD OFF: no fill,
//    unless another active consumer depends on one; then it is filled FOR that consumer and is NOT shed either (owner decision 2026-11-15
//    06:58): Derived class, run right after its inputs with the chain that reads it, never optional fill, never in the FillOff list, in
//    standard and AVR-safe. Games (queue 1, owner answer 2026-11-15 via lead 18): such a demanded TD product is OPTIONAL (Fill class), so
//    games, which runs no optional fill, does not make it, and the line says so. A demanded TD product whose ONLY readers are optional
//    fills (no active consumer reads it directly; readers fed by DemandFromGraph with the consumers) follows them (S3A-STALE, owner answer
//    2026-11-15 via lead 18): Fill class, admitted with a reader, listed for FillOff, so it stops at the same step as its readers. Every id
//    has an explicit class (StaticClassOf).
//  - TD reserved slice: derived at Configure from the MEASURED remainder (budget - core), never a fixed number (coordinator 2026-11-14 08:22
//    via lead 10, Q3); below TD's minimum TD shows its reduced tier (the line says so). The 3090 "4K ~8 ms + P10" is a design figure, never
//    a constant here; 3090 numbers are estimates until a VP run there (feedback-no-waiting-on-3090) and are shown as "estimated".
//  - Latency modes: standard (250 ms) and AVR-safe (200 ms, a CEILING on total latency, never a floor) admit the same way; games (1 queued) =
//    backward products only, so no optional fill and no TD look-ahead slice (TD's backward-only tier); competitive (0) = no slot work at all
//    (IC-2 R9). Neither game mode is ever given queueing. kDesignDepth 4 is TD's full-strength need, not a queue floor or cap: below it TD
//    steps down visibly. Coordinator 2026-11-14 ruling via lead 11 (design s9 :168-176).
//  - Ahead compute (OD 11-14, design s10, supersedes "the lane runs the full queue depth" and kMaxLead 13). The feed carries BOTH, named
//    (lead 12 ruling R3): queueAheadFrames = L + W, the frames queued ahead of the render (DelayBudget / QueueFrames own it), and the
//    ahead-compute limit aheadComputeLimit = min(max active consumer request, kAheadCeiling 6 (core/AheadCeiling.h, the one value),
//    queueAheadFrames); 0 with no active consumer. 6 is a ceiling, not a target: PlanAhead may go lower under budget (S-B). The keep window
//    and the queue length are not this header's business and are unchanged.
//    Ctrl+Alt+D shows "ahead compute N (by <consumer>; ceiling 6 | budget | queue)". Held at the owner's 6 cap is the DESIGNED state, not a
//    downgrade (R3): a Ctrl+I info line only, no notice or fallback entry. A visible notice (Ctrl+I, Config status, one-time notice) only
//    when the consumer gets LESS than it requested within the cap (the queue or the budget bound it).
//  - "GPU tier" = the measured costs; the card name is a label only (rule 6). No literal rate, cadence or resolution (S3-T2).
// Pure C++14.

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/LaneSpareWork.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SchedulerContract.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace VpSkeleton {
namespace Admission {

constexpr size_t kProductCount = size_t(kSkeletonProductEnd);

// The ahead ceiling is VpSkeleton::kAheadCeiling (core/AheadCeiling.h; lead 12 ruling R3): one value, no local copy.
// The ahead consumers (TD, motion vectors, ...; each one's declared need, usually 4, TD 4 at full strength, up to 6 if required) and the
// frames queued ahead reach the admission as THE window's feed, QueueWindow.h PlanAheadFeed (built at wiring by PlanAheadFeedOf(window,
// active consumers)): one feed, no parallel consumer list here (C4 s3a MUST 1, 102b LCORE-QW-AHEAD-FEED-CALLER).

enum class LatencyMode : uint8_t { Standard = 0, AvrSafe, Games, Competitive };

inline const char* LatencyModeName(LatencyMode m)
{
    switch (m) {
    case LatencyMode::Standard: return "standard";
    case LatencyMode::AvrSafe: return "AVR-safe";
    case LatencyMode::Games: return "games";
    case LatencyMode::Competitive: return "competitive";
    }
    return "?";
}

struct AdmissionFacts {
    double periodMs = 0.0;                 // the MEASURED source period (1000 / captureRateHz; nominal only while unmeasured)
    double renderMs = 0.0;                 // the measured render EWMA (RenderBudget)
    double costMs[kProductCount] = {};     // the ledger's measured per-frame cost of each product at the current geometry
    bool measured[kProductCount] = {};     // costMs[i] is a measurement
    bool present[kProductCount] = {};      // the product is in the run-time graph (a node; DemandFromGraph): nothing else is admitted
    // Who reads each product (DemandFromGraph with the consumer declarations; S3A-STALE). Not fed = every demanded product counts as read
    // by an active consumer directly (never stopped with an optional reader).
    bool readersFed = false;
    bool consumerReads[kProductCount] = {};    // an ACTIVE consumer reads it directly (a feature: FillOff never switches it off)
    uint64_t readBy[kProductCount] = {};       // bit j: the graph node of product j reads it (any lag or lead)
    LatencyMode mode = LatencyMode::Standard;
    double tdMinMs = 0.0;                  // TD's own minimum tier (its ladder; 0 = TD not running)
    double tdWantMs = 0.0;                 // TD's wanted share (its full tier)
    bool p10Proven = false;                // the ledger row "P10 <= 2 ms at 4K" is recorded (Q4)
    bool estimated = false;                // the costs are estimates (no VP run on this card yet), shown
    // Ahead memory (owner answer via lead 11, 2026-11-14; lead10/design-queue-keyed-products.md s2.7): the VRAM ledger grant for ahead spots and
    // what one demanded ahead frame of each product holds (the s2.7 per-frame memo set at the current geometry, e.g. P13 luma 3 B/px ...).
    uint64_t vramGrantBytes = 0;           // 0 = no grant known: no ahead planning (the memo's own OverBudget refusal stays the backstop)
    uint64_t aheadBytes[kProductCount] = {};   // bytes per demanded ahead frame (0 = the product holds nothing ahead)
    // THE window's feed (QueueWindow.h PlanAheadFeed / PlanAheadFeedOf): the ACTIVE consumers with their declared needs, queueAheadFrames
    // (L + W, the frames queued ahead of the render; DelayBudget / QueueFrames own it, never fixed here) and the window's own
    // aheadComputeLimit (0 = not fed: no drift check).
    PlanAheadFeed aheadFeed;
    int queueBackFrames = 0;               // the window's back term (H + max(R, P)): frames behind the render each ahead product also holds
    int aheadMinFrames = 1;                // the core declared depth (S-B never shrinks Core / Unpack below it; the ladder's declaredDepth)
    int queueFrames = 0;                   // frames the queue holds now (the result while the ladder takes no S-C step)
    // S-C (the LAST step) is THE ladder's (QueueWindow.h PlanAheadLadder): DelayBudget's next lower step for the SAME delay budget (total delay
    // unchanged), never below DelayBudget::kMinimumDepth, standard / AVR-safe only, never a raise; games 1 and competitive 0 are never touched
    // (coordinator 2026-11-14 ruling, owner correction; lead10/design-queue-keyed-products.md s9 :168-176). Not fed = no S-C step (shown).
    // The 200 ms AVR-safe tier is its budgetMs: a CEILING owned by DelayBudget, never a floor.
    DelayBudget::Inputs delayBudget;
    bool delayBudgetFed = false;
};

// The class of a product at Configure: the static class, with P10 promoted to core once proven (Q4).
inline StaticClass ClassOf(ProductId id, const AdmissionFacts& f)
{
    if (id == kP10GrainSplit && f.p10Proven) return StaticClass{ JobClass::Core, true };
    return StaticClassOf(id);
}

// TD is ON when TD itself is an active consumer: it declares its tiers (tdMinMs / tdWantMs; both 0 = TD not running, AdmissionFacts).
inline bool TdOn(const AdmissionFacts& f) { return f.tdMinMs > 0.0 || f.tdWantMs > 0.0; }

// Consumer demand (owner correction 2026-11-15, C4 s3a): `present` is THE run-time graph's node set (ProductGraph.h BuildGraph over the
// ACTIVE consumers' declarations: a product is a node only when an active consumer's read reaches it, directly or as an input). The one
// mapping from the shared graph to the admission; an invalid graph demands nothing (its error is shown by the graph's owner).
inline void DemandFromGraph(const Graph& g, AdmissionFacts& f)
{
    for (size_t i = 0; i < kProductCount; ++i) f.present[i] = g.valid && g.Has(ProductId(i));
}

static_assert(kProductCount <= 64, "AdmissionFacts::readBy is a 64-bit mask of product ids");

// The same demand plus WHO reads each product (S3A-STALE, owner answer 2026-11-15 via lead 18): the graph's edges (each node's inputs, any
// lag or lead; substituted ids) give the product readers, the ACTIVE consumers' declarations the direct reads (a consumer that asked for a
// declared id reads the node made for it). An invalid graph demands nothing and no reader is fed.
inline void DemandFromGraph(const Graph& g, const std::vector<ConsumerDecl>& consumers, AdmissionFacts& f)
{
    DemandFromGraph(g, f);
    f.readersFed = g.valid;
    for (size_t i = 0; i < kProductCount; ++i) { f.consumerReads[i] = false; f.readBy[i] = 0; }
    if (!g.valid) return;
    for (const Node& n : g.nodes) {
        if (size_t(n.id) >= kProductCount) continue;
        for (size_t k = 0; k < n.inputCount && k < n.inputs.size(); ++k) {
            const size_t in = n.inputs[k].product;
            if (in < kProductCount) f.readBy[in] |= uint64_t(1) << n.id;
        }
    }
    for (const ConsumerDecl& c : consumers)
        for (size_t k = 0; k < c.count && k < c.consumes.size(); ++k) {
            const ProductId asked = c.consumes[k].product;
            for (const Node& n : g.nodes)
                if ((n.id == asked || n.declared == asked) && size_t(n.id) < kProductCount) f.consumerReads[n.id] = true;
        }
}

// The settings cost mark from measured ms at the 4K30 laptop reference (control-config rule 4: < 0.5 "+", 0.5-2 "++", > 2 "+++"; none untimed).
inline const char* CostMark(double ms, bool measured)
{
    if (!measured || !(ms >= 0.0)) return "";
    return ms < 0.5 ? "+" : (ms <= 2.0 ? "++" : "+++");
}

}   // namespace Admission
}   // namespace VpSkeleton
