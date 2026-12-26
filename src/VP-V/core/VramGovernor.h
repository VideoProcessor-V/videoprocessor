// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "CardProfile.h"
#include "ProductGraph.h"
#include "ProductSlots.h"
#include "Products.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Skeleton S2: the ONE VRAM governor (coordinator input 2026-10-31, bug hunt doc 38 H2/M3) and the
// tier plan built on it. There is one budget and one shed order for all of VP's video memory:
//
//   budget = (WDDM budget - usage by others) x adaptive headroom
//   usage by others = CurrentUsage - VP's own current allocation (VP's own memory is re-planned,
//   never counted twice, so grants do not flap between rebuilds)
//
// Every VRAM user registers levels (level 0 = full need, each later level smaller, the last the
// minimum; 0 bytes = off) with a tier, a shed order and whether its steps lose picture quality.
// Over budget, users step down ONE level at a time: T2 before T1 before T0; within a tier, lossless
// steps (fewer render-ahead buffers or upload slots, a product recomputed identically in the
// render) before lossy ones, then by shed order, then id. Doc 38's order is render-ahead depth,
// early-upload slots, TemporalDetail future slots. Every user below level 0 gives one plain status
// line (no silent fallbacks); a plan that cannot fit even at every minimum says so. Fixed users
// (libplacebo intermediates, capture planes) have one level and only count.
//
// Skeleton products are users too (PlanTiers): a lane product needs ring + live pool (level 0) and
// can fall back to the live pool alone (level 1 = in-render, identical). T0 products shed readers
// first (reverse topological order); T1/T2 products shed the lowest measured ms saved per MB first,
// so the grant is "T0 first, then T1/T2 by ms saved per MB" expressed as one shed order. A product
// whose same-frame input is in the render goes in the render too. System-RAM products are admitted
// against free system RAM instead. Pure C++14: the renderer polls QueryVideoMemoryInfo and applies
// the levels (ApplyLaneGrants for the slots); nothing here allocates on the GPU.
namespace VpSkeleton {

enum VramUserId : uint16_t {
    kUserLibplacebo = 1,       // intermediates (fixed)
    kUserCapturePlanes,        // capture unpack and decoded planes (fixed)
    kUserRenderAhead,          // render-ahead swapchain depth
    kUserEarlyUpload,          // early-upload pool slots
    kUserNvofProducer,         // optical-flow engine + producer ring
    kUserTemporalDetail,       // temporal-detail memory (v1 reference store + future slots today; td.memory stages in unit v2)
    kUserCameraModel,          // camera-model textures
    kUserInterpolator,         // interpolator engine + grain bands
    kUserEnhancers,            // texture restore, detail pulse, debander extras
    kUserScratchArena,         // SA1: the shared scratch arena, T0 temporaries (GpuAllocator.h)
    kUserScratchArenaExtra,    // SA1: the arena's T1/T2 temporaries (the increment over the T0 plan)
    kUserBasicChroma,          // MV7: BasicChroma's output texture (luma-size rg16, kept across frames; VramUsers.h)
    kUserLongPair,             // SK-MV MV4: the long-pair service's NVOF rings (T2, sheddable: optional, goes first; NOT the producer's protected user)
    kUserMotionMatcher,        // W2-C1 C1-3: the motion engine's matcher (the de-judder's block searches and pair flow textures; T1, stepped)
    kUserSkeletonMemo,         // GF-P2b S10: the skeleton memo's GPU owner-fill spots (MemoGpuGrant.h); its own id, never the arena's
    kUserDitherNeed,           // W23-4p: dither_need GPU block-pass ping-pong + LUT textures (OutputFinishSegment)
    // P-NVOF-SPLIT (owner decision 2026-12-05): the camera fit's own unhinted NVOF session rings (T1, sheddable, below the
    // producer's fixed T0 user; also listed in DeclarableVramUsers)
    kUserNvofCamera,           // camera fit's own NVOF session
    kUserFastObjects,          // Wave B: live Fast Objects / Sports Ball D3D11 compute + upload buffers (0 B when off)
    kUserChromaUndo,           // CR-B CR-3c: PlayerUpsampleUndoGpu textures (distinct from kUserBasicChroma)
    kUserSteadyChroma,         // 2026-12-26 RELEASE slot 120: SteadyChromaGpu textures (distinct from kUserBasicChroma / kUserChromaUndo)
    kUserProductBase = 0x100,  // + ProductId: skeleton lane products
};

// Derived VRAM user id for a skeleton product (uses the kUserProductBase + ProductId namespace).
constexpr uint16_t ProductVramUserId(ProductId id) { return static_cast<uint16_t>(kUserProductBase + id); }

struct VramUser {
    uint16_t id = 0;
    const char* name = "";
    Tier tier = Tier::T0;
    uint8_t shedOrder = 0;            // within a tier and lossless class: lower sheds first
    bool lossless = false;            // its steps keep the picture (latency, robustness or render time)
    uint8_t losslessSteps = 0;        // > 0: first N steps (0 .. N-1) are lossless (lane-ring drop), remaining steps are lossy (history)
    std::vector<uint64_t> levels;     // bytes, non-increasing; levels[0] = full need
    std::vector<const char*> levelText;   // optional: the reduced mode at each level (status wording)
    // CB-B-4: a user the last plan stepped down that still physically holds more than that level gave it (its module frees the
    // texture later). kNoHold (default) = an ordinary user. With a hold, PlanVram starts the user AT holdLevel and never steps it
    // further (stepping frees nothing while it holds), and counts max(level bytes, heldBytes) once, so the bytes above the grant are
    // neither fed back as transient (a second count) nor a reason to shed it again; other users still shed under genuine pressure.
    static constexpr size_t kNoHold = static_cast<size_t>(-1);
    size_t holdLevel = kNoHold;
    uint64_t heldBytes = 0;
};

struct GovernorInput {
    CardProfile card;                 // vramBudgetBytes / vramUsageBytes (live)
    uint64_t ownUsageBytes = 0;       // VP's current allocation (inside vramUsageBytes)
    uint64_t transientBytes = 0;      // declared transient on top (e.g. a pool reopening at a new size)
    double headroom = kHeadroomStart;
    std::vector<VramUser> users;
};

struct UserGrant {
    uint16_t id = 0;
    const char* name = "";
    Tier tier = Tier::T0;
    size_t level = 0;
    uint64_t bytes = 0;
    bool reduced = false;   // below its full need
    bool shed = false;      // at 0 bytes
};

struct GovernorPlan {
    std::vector<UserGrant> grants;    // registration order
    uint64_t budgetBytes = 0;
    uint64_t totalBytes = 0;          // granted, plus the transient
    bool fits = true;
    uint32_t steps = 0;               // level steps taken (trace)
    std::vector<std::string> lines;   // one status line per reduced user, plus an over-budget line

    const UserGrant* Find(uint16_t id) const
    {
        for (const UserGrant& g : grants)
            if (g.id == id)
                return &g;
        return nullptr;
    }
};

inline uint64_t OthersUsage(const CardProfile& card, uint64_t own)
{
    return card.vramUsageBytes > own ? card.vramUsageBytes - own : 0;
}

inline uint64_t GovernorBudget(const CardProfile& card, uint64_t own, double headroomIn)
{
    const double headroom = (std::min)(kHeadroomMax, (std::max)(kHeadroomMin, headroomIn));
    const uint64_t others = OthersUsage(card, own);
    const uint64_t avail = card.vramBudgetBytes > others ? card.vramBudgetBytes - others : 0;
    return uint64_t(double(avail) * headroom);
}

inline uint64_t LevelBytes(const VramUser& u, size_t level)
{
    if (u.levels.empty())
        return 0;
    return u.levels[level < u.levels.size() ? level : u.levels.size() - 1];
}

// What the user costs the budget at `level`: its level bytes, or what it still holds when that is more (CB-B-4).
inline uint64_t CostBytes(const VramUser& u, size_t level)
{
    const uint64_t planned = LevelBytes(u, level);
    return u.holdLevel != VramUser::kNoHold && u.heldBytes > planned ? u.heldBytes : planned;
}

void FinishGovernorPlan(const GovernorInput& in, const std::vector<size_t>& level, GovernorPlan& plan);

// The plan for `in`; `levels` (optional) receives each user's level.
GovernorPlan PlanVram(const GovernorInput& in, std::vector<size_t>* levels = nullptr);

// ---- the tier plan (skeleton products as governor users) ----

enum class Grant : uint8_t { Lane, InRender };

enum class GrantWhy : uint8_t { Granted, RenderOnly, OverBudget, InputInRender, NoGain };

inline const char* Token(GrantWhy w)
{
    switch (w) {
    case GrantWhy::Granted: return "granted";
    case GrantWhy::RenderOnly: return "render_only";
    case GrantWhy::OverBudget: return "over_budget";
    case GrantWhy::InputInRender: return "input_in_render";
    case GrantWhy::NoGain: return "no_gain";
    }
    return "?";
}

struct MeasuredCost {
    ProductId id = kNoProduct;
    double renderMs = 0.0;   // measured in-render cost (PassTimers), replaces the estimate
};

// The ACTUAL bytes of one buffer of a product when its runtime geometry is not what the declaration plans
// (a chroma plane: ProductTextures' layout of the real plane dims). PlanTiers uses it instead of the SizeRule.
struct ActualBuffer {
    ProductId id = kNoProduct;
    uint64_t bytesPerBuffer = 0;
};

struct TierInput {
    std::vector<ActualBuffer> actual;
    double headroom = kHeadroomStart;
    double framePeriodMs = 0.0;              // measured source frame period (0 = unknown)
    std::vector<MeasuredCost> measured;
    uint64_t ownUsageBytes = 0;              // VP's current VRAM allocation (inside CurrentUsage)
    uint64_t transientBytes = 0;
    std::vector<VramUser> otherUsers;        // every non-skeleton VRAM user (early upload, ...)
};

struct TierEntry {
    ProductId id = kNoProduct;
    Tier tier = Tier::T0;
    Backend backend = Backend::Cpu;
    Grant grant = Grant::InRender;
    GrantWhy why = GrantWhy::RenderOnly;
    Residency residency = Residency::Vram;
    uint64_t extraBytes = 0;     // the lane ring: what the lane costs on top of the live pool
    double msSaved = 0.0;        // render critical-path ms the lane removes (upload charged)
    double msPerMB = 0.0;
    // Budget-governed history (ProductDecl::historyFloor): the depth the governor grants. historyFull == historyGranted
    // for every product that is not governed or fits at full depth.
    uint8_t historyFull = 0;
    uint8_t historyGranted = 0;
    bool historyReduced = false;
};

struct TierPlan {
    std::vector<TierEntry> entries;   // grant order: T0 topological, then T1, T2 by ms per MB
    GovernorPlan governor;            // the one plan for every VRAM user (its lines are the notices)
    uint64_t budgetBytes = 0;         // the governor's budget
    uint64_t vramBytes = 0;           // the governor's total (all users)
    uint64_t systemRamBytes = 0;
    bool t0OverBudget = false;        // an essential product runs in the render: visible notice
    bool liveOverBudget = false;      // over budget even at every minimum: visible notice
    bool ofaUsed = false;
    bool ofaFits = true;              // the optical-flow engine keeps up with the frame period
    double ofaLoad = 0.0;             // engine ms per pair / frame period
    std::string notice;               // plain-language status ("" = nothing to show)
    // Governed-history products granted less than their full depth (sorted by id). The host puts them into
    // GraphSettings::historyCaps and rebuilds (AnalysisLane::Configure does it): the graph is then sized for the grant.
    std::vector<HistoryCap> historyCaps;

    const TierEntry* Find(ProductId id) const
    {
        for (const TierEntry& e : entries)
            if (e.id == id)
                return &e;
        return nullptr;
    }
    bool Laned(ProductId id) const
    {
        const TierEntry* e = Find(id);
        return e && e->grant == Grant::Lane;
    }
};

constexpr double kReferencePixels = 1920.0 * 1080.0;

// Estimated in-render ms of a product on this card (a measured cost wins).
double RenderMsOf(const ProductDecl& d, const Graph& g, const CardProfile& card,
                  const std::vector<MeasuredCost>& measured);

TierPlan PlanTiers(const Registry& reg, const Graph& g, const CardProfile& card, const TierInput& in);

// The tier plan's lane grants applied to the slots (a product without a lane: misses not counted).
inline void ApplyLaneGrants(const TierPlan& plan, SlotTable& table)
{
    for (size_t i = 0; i < table.Count(); ++i)
        table.At(i).SetLaneGranted(plan.Laned(table.NodeAt(i).id));
}

// The governor over time: re-plans on every poll; memory pressure (usage above the WDDM budget)
// shrinks the headroom at once, calm polls grow it after a dwell, so levels come back slowly.
class VramGovernor {
public:
    const TierPlan& Update(const Registry& reg, const Graph& g, const CardProfile& card, TierInput in)
    {
        if (card.vramUsageBytes > card.vramBudgetBytes)
            headroom_.OnPressure();
        else
            headroom_.OnCalmWindow();
        in.headroom = headroom_.Value();
        plan_ = PlanTiers(reg, g, card, in);
        return plan_;
    }
    double Headroom() const { return headroom_.Value(); }
    const TierPlan& Plan() const { return plan_; }

private:
    VpSkeleton::Headroom headroom_;
    TierPlan plan_;
};

} // namespace VpSkeleton
