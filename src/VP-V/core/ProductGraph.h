// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Indicator.h"
#include "Products.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Skeleton S0: the product graph (design doc 25 section B2/B3). Built from the active consumer
// declarations, the registry, the queue/render-ahead settings, the source dims and whether the
// card has an optical-flow engine. It holds the closure over inputs (each product once, in a
// deterministic topological order over lag-0 edges, ties by product id) and the fixed slot counts:
//
//   ring = history + 1 (the presented frame) + R (renders started, not presented)
//          + L (lane lead to render start; 0 for render-only) + q (1 lane-owned rejected buffer for
//          every lane backend; 0 for render-only) + 1 only when a consumer holds the next frame's
//          product through the presentation span (a pair consumer, audit 25a N8)
//   (a single-store product, ProductDecl::singletonStore, is the exception: ring = 2 buffers (ping-pong) whatever R and L are,
//   live pool = 0, lane-only, no live fill)
//   live pool = history + 1 + R (+1 for a held span product) + one spare per input reference held
//               by lane readers x lane jobs in flight (a late lane reader may pin a released live
//               buffer until its job ends; laneVisible views are excluded because lane readers read
//               the externally owned view directly and never pin a live-pool buffer):
//               every frame the render holds may be
//               a live fill (design B3 says R + 1; that leaves no live buffer for a history frame
//               that was itself filled live, so an in-render-only history product could not run)
//
// history = max(the product's own history, the largest lag any active node or consumer reads it at).
//
// Look-ahead (K0): an input may carry a LEAD (frames ahead). The effective lead of a node is
// min(its largest declared lead, laneLead - 1): the lane makes N+L when frame N starts rendering, so a
// reader that needs N+L would have zero slack; one frame less is what is safely there. A product read at lead k gets k more ring slots, and
// framesInFlight grows by the largest effective lead. When the queue cannot supply any lead (effective
// lead 0) the node resolves to its shortQueueSubstitute (a visible, non-identical reduced mode, recorded in
// Graph::reductions and listed by Graph::ReducedNodes()). An effective lead above 0 but below the declared lead
// is a PARTIAL lead (Graph::PartialLeadNodes(): both numbers are on the Node). Lead edges are not lag-0 edges: they play no part in the topological order.
// Everything is fixed at build (no per-frame allocation). A rebuild advances the Indicator's
// `graph` counter (GraphOwner); every node honours `graph`, so lane work from the old graph is
// rejected at the seal. Pure C++14.
namespace VpSkeleton {

enum class QueueMode : uint8_t { Normal, Games, Competitive };

// A single-store product (ProductDecl::singletonStore) is a ping-pong of this many buffers, whatever render-ahead and lane lead are.
constexpr unsigned kSingletonStoreBuffers = 2;

// A history depth the VRAM governor granted a governed-history product (VramGovernor.h PlanTiers) below its full
// depth. Carried in GraphSettings so the graph is built with it; a change is a rebuild (kRebuildHistory).
struct HistoryCap {
    ProductId id = kNoProduct;
    uint8_t history = 0;
    bool operator==(const HistoryCap& o) const { return id == o.id && history == o.history; }
    bool operator!=(const HistoryCap& o) const { return !(*this == o); }
};

struct GraphSettings {
    Dims dims;                    // source active picture
    uint8_t renderAhead = 0;      // R
    uint8_t laneLead = 1;         // L, measured to render start (0: backward pairs on arrival)
    uint8_t plannedAhead = 0;     // A11 (C1): planned frames after the take from delay setting (SystemRam ring sizing only)
    uint16_t queueDepth = 0;      // queue capacity in frames (derived from the fixed-ms queue)
    uint16_t lookAheadWalk = 0;   // frames the look-ahead walks copy out of the queue
    QueueMode queueMode = QueueMode::Normal;
    bool ofaPresent = true;       // the card has an optical-flow engine
    uint64_t cardProfileKey = 0;  // CardProfile identity (adapter LUID + driver), a rebuild trigger
    uint8_t laneJobsInFlight = 1; // jobs one lane producer may hold pins for at once (OFA: up to its fence)
    std::vector<HistoryCap> historyCaps;   // governed-history products running below their full depth (sorted by id)
};

struct Node {
    ProductId id = kNoProduct;
    ProductId declared = kNoProduct;   // the id a consumer asked for (differs when substituted)
    Backend backend = Backend::Cpu;
    Tier tier = Tier::T0;
    uint8_t history = 0;               // the granted depth (what the ring and live pool are sized for)
    uint8_t historyFull = 0;           // the depth without a governor cap: max(declared, largest lag read)
    uint8_t historyMin = 0;            // the lowest depth the governor may grant (== historyFull: not governed)
    bool orderedChain = false;         // ProductDecl::orderedChain
    bool singletonStore = false;       // ProductDecl::singletonStore (one persistent store, read at lag 1; never governed)
    bool heldState = false;            // ProductDecl::heldState (a record read at lag >= 1 only; no live pool, no live fill)
    bool holdsSpan = false;
    uint8_t ring = 0;
    uint8_t livePool = 0;
    uint8_t inputCount = 0;
    std::array<InputRef, kMaxInputs> inputs{};   // substituted ids
    VpIndicator::CounterMask reads = 0;          // the product's reads plus `graph`
    VpIndicator::CounterMask spanMask = 0;
    bool missingInputForm = false;
    uint8_t lead = 0;                 // effective look-ahead of this node (0 = none)
    uint8_t declaredLead = 0;         // what the product declared (lead < declaredLead and lead > 0: a partial lead)
    uint8_t leadRead = 0;             // the largest effective lead any node reads THIS product at
    bool shortQueue = false;          // stands in for a look-ahead product the queue cannot feed
    ProductId reducedFrom = kNoProduct;   // that look-ahead product (declared id) when shortQueue
    bool laneVisible = false;         // ProductDecl::laneVisible (a view the lane can read: never demotes a lane reader)
    uint8_t sealLag = 0;              // the final seal runs at N + sealLag (B3 X1; 0 = today; Competitive forces 0)
    uint8_t declaredSealLag = 0;      // ProductDecl::sealLag (differs from sealLag when Competitive forced 0)
    uint64_t bufferBytes = 0;
    uint64_t ringBytes = 0;   // lane ring buffers (0 for render-only)
    uint64_t liveBytes = 0;   // live pool, separate memory
};

enum RebuildReason : uint32_t {
    kRebuildNone = 0,
    kRebuildFirst = 1u << 0,
    kRebuildEra = 1u << 1,
    kRebuildSettings = 1u << 2,
    kRebuildFull = 1u << 3,
    kRebuildAxis = 1u << 4,       // only when the graph has re-based-plane products
    kRebuildQueue = 1u << 5,      // queue depth / mode, render-ahead depth, lane lead, walk
    kRebuildCard = 1u << 6,
    kRebuildDims = 1u << 7,
    kRebuildConsumers = 1u << 8,
    kRebuildHistory = 1u << 9,    // the governor granted a governed-history product another depth
};

// What a rebuild depends on. The `graph` counter itself is deliberately not part of it.
struct GraphKey {
    bool set = false;
    uint32_t era = 0;
    std::array<uint32_t, 4> settings{};   // kSettingsMotion..kSettingsOutput
    uint32_t full = 0;
    uint32_t rebaseH = 0;
    uint32_t rebaseV = 0;
    GraphSettings gs;
    uint64_t consumers = 0;               // fingerprint of the consumer declarations
};

// FNV-1a over the declarations (ids, consumed products, lags, flags), order-sensitive.
uint64_t ConsumerFingerprint(const std::vector<ConsumerDecl>& consumers);

GraphKey KeyOf(const VpIndicator::Stamp& stamp, const GraphSettings& gs,
               const std::vector<ConsumerDecl>& consumers);

// The reasons `after` needs a new graph over `before`. A FULL also moves both rebase counters
// (Indicator::MovedBy), which reports kRebuildFull only, not kRebuildAxis.
uint32_t RebuildReasons(const GraphKey& before, const GraphKey& after, bool hasRebasedPlane);

struct Graph {
    bool valid = false;
    const char* error = "";        // plain reason when invalid (shown in status by the caller)
    std::vector<Node> nodes;       // topological over lag-0 edges, ties by product id
    GraphSettings settings;
    ProductId errorProduct = kNoProduct;   // the product a slot-count overflow names (kNoProduct for other errors)
    std::string errorProductName;          // its token
    size_t framesInFlight = 0;     // audit 25a N6: sizes the Indicator's event ring
    uint64_t totalRingBytes = 0;
    uint64_t totalLiveBytes = 0;
    bool hasRebasedPlane = false;
    // One record per (asked, made) substitution because the queue is short. A node that was ALSO asked
    // for directly is still made as itself: the record, not the node, says what was reduced.
    struct Reduction {
        ProductId asked = kNoProduct;
        ProductId made = kNoProduct;
    };
    std::vector<Reduction> reductions;
    // WARNING level (never a reject): the EFFECTIVE lead reads of ordered-chain products in this graph (a reader whose lead the queue can
    // supply, reading a product that reads itself at lag >= 1). Such a reader cannot be sealed ahead and live-fills its reduced form
    // (Products.h kLeadChainWarning). Empty text = none. Shown on the analysis status lines and the Fallbacks list.
    std::vector<LeadChainRead> leadChainReads;
    std::string leadChainWarning;
    // B3 X1 seal lag: the deepest node sealLag. When above 0 every ring and live pool (single-store / held-state pools excepted) holds
    // maxSealLag more frames and releases run maxSealLag frames later (SlotTable::ReleaseAfter, AnalysisLane::OnFrameRetired), so a
    // frame and its ancestors stay until the final seal. 0 = today's sizes, byte for byte.
    uint8_t maxSealLag = 0;
    bool sealLagForcedZero = false;   // a product declares a seal lag and the mode (Competitive / lane lead 0) runs it at 0

    int IndexOf(ProductId id) const;
    bool Has(ProductId id) const { return IndexOf(id) >= 0; }
    // Nodes that stand in for a look-ahead product the queue cannot feed (plan 45: "camera: causal").
    // Lists a node even when it is also asked for directly; `reductions` names what was reduced.
    std::vector<const Node*> ReducedNodes() const;
    // Nodes whose look-ahead is shorter than declared but not zero (lead < declaredLead).
    std::vector<const Node*> PartialLeadNodes() const;
    // Nodes running below their full history because the budget could not fit it (visible reduced mode).
    std::vector<const Node*> HistoryReducedNodes() const;
    const Node* Find(ProductId id) const;
    // The reason for status / Fallbacks: `error` plus the product a slot-count overflow names.
    std::string ErrorText() const;
    size_t IndicatorCapacity() const;
};

// The product actually made for `id` on this card.
ProductId Resolve(const Registry& reg, ProductId id, bool ofaPresent);

// The largest lead any input of `d` declares.
uint8_t MaxDeclaredLead(const ProductDecl& d);

// The look-ahead the queue can supply to `d`: its declared lead capped by the lane lead (a render-only
// product has no lane, so none).
uint8_t EffectiveLead(const ProductDecl& d, const GraphSettings& gs);

// The seal lag `d` runs with (B3 X1): its declared sealLag, 0 under Competitive / lane lead 0 (low latency is lag 0 only) and for a
// render-only product (no lane result to wait for).
uint8_t SealLagOf(const ProductDecl& d, const GraphSettings& gs);

// Resolve with the queue: the no-engine substitute first, then the short-queue substitute for a
// look-ahead product that cannot get any lead. *shortQueue is set when the latter applied.
ProductId Resolve(const Registry& reg, ProductId id, const GraphSettings& gs, bool* shortQueue = nullptr);

Graph BuildGraph(const Registry& reg, const std::vector<ConsumerDecl>& consumers, const GraphSettings& gs);

// The configured queue's frames: R + L + the look-ahead walk (the term the record histories are derived from, Products.h). A
// GraphSettings overload of the 3-term VpSkeleton::QueueFrames (QueueFrames.h), which it reaches through QueueFramesFor.
inline unsigned QueueFrames(const GraphSettings& gs) { return QueueFramesFor(gs.renderAhead, gs.laneLead, gs.lookAheadWalk); }

// The visible cap note for the record histories of the products THIS graph holds ("" when none is capped or none is in the closure).
std::string GraphHistoryCapNote(const Graph& g, double sourcePeriodMs);

// Owns the current graph; rebuilds on a trigger and advances the Indicator's `graph` counter.
class GraphOwner {
public:
    const Graph& Current() const { return graph_; }
    const GraphKey& Key() const { return key_; }
    uint32_t Rebuilds() const { return rebuilds_; }
    uint32_t LastReasons() const { return lastReasons_; }

    // `stamp` = the Indicator stamp of the first unsealed frame; `fromSeq` = that frame. Returns the
    // rebuild reasons (0 = graph kept). `indicator` may be null (tests, Original pathway).
    uint32_t Update(const Registry& reg, const std::vector<ConsumerDecl>& consumers, const GraphSettings& gs,
                    const VpIndicator::Stamp& stamp, VpIndicator::Indicator* indicator, uint64_t fromSeq);

private:
    Graph graph_;
    GraphKey key_;
    uint32_t rebuilds_ = 0;
    uint32_t lastReasons_ = 0;
};

} // namespace VpSkeleton
