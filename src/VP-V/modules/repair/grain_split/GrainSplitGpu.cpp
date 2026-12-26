// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split GPU passes (GrainSplitGpu.h). Mirrors GrainSplit::Compute (GrainSplit.h), the v3 law (refs/116 s6):
// the two low bands at half resolution and the full-resolution work in shared-memory tiles, the pass structure of
// texture_restore (TextureRestore.cpp: HALF / LOWH / LOWV / STATS / GRAIN / APPLY). Default Unit-5 has no full-resolution
// intermediates; Unit-6 opt-in (Options::unit6SingleG1 = true, private-texture path only) allocates two full-res R32F
// intermediates (m_g1H, m_g1) accounted by WorkingBytes(..., unit6SingleG1 = true).
#include <pch.h>

#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/SkeletonAcquire.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

namespace GrainSplit
{
	namespace Gpu
	{
		namespace
		{
			// Geometry shared by the passes (defines): GS_W/GS_H plane, GS_HW/GS_HH half plane, GS_B block, GS_BW/GS_BH grid.
			// Weights: w1/R1 full-resolution fine band (sigmaFine s), wb/RB and w6/R6 the half-resolution base and low bands
			// (V3HalfWeight of sigmaBase s and sigmaLow s), RL = max(RB, R6).

			// 1. HALF + ACROSS: the half plane by the shared U3 accessor vpu_half_luma_comp (VpUnit::HalfLuma::GlslComponent,
			// channel GS_COMP) in codes (GS_INV_CU) into shared memory (GrainSplit::V3Half), then the base and low Gaussians
			// across (half-resolution edges clamped). Tile TW x TH half px per workgroup (128 x 2 = 256 threads; cuts 4K halo
			// over-fetch from 1.66x to 1.33x and strictly reduces shared memory vs 64 x 4).
			const char* const HALF_HEADER = R"GLSL(
#define TW 128
#define TH 2
#define SW (TW + 2 * RL)
shared float s_r[TH * SW];
)GLSL";
			const char* const HALF_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TW, TH);
int qy = clamp(org.y + lid.y, GS_AHY0, GS_AHY1 - 1);
int rowBase = lid.y * SW;
for (int c = lid.x; c < SW; c += TW) {
    int qx = clamp(org.x - RL + c, GS_AHX0, GS_AHX1 - 1);
    s_r[rowBase + c] = vpu_half_luma_comp(src, ivec2(qx, qy), GS_COMP) * GS_INV_CU;
}
barrier();
ivec2 q = org + lid;
if (q.x < GS_HW && q.y < GS_HH) {
    int c0 = rowBase + lid.x + RL;
    float ab = 0.0, a6 = 0.0;
    for (int k = -RB; k <= RB; k++) ab += wb_w[k + RB] * s_r[c0 + k];
    for (int k = -R6; k <= R6; k++) a6 += w6_w[k + R6] * s_r[c0 + k];
    imageStore(tmp_out, q, vec4(ab, a6, 0.0, 0.0));
}
)GLSL";

			// 2. DOWN: the base and low Gaussians down (half resolution) -> low = (Gb, G6). Tile TC x TR half px (16 x 64).
			const char* const DOWN_HEADER = R"GLSL(
#define TC 16
#define TR 64
#define SH (TR + 2 * RL)
shared vec2 s_c[SH * TC];
)GLSL";
			const char* const DOWN_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TC, TR);
int qx = clamp(org.x + lid.x, GS_AHX0, GS_AHX1 - 1);
for (int r = lid.y; r < SH; r += 16) {
    int qy = clamp(org.y - RL + r, GS_AHY0, GS_AHY1 - 1);
    s_c[r * TC + lid.x] = texelFetch(tmp, ivec2(qx, qy), 0).xy;
}
barrier();
for (int s = 0; s < TR / 16; s++) {
    int ry = lid.y + 16 * s;
    ivec2 q = org + ivec2(lid.x, ry);
    if (q.x < GS_HW && q.y < GS_HH) {
        float ab = 0.0, a6 = 0.0;
        int base = (ry + RL) * TC + lid.x;
        for (int k = -RB; k <= RB; k++) ab += wb_w[k + RB] * s_c[base + k * TC].x;
        for (int k = -R6; k <= R6; k++) a6 += w6_w[k + R6] * s_c[base + k * TC].y;
        imageStore(low_out, q, vec4(ab, a6, 0.0, 0.0));
    }
}
)GLSL";

			// The half-resolution bands at a full-resolution pixel from the shared tile s_l (half indices lo .. lo + LA - 1 with
			// lo = org / 2 - 1, loaded clamped): bilinear at (p + 0.5) / 2 - 0.5, the arithmetic of GrainSplit::V3LowAt. Any
			// origin parity: for p in [org, org + n - 1] the taps span lo + 1 .. lo + (n + 1) / 2 + 1 <= lo + n / 2 + 2.
			const char* const LOW_S_GLSL = R"GLSL(
vec2 low_s(ivec2 p, ivec2 lo)
{
    vec2 h = (vec2(p) + vec2(0.5)) * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    // W23-NEON-B1: clamp tile index into [0, LA - 2] so cropped/letterbox bar workgroups never read OOB in s_l.
    ivec2 a = clamp(i0 - lo, ivec2(0), ivec2(LA - 2));
    vec2 v00 = s_l[a.y * LA + a.x], v10 = s_l[a.y * LA + a.x + 1];
    vec2 v01 = s_l[(a.y + 1) * LA + a.x], v11 = s_l[(a.y + 1) * LA + a.x + 1];
    vec2 top = v00 + (v10 - v00) * f.x, bot = v01 + (v11 - v01) * f.x;
    return top + (bot - top) * f.y;
}
)GLSL";

			// 3a. STATS (refs/127 A1, unit 5): one workgroup per CH x CH chunk (CH = min(B, 16); GS_NC = ceil(B / CH) chunks per
			// block edge, grid bw * GS_NC x bh * GS_NC, every chunk in parallel): the chunk and its R1 apron in shared memory, G1
			// separably, the bands per pixel; per sub-block that meets the chunk (one thread each, the pixel order of unit 4) the
			// sum of (D^2, d1^2, d2^2, d3^2) over its in-plane pixels -> part_out at ((bx * SUB + si) * GS_S + ox, (by * SUB + sj)
			// * GS_S + oy), (ox, oy) = the chunk's place in the sub-block's chunk span (GS_S = the longest span, 1 when CH is a
			// multiple of B / SUB). Deterministic: no atomics.
			const char* const STATS_HEADER = R"GLSL(
#define AP (CH + 2 * R1)
#define LA (CH / 2 + 3)
#define NSUB (GS_SUB * GS_SUB)
shared float s_y[AP * AP];
shared float s_hh[AP * CH];
shared vec2 s_l[LA * LA];
shared vec4 s_px[CH * CH];
)GLSL";
			const char* const STATS_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy) / GS_NC;
ivec2 kc = ivec2(gl_WorkGroupID.xy) - blk * GS_NC;
int cx = kc.x * CH, cy = kc.y * CH;
ivec2 org = blk * GS_B + ivec2(cx, cy);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AP; r += 16) {
    int sy = clamp(org.y - R1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AP;
    for (int c = lid.x; c < AP; c += 16) {
        int sx = clamp(org.x - R1 + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AP; r += 16) {
    int yRow = r * AP;
    int hRow = r * CH;
    for (int c = lid.x; c < CH; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + R1;
        for (int k = -R1; k <= R1; k++) acc += w1_w[k + R1] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
barrier();
if (lid.x < CH && lid.y < CH) {
    ivec2 p = org + lid;
    float g1 = 0.0;
    for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_hh[(lid.y + R1 + k) * CH + lid.x];
    float y = s_y[(lid.y + R1) * AP + lid.x + R1];
    vec2 l = low_s(p, lo);
    float d1 = y - g1, d2 = g1 - l.x, d3 = l.x - l.y, dd = d1 + d2;
    bool inside = p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1;
    s_px[lid.y * CH + lid.x] = inside ? vec4(dd * dd, d1 * d1, d2 * d2, d3 * d3) : vec4(-1.0);
}
barrier();
if (li < uint(NSUB)) {
    int si = int(li) % GS_SUB, sj = int(li) / GS_SUB;
    int sx0 = (si * GS_B) / GS_SUB, sy0 = (sj * GS_B) / GS_SUB;
    int x0 = max(sx0, cx), x1 = min(((si + 1) * GS_B) / GS_SUB, cx + CH);
    int y0 = max(sy0, cy), y1 = min(((sj + 1) * GS_B) / GS_SUB, cy + CH);
    if (x0 < x1 && y0 < y1) {
        vec4 acc = vec4(0.0);
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) {
                int px = blk.x * GS_B + xx, py = blk.y * GS_B + yy;
                if (px >= GS_AX0 && px < GS_AX1 && py >= GS_AY0 && py < GS_AY1)
                    acc += s_px[(yy - cy) * CH + (xx - cx)];
            }
        ivec2 o = kc - ivec2(sx0 / CH, sy0 / CH);
        imageStore(part_out, ivec2((blk.x * GS_SUB + si) * GS_S + o.x, (blk.y * GS_SUB + sj) * GS_S + o.y), acc);
    }
}
)GLSL";

			// 3b. REDUCE (unit 5): one thread per block. Per sub-block (fixed order) the chunk partials of its span (chunk order
			// of unit 4) and its in-plane pixel count (analytic: the sub-block rectangle clipped to the active picture); then the
			// quietest sub-block energies (sorted) x CAL and the block means -> quiet = (quiet, e3, e1, e2).
			const char* const REDUCE_BODY = R"GLSL(
ivec2 blk = ivec2(gl_GlobalInvocationID.xy);
if (blk.x < GS_BW && blk.y < GS_BH) {
    float e[NSUB];
    int n = 0;
    vec4 tot = vec4(0.0);
    float cnt = 0.0;
    bool badBlock = false;
    ivec2 borg = blk * GS_B;
    for (int i = 0; i < NSUB; i++) {
        int si = i % GS_SUB, sj = i / GS_SUB;
        int x0 = (si * GS_B) / GS_SUB, x1 = ((si + 1) * GS_B) / GS_SUB;
        int y0 = (sj * GS_B) / GS_SUB, y1 = ((sj + 1) * GS_B) / GS_SUB;
        vec4 s = vec4(0.0);
        float c = 0.0;
        if (x0 < x1 && y0 < y1) {
            for (int ky = y0 / CH; ky <= (y1 - 1) / CH; ky++)
                for (int kx = x0 / CH; kx <= (x1 - 1) / CH; kx++)
                    s += texelFetch(part, ivec2((blk.x * GS_SUB + si) * GS_S + kx - x0 / CH, (blk.y * GS_SUB + sj) * GS_S + ky - y0 / CH), 0);
            c = float(max(0, min(borg.x + x1, GS_AX1) - max(borg.x + x0, GS_AX0)) * max(0, min(borg.y + y1, GS_AY1) - max(borg.y + y0, GS_AY0)));
        }
        if ((floatBitsToUint(s.x) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.y) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.z) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.w) & 0x7f800000u) == 0x7f800000u) badBlock = true;
        if (c > 0.0) { e[n] = s.x / c; n++; }
        tot += s;
        cnt += c;
    }
    for (int i = 1; i < n; i++) {
        float v = e[i];
        int j = i - 1;
        while (j >= 0 && e[j] > v) { e[j + 1] = e[j]; j--; }
        e[j + 1] = v;
    }
    int nq = min(n, max(1, GS_QUIET));
    float m = 0.0;
    for (int i = 0; i < nq; i++) m += e[i];
    float quiet = badBlock ? uintBitsToFloat(0x7fc00000u) : (n > 0 ? GS_CAL * m / float(nq) : 0.0);
    float c = max(cnt, 1.0);
    imageStore(quiet_out, blk, vec4(quiet, tot.w / c, tot.y / c, tot.z / c));
}
)GLSL";

			// 4a. LEVEL (refs/116b, unit 4; GS 155 zero-energy exclusion): ONE workgroup. Per luma bin the 10th percentile of
			// the blocks' quiet values, by an integer histogram of 1/8-octave classes (key from the float bits: identical to
			// GrainSplit::LevelKey), -> level_out(bin) = (class-midpoint level in ten-bit-equivalent codes^2, valid, 0, 0).
			// Integer counts make the table order-independent.
			// GS 155: at the two quantization boundary bins (bin 0 crushed black, bin GS_LEVEL_BINS - 1 clipped white), blocks
			// with ten-bit-equivalent energy q <= 1/12 code^2 (GS_LEVEL_ZERO_FLOOR, variance of uniform [-0.5, +0.5] code
			// quantization rounding error: integral_{-0.5}^{+0.5} x^2 dx = 1/12) are excluded so flat-clipped blocks cannot
			// collapse the boundary percentile toward zero. Exclusion is strictly by energy, NEVER by pixel code value
			// (ADR-0002: grainy BTB/WTW blocks have q > 1/12 and remain included). Mirrors GrainSplit::GrainLevelTable.
			const char* const LEVEL_SHMEM_HEADER = R"GLSL(
#define GS_KEYS 160
shared uint s_hist[GS_LEVEL_BINS * GS_KEYS];
shared uint s_n[GS_LEVEL_BINS];
)GLSL";
			const char* const LEVEL_LUMA_HEADER = R"GLSL(float gs_block_luma(ivec2 b)
{
    ivec2 p = ivec2(clamp(b.x * GS_B + GS_B / 2, GS_AX0, GS_AX1 - 1), clamp(b.y * GS_B + GS_B / 2, GS_AY0, GS_AY1 - 1));
    vec2 h = (vec2(p) + vec2(0.5)) * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    ivec2 hlo = ivec2(GS_AHX0, GS_AHY0), hhi = ivec2(GS_AHX1 - 1, GS_AHY1 - 1);
    float a = texelFetch(low, clamp(i0, hlo, hhi), 0).x, bb = texelFetch(low, clamp(i0 + ivec2(1, 0), hlo, hhi), 0).x;
    float c = texelFetch(low, clamp(i0 + ivec2(0, 1), hlo, hhi), 0).x, d = texelFetch(low, clamp(i0 + ivec2(1, 1), hlo, hhi), 0).x;
    float top = a + (bb - a) * f.x, bot = c + (d - c) * f.x;
    return top + (bot - top) * f.y;
}
int gs_level_bin(float lumaTen)
{
    return clamp(int(floor(lumaTen * float(GS_LEVEL_BINS) / 1024.0)), 0, GS_LEVEL_BINS - 1);
}
)GLSL";
			const char* const LEVEL_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
for (uint i = li; i < uint(GS_LEVEL_BINS * GS_KEYS); i += 256u) s_hist[i] = 0u;
if (li < uint(GS_LEVEL_BINS)) s_n[li] = 0u;
barrier();
for (uint i = li; i < uint(GS_BW * GS_BH); i += 256u) {
    ivec2 b = ivec2(int(i % uint(GS_BW)), int(i / uint(GS_BW)));
    if (b.x < GS_ABX0 || b.x >= GS_ABX1 || b.y < GS_ABY0 || b.y >= GS_ABY1) continue;
    float q = texelFetch(quiet, b, 0).x / (GS_CODE_SCALE * GS_CODE_SCALE);
    float lumaTen = gs_block_luma(b) / GS_CODE_SCALE;
    // IEEE-754 bit check for NaN/Inf (immune to FXC fast-math eliding isnan()/isinf() without /Gis).
    bool qBad = (floatBitsToUint(q) & 0x7f800000u) == 0x7f800000u || q < 0.0 || q >= 1e30;
    bool lBad = (floatBitsToUint(lumaTen) & 0x7f800000u) == 0x7f800000u || lumaTen < -1e30 || lumaTen >= 1e30;
    if (qBad || lBad) continue;
    int bin = gs_level_bin(lumaTen);
    bool isGuardBin = (bin == 0 || bin == GS_LEVEL_BINS - 1) ||
        (GS_IS_CHROMA != 0 && (bin == GS_LEVEL_BINS / 2 || bin == (GS_LEVEL_BINS / 2) - 1));
    if (isGuardBin && !(q > GS_LEVEL_ZERO_FLOOR)) continue;
    int key = clamp(int(floatBitsToUint(max(q, 0.015625)) >> 20) - 968, 0, GS_KEYS - 1);
    atomicAdd(s_hist[bin * GS_KEYS + key], 1u);
    atomicAdd(s_n[bin], 1u);
}
barrier();
if (li < uint(GS_LEVEL_BINS)) {
    int j = int(li);
    int n = int(s_n[j]);
    vec4 o = vec4(0.0);
    if (n >= GS_LEVEL_MINB && n > 0) {
        int r = max(1, (GS_LEVEL_PCT * n + 99) / 100);
        int acc = 0, k = 0;
        for (; k < GS_KEYS; k++) {
            acc += int(s_hist[j * GS_KEYS + k]);
            if (acc >= r) break;
        }
        k = min(k, GS_KEYS - 1);
        o = vec4(uintBitsToFloat((uint(k + 968) << 20) | (1u << 19)), 1.0, 0.0, 0.0);
    }
    imageStore(level_out, ivec2(j, 0), o);
}
)GLSL";

			// 4b. NMIN: per block, the minimum of quiet over (2 n + 1)^2 active-rect blocks, then (unit 4) capped by the frame level function
			// at the block's luma (piecewise linear over the valid bin centres, constant beyond) -> blocks = (N, e3, e1, e2).
			const char* const NMIN_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
if (b.x < GS_BW && b.y < GS_BH) {
    float m = 1e30;
    for (int j = -GS_NG; j <= GS_NG; j++)
        for (int i = -GS_NG; i <= GS_NG; i++)
            m = min(m, texelFetch(quiet, ivec2(clamp(b.x + i, GS_ABX0, GS_ABX1 - 1), clamp(b.y + j, GS_ABY0, GS_ABY1 - 1)), 0).x);
#if GS_LEVEL_ON
    float lumaTen = gs_block_luma(b) / GS_CODE_SCALE;
    float pos = lumaTen * float(GS_LEVEL_BINS) / 1024.0 - 0.5;
    int lo = -1, hi = -1;
    for (int j = 0; j < GS_LEVEL_BINS; j++) {
        if (texelFetch(level, ivec2(j, 0), 0).y < 0.5) continue;
        if (float(j) <= pos) lo = j;
        if (float(j) >= pos && hi < 0) hi = j;
    }
    if (lo >= 0 || hi >= 0) {
        float cap;
        if (lo < 0) cap = texelFetch(level, ivec2(hi, 0), 0).x;
        else if (hi < 0 || hi == lo) cap = texelFetch(level, ivec2(lo, 0), 0).x;
        else {
            float a = texelFetch(level, ivec2(lo, 0), 0).x, c = texelFetch(level, ivec2(hi, 0), 0).x;
            cap = a + (c - a) * ((pos - float(lo)) / float(hi - lo));
        }
        m = min(m, cap * GS_CODE_SCALE * GS_CODE_SCALE);
    }
#endif
    vec4 q = texelFetch(quiet, b, 0);
    imageStore(blocks_out, b, vec4(m, q.y, q.z, q.w));
}
)GLSL";

			// 5. APPLY: 16 x 16 output px per workgroup; the plane with a 1 px border and the R1 apron in shared memory,
			// G1 for the 16 x 16 centre, D = Y - Gb over the 18 x 18 (positions clamped to active rect, as GrainSplit's d.get), the 3 x 3
			// energy, f = clamp(1 - kappa N / max(e, floor), 0, 1) -> the product (Full: split rgba32f; Compact: A, B).
			const char* const APPLY_HEADER = R"GLSL(
#define AC 16
#define AW (AC + 2)
#define AA (AW + 2 * R1)
#define LA (AC / 2 + 2)
shared float s_y[AA * AA];
shared float s_hh[AA * AC];
shared vec2 s_l[LA * LA];
shared float s_d[AW * AW];
)GLSL";
			const char* const APPLY_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 so = org - ivec2(1 + R1);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AA; r += 16) {
    int sy = clamp(so.y + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AA;
    for (int c = lid.x; c < AA; c += 16) {
        int sx = clamp(so.x + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AA; r += 16) {
    int yRow = r * AA;
    int hRow = r * AC;
    for (int c = lid.x; c < AC; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + 1 + R1;
        for (int k = -R1; k <= R1; k++) acc += w1_w[k + R1] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
for (int r = lid.y; r < AW; r += 16) {
    int qy = clamp(org.y - 1 + r, GS_AY0, GS_AY1 - 1);
    int sqy = clamp(qy - so.y, 0, AA - 1);
    int dRow = r * AW;
    for (int c = lid.x; c < AW; c += 16) {
        int qx = clamp(org.x - 1 + c, GS_AX0, GS_AX1 - 1);
        int sqx = clamp(qx - so.x, 0, AA - 1);
        s_d[dRow + c] = s_y[sqy * AA + sqx] - low_s(ivec2(qx, qy), lo).x;
    }
}
barrier();
ivec2 p = org + lid;
if (p.x < GS_W && p.y < GS_H) {
    float g1 = 0.0;
    for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_hh[(lid.y + 1 + R1 + k) * AC + lid.x];
    int ci = (lid.y + 1) * AW + lid.x + 1;
    float e = 0.0;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            float v = s_d[ci + j * AW + i];
            e += v * v;
        }
    e /= 9.0;
    float y = s_y[(lid.y + 1 + R1) * AA + lid.x + 1 + R1];
    float gb = low_s(p, lo).x;
    float d1 = y - g1, d2 = g1 - gb;
    ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
    float nn = texelFetch(blocks, ab, 0).x;
    float f = clamp(1.0 - GS_KAPPA * nn / max(e, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
    imageStore(split_a, p, vec4(f * d1, f * d2, 0.0, 0.0));
    imageStore(split_b, p, vec4(f, gb * GS_CU, 0.0, 0.0));
#else
    imageStore(split_out, p, vec4(f * d1, f * d2, f, gb));
#endif
}
)GLSL";

			// P3-4K-SPEEDUP: 32x32 tile fast paths for STATS (B == 32, SUB == 4; s_y holds SY_N = max(AP^2, 2048) floats,
			// because the reduction phase reuses it as two 1024-float arrays) and APPLY (R1 >= 2).
			// Cuts 4K global halo over-fetch by ~2x (5.06x->2.64x in STATS, 5.64x->2.85x in APPLY), cuts workgroups 4x,
			// reuses dead shared arrays to keep occupancy high (20.7 KB in APPLY, 24.5 KB in STATS), and preserves
			// exact unit-4 float summation order (bit-identical to unit 4 on every pixel).
			const char* const STATS32_HEADER = R"GLSL(
#define CH32 32
#define AP (CH32 + 2 * R1)
#define LA (CH32 / 2 + 3)
shared float s_y[SY_N];
shared float s_hh[AP * CH32];
shared vec2 s_l[LA * LA];
shared float s_w[CH32 * CH32];
)GLSL";
			const char* const STATS32_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 org = blk * CH32;
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AP; r += 16) {
    int sy = clamp(org.y - R1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AP;
    for (int c = lid.x; c < AP; c += 16) {
        int sx = clamp(org.x - R1 + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AP; r += 16) {
    int yRow = r * AP;
    int hRow = r * CH32;
    for (int c = lid.x; c < CH32; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + R1;
        for (int k = -R1; k <= R1; k++) acc += w1_w[k + R1] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
barrier();
vec4 px00, px10, px01, px11;
for (int dy = 0; dy < 2; dy++) {
    int py = lid.y + 16 * dy;
    for (int dx = 0; dx < 2; dx++) {
        int px = lid.x + 16 * dx;
        ivec2 p = org + ivec2(px, py);
        float g1 = 0.0;
        for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_hh[(py + R1 + k) * CH32 + px];
        float y = s_y[(py + R1) * AP + px + R1];
        vec2 l = low_s(p, lo);
        float d1 = y - g1, d2 = g1 - l.x, d3 = l.x - l.y, dd = d1 + d2;
        bool inside = p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1;
        vec4 v = inside ? vec4(dd * dd, d1 * d1, d2 * d2, d3 * d3) : vec4(0.0);
        if (dy == 0) { if (dx == 0) px00 = v; else px10 = v; }
        else         { if (dx == 0) px01 = v; else px11 = v; }
    }
}
barrier();
{
    int i00 = lid.y * CH32 + lid.x;
    int i10 = i00 + 16;
    int i01 = (lid.y + 16) * CH32 + lid.x;
    int i11 = i01 + 16;
    s_y[i00] = px00.x; s_y[1024 + i00] = px00.y; s_hh[i00] = px00.z; s_w[i00] = px00.w;
    s_y[i10] = px10.x; s_y[1024 + i10] = px10.y; s_hh[i10] = px10.z; s_w[i10] = px10.w;
    s_y[i01] = px01.x; s_y[1024 + i01] = px01.y; s_hh[i01] = px01.z; s_w[i01] = px01.w;
    s_y[i11] = px11.x; s_y[1024 + i11] = px11.y; s_hh[i11] = px11.z; s_w[i11] = px11.w;
}
barrier();
if (li < 16u) {
    int si = int(li) & 3, sj = int(li) >> 2;
    int x0 = si * 8, y0 = sj * 8;
    vec4 acc = vec4(0.0);
    for (int yy = y0; yy < y0 + 8; yy++) {
        int py = org.y + yy;
        if (py < GS_AY0 || py >= GS_AY1) continue;
        int row = yy * CH32;
        for (int xx = x0; xx < x0 + 8; xx++) {
            int px = org.x + xx;
            if (px >= GS_AX0 && px < GS_AX1) {
                int idx = row + xx;
                acc += vec4(s_y[idx], s_y[1024 + idx], s_hh[idx], s_w[idx]);
            }
        }
    }
    imageStore(part_out, ivec2(blk.x * 4 + si, blk.y * 4 + sj), acc);
}
)GLSL";

			const char* const APPLY32_HEADER = R"GLSL(
#define AC 32
#define AW (AC + 2)
#define AA (AW + 2 * R1)
#define LA (AC / 2 + 2)
shared float s_y[AA * AA];
shared float s_hh[AA * AC];
shared vec2 s_l[LA * LA];
)GLSL";
			const char* const APPLY32_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 so = org - ivec2(1 + R1);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AA; r += 16) {
    int sy = clamp(so.y + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AA;
    for (int c = lid.x; c < AA; c += 16) {
        int sx = clamp(so.x + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AA; r += 16) {
    int yRow = r * AA;
    int hRow = r * AC;
    for (int c = lid.x; c < AC; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + 1 + R1;
        for (int k = -R1; k <= R1; k++) acc += w1_w[k + R1] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
barrier();
float g1_00, g1_10, g1_01, g1_11;
float y_00, y_10, y_01, y_11;
float gb_00, gb_10, gb_01, gb_11;
for (int dy = 0; dy < 2; dy++) {
    int py = lid.y + 16 * dy;
    for (int dx = 0; dx < 2; dx++) {
        int px = lid.x + 16 * dx;
        float g1 = 0.0;
        for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_hh[(py + 1 + R1 + k) * AC + px];
        float yv = s_y[(py + 1 + R1) * AA + px + 1 + R1];
        float gbv = low_s(org + ivec2(px, py), lo).x;
        if (dy == 0) {
            if (dx == 0) { g1_00 = g1; y_00 = yv; gb_00 = gbv; }
            else         { g1_10 = g1; y_10 = yv; gb_10 = gbv; }
        } else {
            if (dx == 0) { g1_01 = g1; y_01 = yv; gb_01 = gbv; }
            else         { g1_11 = g1; y_11 = yv; gb_11 = gbv; }
        }
    }
}
barrier();
// s_hh is now dead and has size AA * 32 >= 38 * 32 = 1216 >= 34 * 34 = AW * AW (guaranteed by host gate R1 >= 2).
for (int r = lid.y; r < AW; r += 16) {
    int qy = clamp(org.y - 1 + r, GS_AY0, GS_AY1 - 1);
    int sqy = clamp(qy - so.y, 0, AA - 1);
    int dRow = r * AW;
    for (int c = lid.x; c < AW; c += 16) {
        int qx = clamp(org.x - 1 + c, GS_AX0, GS_AX1 - 1);
        int sqx = clamp(qx - so.x, 0, AA - 1);
        s_hh[dRow + c] = s_y[sqy * AA + sqx] - low_s(ivec2(qx, qy), lo).x;
    }
}
barrier();
for (int dy = 0; dy < 2; dy++) {
    int py = lid.y + 16 * dy;
    for (int dx = 0; dx < 2; dx++) {
        int px = lid.x + 16 * dx;
        ivec2 p = org + ivec2(px, py);
        if (p.x < GS_W && p.y < GS_H) {
            int ci = (py + 1) * AW + px + 1;
            float e = 0.0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++) {
                    float v = s_hh[ci + j * AW + i];
                    e += v * v;
                }
            e /= 9.0;
            float y = (dy == 0) ? ((dx == 0) ? y_00 : y_10) : ((dx == 0) ? y_01 : y_11);
            float g1 = (dy == 0) ? ((dx == 0) ? g1_00 : g1_10) : ((dx == 0) ? g1_01 : g1_11);
            float gb = (dy == 0) ? ((dx == 0) ? gb_00 : gb_10) : ((dx == 0) ? gb_01 : gb_11);
            float d1 = y - g1, d2 = g1 - gb;
            ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
            float nn = texelFetch(blocks, ab, 0).x;
            float f = clamp(1.0 - GS_KAPPA * nn / max(e, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
            imageStore(split_a, p, vec4(f * d1, f * d2, 0.0, 0.0));
            imageStore(split_b, p, vec4(f, gb * GS_CU, 0.0, 0.0));
#else
            imageStore(split_out, p, vec4(f * d1, f * d2, f, gb));
#endif
        }
    }
}
)GLSL";

			constexpr const char* kArenaOwner = "grain_split";
			constexpr int kHalfTw = 128, kHalfTh = 2, kDownTc = 16, kDownTr = 64, kDownPairTr = 32, kApplyTile = 16;
			constexpr int kG1HTw = 128, kG1HTh = 2;

			// Unit-6 Single-G1 (Option A): compute the separable fine Gaussian G1 once in FP32 (R32F) via 1D horizontal G1H
			// followed by 1D vertical G1V fused into STATS (writing both part_out and g1_out), then read g1_tex in a blur-free
			// APPLY pass. Bit-exact to Unit-4/Unit-5 (same FP32 tap loop order, boundary clamping, and sub-block reduction).
			// Kept strictly separate from the constants hashed by FullShaderFingerprint().
			const char* const G1H_HEADER = R"GLSL(
#define G1H_TW 128
#define G1H_TH 2
#define G1H_SW (G1H_TW + 2 * R1)
shared float s_g1h[G1H_TH * G1H_SW];
)GLSL";
			const char* const G1H_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(G1H_TW, G1H_TH);
int sy = clamp(org.y + lid.y, GS_AY0, GS_AY1 - 1);
int rowBase = lid.y * G1H_SW;
for (int c = lid.x; c < G1H_SW; c += G1H_TW) {
    int sx = clamp(org.x - R1 + c, GS_AX0, GS_AX1 - 1);
    s_g1h[rowBase + c] = gs_y(sx, sy);
}
barrier();
ivec2 q = org + lid;
if (q.x < GS_W && q.y < GS_H) {
    int c0 = rowBase + lid.x + R1;
    float acc = 0.0;
    for (int k = -R1; k <= R1; k++) acc += w1_w[k + R1] * s_g1h[c0 + k];
    imageStore(g1h_out, q, vec4(acc, 0.0, 0.0, 0.0));
}
)GLSL";

			const char* const STATS32_G1V_HEADER = R"GLSL(
#define CH32 32
#define AP (CH32 + 2 * R1)
#define LA (CH32 / 2 + 3)
shared float s_buf[SBUF_N];
shared vec2 s_l[LA * LA];
)GLSL";
			const char* const STATS32_G1V_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 org = blk * CH32;
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AP; r += 16) {
    int sy = clamp(org.y - R1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * CH32;
    for (int c = lid.x; c < CH32; c += 16) {
        int sx = clamp(org.x + c, 0, GS_W - 1);
        s_buf[rowBase + c] = texelFetch(g1h, ivec2(sx, sy), 0).x;
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
vec4 px00, px10, px01, px11;
for (int dy = 0; dy < 2; dy++) {
    int py = lid.y + 16 * dy;
    for (int dx = 0; dx < 2; dx++) {
        int px = lid.x + 16 * dx;
        ivec2 p = org + ivec2(px, py);
        vec4 v = vec4(0.0);
        if (p.x < GS_W && p.y < GS_H) {
            float g1 = 0.0;
            for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_buf[(py + R1 + k) * CH32 + px];
            imageStore(g1_out, p, vec4(g1, 0.0, 0.0, 0.0));
            if (p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1) {
                float y = gs_y(p.x, p.y);
                vec2 l = low_s(p, lo);
                float d1 = y - g1, d2 = g1 - l.x, d3 = l.x - l.y, dd = d1 + d2;
                v = vec4(dd * dd, d1 * d1, d2 * d2, d3 * d3);
            }
        }
        if (dy == 0) { if (dx == 0) px00 = v; else px10 = v; }
        else         { if (dx == 0) px01 = v; else px11 = v; }
    }
}
barrier();
{
    int i00 = lid.y * CH32 + lid.x;
    int i10 = i00 + 16;
    int i01 = (lid.y + 16) * CH32 + lid.x;
    int i11 = i01 + 16;
    s_buf[i00] = px00.x; s_buf[1024 + i00] = px00.y; s_buf[2048 + i00] = px00.z; s_buf[3072 + i00] = px00.w;
    s_buf[i10] = px10.x; s_buf[1024 + i10] = px10.y; s_buf[2048 + i10] = px10.z; s_buf[3072 + i10] = px10.w;
    s_buf[i01] = px01.x; s_buf[1024 + i01] = px01.y; s_buf[2048 + i01] = px01.z; s_buf[3072 + i01] = px01.w;
    s_buf[i11] = px11.x; s_buf[1024 + i11] = px11.y; s_buf[2048 + i11] = px11.z; s_buf[3072 + i11] = px11.w;
}
barrier();
if (li < 16u) {
    int si = int(li) & 3, sj = int(li) >> 2;
    int x0 = si * 8, y0 = sj * 8;
    vec4 acc = vec4(0.0);
    for (int yy = y0; yy < y0 + 8; yy++) {
        int py = org.y + yy;
        if (py < GS_AY0 || py >= GS_AY1) continue;
        int row = yy * CH32;
        for (int xx = x0; xx < x0 + 8; xx++) {
            int px = org.x + xx;
            if (px >= GS_AX0 && px < GS_AX1) {
                int idx = row + xx;
                acc += vec4(s_buf[idx], s_buf[1024 + idx], s_buf[2048 + idx], s_buf[3072 + idx]);
            }
        }
    }
    imageStore(part_out, ivec2(blk.x * 4 + si, blk.y * 4 + sj), acc);
}
)GLSL";

			const char* const STATS_G1V_HEADER = R"GLSL(
#define AP (CH + 2 * R1)
#define LA (CH / 2 + 3)
#define NSUB (GS_SUB * GS_SUB)
shared float s_hh[AP * CH];
shared vec2 s_l[LA * LA];
shared vec4 s_px[CH * CH];
)GLSL";
			const char* const STATS_G1V_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy) / GS_NC;
ivec2 kc = ivec2(gl_WorkGroupID.xy) - blk * GS_NC;
int cx = kc.x * CH, cy = kc.y * CH;
ivec2 org = blk * GS_B + ivec2(cx, cy);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AP; r += 16) {
    int sy = clamp(org.y - R1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * CH;
    for (int c = lid.x; c < CH; c += 16) {
        int sx = clamp(org.x + c, 0, GS_W - 1);
        s_hh[rowBase + c] = texelFetch(g1h, ivec2(sx, sy), 0).x;
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
if (lid.x < CH && lid.y < CH) {
    ivec2 p = org + lid;
    bool inBlock = (cx + lid.x < GS_B) && (cy + lid.y < GS_B);
    vec4 v = vec4(-1.0);
    if (inBlock && p.x < GS_W && p.y < GS_H) {
        float g1 = 0.0;
        for (int k = -R1; k <= R1; k++) g1 += w1_w[k + R1] * s_hh[(lid.y + R1 + k) * CH + lid.x];
        imageStore(g1_out, p, vec4(g1, 0.0, 0.0, 0.0));
        if (p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1) {
            float y = gs_y(p.x, p.y);
            vec2 l = low_s(p, lo);
            float d1 = y - g1, d2 = g1 - l.x, d3 = l.x - l.y, dd = d1 + d2;
            v = vec4(dd * dd, d1 * d1, d2 * d2, d3 * d3);
        }
    }
    s_px[lid.y * CH + lid.x] = v;
}
barrier();
if (li < uint(NSUB)) {
    int si = int(li) % GS_SUB, sj = int(li) / GS_SUB;
    int sx0 = (si * GS_B) / GS_SUB, sy0 = (sj * GS_B) / GS_SUB;
    int x0 = max(sx0, cx), x1 = min(((si + 1) * GS_B) / GS_SUB, cx + CH);
    int y0 = max(sy0, cy), y1 = min(((sj + 1) * GS_B) / GS_SUB, cy + CH);
    if (x0 < x1 && y0 < y1) {
        vec4 acc = vec4(0.0);
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) {
                int px = blk.x * GS_B + xx, py = blk.y * GS_B + yy;
                if (px >= GS_AX0 && px < GS_AX1 && py >= GS_AY0 && py < GS_AY1)
                    acc += s_px[(yy - cy) * CH + (xx - cx)];
            }
        ivec2 o = kc - ivec2(sx0 / CH, sy0 / CH);
        imageStore(part_out, ivec2((blk.x * GS_SUB + si) * GS_S + o.x, (blk.y * GS_SUB + sj) * GS_S + o.y), acc);
    }
}
)GLSL";

			// Unit-6 Single-G1 cropped-plane bar fill (D5 #3): STATS32_G1V / STATS_G1V only dispatch over
			// the active-crop block grid, leaving letterbox/pillarbox bar texels in g1_out unwritten.
			// Fill all bar pixels outside [GS_AX0, GS_AX1) x [GS_AY0, GS_AY1) with the identical vertical G1
			// tap loop on full-plane g1h so bar output matches Unit-5 0-ULP everywhere.
			const char* const G1V_BARS_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < GS_W && p.y < GS_H && (p.x < GS_AX0 || p.x >= GS_AX1 || p.y < GS_AY0 || p.y >= GS_AY1)) {
    float g1 = 0.0;
    for (int k = -R1; k <= R1; k++)
        g1 += w1_w[k + R1] * texelFetch(g1h, ivec2(p.x, clamp(p.y + k, GS_AY0, GS_AY1 - 1)), 0).x;
    imageStore(g1_out, p, vec4(g1, 0.0, 0.0, 0.0));
}
)GLSL";

			const char* const APPLY32_NOG1_HEADER = R"GLSL(
#define AC 32
#define AW (AC + 2)
#define LA (AC / 2 + 2)
shared float s_y[AW * AW];
shared vec2 s_l[LA * LA];
shared float s_d[AW * AW];
)GLSL";
			const char* const APPLY32_NOG1_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AW; r += 16) {
    int qy = clamp(org.y - 1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AW;
    for (int c = lid.x; c < AW; c += 16) {
        int qx = clamp(org.x - 1 + c, GS_AX0, GS_AX1 - 1);
        float yv = gs_y(qx, qy);
        s_y[rowBase + c] = yv;
        s_d[rowBase + c] = yv - low_s(ivec2(qx, qy), lo).x;
    }
}
barrier();
for (int dy = 0; dy < 2; dy++) {
    int py = lid.y + 16 * dy;
    for (int dx = 0; dx < 2; dx++) {
        int px = lid.x + 16 * dx;
        ivec2 p = org + ivec2(px, py);
        if (p.x < GS_W && p.y < GS_H) {
            int ci = (py + 1) * AW + px + 1;
            float e = 0.0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++) {
                    float v = s_d[ci + j * AW + i];
                    e += v * v;
                }
            e /= 9.0;
            float y = s_y[ci];
            float g1 = texelFetch(g1_tex, p, 0).x;
            float gb = low_s(p, lo).x;
            float d1 = y - g1, d2 = g1 - gb;
            ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
            float nn = texelFetch(blocks, ab, 0).x;
            float f = clamp(1.0 - GS_KAPPA * nn / max(e, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
            imageStore(split_a, p, vec4(f * d1, f * d2, 0.0, 0.0));
            imageStore(split_b, p, vec4(f, gb * GS_CU, 0.0, 0.0));
#else
            imageStore(split_out, p, vec4(f * d1, f * d2, f, gb));
#endif
        }
    }
}
)GLSL";

			const char* const APPLY16_NOG1_HEADER = R"GLSL(
#define AC 16
#define AW (AC + 2)
#define LA (AC / 2 + 2)
shared float s_y[AW * AW];
shared vec2 s_l[LA * LA];
shared float s_d[AW * AW];
)GLSL";
			const char* const APPLY16_NOG1_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AW; r += 16) {
    int qy = clamp(org.y - 1 + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AW;
    for (int c = lid.x; c < AW; c += 16) {
        int qx = clamp(org.x - 1 + c, GS_AX0, GS_AX1 - 1);
        float yv = gs_y(qx, qy);
        s_y[rowBase + c] = yv;
        s_d[rowBase + c] = yv - low_s(ivec2(qx, qy), lo).x;
    }
}
barrier();
ivec2 p = org + lid;
if (p.x < GS_W && p.y < GS_H) {
    int ci = (lid.y + 1) * AW + lid.x + 1;
    float e = 0.0;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            float v = s_d[ci + j * AW + i];
            e += v * v;
        }
    e /= 9.0;
    float y = s_y[ci];
    float g1 = texelFetch(g1_tex, p, 0).x;
    float gb = low_s(p, lo).x;
    float d1 = y - g1, d2 = g1 - gb;
    ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
    float nn = texelFetch(blocks, ab, 0).x;
    float f = clamp(1.0 - GS_KAPPA * nn / max(e, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
    imageStore(split_a, p, vec4(f * d1, f * d2, 0.0, 0.0));
    imageStore(split_b, p, vec4(f, gb * GS_CU, 0.0, 0.0));
#else
    imageStore(split_out, p, vec4(f * d1, f * d2, f, gb));
#endif
}
)GLSL";

			// P3-OPPORTUNITY-2: Step 0 variant reading precomputed P1 half-res texture directly (uncropped comp 0).
			// Kept strictly separate from the 14 constants hashed by FullShaderFingerprint().
			const char* const HALF_FROM_P1_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TW, TH);
int qy = clamp(org.y + lid.y, GS_AHY0, GS_AHY1 - 1);
int rowBase = lid.y * SW;
for (int c = lid.x; c < SW; c += TW) {
    int qx = clamp(org.x - RL + c, GS_AHX0, GS_AHX1 - 1);
    float pv = texelFetch(p1_half, ivec2(qx, qy), 0).r;
    s_r[rowBase + c] = ((floatBitsToUint(pv) & 0x7f800000u) == 0x7f800000u ? 0.0 : pv) * GS_INV_CU;
}
barrier();
ivec2 q = org + lid;
if (q.x < GS_HW && q.y < GS_HH) {
    int c0 = rowBase + lid.x + RL;
    float ab = 0.0, a6 = 0.0;
    for (int k = -RB; k <= RB; k++) ab += wb_w[k + RB] * s_r[c0 + k];
    for (int k = -R6; k <= R6; k++) a6 += w6_w[k + R6] * s_r[c0 + k];
    imageStore(tmp_out, q, vec4(ab, a6, 0.0, 0.0));
}
)GLSL";

			// P3-OPPORTUNITY-1c: packed semi-planar vec2 CbCr compute passes (7 dispatches instead of 14; reads uvPlane .xy once).
			// Kept strictly separate from the 14 constants hashed by FullShaderFingerprint().
			const char* const HALF_PAIR_HEADER = R"GLSL(
#define TW 128
#define TH 2
#define SW (TW + 2 * RL)
shared vec2 s_r[TH * SW];
)GLSL";
			const char* const HALF_PAIR_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TW, TH);
ivec2 hi = textureSize(src, 0) - ivec2(1);
int qy = clamp(org.y + lid.y, GS_AHY0, GS_AHY1 - 1);
int rowBase = lid.y * SW;
for (int c = lid.x; c < SW; c += TW) {
    int qx = clamp(org.x - RL + c, GS_AHX0, GS_AHX1 - 1);
    ivec2 q = ivec2(qx, qy);
#ifdef GS_CROPPED
    ivec2 alo = ivec2(GS_AX0, GS_AY0), ahi = ivec2(GS_AX1 - 1, GS_AY1 - 1);
    ivec2 p0 = clamp(q * 2, alo, ahi);
    ivec2 p1 = clamp(q * 2 + ivec2(1), alo, ahi);
#else
    ivec2 p0 = min(q * 2, hi);
    ivec2 p1 = min(q * 2 + ivec2(1), hi);
#endif
    vec2 a = texelFetch(src, ivec2(p0.x, p0.y), 0).xy;
    vec2 b = texelFetch(src, ivec2(p1.x, p0.y), 0).xy;
    vec2 c0 = texelFetch(src, ivec2(p0.x, p1.y), 0).xy;
    vec2 d = texelFetch(src, ivec2(p1.x, p1.y), 0).xy;
    a = vec2((floatBitsToUint(a.x) & 0x7f800000u) == 0x7f800000u ? 0.0 : a.x, (floatBitsToUint(a.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : a.y);
    b = vec2((floatBitsToUint(b.x) & 0x7f800000u) == 0x7f800000u ? 0.0 : b.x, (floatBitsToUint(b.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : b.y);
    c0 = vec2((floatBitsToUint(c0.x) & 0x7f800000u) == 0x7f800000u ? 0.0 : c0.x, (floatBitsToUint(c0.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : c0.y);
    d = vec2((floatBitsToUint(d.x) & 0x7f800000u) == 0x7f800000u ? 0.0 : d.x, (floatBitsToUint(d.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : d.y);
    s_r[rowBase + c] = vec2(vpu_half_luma_mean4(a.x, b.x, c0.x, d.x), vpu_half_luma_mean4(a.y, b.y, c0.y, d.y)) * GS_INV_CU;
}
barrier();
ivec2 q = org + lid;
if (q.x < GS_HW && q.y < GS_HH) {
    int c0 = rowBase + lid.x + RL;
    vec2 ab = vec2(0.0), a6 = vec2(0.0);
    for (int k = -RB; k <= RB; k++) ab += wb_w[k + RB] * s_r[c0 + k];
    for (int k = -R6; k <= R6; k++) a6 += w6_w[k + R6] * s_r[c0 + k];
    imageStore(tmp_out, q, vec4(ab.x, a6.x, ab.y, a6.y));
}
)GLSL";

			const char* const DOWN_PAIR_HEADER = R"GLSL(
#define TC 16
#define TR 32
#define SH (TR + 2 * RL)
shared vec4 s_c[SH * TC];
)GLSL";
			const char* const DOWN_PAIR_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TC, TR);
for (uint i = li; i < uint(SH * TC); i += 256u) {
    int r = int(i / uint(TC)), c = int(i % uint(TC));
    ivec2 q = ivec2(clamp(org.x + c, GS_AHX0, GS_AHX1 - 1), clamp(org.y - RL + r, GS_AHY0, GS_AHY1 - 1));
    s_c[i] = texelFetch(tmp, q, 0);
}
barrier();
for (int s = 0; s < TR / 16; s++) {
    int ry = lid.y + 16 * s;
    ivec2 q = org + ivec2(lid.x, ry);
    if (q.x < GS_HW && q.y < GS_HH) {
        vec2 ab = vec2(0.0), a6 = vec2(0.0);
        for (int k = -RB; k <= RB; k++) ab += wb(k) * s_c[(ry + RL + k) * TC + lid.x].xz;
        for (int k = -R6; k <= R6; k++) a6 += w6(k) * s_c[(ry + RL + k) * TC + lid.x].yw;
        imageStore(low_out, q, vec4(ab.x, a6.x, ab.y, a6.y));
    }
}
)GLSL";

			const char* const LOW_S_PAIR_GLSL = R"GLSL(
vec4 low_s_pair(ivec2 p, ivec2 lo)
{
    vec2 h = (vec2(p) + vec2(0.5)) * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    ivec2 a = clamp(i0 - lo, ivec2(0), ivec2(LA - 2));
    vec4 v00 = s_l[a.y * LA + a.x], v10 = s_l[a.y * LA + a.x + 1];
    vec4 v01 = s_l[(a.y + 1) * LA + a.x], v11 = s_l[(a.y + 1) * LA + a.x + 1];
    vec4 top = v00 + (v10 - v00) * f.x, bot = v01 + (v11 - v01) * f.x;
    return top + (bot - top) * f.y;
}
)GLSL";

			const char* const STATS_PAIR_HEADER = R"GLSL(
#define AP (CH + 2 * R1)
#define LA (CH / 2 + 3)
#define NSUB (GS_SUB * GS_SUB)
shared vec2 s_y[AP * AP];
shared vec2 s_hh[AP * CH];
shared vec4 s_l[LA * LA];
shared vec4 s_px0[CH * CH];
shared vec4 s_px1[CH * CH];
)GLSL";
			const char* const STATS_PAIR_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy) / GS_NC;
ivec2 kc = ivec2(gl_WorkGroupID.xy) - blk * GS_NC;
int cx = kc.x * CH, cy = kc.y * CH;
ivec2 org = blk * GS_B + ivec2(cx, cy);
ivec2 lo = org / 2 - ivec2(1);
for (uint i = li; i < uint(AP * AP); i += 256u) {
    int r = int(i / uint(AP)), c = int(i % uint(AP));
    s_y[i] = gs_y2(clamp(org.x - R1 + c, GS_AX0, GS_AX1 - 1), clamp(org.y - R1 + r, GS_AY0, GS_AY1 - 1));
}
for (uint i = li; i < uint(LA * LA); i += 256u) {
    int r = int(i / uint(LA)), c = int(i % uint(LA));
    s_l[i] = texelFetch(low, clamp(lo + ivec2(c, r), ivec2(GS_AHX0, GS_AHY0), ivec2(GS_AHX1 - 1, GS_AHY1 - 1)), 0);
}
barrier();
for (uint i = li; i < uint(AP * CH); i += 256u) {
    int r = int(i / uint(CH)), c = int(i % uint(CH));
    vec2 acc = vec2(0.0);
    for (int k = -R1; k <= R1; k++) acc += w1(k) * s_y[r * AP + c + R1 + k];
    s_hh[i] = acc;
}
barrier();
if (lid.x < CH && lid.y < CH) {
    ivec2 p = org + lid;
    vec2 g1 = vec2(0.0);
    for (int k = -R1; k <= R1; k++) g1 += w1(k) * s_hh[(lid.y + R1 + k) * CH + lid.x];
    vec2 y = s_y[(lid.y + R1) * AP + lid.x + R1];
    vec4 l = low_s_pair(p, lo);
    vec2 d1 = y - g1, d2 = g1 - l.xz, d3 = l.xz - l.yw, dd = d1 + d2;
    bool inside = p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1;
    s_px0[lid.y * CH + lid.x] = inside ? vec4(dd.x * dd.x, d1.x * d1.x, d2.x * d2.x, d3.x * d3.x) : vec4(-1.0);
    s_px1[lid.y * CH + lid.x] = inside ? vec4(dd.y * dd.y, d1.y * d1.y, d2.y * d2.y, d3.y * d3.y) : vec4(-1.0);
}
barrier();
if (li < uint(NSUB)) {
    int si = int(li) % GS_SUB, sj = int(li) / GS_SUB;
    int sx0 = (si * GS_B) / GS_SUB, sy0 = (sj * GS_B) / GS_SUB;
    int x0 = max(sx0, cx), x1 = min(((si + 1) * GS_B) / GS_SUB, cx + CH);
    int y0 = max(sy0, cy), y1 = min(((sj + 1) * GS_B) / GS_SUB, cy + CH);
    if (x0 < x1 && y0 < y1) {
        vec4 acc0 = vec4(0.0), acc1 = vec4(0.0);
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) {
                int px = blk.x * GS_B + xx, py = blk.y * GS_B + yy;
                if (px >= GS_AX0 && px < GS_AX1 && py >= GS_AY0 && py < GS_AY1) {
                    int idx = (yy - cy) * CH + (xx - cx);
                    acc0 += s_px0[idx];
                    acc1 += s_px1[idx];
                }
            }
        ivec2 o = kc - ivec2(sx0 / CH, sy0 / CH);
        ivec2 dst = ivec2((blk.x * GS_SUB + si) * GS_S + o.x, (blk.y * GS_SUB + sj) * GS_S + o.y);
        imageStore(part_out0, dst, acc0);
        imageStore(part_out1, dst, acc1);
    }
}
)GLSL";

			const char* const REDUCE_PAIR_HEADER = R"GLSL(
vec4 gs_reduce_part(sampler2D p_tex, ivec2 blk)
{
    float e[NSUB];
    int n = 0;
    vec4 tot = vec4(0.0);
    float cnt = 0.0;
    bool badBlock = false;
    ivec2 borg = blk * GS_B;
    for (int i = 0; i < NSUB; i++) {
        int si = i % GS_SUB, sj = i / GS_SUB;
        int x0 = (si * GS_B) / GS_SUB, x1 = ((si + 1) * GS_B) / GS_SUB;
        int y0 = (sj * GS_B) / GS_SUB, y1 = ((sj + 1) * GS_B) / GS_SUB;
        vec4 s = vec4(0.0);
        float c = 0.0;
        if (x0 < x1 && y0 < y1) {
            for (int ky = y0 / CH; ky <= (y1 - 1) / CH; ky++)
                for (int kx = x0 / CH; kx <= (x1 - 1) / CH; kx++)
                    s += texelFetch(p_tex, ivec2((blk.x * GS_SUB + si) * GS_S + kx - x0 / CH, (blk.y * GS_SUB + sj) * GS_S + ky - y0 / CH), 0);
            c = float(max(0, min(borg.x + x1, GS_AX1) - max(borg.x + x0, GS_AX0)) * max(0, min(borg.y + y1, GS_AY1) - max(borg.y + y0, GS_AY0)));
        }
        if ((floatBitsToUint(s.x) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.y) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.z) & 0x7f800000u) == 0x7f800000u ||
            (floatBitsToUint(s.w) & 0x7f800000u) == 0x7f800000u) badBlock = true;
        if (c > 0.0) { e[n] = s.x / c; n++; }
        tot += s;
        cnt += c;
    }
    for (int i = 1; i < n; i++) {
        float v = e[i];
        int j = i - 1;
        while (j >= 0 && e[j] > v) { e[j + 1] = e[j]; j--; }
        e[j + 1] = v;
    }
    int nq = min(n, max(1, GS_QUIET));
    float m = 0.0;
    for (int i = 0; i < nq; i++) m += e[i];
    float quiet = badBlock ? uintBitsToFloat(0x7fc00000u) : (n > 0 ? GS_CAL * m / float(nq) : 0.0);
    float c = max(cnt, 1.0);
    return vec4(quiet, tot.w / c, tot.y / c, tot.z / c);
}
)GLSL";
			const char* const REDUCE_PAIR_BODY = R"GLSL(
ivec2 blk = ivec2(gl_GlobalInvocationID.xy);
if (blk.x < GS_BW && blk.y < GS_BH) {
    imageStore(quiet_out0, blk, gs_reduce_part(part0, blk));
    imageStore(quiet_out1, blk, gs_reduce_part(part1, blk));
}
)GLSL";

			const char* const LEVEL_PAIR_SHMEM_HEADER = R"GLSL(
#define GS_KEYS 160
shared uint s_hist0[GS_LEVEL_BINS * GS_KEYS];
shared uint s_n0[GS_LEVEL_BINS];
shared uint s_hist1[GS_LEVEL_BINS * GS_KEYS];
shared uint s_n1[GS_LEVEL_BINS];
)GLSL";
			const char* const LEVEL_PAIR_LUMA_HEADER = R"GLSL(vec2 gs_block_luma2(ivec2 b)
{
    ivec2 p = ivec2(clamp(b.x * GS_B + GS_B / 2, GS_AX0, GS_AX1 - 1), clamp(b.y * GS_B + GS_B / 2, GS_AY0, GS_AY1 - 1));
    vec2 h = (vec2(p) + vec2(0.5)) * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    ivec2 hlo = ivec2(GS_AHX0, GS_AHY0), hhi = ivec2(GS_AHX1 - 1, GS_AHY1 - 1);
    vec2 a = texelFetch(low, clamp(i0, hlo, hhi), 0).xz;
    vec2 bb = texelFetch(low, clamp(i0 + ivec2(1, 0), hlo, hhi), 0).xz;
    vec2 c = texelFetch(low, clamp(i0 + ivec2(0, 1), hlo, hhi), 0).xz;
    vec2 d = texelFetch(low, clamp(i0 + ivec2(1, 1), hlo, hhi), 0).xz;
    vec2 top = a + (bb - a) * f.x, bot = c + (d - c) * f.x;
    return top + (bot - top) * f.y;
}
int gs_level_bin2(float lumaTen)
{
    return clamp(int(floor(lumaTen * float(GS_LEVEL_BINS) / 1024.0)), 0, GS_LEVEL_BINS - 1);
}
)GLSL";
			const char* const LEVEL_PAIR_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
for (uint i = li; i < uint(GS_LEVEL_BINS * GS_KEYS); i += 256u) {
    s_hist0[i] = 0u;
    s_hist1[i] = 0u;
}
if (li < uint(GS_LEVEL_BINS)) {
    s_n0[li] = 0u;
    s_n1[li] = 0u;
}
barrier();
for (uint i = li; i < uint(GS_BW * GS_BH); i += 256u) {
    ivec2 b = ivec2(int(i % uint(GS_BW)), int(i / uint(GS_BW)));
    if (b.x < GS_ABX0 || b.x >= GS_ABX1 || b.y < GS_ABY0 || b.y >= GS_ABY1) continue;
    vec2 lumaTen = gs_block_luma2(b) / GS_CODE_SCALE;
    float q0 = texelFetch(quiet0, b, 0).x / (GS_CODE_SCALE * GS_CODE_SCALE);
    bool q0Bad = (floatBitsToUint(q0) & 0x7f800000u) == 0x7f800000u || q0 < 0.0 || q0 >= 1e30;
    bool l0Bad = (floatBitsToUint(lumaTen.x) & 0x7f800000u) == 0x7f800000u || lumaTen.x < -1e30 || lumaTen.x >= 1e30;
    if (!q0Bad && !l0Bad) {
        int bin = gs_level_bin2(lumaTen.x);
        bool isGuardBin = (bin == 0 || bin == GS_LEVEL_BINS - 1) ||
            (GS_IS_CHROMA != 0 && (bin == GS_LEVEL_BINS / 2 || bin == (GS_LEVEL_BINS / 2) - 1));
        if (!isGuardBin || (q0 > GS_LEVEL_ZERO_FLOOR)) {
            int key = clamp(int(floatBitsToUint(max(q0, 0.015625)) >> 20) - 968, 0, GS_KEYS - 1);
            atomicAdd(s_hist0[bin * GS_KEYS + key], 1u);
            atomicAdd(s_n0[bin], 1u);
        }
    }
    float q1 = texelFetch(quiet1, b, 0).x / (GS_CODE_SCALE * GS_CODE_SCALE);
    bool q1Bad = (floatBitsToUint(q1) & 0x7f800000u) == 0x7f800000u || q1 < 0.0 || q1 >= 1e30;
    bool l1Bad = (floatBitsToUint(lumaTen.y) & 0x7f800000u) == 0x7f800000u || lumaTen.y < -1e30 || lumaTen.y >= 1e30;
    if (!q1Bad && !l1Bad) {
        int bin = gs_level_bin2(lumaTen.y);
        bool isGuardBin = (bin == 0 || bin == GS_LEVEL_BINS - 1) ||
            (GS_IS_CHROMA != 0 && (bin == GS_LEVEL_BINS / 2 || bin == (GS_LEVEL_BINS / 2) - 1));
        if (!isGuardBin || (q1 > GS_LEVEL_ZERO_FLOOR)) {
            int key = clamp(int(floatBitsToUint(max(q1, 0.015625)) >> 20) - 968, 0, GS_KEYS - 1);
            atomicAdd(s_hist1[bin * GS_KEYS + key], 1u);
            atomicAdd(s_n1[bin], 1u);
        }
    }
}
barrier();
if (li < uint(GS_LEVEL_BINS)) {
    int j = int(li);
    int n0 = int(s_n0[j]);
    vec4 o0 = vec4(0.0);
    if (n0 >= GS_LEVEL_MINB && n0 > 0) {
        int r = max(1, (GS_LEVEL_PCT * n0 + 99) / 100);
        int acc = 0, k = 0;
        for (; k < GS_KEYS; k++) {
            acc += int(s_hist0[j * GS_KEYS + k]);
            if (acc >= r) break;
        }
        k = min(k, GS_KEYS - 1);
        o0 = vec4(uintBitsToFloat((uint(k + 968) << 20) | (1u << 19)), 1.0, 0.0, 0.0);
    }
    imageStore(level_out0, ivec2(j, 0), o0);
    int n1 = int(s_n1[j]);
    vec4 o1 = vec4(0.0);
    if (n1 >= GS_LEVEL_MINB && n1 > 0) {
        int r = max(1, (GS_LEVEL_PCT * n1 + 99) / 100);
        int acc = 0, k = 0;
        for (; k < GS_KEYS; k++) {
            acc += int(s_hist1[j * GS_KEYS + k]);
            if (acc >= r) break;
        }
        k = min(k, GS_KEYS - 1);
        o1 = vec4(uintBitsToFloat((uint(k + 968) << 20) | (1u << 19)), 1.0, 0.0, 0.0);
    }
    imageStore(level_out1, ivec2(j, 0), o1);
}
)GLSL";

			const char* const NMIN_PAIR_HEADER = R"GLSL(
#if GS_LEVEL_ON
float gs_apply_level_cap(sampler2D lvl, float lumaTen, float m)
{
    float pos = lumaTen * float(GS_LEVEL_BINS) / 1024.0 - 0.5;
    int lo = -1, hi = -1;
    for (int j = 0; j < GS_LEVEL_BINS; j++) {
        if (texelFetch(lvl, ivec2(j, 0), 0).y < 0.5) continue;
        if (float(j) <= pos) lo = j;
        if (float(j) >= pos && hi < 0) hi = j;
    }
    if (lo >= 0 || hi >= 0) {
        float cap;
        if (lo < 0) cap = texelFetch(lvl, ivec2(hi, 0), 0).x;
        else if (hi < 0 || hi == lo) cap = texelFetch(lvl, ivec2(lo, 0), 0).x;
        else {
            float a = texelFetch(lvl, ivec2(lo, 0), 0).x, c = texelFetch(lvl, ivec2(hi, 0), 0).x;
            cap = a + (c - a) * ((pos - float(lo)) / float(hi - lo));
        }
        m = min(m, cap * GS_CODE_SCALE * GS_CODE_SCALE);
    }
    return m;
}
#endif
)GLSL";
			const char* const NMIN_PAIR_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
if (b.x < GS_BW && b.y < GS_BH) {
    float m0 = 1e30, m1 = 1e30;
    for (int j = -GS_NG; j <= GS_NG; j++)
        for (int i = -GS_NG; i <= GS_NG; i++) {
            ivec2 q = ivec2(clamp(b.x + i, GS_ABX0, GS_ABX1 - 1), clamp(b.y + j, GS_ABY0, GS_ABY1 - 1));
            m0 = min(m0, texelFetch(quiet0, q, 0).x);
            m1 = min(m1, texelFetch(quiet1, q, 0).x);
        }
#if GS_LEVEL_ON
    vec2 lumaTen = gs_block_luma2(b) / GS_CODE_SCALE;
    m0 = gs_apply_level_cap(level0, lumaTen.x, m0);
    m1 = gs_apply_level_cap(level1, lumaTen.y, m1);
#endif
    vec4 q0 = texelFetch(quiet0, b, 0);
    vec4 q1 = texelFetch(quiet1, b, 0);
    float q0y = (floatBitsToUint(q0.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : q0.y;
    float q0z = (floatBitsToUint(q0.z) & 0x7f800000u) == 0x7f800000u ? 0.0 : q0.z;
    float q0w = (floatBitsToUint(q0.w) & 0x7f800000u) == 0x7f800000u ? 0.0 : q0.w;
    float q1y = (floatBitsToUint(q1.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : q1.y;
    float q1z = (floatBitsToUint(q1.z) & 0x7f800000u) == 0x7f800000u ? 0.0 : q1.z;
    float q1w = (floatBitsToUint(q1.w) & 0x7f800000u) == 0x7f800000u ? 0.0 : q1.w;
    imageStore(blocks_out0, b, vec4(m0, q0y, q0z, q0w));
    imageStore(blocks_out1, b, vec4(m1, q1y, q1z, q1w));
}
)GLSL";

			const char* const APPLY_PAIR_HEADER = R"GLSL(
#define AC 16
#define AW (AC + 2)
#define AA (AW + 2 * R1)
#define LA (AC / 2 + 2)
shared vec2 s_y[AA * AA];
shared vec2 s_hh[AA * AC];
shared vec4 s_l[LA * LA];
shared vec2 s_d[AW * AW];
)GLSL";
			const char* const APPLY_PAIR_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 so = org - ivec2(1 + R1);
ivec2 lo = org / 2 - ivec2(1);
for (uint i = li; i < uint(AA * AA); i += 256u) {
    int r = int(i / uint(AA)), c = int(i % uint(AA));
    s_y[i] = gs_y2(clamp(so.x + c, GS_AX0, GS_AX1 - 1), clamp(so.y + r, GS_AY0, GS_AY1 - 1));
}
for (uint i = li; i < uint(LA * LA); i += 256u) {
    int r = int(i / uint(LA)), c = int(i % uint(LA));
    s_l[i] = texelFetch(low, clamp(lo + ivec2(c, r), ivec2(GS_AHX0, GS_AHY0), ivec2(GS_AHX1 - 1, GS_AHY1 - 1)), 0);
}
barrier();
for (uint i = li; i < uint(AA * AC); i += 256u) {
    int r = int(i / uint(AC)), c = int(i % uint(AC));
    vec2 acc = vec2(0.0);
    for (int k = -R1; k <= R1; k++) acc += w1(k) * s_y[r * AA + c + 1 + R1 + k];
    s_hh[i] = acc;
}
for (uint i = li; i < uint(AW * AW); i += 256u) {
    int r = int(i / uint(AW)), c = int(i % uint(AW));
    ivec2 q = clamp(org - ivec2(1) + ivec2(c, r), ivec2(GS_AX0, GS_AY0), ivec2(GS_AX1 - 1, GS_AY1 - 1));
    ivec2 sq = clamp(q - so, ivec2(0), ivec2(AA - 1));
    s_d[i] = s_y[sq.y * AA + sq.x] - low_s_pair(q, lo).xz;
}
barrier();
ivec2 p = org + lid;
if (p.x < GS_W && p.y < GS_H) {
    vec2 g1 = vec2(0.0);
    for (int k = -R1; k <= R1; k++) g1 += w1(k) * s_hh[(lid.y + 1 + R1 + k) * AC + lid.x];
    int ci = (lid.y + 1) * AW + lid.x + 1;
    vec2 e = vec2(0.0);
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            vec2 v = s_d[ci + j * AW + i];
            e += v * v;
        }
    e /= 9.0;
    vec2 y = s_y[(lid.y + 1 + R1) * AA + lid.x + 1 + R1];
    vec2 gb = low_s_pair(p, lo).xz;
    vec2 d1 = y - g1, d2 = g1 - gb;
    ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
    float nn0 = texelFetch(blocks0, ab, 0).x;
    float nn1 = texelFetch(blocks1, ab, 0).x;
    float f0 = clamp(1.0 - GS_KAPPA * nn0 / max(e.x, GS_FLOOR), 0.0, 1.0);
    float f1 = clamp(1.0 - GS_KAPPA * nn1 / max(e.y, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
    imageStore(split_a0, p, vec4(f0 * d1.x, f0 * d2.x, 0.0, 0.0));
    imageStore(split_b0, p, vec4(f0, gb.x * GS_CU, 0.0, 0.0));
    imageStore(split_a1, p, vec4(f1 * d1.y, f1 * d2.y, 0.0, 0.0));
    imageStore(split_b1, p, vec4(f1, gb.y * GS_CU, 0.0, 0.0));
#else
    imageStore(split_out0, p, vec4(f0 * d1.x, f0 * d2.x, f0, gb.x));
    imageStore(split_out1, p, vec4(f1 * d1.y, f1 * d2.y, f1, gb.y));
#endif
}
)GLSL";


			// GSP-04: Opt-in anisotropic horizontal scaleX variants for STATS and APPLY (used ONLY when Options::scaleX > 0 && |scaleX - scale| > 1e-9).
			// Kept strictly separate from the constants hashed by FullShaderFingerprint().
			const char* const STATS_ANISO_HEADER = R"GLSL(
#define AP_X (CH + 2 * R1X)
#define AP_Y (CH + 2 * R1Y)
#define LA (CH / 2 + 3)
#define NSUB (GS_SUB * GS_SUB)
shared float s_y[AP_Y * AP_X];
shared float s_hh[AP_Y * CH];
shared vec2 s_l[LA * LA];
shared vec4 s_px[CH * CH];
)GLSL";
			const char* const STATS_ANISO_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy) / GS_NC;
ivec2 kc = ivec2(gl_WorkGroupID.xy) - blk * GS_NC;
int cx = kc.x * CH, cy = kc.y * CH;
ivec2 org = blk * GS_B + ivec2(cx, cy);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AP_Y; r += 16) {
    int sy = clamp(org.y - R1Y + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AP_X;
    for (int c = lid.x; c < AP_X; c += 16) {
        int sx = clamp(org.x - R1X + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AP_Y; r += 16) {
    int yRow = r * AP_X;
    int hRow = r * CH;
    for (int c = lid.x; c < CH; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + R1X;
        for (int k = -R1X; k <= R1X; k++) acc += w1x_w[k + R1X] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
barrier();
if (lid.x < CH && lid.y < CH) {
    ivec2 p = org + lid;
    float g1 = 0.0;
    for (int k = -R1Y; k <= R1Y; k++) g1 += w1y_w[k + R1Y] * s_hh[(lid.y + R1Y + k) * CH + lid.x];
    float y = s_y[(lid.y + R1Y) * AP_X + lid.x + R1X];
    vec2 l = low_s(p, lo);
    float d1 = y - g1, d2 = g1 - l.x, d3 = l.x - l.y, dd = d1 + d2;
    bool inside = p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1;
    s_px[lid.y * CH + lid.x] = inside ? vec4(dd * dd, d1 * d1, d2 * d2, d3 * d3) : vec4(-1.0);
}
barrier();
if (li < uint(NSUB)) {
    int si = int(li) % GS_SUB, sj = int(li) / GS_SUB;
    int sx0 = (si * GS_B) / GS_SUB, sy0 = (sj * GS_B) / GS_SUB;
    int x0 = max(sx0, cx), x1 = min(((si + 1) * GS_B) / GS_SUB, cx + CH);
    int y0 = max(sy0, cy), y1 = min(((sj + 1) * GS_B) / GS_SUB, cy + CH);
    if (x0 < x1 && y0 < y1) {
        vec4 acc = vec4(0.0);
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) {
                int px = blk.x * GS_B + xx, py = blk.y * GS_B + yy;
                if (px >= GS_AX0 && px < GS_AX1 && py >= GS_AY0 && py < GS_AY1)
                    acc += s_px[(yy - cy) * CH + (xx - cx)];
            }
        ivec2 o = kc - ivec2(sx0 / CH, sy0 / CH);
        imageStore(part_out, ivec2((blk.x * GS_SUB + si) * GS_S + o.x, (blk.y * GS_SUB + sj) * GS_S + o.y), acc);
    }
}
)GLSL";

			const char* const APPLY_ANISO_HEADER = R"GLSL(
#define AC 16
#define AW (AC + 2)
#define AA_X (AW + 2 * R1X)
#define AA_Y (AW + 2 * R1Y)
#define LA (AC / 2 + 2)
shared float s_y[AA_Y * AA_X];
shared float s_hh[AA_Y * AC];
shared vec2 s_l[LA * LA];
shared float s_d[AW * AW];
)GLSL";
			const char* const APPLY_ANISO_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 so = org - ivec2(1 + R1X, 1 + R1Y);
ivec2 lo = org / 2 - ivec2(1);
for (int r = lid.y; r < AA_Y; r += 16) {
    int sy = clamp(so.y + r, GS_AY0, GS_AY1 - 1);
    int rowBase = r * AA_X;
    for (int c = lid.x; c < AA_X; c += 16) {
        int sx = clamp(so.x + c, GS_AX0, GS_AX1 - 1);
        s_y[rowBase + c] = gs_y(sx, sy);
    }
}
for (int r = lid.y; r < LA; r += 16) {
    int ly = clamp(lo.y + r, GS_AHY0, GS_AHY1 - 1);
    int rowBase = r * LA;
    for (int c = lid.x; c < LA; c += 16) {
        int lx = clamp(lo.x + c, GS_AHX0, GS_AHX1 - 1);
        s_l[rowBase + c] = texelFetch(low, ivec2(lx, ly), 0).xy;
    }
}
barrier();
for (int r = lid.y; r < AA_Y; r += 16) {
    int yRow = r * AA_X;
    int hRow = r * AC;
    for (int c = lid.x; c < AC; c += 16) {
        float acc = 0.0;
        int yc = yRow + c + 1 + R1X;
        for (int k = -R1X; k <= R1X; k++) acc += w1x_w[k + R1X] * s_y[yc + k];
        s_hh[hRow + c] = acc;
    }
}
for (int r = lid.y; r < AW; r += 16) {
    int qy = clamp(org.y - 1 + r, GS_AY0, GS_AY1 - 1);
    int sqy = clamp(qy - so.y, 0, AA_Y - 1);
    int dRow = r * AW;
    for (int c = lid.x; c < AW; c += 16) {
        int qx = clamp(org.x - 1 + c, GS_AX0, GS_AX1 - 1);
        int sqx = clamp(qx - so.x, 0, AA_X - 1);
        s_d[dRow + c] = s_y[sqy * AA_X + sqx] - low_s(ivec2(qx, qy), lo).x;
    }
}
barrier();
ivec2 p = org + lid;
if (p.x < GS_W && p.y < GS_H) {
    float g1 = 0.0;
    for (int k = -R1Y; k <= R1Y; k++) g1 += w1y_w[k + R1Y] * s_hh[(lid.y + 1 + R1Y + k) * AC + lid.x];
    int ci = (lid.y + 1) * AW + lid.x + 1;
    float e = 0.0;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            float v = s_d[ci + j * AW + i];
            e += v * v;
        }
    e /= 9.0;
    float y = s_y[(lid.y + 1 + R1Y) * AA_X + lid.x + 1 + R1X];
    float gb = low_s(p, lo).x;
    float d1 = y - g1, d2 = g1 - gb;
    ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
    float nn = texelFetch(blocks, ab, 0).x;
    float f = clamp(1.0 - GS_KAPPA * nn / max(e, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
    imageStore(split_a, p, vec4(f * d1, f * d2, 0.0, 0.0));
    imageStore(split_b, p, vec4(f, gb * GS_CU, 0.0, 0.0));
#else
    imageStore(split_out, p, vec4(f * d1, f * d2, f, gb));
#endif
}
)GLSL";

			const char* const STATS_PAIR_ANISO_HEADER = R"GLSL(
#define AP_X (CH + 2 * R1X)
#define AP_Y (CH + 2 * R1Y)
#define LA (CH / 2 + 3)
#define NSUB (GS_SUB * GS_SUB)
shared vec2 s_y[AP_Y * AP_X];
shared vec2 s_hh[AP_Y * CH];
shared vec4 s_l[LA * LA];
shared vec4 s_px0[CH * CH];
shared vec4 s_px1[CH * CH];
)GLSL";
			const char* const STATS_PAIR_ANISO_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 blk = ivec2(gl_WorkGroupID.xy) / GS_NC;
ivec2 kc = ivec2(gl_WorkGroupID.xy) - blk * GS_NC;
int cx = kc.x * CH, cy = kc.y * CH;
ivec2 org = blk * GS_B + ivec2(cx, cy);
ivec2 lo = org / 2 - ivec2(1);
for (uint i = li; i < uint(AP_Y * AP_X); i += 256u) {
    int r = int(i / uint(AP_X)), c = int(i % uint(AP_X));
    s_y[i] = gs_y2(clamp(org.x - R1X + c, GS_AX0, GS_AX1 - 1), clamp(org.y - R1Y + r, GS_AY0, GS_AY1 - 1));
}
for (uint i = li; i < uint(LA * LA); i += 256u) {
    int r = int(i / uint(LA)), c = int(i % uint(LA));
    s_l[i] = texelFetch(low, clamp(lo + ivec2(c, r), ivec2(GS_AHX0, GS_AHY0), ivec2(GS_AHX1 - 1, GS_AHY1 - 1)), 0);
}
barrier();
for (uint i = li; i < uint(AP_Y * CH); i += 256u) {
    int r = int(i / uint(CH)), c = int(i % uint(CH));
    vec2 acc = vec2(0.0);
    for (int k = -R1X; k <= R1X; k++) acc += w1x(k) * s_y[r * AP_X + c + R1X + k];
    s_hh[i] = acc;
}
barrier();
if (lid.x < CH && lid.y < CH) {
    ivec2 p = org + lid;
    vec2 g1 = vec2(0.0);
    for (int k = -R1Y; k <= R1Y; k++) g1 += w1y(k) * s_hh[(lid.y + R1Y + k) * CH + lid.x];
    vec2 y = s_y[(lid.y + R1Y) * AP_X + lid.x + R1X];
    vec4 l = low_s_pair(p, lo);
    vec2 d1 = y - g1, d2 = g1 - l.xz, d3 = l.xz - l.yw, dd = d1 + d2;
    bool inside = p.x >= GS_AX0 && p.x < GS_AX1 && p.y >= GS_AY0 && p.y < GS_AY1;
    s_px0[lid.y * CH + lid.x] = inside ? vec4(dd.x * dd.x, d1.x * d1.x, d2.x * d2.x, d3.x * d3.x) : vec4(-1.0);
    s_px1[lid.y * CH + lid.x] = inside ? vec4(dd.y * dd.y, d1.y * d1.y, d2.y * d2.y, d3.y * d3.y) : vec4(-1.0);
}
barrier();
if (li < uint(NSUB)) {
    int si = int(li) % GS_SUB, sj = int(li) / GS_SUB;
    int sx0 = (si * GS_B) / GS_SUB, sy0 = (sj * GS_B) / GS_SUB;
    int x0 = max(sx0, cx), x1 = min(((si + 1) * GS_B) / GS_SUB, cx + CH);
    int y0 = max(sy0, cy), y1 = min(((sj + 1) * GS_B) / GS_SUB, cy + CH);
    if (x0 < x1 && y0 < y1) {
        vec4 acc0 = vec4(0.0), acc1 = vec4(0.0);
        for (int yy = y0; yy < y1; yy++)
            for (int xx = x0; xx < x1; xx++) {
                int px = blk.x * GS_B + xx, py = blk.y * GS_B + yy;
                if (px >= GS_AX0 && px < GS_AX1 && py >= GS_AY0 && py < GS_AY1) {
                    int idx = (yy - cy) * CH + (xx - cx);
                    acc0 += s_px0[idx];
                    acc1 += s_px1[idx];
                }
            }
        ivec2 o = kc - ivec2(sx0 / CH, sy0 / CH);
        ivec2 dst = ivec2((blk.x * GS_SUB + si) * GS_S + o.x, (blk.y * GS_SUB + sj) * GS_S + o.y);
        imageStore(part_out0, dst, acc0);
        imageStore(part_out1, dst, acc1);
    }
}
)GLSL";

			const char* const APPLY_PAIR_ANISO_HEADER = R"GLSL(
#define AC 16
#define AW (AC + 2)
#define AA_X (AW + 2 * R1X)
#define AA_Y (AW + 2 * R1Y)
#define LA (AC / 2 + 2)
shared vec2 s_y[AA_Y * AA_X];
shared vec2 s_hh[AA_Y * AC];
shared vec4 s_l[LA * LA];
shared vec2 s_d[AW * AW];
)GLSL";
			const char* const APPLY_PAIR_ANISO_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * AC;
ivec2 so = org - ivec2(1 + R1X, 1 + R1Y);
ivec2 lo = org / 2 - ivec2(1);
for (uint i = li; i < uint(AA_Y * AA_X); i += 256u) {
    int r = int(i / uint(AA_X)), c = int(i % uint(AA_X));
    s_y[i] = gs_y2(clamp(so.x + c, GS_AX0, GS_AX1 - 1), clamp(so.y + r, GS_AY0, GS_AY1 - 1));
}
for (uint i = li; i < uint(LA * LA); i += 256u) {
    int r = int(i / uint(LA)), c = int(i % uint(LA));
    s_l[i] = texelFetch(low, clamp(lo + ivec2(c, r), ivec2(GS_AHX0, GS_AHY0), ivec2(GS_AHX1 - 1, GS_AHY1 - 1)), 0);
}
barrier();
for (uint i = li; i < uint(AA_Y * AC); i += 256u) {
    int r = int(i / uint(AC)), c = int(i % uint(AC));
    vec2 acc = vec2(0.0);
    for (int k = -R1X; k <= R1X; k++) acc += w1x(k) * s_y[r * AA_X + c + 1 + R1X + k];
    s_hh[i] = acc;
}
for (uint i = li; i < uint(AW * AW); i += 256u) {
    int r = int(i / uint(AW)), c = int(i % uint(AW));
    ivec2 q = clamp(org - ivec2(1) + ivec2(c, r), ivec2(GS_AX0, GS_AY0), ivec2(GS_AX1 - 1, GS_AY1 - 1));
    ivec2 sq = clamp(q - so, ivec2(0), ivec2(AA_X - 1, AA_Y - 1));
    s_d[i] = s_y[sq.y * AA_X + sq.x] - low_s_pair(q, lo).xz;
}
barrier();
ivec2 p = org + lid;
if (p.x < GS_W && p.y < GS_H) {
    vec2 g1 = vec2(0.0);
    for (int k = -R1Y; k <= R1Y; k++) g1 += w1y(k) * s_hh[(lid.y + 1 + R1Y + k) * AC + lid.x];
    int ci = (lid.y + 1) * AW + lid.x + 1;
    vec2 e = vec2(0.0);
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            vec2 v = s_d[ci + j * AW + i];
            e += v * v;
        }
    e /= 9.0;
    vec2 y = s_y[(lid.y + 1 + R1Y) * AA_X + lid.x + 1 + R1X];
    vec2 gb = low_s_pair(p, lo).xz;
    vec2 d1 = y - g1, d2 = g1 - gb;
    ivec2 ab = clamp(p / GS_B, ivec2(GS_ABX0, GS_ABY0), ivec2(GS_ABX1 - 1, GS_ABY1 - 1));
    float nn0 = texelFetch(blocks0, ab, 0).x;
    float nn1 = texelFetch(blocks1, ab, 0).x;
    float f0 = clamp(1.0 - GS_KAPPA * nn0 / max(e.x, GS_FLOOR), 0.0, 1.0);
    float f1 = clamp(1.0 - GS_KAPPA * nn1 / max(e.y, GS_FLOOR), 0.0, 1.0);
#ifdef GS_COMPACT
    imageStore(split_a0, p, vec4(f0 * d1.x, f0 * d2.x, 0.0, 0.0));
    imageStore(split_b0, p, vec4(f0, gb.x * GS_CU, 0.0, 0.0));
    imageStore(split_a1, p, vec4(f1 * d1.y, f1 * d2.y, 0.0, 0.0));
    imageStore(split_b1, p, vec4(f1, gb.y * GS_CU, 0.0, 0.0));
#else
    imageStore(split_out0, p, vec4(f0 * d1.x, f0 * d2.x, f0, gb.x));
    imageStore(split_out1, p, vec4(f1 * d1.y, f1 * d2.y, f1, gb.y));
#endif
}
)GLSL";

			// Opens the arena scope of one Compute and closes it on every exit.
			struct ScopeGuard
			{
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* a;
				bool opened = false;   // a refused (nested) scope is not ours to close
				explicit ScopeGuard(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena) : a(arena) { if (a) opened = a->BeginScope(kArenaScope); }
				~ScopeGuard() { if (a && opened) a->EndScope(); }
				ScopeGuard(const ScopeGuard&) = delete;
				ScopeGuard& operator=(const ScopeGuard&) = delete;
			};

			// float NAME(int k), k in -R..R, with the weights `weight(k)` and radius r, backed by a global const array
			// NAME_w[2*R+1] so FXC/SPIRV-Cross folds weights into immediate constants instead of per-call local arrays.
			template <typename F>
			std::string WeightsGlsl(const char* name, const char* radiusName, int r, F weight)
			{
				const std::string arr = std::string(name) + "_w";
				return VpvGpu::DefineInt(radiusName, r) +
					VpvGpu::ConstArray(arr.c_str(), 2 * r + 1, [&](int i) { return weight(i - r); }) +
					"float " + name + "(int k) { return " + arr + "[k + " + radiusName + "]; }\n";
			}

			int HalfOf(int v) { return (v + 1) / 2; }
			int ChunkOf(int B) { return (std::min)(B, 16); }
			int ChunksPerBlock(int B) { const int ch = ChunkOf(B); return (B + ch - 1) / ch; }
			// The longest chunk span of a sub-block (in chunks, per axis): sub-block i covers [i B / sub, (i + 1) B / sub).
			int SpanOf(int B, int sub)
			{
				const int ch = ChunkOf(B);
				int s = 1;
				for (int i = 0; i < sub; ++i)
				{
					const int x0 = (i * B) / sub, x1 = ((i + 1) * B) / sub;
					if (x0 < x1) s = (std::max)(s, (x1 - 1) / ch - x0 / ch + 1);
				}
				return s;
			}
			// The partial-sum texture of the grain level pass: (bw * sub * span) x (bh * sub * span).
			void PartialSize(int bw, int bh, int B, int sub, int* pw, int* ph)
			{
				const int span = SpanOf(B, sub);
				*pw = bw * sub * span;
				*ph = bh * sub * span;
			}
			void NormalizeActiveRect(int w, int h, const Options& options, int& ax0, int& ay0, int& ax1, int& ay1)
			{
				ax0 = 0;
				ay0 = 0;
				ax1 = w;
				ay1 = h;
				if (options.activeX1 > options.activeX0 && options.activeY1 > options.activeY0)
				{
					ax0 = (std::max)(0, (std::min)(w - 1, options.activeX0));
					ay0 = (std::max)(0, (std::min)(h - 1, options.activeY0));
					ax1 = (std::max)(ax0 + 1, (std::min)(w, options.activeX1));
					ay1 = (std::max)(ay0 + 1, (std::min)(h, options.activeY1));
				}
			}

			// The rect a Frame is stamped with: zeros when the normalised rect is the full plane (E3a), else the rect itself.
			ActiveRect StampRect(int w, int h, const Options& options)
			{
				int ax0 = 0, ay0 = 0, ax1 = 0, ay1 = 0;
				NormalizeActiveRect(w, h, options, ax0, ay0, ax1, ay1);
				ActiveRect r;
				if (ax0 > 0 || ay0 > 0 || ax1 < w || ay1 < h)
				{
					r.x0 = ax0;
					r.y0 = ay0;
					r.x1 = ax1;
					r.y1 = ay1;
				}
				return r;
			}

			// The shapes of the four working intermediates (tmp + low half-size, part, quiet block grid): the one source of
			// ArenaRequests and WorkingBytes.
			struct WorkingShapes
			{
				int hw = 0, hh = 0, pw = 0, ph = 0, bw = 0, bh = 0;
			};
			// `rect` (B2): a crop's block grid is the rect's own (BlockGridOf); zeros = the plane's grid, as ever.
			WorkingShapes WorkingOf(int w, int h, int B, int sub, const ActiveRect& rect = ActiveRect{})
			{
				WorkingShapes s;
				s.hw = HalfOf(w);
				s.hh = HalfOf(h);
				const BlockGrid g = BlockGridOf(w, h, B, rect);
				s.bw = g.bw;
				s.bh = g.bh;
				PartialSize(s.bw, s.bh, B, sub, &s.pw, &s.ph);
				return s;
			}
			// Input and law validation shared by Splitter::Begin, Splitter::StepOn, and Splitter::Compute(OwnerGpuContext&).
			// Rejects NaN, +/-Inf, non-positive values, and reciprocals/products that overflow or underflow IEEE-754 double
			// before any GPU allocation or GaussRadius/V3HalfRadius cast.
			bool ValidateInput(pl_tex plane, int component, double codeUnit, double scale, int B, std::string& error)
			{
				if (!plane || !plane->params.sampleable || plane->params.w < 1 || plane->params.h < 1 || component < 0 || component > 3 || B < 1)
				{
					error = "grain split: invalid input";
					return false;
				}
				if (!std::isfinite(codeUnit) || !std::isfinite(scale))
				{
					error = "grain split: invalid input (non-finite codeUnit or scale)";
					return false;
				}
				if (!(codeUnit > 0.0) || !(scale > 0.0))
				{
					error = "grain split: invalid input";
					return false;
				}
				if (!std::isfinite(1.0 / codeUnit))
				{
					error = "grain split: invalid input (non-finite 1 / codeUnit)";
					return false;
				}
				return true;
			}
			bool ValidateLaw(double scale, const Params& params, std::string& error)
			{
				if (params.subBlocks < 1 || params.subBlocks > 16 || params.levelBins < 1 || params.levelBins > 16 || params.levelPercentile < 1 ||
					params.levelPercentile > 99 || params.levelMinBlocks < 1 || params.sourceBits < 8 || params.sourceBits > 16)
				{
					error = "grain split: invalid law";
					return false;
				}
				const double s1 = params.sigmaFine * scale;
				const double sb = params.sigmaBase * scale;
				const double s6 = params.sigmaLow * scale;
				const double ds = GrainSplit::DepthScale(params.sourceBits);
				const double energyFloorScaled = params.energyFloor * ds * ds;
				if (!std::isfinite(params.sigmaFine) || !std::isfinite(params.sigmaBase) || !std::isfinite(params.sigmaLow) ||
					!std::isfinite(s1) || !std::isfinite(sb) || !std::isfinite(s6) ||
					!std::isfinite(s1 * s1) || !std::isfinite(sb * sb) || !std::isfinite(s6 * s6) ||
					!std::isfinite(params.grainCal) || !std::isfinite(params.kappa) ||
					!std::isfinite(params.energyFloor) || !std::isfinite(energyFloorScaled))
				{
					error = "grain split: invalid law (non-finite parameter)";
					return false;
				}
				if (!(params.sigmaFine > 0.0) || !(s1 > 0.0) || !(s1 * s1 > 0.0) ||
					!(sb >= GrainSplit::kV3MinLowSigma) || !(s6 >= GrainSplit::kV3MinLowSigma) ||
					!(params.grainCal >= 0.0) || !(params.kappa >= 0.0) || !(params.energyFloor > 0.0))
				{
					error = "grain split: invalid law";
					return false;
				}
				return true;
			}
			double EffectiveScaleX(double scale, double scaleX)
			{
				return scaleX > 0.0 ? scaleX : scale;
			}
			bool IsAnisotropicScale(double scale, double scaleX)
			{
				return scaleX > 0.0 && std::fabs(scaleX - scale) > 1e-9;
			}
			bool ValidateScaleX(double scaleX, const Params& params, std::string& error)
			{
				if (!std::isfinite(scaleX) || scaleX < 0.0)
				{
					error = "grain split: invalid input (non-finite or negative scaleX)";
					return false;
				}
				if (scaleX > 0.0)
					return ValidateLaw(scaleX, params, error);
				return true;
			}
			// Checks pass shared-memory demand against maxShmem, guarding GaussRadius / V3HalfRadius against int/size_t overflow
			// before casting to int. The 3.0 and 3.5 / 1e-9 factors mirror the exact contract of BandFromBase::BandRadius
			// (BandFromBase.h) and GrainSplit::V3HalfRadius (GrainSplit.h).
			bool CheckPassSharedMemory(uint64_t maxShmem, int B, double scale, const Params& params, std::string& error, double scaleX = 0.0)
			{
				const double effScaleX = EffectiveScaleX(scale, scaleX);
				const double s1 = params.sigmaFine * scale, s1x = params.sigmaFine * effScaleX;
				const double sb = params.sigmaBase * scale, sbx = params.sigmaBase * effScaleX;
				const double s6 = params.sigmaLow * scale, s6x = params.sigmaLow * effScaleX;
				const double hb = GrainSplit::V3HalfSigma(sb), hbx = GrainSplit::V3HalfSigma(sbx);
				const double h6 = GrainSplit::V3HalfSigma(s6), h6x = GrainSplit::V3HalfSigma(s6x);
				// Largest radius where tileSpan + 2 * r fits in int and sizeof(float) * aa * aa stays <= SIZE_MAX / 2.
				const int maxTileSpan = (std::max)(kApplyTile + 2, (std::max)(kHalfTw, kDownTr));
				const size_t maxAa = static_cast<size_t>(std::sqrt(static_cast<double>((std::numeric_limits<size_t>::max)() / (2u * sizeof(float)))));
				const size_t maxSpan = (std::min)(static_cast<size_t>((std::numeric_limits<int>::max)()), maxAa);
				const double maxSafeRadius = static_cast<double>(maxSpan - static_cast<size_t>(maxTileSpan)) / 2.0;
				const double r1Raw = std::ceil(3.0 * s1), r1xRaw = std::ceil(3.0 * s1x);
				const double rbRaw = std::ceil(3.5 * hb - 1e-9), rbxRaw = std::ceil(3.5 * hbx - 1e-9);
				const double r6Raw = std::ceil(3.5 * h6 - 1e-9), r6xRaw = std::ceil(3.5 * h6x - 1e-9);
				if (!std::isfinite(hb) || !std::isfinite(h6) || !std::isfinite(r1Raw) || !std::isfinite(rbRaw) || !std::isfinite(r6Raw) ||
					!std::isfinite(hbx) || !std::isfinite(h6x) || !std::isfinite(r1xRaw) || !std::isfinite(rbxRaw) || !std::isfinite(r6xRaw))
				{
					error = "grain split: invalid law (non-finite filter radius)";
					return false;
				}
				if (r1Raw > maxSafeRadius || rbRaw > maxSafeRadius || r6Raw > maxSafeRadius ||
					r1xRaw > maxSafeRadius || rbxRaw > maxSafeRadius || r6xRaw > maxSafeRadius)
				{
					error = "grain split: the passes exceed shared memory (filter radius overflow), the device offers " +
						std::to_string(maxShmem) + " B";
					return false;
				}
				const int r1 = GaussRadius(s1), r1x = GaussRadius(s1x);
				const int rl = (std::max)(GrainSplit::V3HalfRadius(sb), GrainSplit::V3HalfRadius(s6));
				const int rlx = (std::max)(GrainSplit::V3HalfRadius(sbx), GrainSplit::V3HalfRadius(s6x));
				const int ch = ChunkOf(B), apX = ch + 2 * r1x, apY = ch + 2 * r1, la = ch / 2 + 3;
				const int aw = kApplyTile + 2, aaX = aw + 2 * r1x, aaY = aw + 2 * r1, lapp = kApplyTile / 2 + 2;
				const size_t need[5] = { sizeof(float) * size_t(kHalfTh) * size_t(kHalfTw + 2 * rlx), 2 * sizeof(float) * size_t(kDownTc) * size_t(kDownTr + 2 * rl),
					sizeof(float) * (size_t(apY) * apX + size_t(apY) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch),
					sizeof(float) * (size_t(aaY) * aaX + size_t(aaY) * kApplyTile + 2u * size_t(lapp) * lapp + size_t(aw) * aw),
					sizeof(uint32_t) * (size_t(params.levelBins) * 160u + size_t(params.levelBins)) };
				const size_t most = (std::max)((std::max)(need[0], need[1]), (std::max)((std::max)(need[2], need[3]), need[4]));
				if (uint64_t(most) > maxShmem)
				{
					error = "grain split: the passes need " + std::to_string(most) + " B of shared memory, the device offers " +
						std::to_string(maxShmem) + " B";
					return false;
				}
				return true;
			}

			// True when all 7 packed vec2 CbCr passes fit within maxShmem (otherwise ComputePair falls back to 2 scalar splits).
			bool CheckPassPairSharedMemory(uint64_t maxShmem, int B, double scale, const Params& params, double scaleX = 0.0)
			{
				if (maxShmem == 0)
					return false;
				const double effScaleX = EffectiveScaleX(scale, scaleX);
				const double s1 = params.sigmaFine * scale, s1x = params.sigmaFine * effScaleX;
				const double sb = params.sigmaBase * scale, sbx = params.sigmaBase * effScaleX;
				const double s6 = params.sigmaLow * scale, s6x = params.sigmaLow * effScaleX;
				const double hb = GrainSplit::V3HalfSigma(sb), hbx = GrainSplit::V3HalfSigma(sbx);
				const double h6 = GrainSplit::V3HalfSigma(s6), h6x = GrainSplit::V3HalfSigma(s6x);
				const int maxTileSpan = (std::max)(kApplyTile + 2, (std::max)(kHalfTw, kDownPairTr));
				const size_t maxAa = static_cast<size_t>(std::sqrt(static_cast<double>((std::numeric_limits<size_t>::max)() / (4u * sizeof(float)))));
				const size_t maxSpan = (std::min)(static_cast<size_t>((std::numeric_limits<int>::max)()), maxAa);
				const double maxSafeRadius = static_cast<double>(maxSpan - static_cast<size_t>(maxTileSpan)) / 2.0;
				const double r1Raw = std::ceil(3.0 * s1), r1xRaw = std::ceil(3.0 * s1x);
				const double rbRaw = std::ceil(3.5 * hb - 1e-9), rbxRaw = std::ceil(3.5 * hbx - 1e-9);
				const double r6Raw = std::ceil(3.5 * h6 - 1e-9), r6xRaw = std::ceil(3.5 * h6x - 1e-9);
				if (!std::isfinite(hb) || !std::isfinite(h6) || !std::isfinite(r1Raw) || !std::isfinite(rbRaw) || !std::isfinite(r6Raw) ||
					!std::isfinite(hbx) || !std::isfinite(h6x) || !std::isfinite(r1xRaw) || !std::isfinite(rbxRaw) || !std::isfinite(r6xRaw) ||
					r1Raw > maxSafeRadius || rbRaw > maxSafeRadius || r6Raw > maxSafeRadius ||
					r1xRaw > maxSafeRadius || rbxRaw > maxSafeRadius || r6xRaw > maxSafeRadius)
					return false;
				const int r1 = GaussRadius(s1), r1x = GaussRadius(s1x);
				const int rl = (std::max)(GrainSplit::V3HalfRadius(sb), GrainSplit::V3HalfRadius(s6));
				const int rlx = (std::max)(GrainSplit::V3HalfRadius(sbx), GrainSplit::V3HalfRadius(s6x));
				const int ch = ChunkOf(B), apX = ch + 2 * r1x, apY = ch + 2 * r1, la = ch / 2 + 3;
				const int aw = kApplyTile + 2, aaX = aw + 2 * r1x, aaY = aw + 2 * r1, lapp = kApplyTile / 2 + 2;
				const size_t need[5] = {
					2u * sizeof(float) * size_t(kHalfTh) * size_t(kHalfTw + 2 * rlx),
					4u * sizeof(float) * size_t(kDownTc) * size_t(kDownPairTr + 2 * rl),
					sizeof(float) * (2u * size_t(apY) * apX + 2u * size_t(apY) * ch + 4u * size_t(la) * la + 8u * size_t(ch) * ch),
					sizeof(float) * (2u * size_t(aaY) * aaX + 2u * size_t(aaY) * kApplyTile + 4u * size_t(lapp) * lapp + 2u * size_t(aw) * aw),
					2u * sizeof(uint32_t) * (size_t(params.levelBins) * 160u + size_t(params.levelBins))
				};
				const size_t most = (std::max)((std::max)(need[0], need[1]), (std::max)((std::max)(need[2], need[3]), need[4]));
				return uint64_t(most) <= maxShmem;
			}
		}

		uint64_t WorkingBytes(int w, int h, int B, int sub, bool unit6SingleG1)
		{
			if (w < 1 || h < 1 || B < 1 || sub < 1)
				return 0;
			const WorkingShapes s = WorkingOf(w, h, B, sub);
			const uint64_t base = 2u * uint64_t(s.hw) * uint64_t(s.hh) * 8u   // tmp + low, rg32f
				+ uint64_t(s.pw) * uint64_t(s.ph) * 16u                        // part, rgba32f
				+ uint64_t(s.bw) * uint64_t(s.bh) * 16u;                       // quiet, rgba32f
			return base + (unit6SingleG1 ? 2u * uint64_t(w) * uint64_t(h) * 4u : 0u);   // Unit-6 opt-in: g1H + g1, r32f
		}

		ContextShapes ContextShapesOf(int w, int h, int B, const Params& params, VpSkeleton::TexFormat t2, VpSkeleton::TexFormat t4,
			const ActiveRect& rect)
		{
			ContextShapes c;
			if (w < 1 || h < 1 || B < 1 || params.subBlocks < 1 || params.levelBins < 1)
				return c;   // all empty: not Valid, 0 bytes
			const WorkingShapes s = WorkingOf(w, h, B, params.subBlocks, rect);   // ArenaRequests / WorkingBytes (plane) or the rect's grid
			const auto shape = [](int sw, int sh, VpSkeleton::TexFormat f) {
				VpSkeleton::TexShape t;
				t.w = static_cast<uint32_t>(sw);
				t.h = static_cast<uint32_t>(sh);
				t.fmt = f;
				return t;
			};
			c.tmp = shape(s.hw, s.hh, t2);
			c.low = shape(s.hw, s.hh, t2);
			c.part = shape(s.pw, s.ph, t4);
			c.quiet = shape(s.bw, s.bh, t4);
			c.level = shape(params.levelBins, 1, t4);
			c.split = shape(w, h, t4);         // Full: (s1, s2, f, base)
			c.blocks = shape(s.bw, s.bh, t4);  // (N, e3, 0, 0)
			return c;
		}

		ContextShapesPair ContextShapesOfPair(int w, int h, int B, const Params& params, VpSkeleton::TexFormat t2, VpSkeleton::TexFormat t4,
			const ActiveRect& rect)
		{
			(void)t2;
			ContextShapesPair c;
			if (w < 1 || h < 1 || B < 1 || params.subBlocks < 1 || params.levelBins < 1)
				return c;
			const WorkingShapes s = WorkingOf(w, h, B, params.subBlocks, rect);
			const auto shape = [](int sw, int sh, VpSkeleton::TexFormat f) {
				VpSkeleton::TexShape t;
				t.w = static_cast<uint32_t>(sw);
				t.h = static_cast<uint32_t>(sh);
				t.fmt = f;
				return t;
			};
			c.tmp = shape(s.hw, s.hh, t4);     // packed (tmp_cb_b, tmp_cb_6, tmp_cr_b, tmp_cr_6)
			c.low = shape(s.hw, s.hh, t4);     // packed (Gb_cb, G6_cb, Gb_cr, G6_cr)
			c.partCb = shape(s.pw, s.ph, t4);
			c.partCr = shape(s.pw, s.ph, t4);
			c.quietCb = shape(s.bw, s.bh, t4);
			c.quietCr = shape(s.bw, s.bh, t4);
			c.levelCb = shape(params.levelBins, 1, t4);
			c.levelCr = shape(params.levelBins, 1, t4);
			c.splitCb = shape(w, h, t4);
			c.splitCr = shape(w, h, t4);
			c.blocksCb = shape(s.bw, s.bh, t4);
			c.blocksCr = shape(s.bw, s.bh, t4);
			return c;
		}

		// ND03: the law's one band Gaussian (the U2 unit's VpUnit::BandFromBase::BandRadius / BandWeight).
		int GaussRadius(double sigma) { return VpUnit::BandFromBase::BandRadius(sigma); }

		double GaussWeight(int k, double sigma) { return VpUnit::BandFromBase::BandWeight(k, sigma); }

		void Splitter::Release(pl_gpu gpu)
		{
			const bool sameGpu = gpu != nullptr && (m_ownerGpu == nullptr || m_ownerGpu == gpu);
			for (pl_tex* t : { &m_tmp, &m_low, &m_part, &m_quiet, &m_level, &m_blocks, &m_outFull, &m_outA, &m_outB,
				&m_g1H, &m_g1,
				&m_tmpPair, &m_lowPair, &m_partCr, &m_quietCr, &m_levelCr, &m_blocksCr, &m_outFullCr, &m_outACr, &m_outBCr })
			{
				if (sameGpu && *t)
					pl_tex_destroy(gpu, t);
				*t = nullptr;
			}
			m_ownerGpu = nullptr;
			m_unit6ScratchBytes = 0;
			m_lastStatsPath = StatsPath::None;
			m_unit6Note.clear();
			m_run = Run();
			m_out = Frame();
		}

		namespace
		{
			std::string ViewGlslBody(GrainSplit::Storage storage, double codeUnit);
		}

		// The unit version is embedded in every prelude (a mismatch is detectable in the GLSL itself).
		std::string ViewGlsl(GrainSplit::Storage storage, double codeUnit)
		{
			return std::string("#define GS_UNIT_VERSION ") + std::to_string(GrainSplit::kUnitVersion) + "\n" + ViewGlslBody(storage, codeUnit);
		}

		namespace
		{
		std::string ViewGlslBody(GrainSplit::Storage storage, double codeUnit)
		{
			if (storage != GrainSplit::Storage::Compact)
				return "vec4 gs_fetch(ivec2 p) { return texelFetch(split, p, 0); }\n"
					"vec2 gs_blocks(ivec2 b) { return texelFetch(gblocks, b, 0).xy; }\n"
					"#define GS_HAS_ENERGIES 0\n"   // Full is read as before: no band energies through the view
					"vec2 gs_energies(ivec2 b) { return vec2(-1.0); }\n"
					"float gs_tilt(ivec2 b) { return 0.0; }\n";
			return "const float gs_cu = " + VpvGpu::Num(codeUnit) + ";\n"
				"vec4 gs_fetch(ivec2 p)\n{\n    vec2 a = texelFetch(gs_a, p, 0).xy;\n    vec2 b = texelFetch(gs_b, p, 0).xy;\n"
				"    return vec4(a.x, a.y, b.x, b.y / gs_cu);\n}\n"
				"vec2 gs_blocks(ivec2 b) { return texelFetch(gblocks, b, 0).xy; }\n"
				"#define GS_HAS_ENERGIES 1\n"
				"vec2 gs_energies(ivec2 b) { return texelFetch(gblocks, b, 0).zw; }\n"   // (e1, e2): block means of d1^2, d2^2 (codes^2)
				"float gs_tilt(ivec2 b)\n{\n    vec2 e = texelFetch(gblocks, b, 0).zw;\n    return log2((e.x + 1e-3) / (e.y + 1e-3));\n}\n";   // derived, not stored
		}
		}

		uint64_t FullShaderFingerprint()
		{
			uint64_t h = 14695981039346656037ull;
			for (const char* body : { HALF_HEADER, HALF_BODY, DOWN_HEADER, DOWN_BODY, LOW_S_GLSL, STATS_HEADER, STATS_BODY, STATS32_HEADER, STATS32_BODY, REDUCE_BODY, LEVEL_SHMEM_HEADER, LEVEL_LUMA_HEADER, LEVEL_BODY, NMIN_BODY, APPLY_HEADER, APPLY_BODY, APPLY32_HEADER, APPLY32_BODY })
				for (const char* c = body; *c; ++c)
					if (*c != '\r')
					{
						h ^= static_cast<unsigned char>(*c);
						h *= 1099511628211ull;
					}
			return h;
		}

		void BindView(const Frame& f, std::vector<pl_shader_desc>& out)
		{
			if (Compact(&f))
			{
				out.push_back(VpvGpu::Sampled("gs_a", f.split));
				out.push_back(VpvGpu::Sampled("gs_b", f.splitB));
			}
			else
				out.push_back(VpvGpu::Sampled("split", f.split));
			out.push_back(VpvGpu::Sampled("gblocks", f.blocks));
		}

		std::string ViewGlslPixels(const Frame& f)
		{
			if (!f.HasMultiFrameSplit())
				return ViewGlsl(f.storage, f.codeUnit)
					+ "#define GS_HAS_MULTI_PIXELS 0\n"
					"float gs_clean_d(ivec2 p) { vec4 s = gs_fetch(p); return s.x + s.y; }\n"
					"float gs_grain_d(ivec2 p) { return 0.0; }\n";
			std::string base = ViewGlsl(f.storage, f.codeUnit);
			const size_t pos = base.find("vec4 gs_fetch(");
			if (pos != std::string::npos)
				base.replace(pos, std::strlen("vec4 gs_fetch("), "vec4 gs_fetch_single(");
			return base
				+ "#define GS_HAS_MULTI_PIXELS 1\n"
				"float gs_clean_d(ivec2 p) { return texelFetch(gs_multi_clean_d, p, 0).x; }\n"
				"float gs_grain_d(ivec2 p) { return texelFetch(gs_multi_grain_d, p, 0).x; }\n"
				"vec4 gs_fetch(ivec2 p) { vec4 s = gs_fetch_single(p); return vec4(gs_clean_d(p), 0.0, s.z, s.w); }\n";
		}

		void BindViewPixels(const Frame& f, std::vector<pl_shader_desc>& out)
		{
			BindView(f, out);
			if (f.HasMultiFrameSplit())
			{
				out.push_back(VpvGpu::Sampled("gs_multi_clean_d", f.multiCleanD, false));
				out.push_back(VpvGpu::Sampled("gs_multi_grain_d", f.multiGrainD, false));
			}
		}

		std::string ViewGlslCr(GrainSplit::Storage storage, double codeUnit)
		{
			if (storage != GrainSplit::Storage::Compact)
				return "vec4 gs_fetch_cr(ivec2 p) { return texelFetch(split_cr, p, 0); }\n"
					"vec2 gs_blocks_cr(ivec2 b) { return texelFetch(gblocks_cr, b, 0).xy; }\n";
			return "const float gs_cu_cr = " + VpvGpu::Num(codeUnit) + ";\n"
				"vec4 gs_fetch_cr(ivec2 p)\n{\n    vec2 a = texelFetch(gs_a_cr, p, 0).xy;\n    vec2 b = texelFetch(gs_b_cr, p, 0).xy;\n"
				"    return vec4(a.x, a.y, b.x, b.y / gs_cu_cr);\n}\n"
				"vec2 gs_blocks_cr(ivec2 b) { return texelFetch(gblocks_cr, b, 0).xy; }\n";
		}

		void BindViewCr(const Frame& f, std::vector<pl_shader_desc>& out)
		{
			if (Compact(&f))
			{
				out.push_back(VpvGpu::Sampled("gs_a_cr", f.split));
				out.push_back(VpvGpu::Sampled("gs_b_cr", f.splitB));
			}
			else
				out.push_back(VpvGpu::Sampled("split_cr", f.split));
			out.push_back(VpvGpu::Sampled("gblocks_cr", f.blocks));
		}

		std::vector<VpSkeleton::ArenaRequest> Splitter::ArenaRequests(pl_gpu gpu, int w, int h, int B, GrainSplit::Storage storage,
			int subBlocks)
		{
			(void)storage;   // v3: the same intermediates for both layouts
			std::vector<VpSkeleton::ArenaRequest> r;
			VpSkeleton::TexFormat t2 = VpSkeleton::TexFormat::RG32F, t4 = VpSkeleton::TexFormat::RGBA32F;
			if (!gpu || w < 1 || h < 1 || B < 1 || subBlocks < 1 || subBlocks > 16 ||
				!VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 2), &t2) ||
				!VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 4), &t4))
				return r;
			const WorkingShapes s = WorkingOf(w, h, B, subBlocks);   // the same shapes as WorkingBytes
			VpSkeleton::ArenaRequest a;
			a.scope = kArenaScope;
			a.owner = kArenaOwner;
			a.tier = VpSkeleton::Tier::T0;
			a.shape.w = static_cast<uint32_t>(s.hw); a.shape.h = static_cast<uint32_t>(s.hh); a.shape.fmt = t2;
			a.count = 2;   // tmp (across) + low (Gb, G6) at half resolution
			r.push_back(a);
			a.shape.w = static_cast<uint32_t>(s.pw); a.shape.h = static_cast<uint32_t>(s.ph); a.shape.fmt = t4;
			a.count = 1;   // part = the grain level pass's per-(sub-block, chunk) partial sums
			r.push_back(a);
			a.shape.w = static_cast<uint32_t>(s.bw); a.shape.h = static_cast<uint32_t>(s.bh); a.shape.fmt = t4;
			a.count = 1;   // quiet = (quiet, e3, e1, e2) per block
			r.push_back(a);
			return r;
		}

		bool Splitter::Compute(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B, const Params& params)
		{
			return Compute(gpu, dispatch, plane, component, codeUnit, scale, B, params, Options());
		}

		bool Splitter::Compute(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B, const Params& params,
			const Options& options)
		{
			// One arena scope across the seven steps (they share the arena's temporaries), closed on every exit.
			ScopeGuard scope(options.arena);
			for (uint32_t i = 0; i < StepCount(); ++i)
				if (!Step(gpu, dispatch, plane, component, codeUnit, scale, B, params, options, i))
					return false;
			return true;
		}

		bool Splitter::Compute(VpSkeleton::OwnerGpuContext& ctx, pl_tex plane, int component, double codeUnit, double scale, int B,
			const Params& params, uint64_t seq, ContextHold& hold,
			int activeX0, int activeY0, int activeX1, int activeY1, bool isChroma,
			GrainSplit::Storage requestedStorage,
			uint8_t range, uint8_t planeForm, uint8_t splitLaw)
		{
			hold = ContextHold();
			m_run = Run();
			m_out = Frame();
			m_error.clear();
			m_scratchShort = false;
			// R19-27: no device handle is taken here. The context's dispatch is handed to the passes in the house form (the cast
			// of ctx.Dispatch() at each call), its shared-memory limit replaces the device's, and every texture is the context's.
			if (ctx.Dispatch() == nullptr)
			{
				m_error = "grain split: no GPU context (used after its fill returned, or no skeleton GPU device)";
				return false;
			}
			if (ctx.MaxSharedMemory() == 0)
			{
				m_error = "grain split: the GPU context does not report the device's compute shared memory";
				return false;
			}
			if (!ValidateInput(plane, component, codeUnit, scale, B, m_error) || !ValidateLaw(scale, params, m_error) ||
				!CheckPassSharedMemory(ctx.MaxSharedMemory(), B, scale, params, m_error))
				return false;
			Options o;
			const StorageChoice sc = ChooseStorage(requestedStorage, plane->params.format, codeUnit);
			o.storage = sc.storage; // RP-30: Compact (8 B/px) on UNORM <=12-bit when requested, Full (16 B/px) fallback for float/high-depth
			o.seq = seq;
			o.activeX0 = activeX0;
			o.activeY0 = activeY0;
			o.activeX1 = activeX1;
			o.activeY1 = activeY1;
			o.isChroma = isChroma;
			o.range = range;
			o.planeForm = planeForm;
			o.splitLaw = splitLaw;
			const ActiveRect rect = StampRect(plane->params.w, plane->params.h, o);
			const ContextShapes shapes = ContextShapesOf(plane->params.w, plane->params.h, B, params, VpSkeleton::TexFormat::RG32F,
				VpSkeleton::TexFormat::RGBA32F, rect);   // rg32f / rgba32f; a crop's blocks, part and quiet are the rect's grid
			if (!shapes.Valid())
			{
				m_error = "grain split: invalid input";
				return false;
			}
			struct Want
			{
				const VpSkeleton::TexShape* shape;
				pl_tex* tex;
				const char* name;
			};
			const bool useCompact = (o.storage == GrainSplit::Storage::Compact);
			VpSkeleton::TexShape compactA = shapes.split;
			compactA.fmt = VpSkeleton::TexFormat::RG16F;
			VpSkeleton::TexShape compactB = shapes.split;
			compactB.fmt = VpSkeleton::TexFormat::RG16;
			const Want wantFull[7] = {
				{ &shapes.tmp, &o.scratch.tmp, "tmp" }, { &shapes.low, &o.scratch.low, "low" }, { &shapes.part, &o.scratch.part, "part" },
				{ &shapes.quiet, &o.scratch.quiet, "quiet" }, { &shapes.level, &o.scratch.level, "level table" },
				{ &shapes.split, &o.targets.split, "split" }, { &shapes.blocks, &o.targets.blocks, "blocks" },
			};
			const Want wantCompact[8] = {
				{ &shapes.tmp, &o.scratch.tmp, "tmp" }, { &shapes.low, &o.scratch.low, "low" }, { &shapes.part, &o.scratch.part, "part" },
				{ &shapes.quiet, &o.scratch.quiet, "quiet" }, { &shapes.level, &o.scratch.level, "level table" },
				{ &compactA, &o.targets.split, "splitA" }, { &compactB, &o.targets.splitB, "splitB" }, { &shapes.blocks, &o.targets.blocks, "blocks" },
			};
			const Want* wantPtr = useCompact ? wantCompact : wantFull;
			const size_t wantCount = useCompact ? 8u : 7u;
			for (size_t wi = 0; wi < wantCount; ++wi)
			{
				const Want& item = wantPtr[wi];
				VpSkeleton::GpuMemoHandle made;
				std::string why;
				if (!ctx.Allocate(*item.shape, made, why) || made.resource == nullptr)
				{
					m_error = std::string("grain split: the ") + item.name + " texture was refused: " + why;
					hold = ContextHold();   // what was made goes back to the device
					return false;
				}
				*item.tex = static_cast<pl_tex>(made.resource);
				hold.keep.push_back(made.keepAlive);
				hold.bytes += made.bytes;
			}
			Device dev;
			dev.maxShmem = ctx.MaxSharedMemory();   // dev.gpu stays null: every texture above is supplied, no lookup is needed
			for (uint32_t i = 0; i < StepCount(); ++i)
				if (!StepOn(dev, static_cast<pl_dispatch>(ctx.Dispatch()), plane, component, codeUnit, scale, B, params, o, i))
				{
					hold = ContextHold();
					return false;
				}
			// GF-P1 S6 (GV AMEND): after the last pass only the outputs are read (Frame: split [+ splitB], blocks). The five scratch
			// keep-alives (tmp, low, part, quiet, level table: want[0..4]) are let go here, so the memo spot pins only the outputs;
			// the context's device retires them and destroys them at its FlushReleases, after the passes that used them. The fill's
			// reserve (ReserveFor, ContextShapesOf(...).Bytes()) stays the peak; `hold.bytes` is what the spot keeps.
			static_assert(sizeof(wantFull) / sizeof(wantFull[0]) == 7, "five scratch textures, then split and blocks");
			static_assert(sizeof(wantCompact) / sizeof(wantCompact[0]) == 8, "five scratch textures, then splitA, splitB and blocks");
			hold.keep.erase(hold.keep.begin(), hold.keep.begin() + 5);
			hold.bytes = useCompact
				? (VpSkeleton::ShapeBytes(compactA) + VpSkeleton::ShapeBytes(compactB) + VpSkeleton::ShapeBytes(shapes.blocks))
				: (VpSkeleton::ShapeBytes(shapes.split) + VpSkeleton::ShapeBytes(shapes.blocks));
			return true;
		}

		namespace
		{
			uint64_t DoubleBits(double v)
			{
				uint64_t bits = 0;
				std::memcpy(&bits, &v, sizeof(bits));
				return bits;
			}
		}

		// F183 + F87 (X-grain-td X-18) + Audit C S8: key extra splits (fast objects ahead, crop beside whole frame) by
		// dims, component, chroma/pair flags, B, scales, active rect, and splitLaw (no raw pl_tex pointer).
		// Leave range and planeForm stamps that do not change split pixels OUT of the U1 duplicate-alarm key
		// so two identical splits with different stamps are still caught by U1!
		uint64_t U1ComputeOnceVariant(pl_tex plane, int component, bool isChroma, bool isPair, int B,
			double scale, double scaleX, const ActiveRect& rect,
			uint8_t range, uint8_t planeForm, uint8_t splitLaw)
		{
			(void)range;
			(void)planeForm;
			const int w = plane ? plane->params.w : 0;
			const int h = plane ? plane->params.h : 0;
			const int64_t dims = (static_cast<int64_t>(static_cast<uint32_t>(w)) << 32) |
				static_cast<int64_t>(static_cast<uint32_t>(h));
			const int64_t keyAxes = static_cast<int64_t>(splitLaw);
			const int64_t flags = (static_cast<int64_t>(static_cast<uint32_t>(B)) << 16) |
				(static_cast<int64_t>(component & 0xff) << 4) |
				(isChroma ? 2ll : 0ll) | (isPair ? 1ll : 0ll);
			const uint64_t scaleMix = ::ComputeOnce::Variant(
				static_cast<int64_t>(DoubleBits(scale)),
				static_cast<int64_t>(DoubleBits(EffectiveScaleX(scale, scaleX))),
				(static_cast<int64_t>(static_cast<uint32_t>(rect.x0)) << 32) | static_cast<int64_t>(static_cast<uint32_t>(rect.y0)),
				(static_cast<int64_t>(static_cast<uint32_t>(rect.x1)) << 32) | static_cast<int64_t>(static_cast<uint32_t>(rect.y1)));
			return ::ComputeOnce::Variant(dims, keyAxes, flags, static_cast<int64_t>(scaleMix));
		}

		namespace
		{

			struct PassText
			{
				std::string geo, w1, w1X, w1Aniso, wlow, wlowX, yread, yreadPair, invCuDef, nminBody;
				int r1 = 1, rb = 1, r6 = 1;
				int r1x = 1, rbx = 1, r6x = 1;
				bool cropped = false;
				bool aniso = false;
				// B2: the lattice-anchored twin of each shader text a crop pass runs (key = the base text's address). Empty when
				// uncropped, so an uncropped pass runs the base text itself, byte for byte.
				std::vector<std::pair<const char*, std::string>> lattice;
				// The text a pass runs: the base text, or (crop) its rect-anchored twin. A text with no twin fails the compile.
				const char* L(const char* text) const
				{
					if (!cropped)
						return text;
					for (const auto& e : lattice)
						if (e.first == text)
							return e.second.c_str();
					return "\n#error crop lattice: this shader text was not made rect-anchored\n";
				}
			};

			struct PassTextKey
			{
				int w = 0, h = 0, B = 0, bw = 0, bh = 0, component = 0;
				int ax0 = 0, ay0 = 0, ax1 = 0, ay1 = 0;
				int levelBins = 0, levelPercentile = 0, levelMinBlocks = 0, sourceBits = 0;
				uint64_t codeUnitBits = 0, scaleBits = 0, scaleXBits = 0, sFineBits = 0, sBaseBits = 0, sLowBits = 0;
				bool isChroma = false, levelCap = false;
				bool operator==(const PassTextKey& o) const
				{
					return w == o.w && h == o.h && B == o.B && bw == o.bw && bh == o.bh && component == o.component &&
						ax0 == o.ax0 && ay0 == o.ay0 && ax1 == o.ax1 && ay1 == o.ay1 &&
						levelBins == o.levelBins && levelPercentile == o.levelPercentile &&
						levelMinBlocks == o.levelMinBlocks && sourceBits == o.sourceBits &&
						codeUnitBits == o.codeUnitBits && scaleBits == o.scaleBits && scaleXBits == o.scaleXBits &&
						sFineBits == o.sFineBits && sBaseBits == o.sBaseBits && sLowBits == o.sLowBits &&
						isChroma == o.isChroma && levelCap == o.levelCap;
				}
			};

			// B2: replaces every `from` in `s` by `to`; returns how many it replaced.
			int ReplaceAll(std::string& s, const std::string& from, const std::string& to)
			{
				int n = 0;
				for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
				{
					s.replace(at, from.size(), to);
					++n;
				}
				return n;
			}

			// GSP-05: Sanitize q.yzw (e3, e1, e2) in NMIN_BODY against IEEE NaN/Inf while keeping NMIN_BODY untouched for FullShaderFingerprint.
			std::string SanitizeNminBody(const char* base)
			{
				std::string t(base);
				const int n = ReplaceAll(t,
					"imageStore(blocks_out, b, vec4(m, q.y, q.z, q.w));",
					"float qy = (floatBitsToUint(q.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : q.y;\n"
					"    float qz = (floatBitsToUint(q.z) & 0x7f800000u) == 0x7f800000u ? 0.0 : q.z;\n"
					"    float qw = (floatBitsToUint(q.w) & 0x7f800000u) == 0x7f800000u ? 0.0 : q.w;\n"
					"    imageStore(blocks_out, b, vec4(m, qy, qz, qw));");
				if (n == 0)
					t += "\n#error nmin sanitize: blocks_out store site not found\n";
				return t;
			}

			// GSP-05: Sanitize the 4 texelFetch(src, ...)[comp] taps inside HalfLuma::GlslComponent / GlslComponentClamped
			// while leaving HALF_HEADER and HALF_BODY byte-identical for FullShaderFingerprint.
			std::string SanitizeHalfBoxGlsl(std::string s)
			{
				const int n1 = ReplaceAll(s, " = texelFetch(src, ", " = gs_finite1(texelFetch(src, ");
				const int n2 = ReplaceAll(s, ")[comp];", ")[comp]);");
				if (n1 != 4 || n2 != 4)
					s += "\n#error halfBox sanitize: expected 4 texelFetch tap sites\n";
				return "float gs_finite1(float v) { return (floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u ? 0.0 : v; }\n" + s;
			}

			// B2: the rect-anchored twin of a shader text. Every pixel-to-block site of the base text is moved from the plane
			// lattice (blk * GS_B) to the lattice anchored at (GS_OX, GS_OY); a text with no site to move is a bug in this list,
			// so it gets an #error (loud), never a silent plane lattice.
			std::string LatticeTwin(const char* base)
			{
				std::string t(base);
				int n = ReplaceAll(t, "blk * GS_B", "(blk * GS_B + GS_O)");
				n += ReplaceAll(t, "blk * CH32", "(blk * CH32 + GS_O)");
				n += ReplaceAll(t, "blk.x * GS_B", "(blk.x * GS_B + GS_OX)");
				n += ReplaceAll(t, "blk.y * GS_B", "(blk.y * GS_B + GS_OY)");
				n += ReplaceAll(t, "b.x * GS_B + GS_B / 2", "GS_OX + b.x * GS_B + GS_B / 2");
				n += ReplaceAll(t, "b.y * GS_B + GS_B / 2", "GS_OY + b.y * GS_B + GS_B / 2");
				n += ReplaceAll(t, "p / GS_B", "max(p - GS_O, ivec2(0)) / GS_B");
				if (n == 0)
					t += "\n#error crop lattice: no pixel-to-block site found (the reference GLSL changed)\n";
				return t;
			}

			void AddLattice(PassText& t)
			{
				for (const char* base : { STATS_BODY, REDUCE_BODY, LEVEL_LUMA_HEADER, APPLY_BODY, STATS32_BODY, STATS32_G1V_BODY, STATS_G1V_BODY,
					APPLY16_NOG1_BODY, STATS_PAIR_BODY, REDUCE_PAIR_HEADER, LEVEL_PAIR_LUMA_HEADER, APPLY_PAIR_BODY,
					STATS_ANISO_BODY, APPLY_ANISO_BODY, STATS_PAIR_ANISO_BODY, APPLY_PAIR_ANISO_BODY })
					t.lattice.emplace_back(base, LatticeTwin(base));
			}

			PassText MakePassText(int w, int h, int B, int bw, int bh, int component, double codeUnit, double scale, const Params& params, const Options& options)
			{
				using namespace VpvGpu;
				static const char* const kComp[4] = { "x", "y", "z", "w" };
				const int hw = HalfOf(w), hh = HalfOf(h);
				int ax0 = 0, ay0 = 0, ax1 = w, ay1 = h;
				NormalizeActiveRect(w, h, options, ax0, ay0, ax1, ay1);
				int ahx0 = 0, ahy0 = 0, ahx1 = hw, ahy1 = hh;
				if (ax0 > 0 || ax1 < w)
				{
					ahx0 = ax0 / 2;
					ahx1 = (ax1 + 1) / 2;
					ahx0 = (std::max)(0, (std::min)(hw - 1, ahx0));
					ahx1 = (std::max)(ahx0 + 1, (std::min)(hw, ahx1));
				}
				if (ay0 > 0 || ay1 < h)
				{
					ahy0 = ay0 / 2;
					ahy1 = (ay1 + 1) / 2;
					ahy0 = (std::max)(0, (std::min)(hh - 1, ahy0));
					ahy1 = (std::max)(ahy0 + 1, (std::min)(hh, ahy1));
				}
				PassText t;
				t.cropped = (ax0 > 0 || ay0 > 0 || ax1 < w || ay1 < h);
				t.aniso = IsAnisotropicScale(scale, options.scaleX);
				const double effScaleX = EffectiveScaleX(scale, options.scaleX);
				// A crop's lattice starts at the rect corner (B2): the grid bw x bh (ceil(rw/B) x ceil(rh/B)) is all active.
				const int abx0 = t.cropped ? 0 : (std::max)(0, (std::min)(bw - 1, ax0 / B));
				const int aby0 = t.cropped ? 0 : (std::max)(0, (std::min)(bh - 1, ay0 / B));
				const int abx1 = t.cropped ? bw : (std::max)(abx0 + 1, (std::min)(bw, (ax1 + B - 1) / B));
				const int aby1 = t.cropped ? bh : (std::max)(aby0 + 1, (std::min)(bh, (ay1 + B - 1) / B));
				t.geo = DefineInt("GS_W", w) + DefineInt("GS_H", h) + DefineInt("GS_HW", hw) + DefineInt("GS_HH", hh) +
					DefineInt("GS_AX0", ax0) + DefineInt("GS_AY0", ay0) + DefineInt("GS_AX1", ax1) + DefineInt("GS_AY1", ay1) +
					DefineInt("GS_AHX0", ahx0) + DefineInt("GS_AHY0", ahy0) + DefineInt("GS_AHX1", ahx1) + DefineInt("GS_AHY1", ahy1) +
					DefineInt("GS_ABX0", abx0) + DefineInt("GS_ABY0", aby0) + DefineInt("GS_ABX1", abx1) + DefineInt("GS_ABY1", aby1) +
					DefineInt("GS_IS_CHROMA", options.isChroma ? 1 : 0) +
					DefineInt("GS_B", B) + DefineInt("GS_BW", bw) + DefineInt("GS_BH", bh) + DefineInt("GS_UNIT_VERSION", GrainSplit::kUnitVersion) +
					DefineInt("GS_LEVEL_BINS", params.levelBins) + DefineInt("GS_LEVEL_PCT", params.levelPercentile) +
					DefineInt("GS_LEVEL_MINB", params.levelMinBlocks) + DefineInt("GS_LEVEL_ON", params.levelCap ? 1 : 0) +
					Define("GS_CODE_SCALE", GrainSplit::DepthScale(params.sourceBits)) +
					Define("GS_LEVEL_ZERO_FLOOR", GrainSplit::kLevelZeroEnergyFloor);
				if (t.cropped)
				{
					t.geo += DefineInt("GS_OX", ax0) + DefineInt("GS_OY", ay0) + "#define GS_O ivec2(GS_OX, GS_OY)\n";
					AddLattice(t);
				}
				const double s1 = params.sigmaFine * scale, sb = params.sigmaBase * scale, s6 = params.sigmaLow * scale;
				t.r1 = GaussRadius(s1);
				t.rb = GrainSplit::V3HalfRadius(sb);
				t.r6 = GrainSplit::V3HalfRadius(s6);
				t.w1 = WeightsGlsl("w1", "R1", t.r1, [&](int k) { return GaussWeight(k, s1); });
				t.wlow = WeightsGlsl("wb", "RB", t.rb, [&](int k) { return GrainSplit::V3HalfWeight(k, sb); }) +
					WeightsGlsl("w6", "R6", t.r6, [&](int k) { return GrainSplit::V3HalfWeight(k, s6); }) +
					DefineInt("RL", (std::max)(t.rb, t.r6));
				if (t.aniso)
				{
					const double s1x = params.sigmaFine * effScaleX, sbx = params.sigmaBase * effScaleX, s6x = params.sigmaLow * effScaleX;
					t.r1x = GaussRadius(s1x);
					t.rbx = GrainSplit::V3HalfRadius(sbx);
					t.r6x = GrainSplit::V3HalfRadius(s6x);
					t.w1X = WeightsGlsl("w1", "R1", t.r1x, [&](int k) { return GaussWeight(k, s1x); });
					t.w1Aniso = WeightsGlsl("w1x", "R1X", t.r1x, [&](int k) { return GaussWeight(k, s1x); }) +
						WeightsGlsl("w1y", "R1Y", t.r1, [&](int k) { return GaussWeight(k, s1); });
					t.wlowX = WeightsGlsl("wb", "RB", t.rbx, [&](int k) { return GrainSplit::V3HalfWeight(k, sbx); }) +
						WeightsGlsl("w6", "R6", t.r6x, [&](int k) { return GrainSplit::V3HalfWeight(k, s6x); }) +
						DefineInt("RL", (std::max)(t.rbx, t.r6x));
				}
				else
				{
					t.r1x = t.r1;
					t.rbx = t.rb;
					t.r6x = t.r6;
					t.w1X = t.w1;
					t.wlowX = t.wlow;
				}
				const std::string invCuNum = Num(1.0 / codeUnit);
				t.invCuDef = Define("GS_INV_CU", 1.0 / codeUnit);
				// GSP-05: IEEE-754 bit-mask NaN/Inf sanitization on fetched source texels before multiplying by 1 / codeUnit.
				t.yread = "float gs_y(int x, int y) { float v = texelFetch(src, ivec2(x, y), 0)." + std::string(kComp[component]) +
					"; return ((floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u ? 0.0 : v) * " + invCuNum + "; }\n";
				t.yreadPair = "vec2 gs_y2(int x, int y) { vec2 v = texelFetch(src, ivec2(x, y), 0).xy; "
					"return vec2((floatBitsToUint(v.x) & 0x7f800000u) == 0x7f800000u ? 0.0 : v.x, "
					"(floatBitsToUint(v.y) & 0x7f800000u) == 0x7f800000u ? 0.0 : v.y) * " + invCuNum + "; }\n";
				t.nminBody = SanitizeNminBody(NMIN_BODY);
				return t;
			}

			// REP-07: bounded thread-safe PassText cache so Step(0..6) and steady-state frames compute PassText once (~0 allocs/frame).
			std::shared_ptr<const PassText> CachedPassText(int w, int h, int B, int bw, int bh, int component,
				double codeUnit, double scale, const Params& params, const Options& options)
			{
				PassTextKey key;
				key.w = w; key.h = h; key.B = B; key.bw = bw; key.bh = bh; key.component = component;
				NormalizeActiveRect(w, h, options, key.ax0, key.ay0, key.ax1, key.ay1);
				key.levelBins = params.levelBins;
				key.levelPercentile = params.levelPercentile;
				key.levelMinBlocks = params.levelMinBlocks;
				key.sourceBits = params.sourceBits;
				key.codeUnitBits = DoubleBits(codeUnit);
				key.scaleBits = DoubleBits(scale);
				key.scaleXBits = DoubleBits(EffectiveScaleX(scale, options.scaleX));
				key.sFineBits = DoubleBits(params.sigmaFine);
				key.sBaseBits = DoubleBits(params.sigmaBase);
				key.sLowBits = DoubleBits(params.sigmaLow);
				key.isChroma = options.isChroma;
				key.levelCap = params.levelCap;

				struct CacheEntry
				{
					PassTextKey key;
					std::shared_ptr<const PassText> value;
				};
				struct PassTextCache
				{
					enum : size_t { kCap = 16 };
					std::mutex mutex;
					std::array<CacheEntry, kCap> entries;
					size_t count = 0;
					size_t nextEvict = 0;
				};
				static PassTextCache cache;
				{
					std::lock_guard<std::mutex> lock(cache.mutex);
					for (size_t i = 0; i < cache.count; ++i)
					{
						if (cache.entries[i].key == key)
							return cache.entries[i].value;
					}
				}
				std::shared_ptr<const PassText> built = std::make_shared<PassText>(
					MakePassText(w, h, B, bw, bh, component, codeUnit, scale, params, options));
				{
					std::lock_guard<std::mutex> lock(cache.mutex);
					for (size_t i = 0; i < cache.count; ++i)
					{
						if (cache.entries[i].key == key)
							return cache.entries[i].value;
					}
					const size_t slot = cache.count < PassTextCache::kCap ? cache.count++ : (cache.nextEvict++ % PassTextCache::kCap);
					cache.entries[slot].key = key;
					cache.entries[slot].value = built;
				}
				return built;
			}
		}

		bool Splitter::Step(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B, const Params& params,
			const Options& options, uint32_t step)
		{
			Device dev;
			dev.gpu = gpu;
			dev.maxShmem = gpu ? uint64_t(gpu->glsl.max_shmem_size) : 0u;
			return StepOn(dev, dispatch, plane, component, codeUnit, scale, B, params, options, step);
		}

		bool Splitter::StepOn(const Device& dev, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B,
			const Params& params, const Options& options, uint32_t step)
		{
			using namespace VpvGpu;
			if (step >= StepCount())
			{
				m_error = "grain split: step out of range";
				m_run = Run();
				return false;
			}
			if (step == 0)
			{
				m_run = Run();
				m_lastStatsPath = StatsPath::None;   // test/diagnostic engagement query, P6-GRAIN M-13
				if (!Begin(dev, dispatch, plane, component, codeUnit, B, params, options, scale))
					return false;
			}
			else if (!m_run.active || m_run.next != step)
			{
				m_error = "grain split: step out of order";
				m_run = Run();
				m_out = Frame();
				return false;
			}
			else if (dev.gpu != m_run.gpu || (dev.gpu != nullptr && m_ownerGpu != nullptr && dev.gpu != m_ownerGpu))
			{
				if (dev.gpu != nullptr && m_ownerGpu != nullptr && dev.gpu != m_ownerGpu)
					Release(nullptr);
				else
				{
					m_run = Run();
					m_out = Frame();
				}
				m_error = "grain split: GPU device changed mid-step";
				return false;
			}
			else if (!dispatch)
			{
				m_error = "grain split: invalid input";
				m_run = Run();
				m_out = Frame();
				return false;
			}
			else if (!ValidateInput(plane, component, codeUnit, scale, B, m_error) || !ValidateLaw(scale, params, m_error) ||
				!ValidateScaleX(options.scaleX, params, m_error) ||
				!CheckPassSharedMemory(dev.maxShmem, B, scale, params, m_error, options.scaleX))
			{
				m_run = Run();
				m_out = Frame();
				return false;
			}
			else
			{
				const BlockGrid stepGrid = BlockGridOf(plane->params.w, plane->params.h, B, StampRect(plane->params.w, plane->params.h, options));
				if (plane->params.w != m_run.w || plane->params.h != m_run.h || B != m_run.B ||
					stepGrid.bw != m_run.bw || stepGrid.bh != m_run.bh)
				{
					m_error = "grain split: plane dimensions or block grid changed mid-step";
					m_run = Run();
					m_out = Frame();
					return false;
				}
			}
			const Run r = m_run;
			const int w = r.w, h = r.h, bw = r.bw, bh = r.bh, hw = HalfOf(w), hh = HalfOf(h);
			const bool compact = r.compact;
			const std::shared_ptr<const PassText> txtPtr = CachedPassText(w, h, B, bw, bh, component, codeUnit, scale, params, options);
			const PassText& txt = *txtPtr;
			const int rl = (std::max)(txt.rb, txt.r6);
			const int rlx = (std::max)(txt.rbx, txt.r6x);
			auto fail = [&](const char* why) {
				m_error = why;
				m_run = Run();
				m_out = Frame();
				return false;
			};
			switch (step)
			{
			case 0:
			{
				const size_t shmem = sizeof(float) * size_t(kHalfTh) * size_t(kHalfTw + 2 * rlx);
				const bool useP1Half = (options.p1Half != nullptr && !txt.cropped && component == 0 &&
					options.p1Half->params.sampleable && options.p1Half->params.w == hw && options.p1Half->params.h == hh);
				if (useP1Half)
				{
					const pl_shader_desc d[2] = { Sampled("p1_half", options.p1Half), VpvGpu::Storage("tmp_out", r.tmp) };
					const std::string hdr = txt.geo + txt.wlowX + txt.invCuDef + HALF_HEADER;
					if (!Pass(dispatch, "VideoProcessor grain split: half (P1) + across", hdr, HALF_FROM_P1_BODY, d, 2, nullptr, 0,
						(hw + kHalfTw - 1) / kHalfTw, (hh + kHalfTh - 1) / kHalfTh, shmem, kHalfTw, kHalfTh, options.timer))
						return fail("grain split: half pass failed");
				}
				else
				{
					const pl_shader_desc d[2] = { Sampled("src", plane), VpvGpu::Storage("tmp_out", r.tmp) };
					const std::string halfBox = SanitizeHalfBoxGlsl(txt.cropped
						? VpUnit::HalfLuma::GlslComponentClamped("ivec2(GS_AX0, GS_AY0)", "ivec2(GS_AX1 - 1, GS_AY1 - 1)")
						: VpUnit::HalfLuma::GlslComponent());
					const std::string hdr = txt.geo + txt.wlowX + txt.invCuDef + DefineInt("GS_COMP", component) +
						halfBox + HALF_HEADER;
					if (!Pass(dispatch, "VideoProcessor grain split: half + across", hdr, HALF_BODY, d, 2, nullptr, 0,
						(hw + kHalfTw - 1) / kHalfTw, (hh + kHalfTh - 1) / kHalfTh, shmem, kHalfTw, kHalfTh, options.timer))
						return fail("grain split: half pass failed");
				}
				break;
			}
			case 1:
			{
				const pl_shader_desc d[2] = { Sampled("tmp", r.tmp), VpvGpu::Storage("low_out", r.low) };
				const size_t shmem = 2 * sizeof(float) * size_t(kDownTc) * size_t(kDownTr + 2 * rl);
				if (!Pass(dispatch, "VideoProcessor grain split: low bands down", txt.geo + txt.wlow + DOWN_HEADER, DOWN_BODY, d, 2, nullptr, 0,
					(hw + kDownTc - 1) / kDownTc, (hh + kDownTr - 1) / kDownTr, shmem, 16, 16, options.timer))
					return fail("grain split: low pass failed");
				break;
			}
			case 2:
			{
				const bool chunkedOnly = options.statsVariant == StatsVariant::ChunkedOnly;   // diagnostic/test A/B switch
				if (r.unit6)
				{
					// Unit-6 Single-G1: 1D horizontal G1H -> g1H (R32F), then 1D vertical G1V fused into STATS -> part_out + g1 (R32F).
					const size_t shmemG1H = sizeof(float) * size_t(kG1HTh) * size_t(kG1HTw + 2 * txt.r1x);
					const pl_shader_desc dh[2] = { Sampled("src", plane), VpvGpu::Storage("g1h_out", r.g1H) };
					const std::string hdrH = txt.geo + txt.w1X + txt.yread + G1H_HEADER;
					if (!Pass(dispatch, "VideoProcessor grain split: G1 horizontal", hdrH, G1H_BODY, dh, 2, nullptr, 0,
						(w + kG1HTw - 1) / kG1HTw, (h + kG1HTh - 1) / kG1HTh, shmemG1H, kG1HTw, kG1HTh, options.timer))
						return fail("grain split: G1 horizontal pass failed");

					const pl_shader_desc dv[5] = { Sampled("src", plane), Sampled("g1h", r.g1H), Sampled("low", r.low),
						VpvGpu::Storage("part_out", r.part), VpvGpu::Storage("g1_out", r.g1) };
					const int ap32 = 32 + 2 * txt.r1, la32 = 32 / 2 + 3;
					const size_t sbuf32 = (std::max)(size_t(ap32) * 32u, size_t(4096u));
					const size_t shmem32 = sizeof(float) * sbuf32 + 2u * sizeof(float) * size_t(la32) * la32;
					if (B == 32 && params.subBlocks == 4 && !chunkedOnly && uint64_t(shmem32) <= dev.maxShmem)
					{
						const std::string hdrV = txt.geo + txt.w1 + txt.yread + DefineInt("SBUF_N", static_cast<long long>(sbuf32)) +
							STATS32_G1V_HEADER + LOW_S_GLSL;
						if (!Pass(dispatch, "VideoProcessor grain split: grain level + G1V (32x32)", hdrV, txt.L(STATS32_G1V_BODY), dv, 5, nullptr, 0,
							bw, bh, shmem32, 16, 16, options.timer))
							return fail("grain split: grain level pass failed");
						m_lastStatsPath = StatsPath::Unit6Whole32;
					}
					else
					{
						const int ch = ChunkOf(B), nc = ChunksPerBlock(B), ap = ch + 2 * txt.r1, la = ch / 2 + 3;
						const std::string hdrV = txt.geo + txt.w1 + txt.yread + DefineInt("CH", ch) + DefineInt("GS_NC", nc) +
							DefineInt("GS_SUB", params.subBlocks) + DefineInt("GS_S", SpanOf(B, params.subBlocks)) + STATS_G1V_HEADER + LOW_S_GLSL;
						const size_t shmem = sizeof(float) * (size_t(ap) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch);
						if (!Pass(dispatch, "VideoProcessor grain split: grain level + G1V", hdrV, txt.L(STATS_G1V_BODY), dv, 5, nullptr, 0,
							bw * nc, bh * nc, shmem, 16, 16, options.timer))
							return fail("grain split: grain level pass failed");
						m_lastStatsPath = StatsPath::Unit6Chunked;
					}
					if (txt.cropped)
					{
						const pl_shader_desc db[2] = { Sampled("g1h", r.g1H), VpvGpu::Storage("g1_out", r.g1) };
						const std::string hdrBars = txt.geo + txt.w1;
						if (!Pass(dispatch, "VideoProcessor grain split: G1V bar fill", hdrBars, G1V_BARS_BODY, db, 2, nullptr, 0,
							(w + 15) / 16, (h + 15) / 16, 0, 16, 16, options.timer))
							return fail("grain split: G1V bar fill pass failed");
					}
				}
				else
				{
					const pl_shader_desc d[3] = { Sampled("src", plane), Sampled("low", r.low), VpvGpu::Storage("part_out", r.part) };
					const int ap32 = 32 + 2 * txt.r1, la32 = 32 / 2 + 3;
					// STATS32_BODY reuses s_y as two 1024-float reduction arrays (indices 0..2047): s_y is sized to hold both
					// the AP x AP apron and those arrays (P-GRAIN-FASTPATH; before, ap32 < 46 was refused as chunked).
					const size_t sy32 = (std::max)(size_t(ap32) * ap32, size_t(2048u));
					const size_t shmem32 = sizeof(float) * (sy32 + size_t(ap32) * 32u + 2u * size_t(la32) * la32 + 1024u);
					// P3-4K-SPEEDUP: 32x32 whole-block STATS fast path when B==32, SUB==4 and shmem fits (the lane pairing at 4K included).
					if (!txt.aniso && B == 32 && params.subBlocks == 4 && !chunkedOnly && uint64_t(shmem32) <= dev.maxShmem)
					{
						const std::string hdr = txt.geo + txt.w1 + txt.yread + DefineInt("SY_N", static_cast<long long>(sy32)) +
							STATS32_HEADER + LOW_S_GLSL;
						if (!Pass(dispatch, "VideoProcessor grain split: grain level (32x32)", hdr, txt.L(STATS32_BODY), d, 3, nullptr, 0, bw, bh,
							shmem32, 16, 16, options.timer))
							return fail("grain split: grain level pass failed");
						m_lastStatsPath = StatsPath::Whole32;
					}
					else if (txt.aniso)
					{
						const int ch = ChunkOf(B), nc = ChunksPerBlock(B), apX = ch + 2 * txt.r1x, apY = ch + 2 * txt.r1, la = ch / 2 + 3;
						const std::string hdr = txt.geo + txt.w1Aniso + txt.yread + DefineInt("CH", ch) + DefineInt("GS_NC", nc) +
							DefineInt("GS_SUB", params.subBlocks) + DefineInt("GS_S", SpanOf(B, params.subBlocks)) + STATS_ANISO_HEADER + LOW_S_GLSL;
						const size_t shmem = sizeof(float) * (size_t(apY) * apX + size_t(apY) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch);
						if (!Pass(dispatch, "VideoProcessor grain split: grain level", hdr, txt.L(STATS_ANISO_BODY), d, 3, nullptr, 0, bw * nc, bh * nc, shmem, 16, 16, options.timer))
							return fail("grain split: grain level pass failed");
						m_lastStatsPath = StatsPath::Chunked;
					}
					else
					{
						const int ch = ChunkOf(B), nc = ChunksPerBlock(B), ap = ch + 2 * txt.r1, la = ch / 2 + 3;
						const std::string hdr = txt.geo + txt.w1 + txt.yread + DefineInt("CH", ch) + DefineInt("GS_NC", nc) + DefineInt("GS_SUB", params.subBlocks) +
							DefineInt("GS_S", SpanOf(B, params.subBlocks)) + STATS_HEADER + LOW_S_GLSL;
						const size_t shmem = sizeof(float) * (size_t(ap) * ap + size_t(ap) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch);
						if (!Pass(dispatch, "VideoProcessor grain split: grain level", hdr, txt.L(STATS_BODY), d, 3, nullptr, 0, bw * nc, bh * nc, shmem, 16, 16, options.timer))
							return fail("grain split: grain level pass failed");
						m_lastStatsPath = StatsPath::Chunked;
					}
				}
				break;
			}
			case 3:
			{
				const std::string hdr = txt.geo + DefineInt("CH", ChunkOf(B)) + DefineInt("GS_SUB", params.subBlocks) + DefineInt("GS_S", SpanOf(B, params.subBlocks)) +
					DefineInt("NSUB", params.subBlocks * params.subBlocks) + DefineInt("GS_QUIET", params.quietSubBlocks) + Define("GS_CAL", params.grainCal);
				const pl_shader_desc d[2] = { Sampled("part", r.part), VpvGpu::Storage("quiet_out", r.quiet) };
				if (!Pass(dispatch, "VideoProcessor grain split: grain level reduce", hdr, txt.L(REDUCE_BODY), d, 2, nullptr, 0, (bw + 15) / 16, (bh + 15) / 16, 0, 16, 16,
					options.timer))
					return fail("grain split: grain level reduce pass failed");
				break;
			}
			case 4:
			{
				static constexpr size_t kD3d11MaxTgsmBytes = 32768u;
				static constexpr size_t kMaxSingleBins = kD3d11MaxTgsmBytes / (sizeof(uint32_t) * 161u);
				if (params.levelBins <= 0 || size_t(params.levelBins) > kMaxSingleBins)
					return fail("grain split: levelBins exceeds D3D11 32 KB shared-memory limit");
				const pl_shader_desc d[3] = { Sampled("quiet", r.quiet), Sampled("low", r.low), VpvGpu::Storage("level_out", r.level) };
				const size_t shmem = sizeof(uint32_t) * (size_t(params.levelBins) * 160u + size_t(params.levelBins));
				if (!Pass(dispatch, "VideoProcessor grain split: noise level function",
					txt.geo + LEVEL_SHMEM_HEADER + txt.L(LEVEL_LUMA_HEADER), LEVEL_BODY, d, 3, nullptr, 0, 1, 1, shmem, 16, 16,
					options.timer))
					return fail("grain split: noise level pass failed");
				break;
			}
			case 5:
			{
				const pl_shader_desc d[4] = { Sampled("quiet", r.quiet), Sampled("low", r.low), Sampled("level", r.level), VpvGpu::Storage("blocks_out", r.blocks) };
				if (!Pass(dispatch, "VideoProcessor grain split: neighbourhood minimum",
					txt.geo + DefineInt("GS_NG", params.neighbourhood) + txt.L(LEVEL_LUMA_HEADER), txt.nminBody.c_str(), d, 4,
					nullptr, 0, (bw + 15) / 16, (bh + 15) / 16, 0, 16, 16, options.timer))
					return fail("grain split: minimum pass failed");
				break;
			}
			default:
			{
				const double ds = GrainSplit::DepthScale(params.sourceBits);
				if (r.unit6)
				{
					// Unit-6 Single-G1: blur-free APPLY reading precomputed R32F g1_tex (32x32 when uncropped, 16x16 when cropped).
					const size_t shmem32 = sizeof(float) * (2u * size_t(34u * 34u) + 2u * size_t(18u * 18u));
					const size_t shmem16 = sizeof(float) * (2u * size_t(18u * 18u) + 2u * size_t(10u * 10u));
					const bool useApply32 = (!txt.cropped && uint64_t(shmem32) <= dev.maxShmem);
					const int tile = useApply32 ? 32 : kApplyTile;
					const size_t shmem = useApply32 ? shmem32 : shmem16;
					std::string hdr = txt.geo + txt.yread + Define("GS_KAPPA", params.kappa) + Define("GS_FLOOR", params.energyFloor * ds * ds) +
						(useApply32 ? APPLY32_NOG1_HEADER : APPLY16_NOG1_HEADER) + LOW_S_GLSL;
					const char* const applyBody = txt.L(useApply32 ? APPLY32_NOG1_BODY : APPLY16_NOG1_BODY);
					const int gx = (w + tile - 1) / tile, gy = (h + tile - 1) / tile;
					if (compact)
					{
						hdr = DefineInt("GS_COMPACT", 1) + Define("GS_CU", codeUnit) + hdr;
						const pl_shader_desc d[6] = { Sampled("src", plane), Sampled("g1_tex", r.g1), Sampled("low", r.low), Sampled("blocks", r.blocks),
							VpvGpu::Storage("split_a", r.outA), VpvGpu::Storage("split_b", r.outB) };
						if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (compact 32x32 no-G1)" : "VideoProcessor grain split: Wiener share (compact no-G1)",
							hdr, applyBody, d, 6, nullptr, 0, gx, gy, shmem, 16, 16, options.timer))
							return fail("grain split: Wiener pass failed");
						m_out.split = r.outA;
						m_out.splitB = r.outB;
					}
					else
					{
						const pl_shader_desc d[5] = { Sampled("src", plane), Sampled("g1_tex", r.g1), Sampled("low", r.low), Sampled("blocks", r.blocks),
							VpvGpu::Storage("split_out", r.outFull) };
						if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (32x32 no-G1)" : "VideoProcessor grain split: Wiener share (no-G1)",
							hdr, applyBody, d, 5, nullptr, 0, gx, gy, shmem, 16, 16, options.timer))
							return fail("grain split: Wiener pass failed");
						m_out.split = r.outFull;
						m_out.splitB = nullptr;
					}
				}
				else
				{
					const int aw32 = 34, aa32 = aw32 + 2 * txt.r1, la32 = 32 / 2 + 2;
					const size_t shmem32 = sizeof(float) * (size_t(aa32) * aa32 + size_t(aa32) * 32u + 2u * size_t(la32) * la32);
					// P3-4K-SPEEDUP: 32x32 APPLY fast path (4.18 ms 4K Compact; uncropped & isotropic for 100% parity).
					const bool useApply32 = (!txt.cropped && !txt.aniso && txt.r1 >= 2 && uint64_t(shmem32) <= dev.maxShmem);
					const int tile = useApply32 ? 32 : kApplyTile;
					const int aw = kApplyTile + 2, aaX = aw + 2 * txt.r1x, aaY = aw + 2 * txt.r1, la = kApplyTile / 2 + 2;
					const size_t shmem = useApply32 ? shmem32
						: sizeof(float) * (size_t(aaY) * aaX + size_t(aaY) * kApplyTile + 2u * size_t(la) * la + size_t(aw) * aw);
					std::string hdr = txt.geo + (txt.aniso ? txt.w1Aniso : txt.w1) + txt.yread +
						Define("GS_KAPPA", params.kappa) + Define("GS_FLOOR", params.energyFloor * ds * ds) +
						(txt.aniso ? APPLY_ANISO_HEADER : (useApply32 ? APPLY32_HEADER : APPLY_HEADER)) + LOW_S_GLSL;
					const char* const applyBody = txt.L(txt.aniso ? APPLY_ANISO_BODY : (useApply32 ? APPLY32_BODY : APPLY_BODY));
					const int gx = (w + tile - 1) / tile, gy = (h + tile - 1) / tile;
					if (compact)
					{
						hdr = DefineInt("GS_COMPACT", 1) + Define("GS_CU", codeUnit) + hdr;
						const pl_shader_desc d[5] = { Sampled("src", plane), Sampled("low", r.low), Sampled("blocks", r.blocks),
							VpvGpu::Storage("split_a", r.outA), VpvGpu::Storage("split_b", r.outB) };
						if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (compact 32x32)" : "VideoProcessor grain split: Wiener share (compact)",
							hdr, applyBody, d, 5, nullptr, 0, gx, gy, shmem, 16, 16, options.timer))
							return fail("grain split: Wiener pass failed");
						m_out.split = r.outA;
						m_out.splitB = r.outB;
					}
					else
					{
						const pl_shader_desc d[4] = { Sampled("src", plane), Sampled("low", r.low), Sampled("blocks", r.blocks),
							VpvGpu::Storage("split_out", r.outFull) };
						if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (32x32)" : "VideoProcessor grain split: Wiener share",
							hdr, applyBody, d, 4, nullptr, 0, gx, gy, shmem, 16, 16, options.timer))
							return fail("grain split: Wiener pass failed");
						m_out.split = r.outFull;
						m_out.splitB = nullptr;
					}
				}
				m_out.blocks = r.blocks;
				m_out.w = w; m_out.h = h; m_out.bw = bw; m_out.bh = bh; m_out.B = B; m_out.scale = scale;
				m_out.codeUnit = codeUnit; m_out.component = component;
				m_out.storage = r.storage;
				m_out.seq = options.seq;
				m_out.version = GrainSplit::kUnitVersion;
				m_out.active = StampRect(w, h, options);
				m_out.low = (options.keepLow || options.targets.low != nullptr) ? r.low : nullptr;
				break;
			}
			}
			m_run.next = step + 1;
			if (step + 1 == StepCount())
				m_run = Run();
			return true;
		}

		bool Splitter::Begin(const Device& dev, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, int B, const Params& params,
			const Options& options, double scale)
		{
			using namespace VpvGpu;
			const pl_gpu gpu = dev.gpu;   // null on the context entry: every texture is supplied, nothing is looked up or made here
			if (gpu && m_ownerGpu && m_ownerGpu != gpu)
				Release(nullptr);   // SCO-S-3: forget stale handles from a previous device without dereferencing it
			if (gpu)
				m_ownerGpu = gpu;
			m_error.clear();
			m_scratchShort = false;
			m_out = Frame();   // a failed Compute never leaves the previous frame's product looking valid
			if (!dispatch)
			{
				m_error = "grain split: invalid input";
				return false;
			}
			if (!ValidateInput(plane, component, codeUnit, scale, B, m_error))
				return false;
			const bool deviceFreeCompact = (options.storage == GrainSplit::Storage::Compact);
			if (!gpu && (options.arena || !options.scratch.All() || !options.targets.split ||
				!options.targets.blocks || (deviceFreeCompact ? !options.targets.splitB : (options.targets.splitB != nullptr))))
			{
				m_error = "grain split: invalid input (without a device every texture of the requested layout must be supplied by the caller)";
				return false;
			}
			if (!ValidateLaw(scale, params, m_error) || !ValidateScaleX(options.scaleX, params, m_error))
				return false;
			VPV_COMPUTE_ONCE_AT("U1", options.seq ? static_cast<int64_t>(options.seq) : ::ComputeOnce::CurrentSeq(),
				U1ComputeOnceVariant(plane, component, options.isChroma, false, B, scale, options.scaleX,
					StampRect(plane->params.w, plane->params.h, options), options.range, options.planeForm, options.splitLaw));
			// The passes' shared memory against the device limit (a visible refusal, never a silent fallback).
			if (!CheckPassSharedMemory(dev.maxShmem, B, scale, params, m_error, options.scaleX))
				return false;
			const StorageChoice choice = ChooseStorage(options.storage, plane->params.format, codeUnit);
			m_storageNote = choice.why;
			m_unit6Note.clear();
			const bool compact = choice.storage == GrainSplit::Storage::Compact;
			const Targets& tg = options.targets;
			if (choice.downgraded && tg.splitB)
			{
				m_error = "grain split: targets are for the compact layout but storage fell back to full (" + choice.why + ")";
				return false;
			}
			const int w = plane->params.w, h = plane->params.h;
			// B2: a crop's block grid is the rect's own (ceil(rw/B) x ceil(rh/B), anchored at the rect corner); the arena only plans
			// the plane's grid (ArenaRequests), so its part / quiet keep the plane's shapes and the passes use the corner of them.
			const BlockGrid grid = BlockGridOf(w, h, B, StampRect(w, h, options));
			const BlockGrid planeGrid = BlockGridOf(w, h, B, ActiveRect{});
			const int bw = grid.bw, bh = grid.bh, hw = HalfOf(w), hh = HalfOf(h);
			const pl_fmt f4 = gpu ? FloatFormat(gpu, 4) : nullptr, f2 = gpu ? FloatFormat(gpu, 2) : nullptr;
			pl_fmt fA = nullptr, fB = nullptr, fBlocks = f4;
			if (compact && gpu)   // device-free Compact supplies pre-allocated RG16F + RG16 targets via OwnerGpuContext
			{
				fA = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16F);
				fB = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
				if (!fA || !fB || !f4)
				{
					m_error = "grain split: no compact storage formats (rg16f, rg16, rgba32f)";
					return false;
				}
			}
			if (gpu && (!f4 || !f2))
			{
				m_error = "grain split: no rgba32f / rg32f storage texture";
				return false;
			}
			// A supplied texture fits: its size, sampleable + storable, and its format: the device's (with a device) or, device-free,
			// the ledger format of the context's shapes (ContextShapesOf: rg32f for the half planes, rgba32f for the rest).
			const auto formatIs = [&](pl_tex t, pl_fmt fmt, VpSkeleton::TexFormat expected) {
				if (gpu)
					return t->params.format == fmt;
				// FormatOf writes `got` whenever it returns true; the initial value is never compared. R32F is never an
				// `expected` here (only rg32f / rgba32f are), so even an unwritten `got` could not match.
				VpSkeleton::TexFormat got = VpSkeleton::TexFormat::R32F;
				return VpSkeleton::PlTexBackend::FormatOf(t->params.format, &got) && got == expected;
			};
			const VpSkeleton::TexFormat t2x = VpSkeleton::TexFormat::RG32F, t4x = VpSkeleton::TexFormat::RGBA32F;
			const VpSkeleton::TexFormat tAx = VpSkeleton::TexFormat::RG16F, tBx = VpSkeleton::TexFormat::RG16;
			auto usable = [&](pl_tex t, int tw, int th, pl_fmt fmt, VpSkeleton::TexFormat expected) {
				return t && t->params.w == tw && t->params.h == th && formatIs(t, fmt, expected) && t->params.sampleable && t->params.storable;
			};
			if ((tg.split && !usable(tg.split, w, h, compact ? fA : f4, compact ? tAx : t4x)) || (tg.blocks && !usable(tg.blocks, bw, bh, fBlocks, t4x)) ||
				(compact && tg.splitB && !usable(tg.splitB, w, h, fB, tBx)) || (tg.low && !usable(tg.low, hw, hh, f2, t2x)))
			{
				m_error = "grain split: unusable target texture";
				return false;
			}

			// Intermediates (half-resolution tmp + low, block-grid quiet): from the arena (scope closed on every exit), else private.
			pl_tex tmp = nullptr, low = nullptr, part = nullptr, quiet = nullptr, levelTex = nullptr;
			pl_tex g1H = nullptr, g1 = nullptr;
			bool unit6 = false;
			auto freeUnit6 = [&]() {
				if (gpu)
				{
					if (m_g1H) pl_tex_destroy(gpu, &m_g1H);
					if (m_g1) pl_tex_destroy(gpu, &m_g1);
				}
				m_g1H = nullptr;
				m_g1 = nullptr;
				m_unit6ScratchBytes = 0;
				m_lastStatsPath = StatsPath::None;
			};
			int pw = 0, ph = 0;
			PartialSize(bw, bh, B, params.subBlocks, &pw, &ph);
			const Scratch& sc = options.scratch;
			if (sc.Any() && (!sc.All() || options.arena || tg.low != nullptr))
			{
				m_error = "grain split: caller intermediates are all five or none, and never with an arena or targets.low";
				return false;
			}
			if (sc.All())
			{
				freeUnit6();
				if (options.unit6SingleG1)
					m_unit6Note = "caller intermediates supplied";
				// The caller's intermediates (the context entry's: made through a fill's GPU context). Nothing private is made.
				if (!usable(sc.tmp, hw, hh, f2, t2x) || !usable(sc.low, hw, hh, f2, t2x) || !usable(sc.part, pw, ph, f4, t4x) ||
					!usable(sc.quiet, bw, bh, f4, t4x) || !usable(sc.level, params.levelBins, 1, f4, t4x))
				{
					m_error = "grain split: unusable intermediate texture";
					return false;
				}
				tmp = sc.tmp;
				low = sc.low;
				part = sc.part;
				quiet = sc.quiet;
			}
			else if (options.arena)
			{
				// The private temporaries of the non-arena path are not used any more: free them.
				for (pl_tex* t : { &m_tmp, &m_low, &m_part, &m_quiet })
					if (*t) pl_tex_destroy(gpu, t);
				freeUnit6();
				if (options.unit6SingleG1)
					m_unit6Note = "arena path";
				VpSkeleton::TexFormat t2 = VpSkeleton::TexFormat::RG32F, t4 = VpSkeleton::TexFormat::RGBA32F;
				if (!VpSkeleton::PlTexBackend::FormatOf(f2, &t2) || !VpSkeleton::PlTexBackend::FormatOf(f4, &t4))
				{
					m_error = "grain split: rg32f / rgba32f is not an arena format";
					return false;
				}
				VpSkeleton::TexShape half, pshape, qshape;
				int apw = 0, aph = 0;
				PartialSize(planeGrid.bw, planeGrid.bh, B, params.subBlocks, &apw, &aph);
				pshape.w = static_cast<uint32_t>(apw);
				pshape.h = static_cast<uint32_t>(aph);
				pshape.fmt = t4;
				half.w = static_cast<uint32_t>(hw);
				half.h = static_cast<uint32_t>(hh);
				half.fmt = t2;
				qshape.w = static_cast<uint32_t>(planeGrid.bw);
				qshape.h = static_cast<uint32_t>(planeGrid.bh);
				qshape.fmt = t4;
				tmp = options.arena->Acquire(kArenaOwner, half);
				low = tg.low ? tg.low : options.arena->Acquire(kArenaOwner, half);
				part = options.arena->Acquire(kArenaOwner, pshape);
				quiet = options.arena->Acquire(kArenaOwner, qshape);
				if (!tmp || !low || !part || !quiet)
				{
					m_scratchShort = true;
					m_error = std::string("scratch memory short (grain split): ") + (!tmp ? "tmp " : "") + (!low ? "low " : "") + (!part ? "part " : "") +
						(!quiet ? "quiet " : "") + "unavailable";
					return false;
				}
			}
			else
			{
				if (!Ensure(gpu, m_tmp, hw, hh, f2) || (!tg.low && !Ensure(gpu, m_low, hw, hh, f2)) || !Ensure(gpu, m_part, pw, ph, f4) || !Ensure(gpu, m_quiet, bw, bh, f4))
				{
					m_error = "grain split: no rg32f / rgba32f storage texture";
					return false;
				}
				tmp = m_tmp;
				low = tg.low ? tg.low : m_low;
				part = m_part;
				quiet = m_quiet;
				// Unit-6 Single-G1 (Option A, opt-in): allocate private R32F g1H + g1 when enabled and format + shared memory fit;
				// immediately release any stale Unit-6 scratch textures when disabled or on partial allocation failure.
				const int r1 = GaussRadius(params.sigmaFine * scale);
				const int r1x = GaussRadius(params.sigmaFine * EffectiveScaleX(scale, options.scaleX));
				const int ch = ChunkOf(B), ap = ch + 2 * r1, la = ch / 2 + 3;
				const int ap32 = 32 + 2 * r1, la32 = 32 / 2 + 3;
				const size_t shmemG1H = sizeof(float) * size_t(kG1HTh) * size_t(kG1HTw + 2 * r1x);
				const size_t sbuf32 = (std::max)(size_t(ap32) * 32u, size_t(4096u));
				const size_t shmemStats32V = sizeof(float) * sbuf32 + 2u * sizeof(float) * size_t(la32) * la32;
				const size_t shmemStatsV = sizeof(float) * (size_t(ap) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch);
				const size_t shmemApply16NoG1 = sizeof(float) * (2u * size_t(18u * 18u) + 2u * size_t(10u * 10u));
				const bool statsVOk = (B == 32 && params.subBlocks == 4 && uint64_t(shmemStats32V) <= dev.maxShmem)
					|| (uint64_t(shmemStatsV) <= dev.maxShmem);
				const pl_fmt f1 = FloatFormat(gpu, 1);
				if (options.unit6SingleG1 && f1 != nullptr
					&& uint64_t(shmemG1H) <= dev.maxShmem && statsVOk && uint64_t(shmemApply16NoG1) <= dev.maxShmem)
				{
					if (!Ensure(gpu, m_g1H, w, h, f1) || !Ensure(gpu, m_g1, w, h, f1))
					{
						freeUnit6();
						m_error = "grain split: no r32f single-G1 scratch texture";
						return false;
					}
					g1H = m_g1H;
					g1 = m_g1;
					m_unit6ScratchBytes = 2u * static_cast<size_t>(w) * static_cast<size_t>(h) *
						(f1->texel_size ? static_cast<size_t>(f1->texel_size) : size_t(4u));
					unit6 = true;
				}
				else
				{
					freeUnit6();
					if (options.unit6SingleG1)
					{
						// The largest of the Unit-6 demands that failed (numbers from the gates above, never literals).
						size_t need = 0;
						if (uint64_t(shmemG1H) > dev.maxShmem) need = (std::max)(need, shmemG1H);
						if (!statsVOk) need = (std::max)(need, (std::min)(shmemStats32V, shmemStatsV));
						if (uint64_t(shmemApply16NoG1) > dev.maxShmem) need = (std::max)(need, shmemApply16NoG1);
						m_unit6Note = f1 == nullptr ? std::string("no r32f format")
							: "shared memory: needs " + std::to_string(need) + " B, device offers " + std::to_string(dev.maxShmem) + " B";
					}
				}
			}
			if (sc.All())
				levelTex = sc.level;
			else
			{
				if (!Ensure(gpu, m_level, params.levelBins, 1, f4))
				{
					m_error = "grain split: no rgba32f noise level table";
					return false;
				}
				levelTex = m_level;
			}
			// Outputs: the caller's targets, else the Splitter's own.
			pl_tex outA = nullptr, outB = nullptr, outFull = nullptr, blocksTex = tg.blocks;
			if (compact)
			{
				outA = tg.split;
				outB = tg.splitB;
				if ((!outA && !Ensure(gpu, m_outA, w, h, fA)) || (!outB && !Ensure(gpu, m_outB, w, h, fB)))
				{
					m_error = "grain split: no compact output textures";
					return false;
				}
				if (!outA) outA = m_outA;
				if (!outB) outB = m_outB;
			}
			else
			{
				outFull = tg.split;
				if (!outFull && !Ensure(gpu, m_outFull, w, h, f4))
				{
					m_error = "grain split: no rgba32f storage texture";
					return false;
				}
				if (!outFull) outFull = m_outFull;
			}
			if (!blocksTex)
			{
				if (!Ensure(gpu, m_blocks, bw, bh, fBlocks))
				{
					m_error = "grain split: no rgba32f storage texture";
					return false;
				}
				blocksTex = m_blocks;
			}
			m_run.active = true;
			m_run.next = 0;
			m_run.compact = compact;
			m_run.unit6 = unit6;
			m_run.storage = choice.storage;
			m_run.gpu = gpu;
			m_run.w = w; m_run.h = h; m_run.B = B; m_run.bw = bw; m_run.bh = bh;
			m_run.tmp = tmp; m_run.low = low; m_run.part = part; m_run.quiet = quiet; m_run.level = levelTex; m_run.blocks = blocksTex;
			m_run.outFull = outFull; m_run.outA = outA; m_run.outB = outB;
			m_run.g1H = g1H; m_run.g1 = g1;
			return true;
		}

		bool Splitter::RunPairOn(const Device& dev, pl_dispatch dispatch, pl_tex uvPlane, double codeUnit, double scale, int B,
			const Params& params, const Options& options, bool compact, GrainSplit::Storage storage,
			pl_tex tmp, pl_tex low, pl_tex part0, pl_tex part1, pl_tex quiet0, pl_tex quiet1, pl_tex level0, pl_tex level1,
			pl_tex blocks0, pl_tex blocks1, pl_tex out0A, pl_tex out0B, pl_tex out1A, pl_tex out1B, Frame& outCb, Frame& outCr)
		{
			using namespace VpvGpu;
			(void)dev;
			const int w = uvPlane->params.w, h = uvPlane->params.h;
			const BlockGrid grid = BlockGridOf(w, h, B, StampRect(w, h, options));   // B2: a crop's grid is the rect's own
			const int bw = grid.bw, bh = grid.bh, hw = HalfOf(w), hh = HalfOf(h);
			const std::shared_ptr<const PassText> txtPtr = CachedPassText(w, h, B, bw, bh, 0, codeUnit, scale, params, options);
			const PassText& txt = *txtPtr;
			const int rl = (std::max)(txt.rb, txt.r6);
			const int rlx = (std::max)(txt.rbx, txt.r6x);
			auto fail = [&](const char* why) {
				m_error = why;
				outCb = Frame();
				outCr = Frame();
				return false;
			};
			// 0. HALF_PAIR: 2x2 box + base/low across on packed vec2 CbCr.
			{
				const pl_shader_desc d[2] = { Sampled("src", uvPlane), VpvGpu::Storage("tmp_out", tmp) };
				const size_t shmem = 2u * sizeof(float) * size_t(kHalfTh) * size_t(kHalfTw + 2 * rlx);
				const std::string hdr = txt.geo + txt.wlowX + txt.invCuDef + (txt.cropped ? "#define GS_CROPPED 1\n" : "") +
					VpUnit::HalfLuma::GlslMean4() + HALF_PAIR_HEADER;
				if (!Pass(dispatch, "VideoProcessor grain split pair: half + across", hdr, HALF_PAIR_BODY, d, 2, nullptr, 0,
					(hw + kHalfTw - 1) / kHalfTw, (hh + kHalfTh - 1) / kHalfTh, shmem, kHalfTw, kHalfTh, options.timer))
					return fail("grain split pair: half pass failed");
			}
			// 1. DOWN_PAIR: base/low down on packed vec4 (TC=16, TR=32 -> <= 19 KB at 4K, <= 29.7 KB at 8K).
			{
				const pl_shader_desc d[2] = { Sampled("tmp", tmp), VpvGpu::Storage("low_out", low) };
				const size_t shmem = 4u * sizeof(float) * size_t(kDownTc) * size_t(kDownPairTr + 2 * rl);
				if (!Pass(dispatch, "VideoProcessor grain split pair: low bands down", txt.geo + txt.wlow + DOWN_PAIR_HEADER, DOWN_PAIR_BODY,
					d, 2, nullptr, 0, (hw + kDownTc - 1) / kDownTc, (hh + kDownPairTr - 1) / kDownPairTr, shmem, 16, 16, options.timer))
					return fail("grain split pair: low pass failed");
			}
			// 2. STATS_PAIR: chunk sub-block energies for both Cb and Cr.
			{
				const int ch = ChunkOf(B), nc = ChunksPerBlock(B), apX = ch + 2 * txt.r1x, apY = ch + 2 * txt.r1, la = ch / 2 + 3;
				const std::string hdr = txt.geo + (txt.aniso ? txt.w1Aniso : txt.w1) + txt.yreadPair + DefineInt("CH", ch) + DefineInt("GS_NC", nc) +
					DefineInt("GS_SUB", params.subBlocks) + DefineInt("GS_S", SpanOf(B, params.subBlocks)) +
					(txt.aniso ? STATS_PAIR_ANISO_HEADER : STATS_PAIR_HEADER) + LOW_S_PAIR_GLSL;
				const size_t shmem = sizeof(float) * (2u * size_t(apY) * apX + 2u * size_t(apY) * ch + 4u * size_t(la) * la + 8u * size_t(ch) * ch);
				const pl_shader_desc d[4] = { Sampled("src", uvPlane), Sampled("low", low),
					VpvGpu::Storage("part_out0", part0), VpvGpu::Storage("part_out1", part1) };
				if (!Pass(dispatch, "VideoProcessor grain split pair: grain level", hdr,
					txt.L(txt.aniso ? STATS_PAIR_ANISO_BODY : STATS_PAIR_BODY), d, 4, nullptr, 0,
					bw * nc, bh * nc, shmem, 16, 16, options.timer))
					return fail("grain split pair: grain level pass failed");
			}
			// 3. REDUCE_PAIR: quiet sub-blocks + block means for both Cb and Cr.
			{
				const std::string hdr = txt.geo + DefineInt("CH", ChunkOf(B)) + DefineInt("GS_SUB", params.subBlocks) +
					DefineInt("GS_S", SpanOf(B, params.subBlocks)) + DefineInt("NSUB", params.subBlocks * params.subBlocks) +
					DefineInt("GS_QUIET", params.quietSubBlocks) + Define("GS_CAL", params.grainCal) + txt.L(REDUCE_PAIR_HEADER);
				const pl_shader_desc d[4] = { Sampled("part0", part0), Sampled("part1", part1),
					VpvGpu::Storage("quiet_out0", quiet0), VpvGpu::Storage("quiet_out1", quiet1) };
				if (!Pass(dispatch, "VideoProcessor grain split pair: grain level reduce", hdr, REDUCE_PAIR_BODY, d, 4, nullptr, 0,
					(bw + 15) / 16, (bh + 15) / 16, 0, 16, 16, options.timer))
					return fail("grain split pair: grain level reduce pass failed");
			}
			// 4. LEVEL_PAIR: 10th-percentile NLF histograms for both Cb and Cr (with neutral-chroma bin guard).
			{
				static constexpr size_t kD3d11MaxTgsmBytes = 32768u;
				static constexpr size_t kMaxPairBins = kD3d11MaxTgsmBytes / (2u * sizeof(uint32_t) * 161u);
				if (params.levelBins <= 0 || size_t(params.levelBins) > kMaxPairBins)
					return fail("grain split pair: levelBins exceeds D3D11 32 KB shared-memory limit");
				const pl_shader_desc d[5] = { Sampled("quiet0", quiet0), Sampled("quiet1", quiet1), Sampled("low", low),
					VpvGpu::Storage("level_out0", level0), VpvGpu::Storage("level_out1", level1) };
				const size_t shmem = 2u * sizeof(uint32_t) * (size_t(params.levelBins) * 160u + size_t(params.levelBins));
				if (!Pass(dispatch, "VideoProcessor grain split pair: noise level function",
					txt.geo + LEVEL_PAIR_SHMEM_HEADER + txt.L(LEVEL_PAIR_LUMA_HEADER), LEVEL_PAIR_BODY, d, 5, nullptr, 0, 1, 1, shmem, 16, 16, options.timer))
					return fail("grain split pair: noise level pass failed");
			}
			// 5. NMIN_PAIR: neighbourhood minimum + NLF cap for both Cb and Cr.
			{
				const pl_shader_desc d[7] = { Sampled("quiet0", quiet0), Sampled("quiet1", quiet1), Sampled("low", low),
					Sampled("level0", level0), Sampled("level1", level1),
					VpvGpu::Storage("blocks_out0", blocks0), VpvGpu::Storage("blocks_out1", blocks1) };
				if (!Pass(dispatch, "VideoProcessor grain split pair: neighbourhood minimum",
					txt.geo + DefineInt("GS_NG", params.neighbourhood) + txt.L(LEVEL_PAIR_LUMA_HEADER) + NMIN_PAIR_HEADER, NMIN_PAIR_BODY,
					d, 7, nullptr, 0, (bw + 15) / 16, (bh + 15) / 16, 0, 16, 16, options.timer))
					return fail("grain split pair: minimum pass failed");
			}
			// 6. APPLY_PAIR: Wiener share + split outputs for both Cb and Cr.
			{
				const int aw = kApplyTile + 2, aaX = aw + 2 * txt.r1x, aaY = aw + 2 * txt.r1, la = kApplyTile / 2 + 2;
				const size_t shmem = sizeof(float) * (2u * size_t(aaY) * aaX + 2u * size_t(aaY) * kApplyTile + 4u * size_t(la) * la + 2u * size_t(aw) * aw);
				const double ds = GrainSplit::DepthScale(params.sourceBits);
				std::string hdr = txt.geo + (txt.aniso ? txt.w1Aniso : txt.w1) + txt.yreadPair + Define("GS_KAPPA", params.kappa) +
					Define("GS_FLOOR", params.energyFloor * ds * ds) +
					(txt.aniso ? APPLY_PAIR_ANISO_HEADER : APPLY_PAIR_HEADER) + LOW_S_PAIR_GLSL;
				const char* const applyBody = txt.L(txt.aniso ? APPLY_PAIR_ANISO_BODY : APPLY_PAIR_BODY);
				const int gx = (w + kApplyTile - 1) / kApplyTile, gy = (h + kApplyTile - 1) / kApplyTile;
				if (compact)
				{
					hdr = DefineInt("GS_COMPACT", 1) + Define("GS_CU", codeUnit) + hdr;
					const pl_shader_desc d[8] = { Sampled("src", uvPlane), Sampled("low", low),
						Sampled("blocks0", blocks0), Sampled("blocks1", blocks1),
						VpvGpu::Storage("split_a0", out0A), VpvGpu::Storage("split_b0", out0B),
						VpvGpu::Storage("split_a1", out1A), VpvGpu::Storage("split_b1", out1B) };
					if (!Pass(dispatch, "VideoProcessor grain split pair: Wiener share (compact)", hdr, applyBody, d, 8, nullptr, 0,
						gx, gy, shmem, 16, 16, options.timer))
						return fail("grain split pair: Wiener pass failed");
				}
				else
				{
					const pl_shader_desc d[6] = { Sampled("src", uvPlane), Sampled("low", low),
						Sampled("blocks0", blocks0), Sampled("blocks1", blocks1),
						VpvGpu::Storage("split_out0", out0A), VpvGpu::Storage("split_out1", out1A) };
					if (!Pass(dispatch, "VideoProcessor grain split pair: Wiener share", hdr, applyBody, d, 6, nullptr, 0,
						gx, gy, shmem, 16, 16, options.timer))
						return fail("grain split pair: Wiener pass failed");
				}
			}
			auto stamp = [&](Frame& f, pl_tex sp, pl_tex spB, pl_tex blk, int comp) {
				f = Frame();
				f.split = sp;
				f.splitB = compact ? spB : nullptr;
				f.blocks = blk;
				f.w = w; f.h = h; f.bw = bw; f.bh = bh; f.B = B; f.scale = scale;
				f.codeUnit = codeUnit; f.component = comp;
				f.storage = storage;
				f.seq = options.seq;
				f.version = GrainSplit::kUnitVersion;
				f.active = StampRect(w, h, options);
				f.low = nullptr;
			};
			stamp(outCb, out0A, out0B, blocks0, 0);
			stamp(outCr, out1A, out1B, blocks1, 1);
			return true;
		}

		bool Splitter::ComputePair(pl_gpu gpu, pl_dispatch dispatch, pl_tex uvPlane, double codeUnit, double scale, int B,
			const Params& params, const Options& options, Frame& outCb, Frame& outCr)
		{
			using namespace VpvGpu;
			outCb = Frame();
			outCr = Frame();
			m_run = Run();
			m_out = Frame();
			m_error.clear();
			m_scratchShort = false;
			if (!gpu || !dispatch || !uvPlane || !uvPlane->params.format || uvPlane->params.format->num_components < 2)
			{
				m_error = "grain split pair: invalid input (requires 2-component CbCr plane)";
				return false;
			}
			if (m_ownerGpu && m_ownerGpu != gpu)
				Release(nullptr);   // SCO-S-3: forget stale handles from a previous device without dereferencing it
			m_ownerGpu = gpu;
			if (!ValidateInput(uvPlane, 0, codeUnit, scale, B, m_error) || !ValidateLaw(scale, params, m_error) ||
				!ValidateScaleX(options.scaleX, params, m_error))
				return false;
			if (options.scratch.Any())
			{
				m_error = "grain split pair: caller scratch not supported on ComputePair";
				return false;
			}
			if (options.keepLow || options.targets.low != nullptr)
			{
				m_error = "grain split pair: keepLow / targets.low not supported on ComputePair";
				return false;
			}
			const uint64_t maxShmem = uint64_t(gpu->glsl.max_shmem_size);
			const StorageChoice choice = ChooseStorage(options.storage, uvPlane->params.format, codeUnit);
			m_storageNote = choice.why;
			const bool compact = choice.storage == GrainSplit::Storage::Compact;
			const int w = uvPlane->params.w, h = uvPlane->params.h;
			const BlockGrid grid = BlockGridOf(w, h, B, StampRect(w, h, options));   // B2: a crop's grid is the rect's own
			const int bw = grid.bw, bh = grid.bh, hw = HalfOf(w), hh = HalfOf(h);
			const pl_fmt f4 = FloatFormat(gpu, 4);
			if (!f4)
			{
				m_error = "grain split pair: no rgba32f storage texture";
				return false;
			}
			// Fall back cleanly to 2 scalar splits for Compact storage, arena-backed runs, or when packed shmem exceeds maxShmem.
			if (compact || options.arena != nullptr || !CheckPassPairSharedMemory(maxShmem, B, scale, params, options.scaleX))
			{
				if (!CheckPassSharedMemory(maxShmem, B, scale, params, m_error, options.scaleX))
					return false;
				Options oCb = options;
				oCb.targets = Targets();
				if (!Compute(gpu, dispatch, uvPlane, 0, codeUnit, scale, B, params, oCb))
					return false;
				outCb = m_out;
				const bool cbCompact = (outCb.storage == GrainSplit::Storage::Compact && outCb.splitB != nullptr);
				if (!Ensure(gpu, m_blocksCr, bw, bh, f4) ||
					(cbCompact ? (!Ensure(gpu, m_outACr, w, h, outCb.split->params.format) || !Ensure(gpu, m_outBCr, w, h, outCb.splitB->params.format))
						: !Ensure(gpu, m_outFullCr, w, h, f4)))
				{
					outCb = Frame();
					m_error = "grain split pair: no output textures for scalar fallback";
					return false;
				}
				Options oCr = options;
				oCr.targets = Targets();
				oCr.targets.blocks = m_blocksCr;
				if (cbCompact)
				{
					oCr.targets.split = m_outACr;
					oCr.targets.splitB = m_outBCr;
				}
				else
					oCr.targets.split = m_outFullCr;
				if (!Compute(gpu, dispatch, uvPlane, 1, codeUnit, scale, B, params, oCr))
				{
					outCb = Frame();
					return false;
				}
				outCr = m_out;
				return true;
			}
			VPV_COMPUTE_ONCE_AT("U1", options.seq ? static_cast<int64_t>(options.seq) : ::ComputeOnce::CurrentSeq(),
				U1ComputeOnceVariant(uvPlane, 0, true, true, B, scale, options.scaleX, StampRect(w, h, options),
					options.range, options.planeForm, options.splitLaw));
			int pw = 0, ph = 0;
			PartialSize(bw, bh, B, params.subBlocks, &pw, &ph);
			if (!Ensure(gpu, m_tmpPair, hw, hh, f4) || !Ensure(gpu, m_lowPair, hw, hh, f4) ||
				!Ensure(gpu, m_part, pw, ph, f4) || !Ensure(gpu, m_partCr, pw, ph, f4) ||
				!Ensure(gpu, m_quiet, bw, bh, f4) || !Ensure(gpu, m_quietCr, bw, bh, f4) ||
				!Ensure(gpu, m_level, params.levelBins, 1, f4) || !Ensure(gpu, m_levelCr, params.levelBins, 1, f4) ||
				!Ensure(gpu, m_blocks, bw, bh, f4) || !Ensure(gpu, m_blocksCr, bw, bh, f4) ||
				!Ensure(gpu, m_outFull, w, h, f4) || !Ensure(gpu, m_outFullCr, w, h, f4))
			{
				m_error = "grain split pair: no rgba32f storage textures";
				return false;
			}
			Device dev;
			dev.gpu = gpu;
			dev.maxShmem = maxShmem;
			return RunPairOn(dev, dispatch, uvPlane, codeUnit, scale, B, params, options, false, choice.storage,
				m_tmpPair, m_lowPair, m_part, m_partCr, m_quiet, m_quietCr, m_level, m_levelCr,
				m_blocks, m_blocksCr, m_outFull, nullptr, m_outFullCr, nullptr, outCb, outCr);
		}

		bool Splitter::ComputePair(VpSkeleton::OwnerGpuContext& ctx, pl_tex uvPlane, double codeUnit, double scale, int B,
			const Params& params, uint64_t seq, ContextHold& hold, Frame& outCb, Frame& outCr,
			int activeX0, int activeY0, int activeX1, int activeY1,
			uint8_t range, uint8_t planeForm, uint8_t splitLaw)
		{
			hold = ContextHold();
			outCb = Frame();
			outCr = Frame();
			m_run = Run();
			m_out = Frame();
			m_error.clear();
			m_scratchShort = false;
			if (ctx.Dispatch() == nullptr)
			{
				m_error = "grain split pair: no GPU context (used after its fill returned, or no skeleton GPU device)";
				return false;
			}
			if (ctx.MaxSharedMemory() == 0)
			{
				m_error = "grain split pair: the GPU context does not report the device's compute shared memory";
				return false;
			}
			if (!uvPlane || !uvPlane->params.format || uvPlane->params.format->num_components < 2)
			{
				m_error = "grain split pair: invalid input (requires 2-component CbCr plane)";
				return false;
			}
			if (!ValidateInput(uvPlane, 0, codeUnit, scale, B, m_error) || !ValidateLaw(scale, params, m_error))
				return false;
			// Fallback to 2 scalar context splits (identical peak reserve == 2 * ContextShapesOf) when maxShmem is below packed pair need.
			if (!CheckPassPairSharedMemory(ctx.MaxSharedMemory(), B, scale, params))
			{
				if (!CheckPassSharedMemory(ctx.MaxSharedMemory(), B, scale, params, m_error))
					return false;
				ContextHold holdCb, holdCr;
				if (!Compute(ctx, uvPlane, 0, codeUnit, scale, B, params, seq, holdCb, activeX0, activeY0, activeX1, activeY1, true,
					GrainSplit::Storage::Full, range, planeForm, splitLaw))
					return false;
				outCb = m_out;
				if (!Compute(ctx, uvPlane, 1, codeUnit, scale, B, params, seq, holdCr, activeX0, activeY0, activeX1, activeY1, true,
					GrainSplit::Storage::Full, range, planeForm, splitLaw))
				{
					outCb = Frame();
					return false;
				}
				outCr = m_out;
				hold.keep = std::move(holdCb.keep);
				hold.keep.insert(hold.keep.end(), holdCr.keep.begin(), holdCr.keep.end());
				hold.bytes = holdCb.bytes + holdCr.bytes;
				return true;
			}
			Options rectOpt;
			rectOpt.activeX0 = activeX0;
			rectOpt.activeY0 = activeY0;
			rectOpt.activeX1 = activeX1;
			rectOpt.activeY1 = activeY1;
			const ContextShapesPair shapes = ContextShapesOfPair(uvPlane->params.w, uvPlane->params.h, B, params,
				VpSkeleton::TexFormat::RG32F, VpSkeleton::TexFormat::RGBA32F, StampRect(uvPlane->params.w, uvPlane->params.h, rectOpt));
			if (!shapes.Valid())
			{
				m_error = "grain split pair: invalid input";
				return false;
			}
			VPV_COMPUTE_ONCE_AT("U1", seq ? static_cast<int64_t>(seq) : ::ComputeOnce::CurrentSeq(),
				U1ComputeOnceVariant(uvPlane, 0, true, true, B, scale, 0.0, StampRect(uvPlane->params.w, uvPlane->params.h, rectOpt),
					range, planeForm, splitLaw));
			pl_tex tmp = nullptr, low = nullptr, part0 = nullptr, part1 = nullptr, quiet0 = nullptr, quiet1 = nullptr;
			pl_tex level0 = nullptr, level1 = nullptr, split0 = nullptr, blocks0 = nullptr, split1 = nullptr, blocks1 = nullptr;
			struct Want
			{
				const VpSkeleton::TexShape* shape;
				pl_tex* tex;
				const char* name;
			};
			const Want want[12] = {
				{ &shapes.tmp, &tmp, "tmp" }, { &shapes.low, &low, "low" },
				{ &shapes.partCb, &part0, "part(Cb)" }, { &shapes.partCr, &part1, "part(Cr)" },
				{ &shapes.quietCb, &quiet0, "quiet(Cb)" }, { &shapes.quietCr, &quiet1, "quiet(Cr)" },
				{ &shapes.levelCb, &level0, "level(Cb)" }, { &shapes.levelCr, &level1, "level(Cr)" },
				{ &shapes.splitCb, &split0, "split(Cb)" }, { &shapes.blocksCb, &blocks0, "blocks(Cb)" },
				{ &shapes.splitCr, &split1, "split(Cr)" }, { &shapes.blocksCr, &blocks1, "blocks(Cr)" },
			};
			for (const Want& item : want)
			{
				VpSkeleton::GpuMemoHandle made;
				std::string why;
				if (!ctx.Allocate(*item.shape, made, why) || made.resource == nullptr)
				{
					m_error = std::string("grain split pair: the ") + item.name + " texture was refused: " + why;
					hold = ContextHold();
					return false;
				}
				*item.tex = static_cast<pl_tex>(made.resource);
				hold.keep.push_back(made.keepAlive);
				hold.bytes += made.bytes;
			}
			Options o;
			o.storage = GrainSplit::Storage::Full;
			o.seq = seq;
			o.activeX0 = activeX0;
			o.activeY0 = activeY0;
			o.activeX1 = activeX1;
			o.activeY1 = activeY1;
			o.isChroma = true;
			Device dev;
			dev.maxShmem = ctx.MaxSharedMemory();
			if (!RunPairOn(dev, static_cast<pl_dispatch>(ctx.Dispatch()), uvPlane, codeUnit, scale, B, params, o,
				false, GrainSplit::Storage::Full, tmp, low, part0, part1, quiet0, quiet1, level0, level1,
				blocks0, blocks1, split0, nullptr, split1, nullptr, outCb, outCr))
			{
				hold = ContextHold();
				return false;
			}
			// Release the 8 scratch textures (want[0..7]), keeping strictly the 4 outputs (splitCb, blocksCb, splitCr, blocksCr).
			static_assert(sizeof(want) / sizeof(want[0]) == 12, "eight scratch textures, then four outputs");
			hold.keep.erase(hold.keep.begin(), hold.keep.begin() + 8);
			hold.bytes = VpSkeleton::ShapeBytes(shapes.splitCb) + VpSkeleton::ShapeBytes(shapes.blocksCb)
				+ VpSkeleton::ShapeBytes(shapes.splitCr) + VpSkeleton::ShapeBytes(shapes.blocksCr);
			return true;
		}

		bool WarmUpLaneShaders(pl_gpu gpu, pl_dispatch dispatch, int w, int h, int component, double codeUnit, double scale,
			int B, const Params& params, GrainSplit::Storage storage, const WarmUpTextures& tex, std::string& error)
		{
			using namespace VpvGpu;
			error.clear();
			if (!gpu || !dispatch || w < 1 || h < 1 || !tex.src || !tex.tmp || !tex.low || !tex.part || !tex.quiet ||
				!tex.level || !tex.blocks)
			{
				error = "grain split warm-up: invalid device, dispatch, dimensions, or scratch textures";
				return false;
			}
			if (!ValidateInput(tex.src, component, codeUnit, scale, B, error) || !ValidateLaw(scale, params, error))
				return false;
			const uint64_t maxShmem = uint64_t(gpu->glsl.max_shmem_size);
			if (!CheckPassSharedMemory(maxShmem, B, scale, params, error))
				return false;
			const StorageChoice choice = ChooseStorage(storage, tex.src->params.format, codeUnit);
			const bool compact = choice.storage == GrainSplit::Storage::Compact;
			if (compact ? (!tex.outA || !tex.outB) : !tex.outFull)
			{
				error = "grain split warm-up: missing output scratch texture";
				return false;
			}
			const BlockGrid grid = BlockGridOf(w, h, B, ActiveRect{});
			const int bw = grid.bw, bh = grid.bh;
			Options opt;
			opt.storage = choice.storage;
			const std::shared_ptr<const PassText> txtPtr = CachedPassText(w, h, B, bw, bh, component, codeUnit, scale, params, opt);
			const PassText& txt = *txtPtr;
			const int rl = (std::max)(txt.rb, txt.r6);

			// 0. HALF + ACROSS
			{
				const size_t shmem = sizeof(float) * size_t(kHalfTh) * size_t(kHalfTw + 2 * rl);
				const pl_shader_desc d[2] = { Sampled("src", tex.src), VpvGpu::Storage("tmp_out", tex.tmp) };
				const std::string hdr = txt.geo + txt.wlow + txt.invCuDef + DefineInt("GS_COMP", component) +
					SanitizeHalfBoxGlsl(VpUnit::HalfLuma::GlslComponent()) + HALF_HEADER;
				if (!Pass(dispatch, "VideoProcessor grain split: half + across", hdr, HALF_BODY, d, 2, nullptr, 0,
					1, 1, shmem, kHalfTw, kHalfTh, nullptr))
				{
					error = "grain split warm-up: half pass failed";
					return false;
				}
			}
			// 1. DOWN
			{
				const pl_shader_desc d[2] = { Sampled("tmp", tex.tmp), VpvGpu::Storage("low_out", tex.low) };
				const size_t shmem = 2 * sizeof(float) * size_t(kDownTc) * size_t(kDownTr + 2 * rl);
				if (!Pass(dispatch, "VideoProcessor grain split: low bands down", txt.geo + txt.wlow + DOWN_HEADER, DOWN_BODY,
					d, 2, nullptr, 0, 1, 1, shmem, 16, 16, nullptr))
				{
					error = "grain split warm-up: low pass failed";
					return false;
				}
			}
			// 2. STATS (exact same Whole32 vs Chunked selection as Splitter::StepOn Unit-5)
			{
				const pl_shader_desc d[3] = { Sampled("src", tex.src), Sampled("low", tex.low), VpvGpu::Storage("part_out", tex.part) };
				const int ap32 = 32 + 2 * txt.r1, la32 = 32 / 2 + 3;
				const size_t sy32 = (std::max)(size_t(ap32) * ap32, size_t(2048u));
				const size_t shmem32 = sizeof(float) * (sy32 + size_t(ap32) * 32u + 2u * size_t(la32) * la32 + 1024u);
				if (B == 32 && params.subBlocks == 4 && uint64_t(shmem32) <= maxShmem)
				{
					const std::string hdr = txt.geo + txt.w1 + txt.yread + DefineInt("SY_N", static_cast<long long>(sy32)) +
						STATS32_HEADER + LOW_S_GLSL;
					if (!Pass(dispatch, "VideoProcessor grain split: grain level (32x32)", hdr, STATS32_BODY, d, 3, nullptr, 0,
						1, 1, shmem32, 16, 16, nullptr))
					{
						error = "grain split warm-up: grain level (32x32) pass failed";
						return false;
					}
				}
				else
				{
					const int ch = ChunkOf(B), nc = ChunksPerBlock(B), ap = ch + 2 * txt.r1, la = ch / 2 + 3;
					const std::string hdr = txt.geo + txt.w1 + txt.yread + DefineInt("CH", ch) + DefineInt("GS_NC", nc) +
						DefineInt("GS_SUB", params.subBlocks) + DefineInt("GS_S", SpanOf(B, params.subBlocks)) + STATS_HEADER + LOW_S_GLSL;
					const size_t shmem = sizeof(float) * (size_t(ap) * ap + size_t(ap) * ch + 2u * size_t(la) * la + 4u * size_t(ch) * ch);
					if (!Pass(dispatch, "VideoProcessor grain split: grain level", hdr, STATS_BODY, d, 3, nullptr, 0,
						1, 1, shmem, 16, 16, nullptr))
					{
						error = "grain split warm-up: grain level pass failed";
						return false;
					}
				}
			}
			// 3. REDUCE
			{
				const std::string hdr = txt.geo + DefineInt("CH", ChunkOf(B)) + DefineInt("GS_SUB", params.subBlocks) +
					DefineInt("GS_S", SpanOf(B, params.subBlocks)) + DefineInt("NSUB", params.subBlocks * params.subBlocks) +
					DefineInt("GS_QUIET", params.quietSubBlocks) + Define("GS_CAL", params.grainCal);
				const pl_shader_desc d[2] = { Sampled("part", tex.part), VpvGpu::Storage("quiet_out", tex.quiet) };
				if (!Pass(dispatch, "VideoProcessor grain split: grain level reduce", hdr, REDUCE_BODY, d, 2, nullptr, 0,
					1, 1, 0, 16, 16, nullptr))
				{
					error = "grain split warm-up: grain level reduce pass failed";
					return false;
				}
			}
			// 4. LEVEL
			{
				static constexpr size_t kD3d11MaxTgsmBytes = 32768u;
				static constexpr size_t kMaxSingleBins = kD3d11MaxTgsmBytes / (sizeof(uint32_t) * 161u);
				if (params.levelBins <= 0 || size_t(params.levelBins) > kMaxSingleBins)
				{
					error = "grain split warm-up: levelBins exceeds D3D11 32 KB shared-memory limit";
					return false;
				}
				const pl_shader_desc d[3] = { Sampled("quiet", tex.quiet), Sampled("low", tex.low), VpvGpu::Storage("level_out", tex.level) };
				const size_t shmem = sizeof(uint32_t) * (size_t(params.levelBins) * 160u + size_t(params.levelBins));
				if (!Pass(dispatch, "VideoProcessor grain split: noise level function",
					txt.geo + LEVEL_SHMEM_HEADER + LEVEL_LUMA_HEADER, LEVEL_BODY, d, 3, nullptr, 0,
					1, 1, shmem, 16, 16, nullptr))
				{
					error = "grain split warm-up: noise level pass failed";
					return false;
				}
			}
			// 5. NMIN
			{
				const pl_shader_desc d[4] = { Sampled("quiet", tex.quiet), Sampled("low", tex.low),
					Sampled("level", tex.level), VpvGpu::Storage("blocks_out", tex.blocks) };
				if (!Pass(dispatch, "VideoProcessor grain split: neighbourhood minimum",
					txt.geo + DefineInt("GS_NG", params.neighbourhood) + LEVEL_LUMA_HEADER, txt.nminBody.c_str(), d, 4,
					nullptr, 0, 1, 1, 0, 16, 16, nullptr))
				{
					error = "grain split warm-up: minimum pass failed";
					return false;
				}
			}
			// 6. APPLY (exact same APPLY32 vs APPLY and Compact vs Full selection as Splitter::StepOn Unit-5)
			{
				const double ds = GrainSplit::DepthScale(params.sourceBits);
				const int aw32 = 34, aa32 = aw32 + 2 * txt.r1, la32 = 32 / 2 + 2;
				const size_t shmem32 = sizeof(float) * (size_t(aa32) * aa32 + size_t(aa32) * 32u + 2u * size_t(la32) * la32);
				const bool useApply32 = (txt.r1 >= 2 && uint64_t(shmem32) <= maxShmem);
				const int aw = kApplyTile + 2, aa = aw + 2 * txt.r1, la = kApplyTile / 2 + 2;
				const size_t shmem = useApply32 ? shmem32
					: sizeof(float) * (size_t(aa) * aa + size_t(aa) * kApplyTile + 2u * size_t(la) * la + size_t(aw) * aw);
				std::string hdr = txt.geo + txt.w1 + txt.yread + Define("GS_KAPPA", params.kappa) +
					Define("GS_FLOOR", params.energyFloor * ds * ds) +
					(useApply32 ? APPLY32_HEADER : APPLY_HEADER) + LOW_S_GLSL;
				const char* const applyBody = useApply32 ? APPLY32_BODY : APPLY_BODY;
				if (compact)
				{
					hdr = DefineInt("GS_COMPACT", 1) + Define("GS_CU", codeUnit) + hdr;
					const pl_shader_desc d[5] = { Sampled("src", tex.src), Sampled("low", tex.low), Sampled("blocks", tex.blocks),
						VpvGpu::Storage("split_a", tex.outA), VpvGpu::Storage("split_b", tex.outB) };
					if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (compact 32x32)" : "VideoProcessor grain split: Wiener share (compact)",
						hdr, applyBody, d, 5, nullptr, 0, 1, 1, shmem, 16, 16, nullptr))
					{
						error = "grain split warm-up: Wiener pass failed";
						return false;
					}
				}
				else
				{
					const pl_shader_desc d[4] = { Sampled("src", tex.src), Sampled("low", tex.low), Sampled("blocks", tex.blocks),
						VpvGpu::Storage("split_out", tex.outFull) };
					if (!Pass(dispatch, useApply32 ? "VideoProcessor grain split: Wiener share (32x32)" : "VideoProcessor grain split: Wiener share",
						hdr, applyBody, d, 4, nullptr, 0, 1, 1, shmem, 16, 16, nullptr))
					{
						error = "grain split warm-up: Wiener pass failed";
						return false;
					}
				}
			}
			return true;
		}
	}
}
