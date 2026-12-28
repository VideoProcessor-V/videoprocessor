// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "ProductGraph.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace VpSkeleton {

uint64_t ConsumerFingerprint(const std::vector<ConsumerDecl>& consumers)
{
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (8 * i)) & 0xFFu;
            h *= 1099511628211ull;
        }
    };
    mix(consumers.size());
    for (const ConsumerDecl& c : consumers) {
        mix(c.id);
        mix(c.count);
        for (size_t k = 0; k < c.count && k < kMaxConsumes; ++k)
            mix((uint64_t(c.consumes[k].product) << 8) | c.consumes[k].lag);
        mix((c.holdsSpan ? 1u : 0u) | (c.hasReducedMode ? 2u : 0u) | (c.overflow ? 4u : 0u));
    }
    return h;
}

GraphKey KeyOf(const VpIndicator::Stamp& stamp, const GraphSettings& gs,
               const std::vector<ConsumerDecl>& consumers)
{
    GraphKey k;
    k.set = true;
    k.era = stamp.era;
    k.settings[0] = stamp.v[VpIndicator::kSettingsMotion];
    k.settings[1] = stamp.v[VpIndicator::kSettingsRebase];
    k.settings[2] = stamp.v[VpIndicator::kSettingsAnalysis];
    k.settings[3] = stamp.v[VpIndicator::kSettingsOutput];
    k.full = stamp.v[VpIndicator::kFull];
    k.rebaseH = stamp.v[VpIndicator::kRebaseH];
    k.rebaseV = stamp.v[VpIndicator::kRebaseV];
    k.gs = gs;
    k.consumers = ConsumerFingerprint(consumers);
    return k;
}

uint32_t RebuildReasons(const GraphKey& before, const GraphKey& after, bool hasRebasedPlane)
{
    if (!before.set)
        return kRebuildFirst;
    uint32_t r = 0;
    if (before.era != after.era)
        r |= kRebuildEra;
    if (before.settings != after.settings)
        r |= kRebuildSettings;
    const bool full = before.full != after.full;
    if (full)
        r |= kRebuildFull;
    if (!full && hasRebasedPlane && (before.rebaseH != after.rebaseH || before.rebaseV != after.rebaseV))
        r |= kRebuildAxis;
    const GraphSettings& a = before.gs;
    const GraphSettings& b = after.gs;
    const unsigned aRingLead = (std::max<unsigned>)(a.laneLead, a.plannedAhead > 0 ? unsigned(a.plannedAhead) + 1u : 0u);
    const unsigned bRingLead = (std::max<unsigned>)(b.laneLead, b.plannedAhead > 0 ? unsigned(b.plannedAhead) + 1u : 0u);
    if (a.renderAhead != b.renderAhead || a.laneLead != b.laneLead || aRingLead != bRingLead
        || a.queueDepth != b.queueDepth || a.lookAheadWalk != b.lookAheadWalk || a.queueMode != b.queueMode
        || a.laneJobsInFlight != b.laneJobsInFlight)
        r |= kRebuildQueue;
    if (a.cardProfileKey != b.cardProfileKey || a.ofaPresent != b.ofaPresent)
        r |= kRebuildCard;
    if (a.dims != b.dims)
        r |= kRebuildDims;
    if (before.consumers != after.consumers)
        r |= kRebuildConsumers;
    if (a.historyCaps != b.historyCaps)
        r |= kRebuildHistory;
    return r;
}

int Graph::IndexOf(ProductId id) const
{
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].id == id)
            return int(i);
    return -1;
}

std::vector<const Node*> Graph::ReducedNodes() const
{
    std::vector<const Node*> out;
    for (const Node& n : nodes)
        if (n.shortQueue)
            out.push_back(&n);
    return out;
}

std::vector<const Node*> Graph::PartialLeadNodes() const
{
    std::vector<const Node*> out;
    for (const Node& n : nodes)
        if (n.lead > 0 && n.lead < n.declaredLead)
            out.push_back(&n);
    return out;
}

std::vector<const Node*> Graph::HistoryReducedNodes() const
{
    std::vector<const Node*> out;
    for (const Node& n : nodes)
        if (n.history < n.historyFull)
            out.push_back(&n);
    return out;
}

const Node* Graph::Find(ProductId id) const
{
    const int i = IndexOf(id);
    return i < 0 ? nullptr : &nodes[size_t(i)];
}

std::string Graph::ErrorText() const
{
    return std::string(error) + (errorProductName.empty() ? std::string() : " (" + errorProductName + ")");
}

size_t Graph::IndicatorCapacity() const
{
    return VpIndicator::Indicator::RequiredCapacity(framesInFlight);
}

ProductId Resolve(const Registry& reg, ProductId id, bool ofaPresent)
{
    if (!reg.Has(id))
        return kNoProduct;
    const ProductDecl& d = reg.Get(id);
    if (!ofaPresent && d.backend == Backend::Ofa && d.noOfaSubstitute != kNoProduct)
        return d.noOfaSubstitute;
    return id;
}

uint8_t MaxDeclaredLead(const ProductDecl& d)
{
    uint8_t m = 0;
    for (size_t k = 0; k < d.inputCount; ++k)
        if (d.inputs[k].lead > m)
            m = d.inputs[k].lead;
    return m;
}

uint8_t EffectiveLead(const ProductDecl& d, const GraphSettings& gs)
{
    if (d.backend == Backend::RenderOnly)
        return 0;
    const uint8_t m = MaxDeclaredLead(d);
    const uint8_t avail = gs.laneLead > 0 ? uint8_t(gs.laneLead - 1) : uint8_t(0);
    return m < avail ? m : avail;
}

uint8_t SealLagOf(const ProductDecl& d, const GraphSettings& gs)
{
    if (d.sealLag == 0 || d.backend == Backend::RenderOnly || gs.laneLead == 0 || gs.queueMode == QueueMode::Competitive)
        return 0;
    return d.sealLag;
}

ProductId Resolve(const Registry& reg, ProductId id, const GraphSettings& gs, bool* shortQueue)
{
    if (shortQueue)
        *shortQueue = false;
    ProductId p = Resolve(reg, id, gs.ofaPresent);
    if (p == kNoProduct)
        return p;
    const ProductDecl& d = reg.Get(p);
    const uint8_t declaredLead = MaxDeclaredLead(d);
    const uint8_t eff = EffectiveLead(d, gs);
    // B3 X1: a lagged-seal lead reader runs its full declared lead or its substitute (the mode follows the declared lead, no partial lead).
    const bool partialLagged = SealLagOf(d, gs) > 0 && eff > 0 && eff < declaredLead;   // B3 X1: mode per declared lead
    if (declaredLead > 0 && (eff == 0 || partialLagged) && d.shortQueueSubstitute != kNoProduct) {
        if (shortQueue)
            *shortQueue = true;
        return Resolve(reg, d.shortQueueSubstitute, gs.ofaPresent);
    }
    return p;
}

Graph BuildGraph(const Registry& reg, const std::vector<ConsumerDecl>& consumers, const GraphSettings& gs)
{
    Graph g;
    g.settings = gs;
    const char* why = "";
    if (!reg.Validate(&why)) {
        g.error = why;
        return g;
    }
    const size_t n = reg.Size();
    std::vector<char> needed(n, 0);
    std::vector<uint8_t> maxLag(n, 0);
    std::vector<uint8_t> maxLeadRead(n, 0);
    std::vector<char> span(n, 0);
    std::vector<ProductId> declaredAs(n, kNoProduct);
    std::vector<ProductId> reducedFrom(n, kNoProduct);
    std::vector<ProductId> work;

    auto want = [&](ProductId asked, uint8_t lag, bool holdsSpan, uint8_t lead) -> bool {
        bool reduced = false;
        const ProductId p = Resolve(reg, asked, gs, &reduced);
        if (p == kNoProduct)
            return false;
        if (lag > maxLag[p])
            maxLag[p] = lag;
        if (lead > maxLeadRead[p])
            maxLeadRead[p] = lead;
        if (holdsSpan)
            span[p] = 1;
        if (reduced) {
            if (reducedFrom[p] == kNoProduct)
                reducedFrom[p] = asked;
            bool known = false;
            for (const Graph::Reduction& r : g.reductions)
                known = known || (r.asked == asked && r.made == p);
            if (!known) {
                Graph::Reduction r;
                r.asked = asked;
                r.made = p;
                g.reductions.push_back(r);
            }
        }
        if (!needed[p]) {
            needed[p] = 1;
            declaredAs[p] = asked;
            work.push_back(p);
        }
        return true;
    };

    for (const ConsumerDecl& c : consumers)
        if (c.overflow || c.count > kMaxConsumes) {
            g.error = "a consumer declares more reads than the seam allows (an extra read was dropped)";
            return g;
        }
    // A held-state product is read at lag >= 1 only: a consumer asking for it at lag 0 is refused, visibly (never silently served).
    for (const ConsumerDecl& c : consumers)
        for (size_t k = 0; k < c.count && k < kMaxConsumes; ++k)
            if (c.consumes[k].lag == 0 && reg.Has(c.consumes[k].product) && reg.Get(c.consumes[k].product).heldState) {
                g.error = "a held-state product is read at lag >= 1 only (a consumer reads it at lag 0); the analysis graph was not built";
                g.errorProduct = c.consumes[k].product;
                g.errorProductName = reg.Get(c.consumes[k].product).token;
                return g;
            }
    for (const ConsumerDecl& c : consumers)
        for (size_t k = 0; k < c.count && k < kMaxConsumes; ++k)
            if (!want(c.consumes[k].product, c.consumes[k].lag, c.holdsSpan, 0)) {
                g.error = "a consumer asks for an unknown product";
                return g;
            }
    // Closure: each product visited once. A lead input is read at the reader's effective lead.
    for (size_t w = 0; w < work.size(); ++w) {
        const ProductDecl& d = reg.Get(work[w]);
        const uint8_t eff = EffectiveLead(d, gs);
        for (size_t k = 0; k < d.inputCount; ++k) {
            const uint8_t lead = d.inputs[k].lead < eff ? d.inputs[k].lead : eff;
            want(d.inputs[k].product, d.inputs[k].lag, false, lead);
        }
    }

    // Topological order over lag-0 edges of the needed set (using effective clamped lead); the smallest ready id first.
    std::vector<int> indeg(n, 0);
    for (size_t p = 0; p < n; ++p) {
        if (!needed[p])
            continue;
        const ProductDecl& d = reg.Get(ProductId(p));
        const uint8_t eff = EffectiveLead(d, gs);
        for (size_t k = 0; k < d.inputCount; ++k) {
            const uint8_t effLead = d.inputs[k].lead < eff ? d.inputs[k].lead : eff;
            if (d.inputs[k].lag == 0 && effLead == 0)
                ++indeg[p];
        }
    }
    std::vector<char> placed(n, 0);
    std::vector<ProductId> order;
    for (;;) {
        ProductId next = kNoProduct;
        for (size_t p = 0; p < n; ++p)
            if (needed[p] && !placed[p] && indeg[p] == 0) {
                next = ProductId(p);
                break;
            }
        if (next == kNoProduct)
            break;
        placed[next] = 1;
        order.push_back(next);
        for (size_t p = 0; p < n; ++p) {
            if (!needed[p] || placed[p])
                continue;
            const ProductDecl& d = reg.Get(ProductId(p));
            const uint8_t eff = EffectiveLead(d, gs);
            for (size_t k = 0; k < d.inputCount; ++k) {
                const uint8_t effLead = d.inputs[k].lead < eff ? d.inputs[k].lead : eff;
                if (d.inputs[k].lag == 0 && effLead == 0
                    && Resolve(reg, d.inputs[k].product, gs) == next)
                    --indeg[p];
            }
        }
    }
    size_t neededCount = 0;
    for (size_t p = 0; p < n; ++p)
        neededCount += needed[p] ? 1u : 0u;
    if (order.size() != neededCount) {
        g.error = "lag-0 cycle between products";
        return g;
    }

    // Input references held by lane jobs: a (late) lane reader pins its inputs for one job at a time
    // (one producer per product), so at most this many released live buffers can be pinned at once.
    // That many spares mean the render never runs short of a live buffer and never waits.
    // A laneVisible product (e.g. kP13SourceRing) is a zero-copy view of externally owned data
    // (queue / early upload): lane jobs read the view directly and never pin a SlotSet live-pool
    // buffer of that product, so lane reads of laneVisible views do not add live-pool spares.
    std::vector<unsigned> laneReadRefs(n, 0);
    for (ProductId p : order) {
        const ProductDecl& d = reg.Get(p);
        if (d.backend == Backend::RenderOnly)
            continue;
        for (size_t k = 0; k < d.inputCount; ++k)
            laneReadRefs[Resolve(reg, d.inputs[k].product, gs)] += reg.Get(Resolve(reg, d.inputs[k].product, gs)).laneVisible ? 0u : 1u;
    }

    const unsigned R = gs.renderAhead;
    size_t maxHistory = 0;
    unsigned maxLead = 0;
    // B3 X1: the deepest seal lag of the closure; every ring / live pool holds K more frames (0 = today).
    unsigned K = 0;
    for (ProductId p : order) {
        const uint8_t lag = SealLagOf(reg.Get(p), gs);
        if (lag > K)
            K = lag;
        if (reg.Get(p).sealLag > 0 && lag == 0)
            g.sealLagForcedZero = true;
    }
    g.maxSealLag = uint8_t(K);
    for (ProductId p : order) {
        const ProductDecl& d = reg.Get(p);
        Node node;
        node.id = p;
        node.declared = declaredAs[p];
        node.backend = d.backend;
        node.tier = d.tier;
        node.laneVisible = d.laneVisible;
        node.historyFull = d.history > maxLag[p] ? d.history : maxLag[p];
        node.historyMin = node.historyFull;
        node.history = node.historyFull;
        if (d.historyFloor != kHistoryFixed) {
            const uint8_t floorEff = d.historyFloor > maxLag[p] ? d.historyFloor : maxLag[p];
            node.historyMin = floorEff < node.historyFull ? floorEff : node.historyFull;
            for (const HistoryCap& c : gs.historyCaps)
                if (c.id == p) {
                    uint8_t h = c.history < node.historyMin ? node.historyMin : c.history;
                    node.history = h < node.historyFull ? h : node.historyFull;
                }
        }
        node.orderedChain = d.orderedChain;
        node.singletonStore = d.singletonStore;
        node.heldState = d.heldState;
        node.holdsSpan = span[p] != 0;
        const bool lane = d.backend != Backend::RenderOnly;
        const unsigned L = lane ? gs.laneLead : 0u;
        // A11 (DESIGN-4K-FEED C1): size SystemRam lane rings (P1, P4, ...) from the delay setting (planned frames after
        // the take plus the arriving frame, never less than L) so brief queue dips never starve P1 with WaitingSlot.
        // GPU-resident products keep L unchanged.
        const unsigned ringL = (lane && d.residency == Residency::SystemRam && gs.plannedAhead > 0)
            ? (std::max<unsigned>)(L, unsigned(gs.plannedAhead) + 1u)
            : L;
        const unsigned q = lane ? 1u : 0u;
        node.lead = EffectiveLead(d, gs);
        node.declaredLead = MaxDeclaredLead(d);
        node.leadRead = maxLeadRead[p];
        node.reducedFrom = reducedFrom[p];
        node.shortQueue = reducedFrom[p] != kNoProduct;
        node.sealLag = SealLagOf(d, gs);
        node.declaredSealLag = d.sealLag;
        if (d.singletonStore && (maxLag[p] > 1 || maxLeadRead[p] > 0)) {
            // The store is a two-buffer ping-pong: a reader deeper than lag 1 (or a look-ahead) would read a buffer the producer already rewrote.
            g.error = "a single-store product is read at lag 0 or 1 only (a consumer or product reads it deeper); the analysis graph was not built";
            g.errorProduct = p;
            g.errorProductName = d.token;
            g.nodes.clear();
            g.totalRingBytes = 0;
            g.totalLiveBytes = 0;
            return g;
        }
        const unsigned spanExtra = node.holdsSpan ? 1u : 0u;
        const unsigned ring = d.singletonStore
            ? kSingletonStoreBuffers
            : unsigned(node.history) + 1u + R + ringL + q + spanExtra + unsigned(node.leadRead) + K;
        if (ring > kSlotCountMax) {
            // Never clamped: a ring smaller than history + 1 would starve the lane with no sign of it. Same visible reject as an overflowing read list.
            g.error = "a product needs more than 255 ring slots (history, render-ahead and lane lead together); the analysis graph was not built";
            g.errorProduct = p;
            g.errorProductName = d.token;
            g.nodes.clear();
            g.totalRingBytes = 0;
            g.totalLiveBytes = 0;
            return g;
        }
        node.ring = uint8_t(ring);
        const unsigned inFlight = gs.laneJobsInFlight == 0 ? 1u : unsigned(gs.laneJobsInFlight);
        const unsigned live = (d.singletonStore || d.heldState)
            ? 0u
            : unsigned(node.history) + 1u + R + spanExtra + laneReadRefs[p] * inFlight + K;
        if (live > kSlotCountMax) {
            g.error = "a product needs more than 255 live-pool buffers (history, render-ahead and lane readers together); the analysis graph was not built";
            g.errorProduct = p;
            g.errorProductName = d.token;
            g.nodes.clear();
            g.totalRingBytes = 0;
            g.totalLiveBytes = 0;
            return g;
        }
        node.livePool = uint8_t(live);
        node.inputCount = d.inputCount;
        for (size_t k = 0; k < d.inputCount; ++k) {
            node.inputs[k].product = Resolve(reg, d.inputs[k].product, gs);
            node.inputs[k].lag = d.inputs[k].lag;
            node.inputs[k].lead = d.inputs[k].lead < node.lead ? d.inputs[k].lead : node.lead;
        }
        node.reads = d.reads | VpIndicator::Bit(VpIndicator::kGraph);
        node.spanMask = d.spanMask;
        node.missingInputForm = d.missingInputForm;
        node.bufferBytes = BytesOf(d.size, gs.dims);
        // Ring buffers only for a lane (a render-only product's slots hold headers; its data is in
        // the live pool). The live pool is separate memory.
        node.ringBytes = lane ? node.bufferBytes * node.ring : 0;
        node.liveBytes = node.bufferBytes * node.livePool;
        g.totalRingBytes += node.ringBytes;
        g.totalLiveBytes += node.liveBytes;
        if (d.rebasedPlane)
            g.hasRebasedPlane = true;
        if (node.history > maxHistory)
            maxHistory = node.history;
        if (node.lead > maxLead)
            maxLead = node.lead;
        g.nodes.push_back(node);
    }
    for (const Node& nd : g.nodes)
        for (size_t k = 0; k < nd.inputCount; ++k) {
            if (nd.inputs[k].lead == 0 || !reg.Get(nd.inputs[k].product).orderedChain)
                continue;
            if (nd.sealLag >= nd.inputs[k].lead)
                continue;   // B3 X1: the final seal reads the chain frame sealed (render-valid): not a warning
            bool known = false;
            for (LeadChainRead& r : g.leadChainReads)
                if (r.reader == nd.id && r.chain == nd.inputs[k].product) {
                    known = true;
                    if (nd.inputs[k].lead > r.lead)
                        r.lead = nd.inputs[k].lead;
                }
            if (!known) {
                LeadChainRead r;
                r.reader = nd.id;
                r.chain = nd.inputs[k].product;
                r.lead = nd.inputs[k].lead;
                g.leadChainReads.push_back(r);
            }
        }
    g.leadChainWarning = reg.LeadChainWarningText(g.leadChainReads);
    g.framesInFlight = size_t(gs.queueDepth) + QueueFramesFor(R, gs.laneLead, gs.lookAheadWalk) + maxHistory + 1u
                       + maxLead + K;
    g.valid = true;
    return g;
}

std::string GraphHistoryCapNote(const Graph& g, double sourcePeriodMs)
{
    if (!g.valid)
        return std::string();
    return RecordHistoryCapNote(sourcePeriodMs, g.Has(kQualityPattern) || g.Has(kQualityPatternCausal), g.Has(kTdTrailSummary),
                                QueueFrames(g.settings));
}

uint32_t GraphOwner::Update(const Registry& reg, const std::vector<ConsumerDecl>& consumers, const GraphSettings& gs,
                            const VpIndicator::Stamp& stamp, VpIndicator::Indicator* indicator, uint64_t fromSeq)
{
    const GraphKey key = KeyOf(stamp, gs, consumers);
    const uint32_t reasons = RebuildReasons(key_, key, graph_.hasRebasedPlane);
    if (reasons == 0)
        return 0;
    graph_ = BuildGraph(reg, consumers, gs);
    key_ = key;
    ++rebuilds_;
    lastReasons_ = reasons;
    if (indicator)
        indicator->Advance(VpIndicator::kGraph, VpResync::Cause::GraphRebuild, fromSeq);
    return reasons;
}

} // namespace VpSkeleton
