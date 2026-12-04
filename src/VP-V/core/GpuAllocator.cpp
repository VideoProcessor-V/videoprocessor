// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "GpuAllocator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace VpSkeleton {

uint32_t BytesPerTexel(TexFormat f)
{
    switch (f) {
    case TexFormat::R8: return 1;  // PRECISION-OK 119#17a: byte-size table row, exact for the R8 format
    case TexFormat::R16: return 2;
    case TexFormat::RG16: return 4;
    case TexFormat::RGBA16: return 8;
    case TexFormat::R16F: return 2;  // PRECISION-OK 119#17a: byte-size table row, exact for 1 channel x 2 bytes (16F)
    case TexFormat::RG16F: return 4;  // PRECISION-OK 119#17a: byte-size table row, exact for 2 channels x 2 bytes (16F)
    case TexFormat::RGBA16F: return 8;  // PRECISION-OK 119#17a: byte-size table row, exact for 4 channels x 2 bytes (16F)
    case TexFormat::R32F: return 4;
    case TexFormat::RG32F: return 8;
    case TexFormat::RGBA32F: return 16;
    }
    return 0;
}

const char* Token(TexFormat f)
{
    switch (f) {
    case TexFormat::R8: return "r8";  // PRECISION-OK 119#17a: format token name, no conversion
    case TexFormat::R16: return "r16";
    case TexFormat::RG16: return "rg16";
    case TexFormat::RGBA16: return "rgba16";
    case TexFormat::R16F: return "r16f";  // PRECISION-OK 119#17a: format token name, no conversion
    case TexFormat::RG16F: return "rg16f";  // PRECISION-OK 119#17a: format token name, no conversion
    case TexFormat::RGBA16F: return "rgba16f";  // PRECISION-OK 119#17a: format token name, no conversion
    case TexFormat::R32F: return "r32f";
    case TexFormat::RG32F: return "rg32f";
    case TexFormat::RGBA32F: return "rgba32f";
    }
    return "?";
}

const ArenaPool* ArenaPlan::FindPool(const TexShape& s) const
{
    for (const ArenaPool& p : pools)
        if (p.shape == s)
            return &p;
    return nullptr;
}

uint32_t ArenaPlan::ScopeCount(uint16_t scope, const TexShape& s) const
{
    uint32_t n = 0;
    for (const ArenaRequest& r : admitted)
        if (r.scope == scope && r.shape == s)
            n += r.count;
    return n;
}

uint32_t ArenaPlan::OwnerCount(uint16_t scope, const char* owner, const TexShape& s) const
{
    uint32_t n = 0;
    const char* const o = owner ? owner : "";
    for (const ArenaRequest& r : admitted)
        if (r.scope == scope && r.shape == s && std::strcmp(r.owner ? r.owner : "", o) == 0)
            n += r.count;
    return n;
}

uint32_t ArenaPlan::OwnerBase(uint16_t scope, const char* owner, const TexShape& s) const
{
    uint32_t n = 0;
    const char* const o = owner ? owner : "";
    for (const ArenaRequest& r : admitted)
        if (r.scope == scope && r.shape == s && std::strcmp(r.owner ? r.owner : "", o) < 0)
            n += r.count;
    return n;
}

bool ArenaPlan::Admits(uint16_t scope, const char* owner, const TexShape& s) const
{
    const char* const o = owner ? owner : "";
    for (const ArenaRequest& r : admitted)
        if (r.scope == scope && r.shape == s && std::strcmp(r.owner ? r.owner : "", o) == 0)
            return true;
    return false;
}

ArenaPlan PlanArena(const std::vector<ArenaRequest>& requests, Tier maxTier)
{
    ArenaPlan plan;
    plan.maxTier = maxTier;
    for (const ArenaRequest& r : requests) {
        if (TierRank(r.tier) > TierRank(maxTier)) {
            ++plan.shedRequests;
            continue;
        }
        if (r.count == 0 || r.shape.w == 0 || r.shape.h == 0) continue;
        plan.admitted.push_back(r);
    }
    std::sort(plan.admitted.begin(), plan.admitted.end(), [](const ArenaRequest& a, const ArenaRequest& b) {
        if (a.scope != b.scope) return a.scope < b.scope;
        const int c = std::strcmp(a.owner ? a.owner : "", b.owner ? b.owner : "");
        if (c != 0) return c < 0;
        if (a.shape != b.shape) return ShapeLess(a.shape, b.shape);
        if (a.count != b.count) return a.count < b.count;
        return TierRank(a.tier) < TierRank(b.tier);
    });
    // Per scope, per shape: the textures it holds at once. Capacity = the max over scopes.
    std::map<uint16_t, std::map<std::tuple<uint8_t, uint32_t, uint32_t>, uint32_t>> perScope;
    for (const ArenaRequest& r : plan.admitted)
        perScope[r.scope][std::make_tuple(uint8_t(r.shape.fmt), r.shape.w, r.shape.h)] += r.count;
    std::map<std::tuple<uint8_t, uint32_t, uint32_t>, uint32_t> capacity;
    for (const auto& sc : perScope) {
        uint64_t scopeBytes = 0;
        for (const auto& kv : sc.second) {
            uint32_t& c = capacity[kv.first];
            if (kv.second > c)
                c = kv.second;
            TexShape s;
            s.fmt = TexFormat(std::get<0>(kv.first));
            s.w = std::get<1>(kv.first);
            s.h = std::get<2>(kv.first);
            scopeBytes += ShapeBytes(s) * kv.second;
        }
        plan.sumAllBytes += scopeBytes;
        plan.maxScopeBytes = (std::max)(plan.maxScopeBytes, scopeBytes);
    }
    for (const auto& kv : capacity) {
        ArenaPool p;
        p.shape.fmt = TexFormat(std::get<0>(kv.first));
        p.shape.w = std::get<1>(kv.first);
        p.shape.h = std::get<2>(kv.first);
        p.capacity = kv.second;
        p.bytes = ShapeBytes(p.shape) * kv.second;
        plan.bytes += p.bytes;
        plan.pools.push_back(p);
    }
    std::sort(plan.pools.begin(), plan.pools.end(),
              [](const ArenaPool& a, const ArenaPool& b) { return ShapeLess(a.shape, b.shape); });
    return plan;
}

VramUser ScratchArenaT0User(const std::vector<ArenaRequest>& requests)
{
    VramUser u;
    u.id = kUserScratchArena;
    u.name = "scratch arena";
    u.tier = Tier::T0;
    u.shedOrder = 200;
    u.lossless = false;
    const uint64_t b0 = PlanArena(requests, Tier::T0).bytes;
    u.levels.push_back(b0);
    u.levelText.push_back(nullptr);
    if (b0 > 0) {
        u.levels.push_back(0);
        u.levelText.push_back("T0 temporaries off");
    }
    return u;
}

VramUser ScratchArenaExtraUser(const std::vector<ArenaRequest>& requests)
{
    VramUser u;
    u.id = kUserScratchArenaExtra;
    u.name = "scratch arena (optional temporaries)";
    u.tier = Tier::T1;
    u.shedOrder = 0;
    u.lossless = false;
    const uint64_t b0 = PlanArena(requests, Tier::T0).bytes;
    const uint64_t b1 = PlanArena(requests, Tier::T1).bytes;
    const uint64_t b2 = PlanArena(requests, Tier::T2).bytes;
    const uint64_t i2 = b2 > b0 ? b2 - b0 : 0;
    const uint64_t i1 = b1 > b0 ? b1 - b0 : 0;
    u.levels.push_back(i2);
    u.levelText.push_back(nullptr);
    if (i1 < u.levels.back()) {
        u.levels.push_back(i1);
        u.levelText.push_back("T2 temporaries off");
    }
    if (u.levels.back() > 0) {
        u.levels.push_back(0);
        u.levelText.push_back("T1 and T2 temporaries off");
    }
    return u;
}

void AddScratchArenaUsers(std::vector<VramUser>& users, const std::vector<ArenaRequest>& requests)
{
    users.push_back(ScratchArenaT0User(requests));
    users.push_back(ScratchArenaExtraUser(requests));
}

ArenaGrant ArenaGrantFor(const std::vector<ArenaRequest>& requests, uint64_t t0Bytes, uint64_t extraBytes)
{
    ArenaGrant g;
    const uint64_t b0 = PlanArena(requests, Tier::T0).bytes;
    if (b0 > t0Bytes)
        return g;   // off
    g.any = true;
    for (Tier t : { Tier::T2, Tier::T1 }) {
        const uint64_t bt = PlanArena(requests, t).bytes;
        if ((bt > b0 ? bt - b0 : 0) <= extraBytes) {
            g.maxTier = t;
            return g;
        }
    }
    g.maxTier = Tier::T0;
    return g;
}

TexShape ProductTexLayout::ShapeOf(size_t i, Dims d) const
{
    const uint64_t div = uint64_t(1) << terms[i].shift;
    TexShape s;
    s.w = terms[i].absW > 0 && terms[i].absH > 0 ? terms[i].absW : uint32_t((uint64_t(d.width) + div - 1) / div);
    s.h = terms[i].absW > 0 && terms[i].absH > 0 ? terms[i].absH : uint32_t((uint64_t(d.height) + div - 1) / div);
    s.fmt = terms[i].fmt;
    return s;
}

uint64_t ProductTexLayout::BytesPerBuffer(Dims d) const
{
    uint64_t b = 0;
    for (size_t i = 0; i < terms.size(); ++i)
        b += ShapeBytes(ShapeOf(i, d));
    return b;
}

bool ProductTexLayout::MatchesDecl(const ProductDecl& decl, Dims d) const
{
    bool hasAbs = false;
    for (const TexTerm& t : terms)
        if (t.absW > 0 && t.absH > 0)
            hasAbs = true;
    if (!hasAbs)
        return BytesPerBuffer(d) == BytesOf(decl.size, d);
    const size_t n = decl.size.termCount < decl.size.terms.size() ? size_t(decl.size.termCount) : decl.size.terms.size();
    // fixedBytes (P12 LUT, 16 KB) is a texture the kernel holds itself, not a grid term: not compared here.
    if (n == 0)
        return false;
    std::map<uint8_t, uint64_t> declRate, layoutRate;
    for (size_t i = 0; i < n; ++i)
        declRate[decl.size.terms[i].shift] += decl.size.terms[i].bytesPerCell;
    for (const TexTerm& t : terms) {
        if (declRate.find(t.shift) == declRate.end())
            return false;   // a shift the declaration does not count
        layoutRate[t.shift] += BytesPerTexel(t.fmt);
        if (t.absW > 0 && t.absH > 0) {
            const uint64_t div = uint64_t(1) << t.shift;
            const uint64_t gw = (uint64_t(d.width) + div - 1) / div;
            const uint64_t gh = (uint64_t(d.height) + div - 1) / div;
            if (uint64_t(t.absW) > gw || uint64_t(t.absH) > gh)
                return false;   // larger than the declared grid in one axis
        }
    }
    for (const auto& kv : declRate) {
        const auto it = layoutRate.find(kv.first);
        if (kv.second != 0 && (it == layoutRate.end() || it->second != kv.second))
            return false;
        if (kv.second == 0 && it != layoutRate.end() && it->second != 0)
            return false;
    }
    return true;
}

std::string FormatMB(uint64_t bytes)
{
    char s[48];
    std::snprintf(s, sizeof(s), "%.1f MiB", double(bytes) / (1024.0 * 1024.0));
    return s;
}

std::vector<std::string> VramLedgerLines(const TierPlan& plan, const ArenaPlan& arena, const Registry& reg)
{
    std::vector<std::string> lines;
    for (const UserGrant& g : plan.governor.grants) {
        std::string line = std::string("VRAM ") + Token(g.tier) + " " + g.name + ": " + FormatMB(g.bytes) + " level "
                           + std::to_string(g.level);
        if (g.shed)
            line += " (off)";
        else if (g.reduced)
            line += " (reduced)";
        lines.push_back(line);
    }
    for (const TierEntry& e : plan.entries)
        if (e.residency == Residency::Transient && reg.Has(e.id))
            lines.push_back(std::string("VRAM ") + reg.Get(e.id).name + ": transient (counted in the scratch arena)");
    {
        std::string line = std::string("VRAM scratch arena plan (up to ") + Token(arena.maxTier) + "): "
                           + std::to_string(arena.pools.size()) + " pools, " + FormatMB(arena.bytes) + ", busiest scope "
                           + FormatMB(arena.maxScopeBytes) + ", private temporaries would be " + FormatMB(arena.sumAllBytes);
        if (arena.shedRequests > 0)
            line += ", " + std::to_string(arena.shedRequests) + " shed by tier";
        lines.push_back(line);
    }
    lines.push_back(std::string("VRAM total ") + FormatMB(plan.vramBytes) + " of budget " + FormatMB(plan.budgetBytes)
                    + (plan.liveOverBudget ? " (OVER budget)" : " (fits)"));
    return lines;
}

} // namespace VpSkeleton
