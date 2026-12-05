// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VramGovernor.h"

#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

// Skeleton SA1: the GPU allocator core (doc 51 section 3, P10 / arena). Two things live here, both pure
// C++14 (no Windows, no GPU, no libplacebo; a Backend template creates the real textures, see
// modules/control/skeleton/PlTexBackend.h):
//
//   1. The SCRATCH ARENA plan: per-render temporaries (row passes, bands, quiet maps, half-resolution
//      work textures) are requested per SCOPE (one render stage = one scope). Scopes run one after the
//      other inside a render, so their temporaries can share memory: the arena keeps, per texture
//      shape, as many textures as the BUSIEST scope needs (capacity[shape] = max over scopes of that
//      scope's count), not the sum. The plan is independent of request order. The arena is a governor
//      user (kUserScratchArena) with levels [plan(T2), plan(T1), plan(T0), 0]: under memory pressure the
//      T2 temporaries go first, then T1, then T0 (ScratchArena.h acquires nothing for a shed request
//      and says so visibly).
//   2. PRODUCT TEXTURES: the ring + live-pool textures of one GPU skeleton product (a graph Node), from
//      a declared layout whose bytes must equal the product's SizeRule (the governor counts exactly what
//      is allocated).
//
// Sizes are always derived from the source dimensions (shift terms): no hard-coded resolutions.
// The ledger lines (VramLedgerLines) are what Ctrl+Alt+D prints: one line per VRAM user with its bytes
// and level, the arena, the total against the budget.
namespace VpSkeleton {

// ---- texture formats and shapes ----

enum class TexFormat : uint8_t { R8, R16, RG16, R16F, RG16F, RGBA16F, R32F, RG32F, RGBA32F, RGBA16 };  // PRECISION-OK 119#17a: format enum vocabulary; names every depth up to 32F, narrows nothing

uint32_t BytesPerTexel(TexFormat f);

const char* Token(TexFormat f);

struct TexShape {
    uint32_t w = 0;
    uint32_t h = 0;
    TexFormat fmt = TexFormat::R8;  // PRECISION-OK 119#17a: default member value only; every producer sets its own format, no conversion
};

inline bool operator==(const TexShape& a, const TexShape& b) { return a.w == b.w && a.h == b.h && a.fmt == b.fmt; }
inline bool operator!=(const TexShape& a, const TexShape& b) { return !(a == b); }

// The sort key of a shape: format, then width, then height (a total order, independent of insertion).
inline bool ShapeLess(const TexShape& a, const TexShape& b)
{
    return std::make_tuple(uint8_t(a.fmt), a.w, a.h) < std::make_tuple(uint8_t(b.fmt), b.w, b.h);
}

inline uint64_t ShapeBytes(const TexShape& s) { return uint64_t(s.w) * uint64_t(s.h) * BytesPerTexel(s.fmt); }

// ---- the scratch arena plan ----

// One scope's request: `count` textures of `shape` for the duration of the scope. `owner` is a stable
// literal naming the consumer (visible in the fallback text and the ledger). `tier` says how essential:
// a shed tier gets nothing from the arena.
struct ArenaRequest {
    uint16_t scope = 0;
    const char* owner = "";
    Tier tier = Tier::T0;
    TexShape shape;
    uint8_t count = 1;
};

struct ArenaPool {
    TexShape shape;
    uint32_t capacity = 0;   // textures kept for this shape (max over scopes)
    uint64_t bytes = 0;      // capacity * ShapeBytes
};

struct ArenaPlan {
    Tier maxTier = Tier::T2;                // requests above this tier are shed
    std::vector<ArenaPool> pools;           // sorted by (format, width, height)
    std::vector<ArenaRequest> admitted;     // sorted by (scope, owner, shape); requests inside maxTier
    uint32_t shedRequests = 0;              // requests dropped for their tier
    uint64_t bytes = 0;                     // what the arena allocates (the sum over pools)
    uint64_t maxScopeBytes = 0;             // the busiest scope's own need (a lower bound of bytes)
    uint64_t sumAllBytes = 0;               // the sum of every scope's need (what private textures would cost)

    bool Empty() const { return pools.empty(); }
    const ArenaPool* FindPool(const TexShape& s) const;
    // How many textures of `shape` the admitted requests of `scope` may hold at once.
    uint32_t ScopeCount(uint16_t scope, const TexShape& s) const;
    // What ONE owner may hold at once of `shape` in `scope`, and where its slice of the pool starts (the sum of
    // the owners sorted before it): usage is counted per (owner, shape) so an owner never takes another's textures.
    uint32_t OwnerCount(uint16_t scope, const char* owner, const TexShape& s) const;
    uint32_t OwnerBase(uint16_t scope, const char* owner, const TexShape& s) const;
    // Whether `owner` asked for `shape` in `scope` and was admitted (not shed by tier).
    bool Admits(uint16_t scope, const char* owner, const TexShape& s) const;
};

inline uint8_t TierRank(Tier t) { return uint8_t(t); }

// The plan for `requests` with every tier up to and including `maxTier`. Deterministic: the result does
// not depend on the order of `requests` (sorted keys, ordered maps, no hashing of pointers).
ArenaPlan PlanArena(const std::vector<ArenaRequest>& requests, Tier maxTier);

// The arena as TWO governor users, so pressure on the optional (T1/T2) temporaries never takes the T0 ones:
//   kUserScratchArena      tier T0: the T0 plan, levels [plan(T0), 0]. It is shed only after every T1/T2 user.
//   kUserScratchArenaExtra tier T1: the increment of the T1/T2 temporaries over the T0 plan, levels
//                          [plan(T2) - plan(T0), plan(T1) - plan(T0), 0] (equal levels dropped).
// Not lossless (a shed temporary switches a repair off or reduces it).
VramUser ScratchArenaT0User(const std::vector<ArenaRequest>& requests);
VramUser ScratchArenaExtraUser(const std::vector<ArenaRequest>& requests);
void AddScratchArenaUsers(std::vector<VramUser>& users, const std::vector<ArenaRequest>& requests);

// What the arena may keep when the governor granted `t0Bytes` to kUserScratchArena and `extraBytes` to
// kUserScratchArenaExtra: `any` is false when the T0 plan does not fit (the arena is off); else the largest
// tier whose increment over the T0 plan fits the extra grant.
struct ArenaGrant {
    bool any = false;
    Tier maxTier = Tier::T0;
};

ArenaGrant ArenaGrantFor(const std::vector<ArenaRequest>& requests, uint64_t t0Bytes, uint64_t extraBytes);

// ---- product textures: ring + live pool of one GPU product ----

// One buffer of a product = these textures; each term is a shift of the source dims and a format. Sizes
// are always derived from the source dims.
struct TexTerm {
    uint8_t shift = 0;
    TexFormat fmt = TexFormat::R8;  // PRECISION-OK 119#17a: default member value only; every term names its own format, no conversion
    // Optional absolute size (both > 0): the ACTUAL plane dims of a product whose geometry is not a plain shift of
    // the source (a chroma plane): the runtime path uses what the plane really is, never an assumed subsampling.
    uint32_t absW = 0;
    uint32_t absH = 0;
};

struct ProductTexLayout {
    std::vector<TexTerm> terms;

    TexShape ShapeOf(size_t i, Dims d) const;
    uint64_t BytesPerBuffer(Dims d) const;
    // The static check of the governor: the layout is exactly what the declaration counts. A layout without
    // absolute terms must equal the SizeRule in total. A layout with absolute terms (a grid whose cell edge is a
    // runtime choice, e.g. the grain split's block edge B) is checked PER SHIFT, not by term position (a layout may
    // split one declared term over several textures, e.g. the compact grain split's A rg16f + B rg16 = 8 B/px):
    //   * every shift the layout uses is declared and every declared shift is used;
    //   * per shift, the bytes per cell of all layout terms at that shift (relative and absolute) sum to the declared
    //     bytes per cell of that shift (all declared terms sharing it);
    //   * an absolute term is at most the declared grid of its shift in EACH axis (absW <= ceil(w / 2^s) and
    //     absH <= ceil(h / 2^s), not only in total bytes): the declaration is the upper bound the governor plans with.
    // fixedBytes of a declaration with an absolute-grid layout are not compared (P12's 16 KB LUT is a texture the kernel holds itself);
    // the governor still counts them: its ledger is BytesOf(decl.size) per buffer (GpuAllocatorTests::P12FixedBytesAreStillInTheGovernorLedger).
    bool MatchesDecl(const ProductDecl& decl, Dims d) const;
};

// The textures of one product: `ring` buffers when laned, always `live` buffers. Allocation happens only
// in Allocate (deterministic order: ring slots, then live slots, textures in term order); nothing is
// allocated per frame. TexBackend: using Handle; Handle Create(const TexShape&); void Destroy(Handle&).
template <class TexBackend>
class ProductTextures {
public:
    using Handle = typename TexBackend::Handle;

    explicit ProductTextures(TexBackend& backend) : backend_(&backend) {}
    ~ProductTextures() { Release(); }
    ProductTextures(const ProductTextures&) = delete;
    ProductTextures& operator=(const ProductTextures&) = delete;

    // Ring + live when `plan.Laned(node.id)` (and the node has a lane), the live pool alone otherwise.
    // False (and nothing held) when a texture could not be created: the caller treats the product as
    // unavailable (a visible, graceful path), never partially allocated.
    // Refuses (visibly: LastRefusal() / RefusalDecision()) when the layout's bytes do not equal the declaration's
    // SizeRule, unless the declaration is a planning-only size (decl.planningSize: its runtime bytes are the
    // layout's actual ones, reported to the governor through TierInput::actual).
    bool Allocate(const Node& node, const ProductDecl& decl, const ProductTexLayout& layout, Dims dims, const TierPlan& plan)
    {
        Release();
        refusal_.clear();
        if (!decl.planningSize && !layout.MatchesDecl(decl, dims)) {
            refusal_ = std::string("layout does not match the declaration of ") + decl.name;
            ++refusals_;
            return false;
        }
        const bool lane = plan.Laned(node.id) && node.backend != Backend::RenderOnly;
        const size_t ringCount = lane ? node.ring : 0;
        const size_t liveCount = node.livePool;
        layout_ = layout;
        dims_ = dims;
        laned_ = lane;
        const size_t perBuffer = layout.terms.size();
        ring_.assign(ringCount * perBuffer, Handle());
        live_.assign(liveCount * perBuffer, Handle());
        for (std::vector<Handle>* set : { &ring_, &live_ })
            for (size_t i = 0; i < set->size(); ++i) {
                Handle h = backend_->Create(layout.ShapeOf(i % perBuffer, dims));
                if (!h) {
                    ++createFailures_;
                    Release();
                    return false;
                }
                (*set)[i] = h;
            }
        bytes_ = (uint64_t(ringCount) + liveCount) * layout.BytesPerBuffer(dims);
        return true;
    }

    void Release()
    {
        for (std::vector<Handle>* set : { &ring_, &live_ }) {
            for (Handle& h : *set)
                if (h)
                    backend_->Destroy(h);
            set->clear();
        }
        bytes_ = 0;
        laned_ = false;
    }

    const std::string& LastRefusal() const { return refusal_; }
    unsigned Refusals() const { return refusals_; }
    FallbackCatalog::Decision RefusalDecision() const
    {
        if (refusal_.empty())
            return FallbackCatalog::Released("product textures");
        return FallbackCatalog::Engaged("product textures", refusal_ + ": the product is unavailable (readers fall back)");
    }
    bool Laned() const { return laned_; }
    const ProductTexLayout& Layout() const { return layout_; }
    size_t TermCount() const { return layout_.terms.size(); }
    size_t RingBuffers() const { return layout_.terms.empty() ? 0 : ring_.size() / layout_.terms.size(); }
    size_t LiveBuffers() const { return layout_.terms.empty() ? 0 : live_.size() / layout_.terms.size(); }
    uint64_t Bytes() const { return bytes_; }
    unsigned CreateFailures() const { return createFailures_; }
    // Texture `term` of ring slot / live buffer `slot` (null when out of range or not laned).
    Handle Ring(size_t slot, size_t term) const { return At(ring_, slot, term); }
    Handle Live(size_t slot, size_t term) const { return At(live_, slot, term); }

private:
    Handle At(const std::vector<Handle>& set, size_t slot, size_t term) const
    {
        const size_t per = layout_.terms.size();
        if (per == 0 || term >= per || (slot + 1) * per > set.size())
            return Handle();
        return set[slot * per + term];
    }

    TexBackend* backend_;
    ProductTexLayout layout_;
    Dims dims_;
    bool laned_ = false;
    std::vector<Handle> ring_;
    std::vector<Handle> live_;
    uint64_t bytes_ = 0;
    unsigned createFailures_ = 0;
    std::string refusal_;
    unsigned refusals_ = 0;
};

// ---- the ledger (Ctrl+Alt+D) ----

std::string FormatMB(uint64_t bytes);

// One line per VRAM user (products and the arena included) with its bytes and level, the arena's plan
// (what it allocates, the busiest scope, what private textures would cost), and the total against the
// governor's budget. Transient products are listed as arena-counted (they have no ring).
std::vector<std::string> VramLedgerLines(const TierPlan& plan, const ArenaPlan& arena, const Registry& reg);

} // namespace VpSkeleton
