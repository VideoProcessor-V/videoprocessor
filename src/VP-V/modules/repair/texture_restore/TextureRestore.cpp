// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/GrainNode.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

// texture_restore (docs/VP-detail-restore.md; the algorithm and the shared constants:
// TextureRestore.h; the CPU model: src/VideoProcessor-Test/TextureRestoreModel.h).
//
// Passes per source frame (luma plane only; every pass a compute shader, nothing read back):
//  1. HALF   full -> half resolution 2x2 box                          (reads the plane once)
//  2. LOWH   half: the s2 and s3 Gaussians across                     (quarter-size)
//  3. LOWV   half: down -> low (rg = L2, L3; two sets: this frame's and the previous one's)
//  4. STATS  one workgroup per tile: G1 in shared memory, the bands, per tile (E1, E2, E3, mu),
//            the quiet sub-block energies and the low band's change energy against the
//            previous frame's L2 (along the vector where trusted)     (reads the plane once)
//  5. GRAIN  per tile: grain level N from the shared P11 re_s4 (or the shared P10 blocks / the on-plane GrainSplit on a
//            cropped or rebased plane). When none is available Apply gates off before any pass (result = source). (tile grid)
//  6. REF    per tile: smoothed statistics, carried references, gains (tile grid; takes restart_all uniform directly)
//  7. APPLY  per pixel: G1 again in shared memory, the pixel split, the gains -> 16-bit output
//                                                                     (reads once, writes once)
// A repeated sequence runs 1-3 and 7 with the frame's own gains, its low bands in a set of its
// own (hunt 3 F7: a repeat may show another picture - a Stage B phase picture, a gap fill, an
// extra - and the next new frame compares against the frame before it, not that picture). A
// picture of another geometry (the crossfade's path being left) runs 1-3 and 7 on textures of
// its own, the gains read at the same picture position.
//
// P-REPAIR E1 (stack order): texture restore runs AFTER the debander (and after detail pulse when that runs). A plane the
// debander processed (Params::upstreamProcessed) still reads the shared SOURCE products (keyed by sequence) and never
// re-estimates grain from the processed plane. After detail pulse ran this frame (Params::pulseRan) texture restore yields
// (same fine bands; not a fallback: no fallback counter and no fallback text; status kPulseYieldStatus).
namespace TextureRestore
{
	bool PictureBounds(const pl_rect2df& r, int w, int h, int out[4])
	{
		out[0] = 0;
		out[1] = 0;
		out[2] = w - 1;
		out[3] = h - 1;
		const float x0 = (std::min)(r.x0, r.x1), x1 = (std::max)(r.x0, r.x1);
		const float y0 = (std::min)(r.y0, r.y1), y1 = (std::max)(r.y0, r.y1);
		if (!(x1 > x0) || !(y1 > y0) || w <= 0 || h <= 0)
			return false;
		const double eps = 1e-4;
		const int lx = (std::max)(0, static_cast<int>(std::ceil(x0 * static_cast<double>(w) - eps)));
		const int ly = (std::max)(0, static_cast<int>(std::ceil(y0 * static_cast<double>(h) - eps)));
		const int hx = (std::min)(w - 1, static_cast<int>(std::floor(x1 * static_cast<double>(w) + eps)) - 1);
		const int hy = (std::min)(h - 1, static_cast<int>(std::floor(y1 * static_cast<double>(h) + eps)) - 1);
		if (hx < lx || hy < ly || (lx == 0 && ly == 0 && hx == w - 1 && hy == h - 1))
			return false;
		out[0] = lx;
		out[1] = ly;
		out[2] = hx;
		out[3] = hy;
		return true;
	}

	namespace
	{
		// W23-IR-L1: FXC-safe finite check so corrupt float NaN/Inf texels cannot poison tile/EMA state.
		const char* const FINITE_GLSL = R"GLSL(
float tr_finite(float x)
{
    uint u = floatBitsToUint(x);
    return ((u & 0x7F800000u) == 0x7F800000u) ? 0.0 : x;
}
)GLSL";

		// REP-05: Fused half-res decimation + horizontal s2/s3 Gaussian in shared memory (64x4 tile, 0 intermediate half texture).
		const char* const FUSED_HALF_LOWH_HEADER = R"GLSL(
#define TR_TW 64
#define TR_TH 4
#define TR_SW (TR_TW + 2 * TR_RL)
shared float tr_sr[TR_TH * TR_SW];
)GLSL";

		const char* const FUSED_HALF_LOWH_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 size = imageSize(dst);
ivec2 hhi = size - ivec2(1);
ivec2 hlo = PIC_HLO(hhi);
ivec2 hhiC = PIC_HHI(hhi);
ivec2 hi = textureSize(src, 0) - ivec2(1);
ivec2 plo = PIC_LO(hi);
ivec2 phi = PIC_HI(hi);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TR_TW, TR_TH);
for (uint i = li; i < uint(TR_TH * TR_SW); i += uint(TR_TW * TR_TH)) {
    int r = int(i / uint(TR_SW)), c = int(i % uint(TR_SW));
    int qx = clamp(org.x - TR_RL + c, hlo.x, hhiC.x);
    int qy = clamp(org.y + r, hlo.y, hhiC.y);
    ivec2 p = ivec2(qx, qy) * 2;
    float acc = tr_finite(texelFetch(src, clamp(p, plo, phi), 0).r) +
                tr_finite(texelFetch(src, clamp(p + ivec2(1, 0), plo, phi), 0).r) +
                tr_finite(texelFetch(src, clamp(p + ivec2(0, 1), plo, phi), 0).r) +
                tr_finite(texelFetch(src, clamp(p + ivec2(1, 1), plo, phi), 0).r);
    tr_sr[i] = 0.25 * acc;
}
barrier();
ivec2 q = org + lid;
if (q.x < size.x && q.y < size.y) {
    int c0 = lid.y * TR_SW + lid.x + TR_RL;
    vec2 acc = vec2(0.0);
    for (int k = -R2; k <= R2; k++)
        acc.x += w2(k) * tr_sr[c0 + k];
    for (int k = -R3; k <= R3; k++)
        acc.y += w3(k) * tr_sr[c0 + k];
    imageStore(dst, q, vec4(acc, 0.0, 1.0));
}
)GLSL";

		// Unshared fallback when device max_shmem_size cannot hold FUSED_HALF_LOWH_HEADER (still needs no half texture).
		const char* const FUSED_HALF_LOWH_UNSHARED_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 hhi = size - ivec2(1);
    ivec2 hlo = PIC_HLO(hhi);
    ivec2 hhiC = PIC_HHI(hhi);
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    ivec2 plo = PIC_LO(hi);
    ivec2 phi = PIC_HI(hi);
    int qy = clamp(q.y, hlo.y, hhiC.y);
    vec2 acc = vec2(0.0);
    for (int i = -TR_RL; i <= TR_RL; i++) {
        int qx = clamp(q.x + i, hlo.x, hhiC.x);
        ivec2 p = ivec2(qx, qy) * 2;
        float b = tr_finite(texelFetch(src, clamp(p, plo, phi), 0).r) +
                  tr_finite(texelFetch(src, clamp(p + ivec2(1, 0), plo, phi), 0).r) +
                  tr_finite(texelFetch(src, clamp(p + ivec2(0, 1), plo, phi), 0).r) +
                  tr_finite(texelFetch(src, clamp(p + ivec2(1, 1), plo, phi), 0).r);
        float hv = 0.25 * b;
        if (i >= -R2 && i <= R2) acc.x += w2(i) * hv;
        if (i >= -R3 && i <= R3) acc.y += w3(i) * hv;
    }
    imageStore(dst, q, vec4(acc, 0.0, 1.0));
}
)GLSL";

		// REP-05: Shared-memory tiled vertical s2/s3 Gaussian (16x64 tile, 16x16 workgroup).
		const char* const TILED_LOWV_HEADER = R"GLSL(
#define TR_TC 16
#define TR_TR 64
#define TR_SH (TR_TR + 2 * TR_RL)
shared vec2 tr_sc[TR_SH * TR_TC];
)GLSL";

		const char* const TILED_LOWV_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 size = imageSize(dst);
ivec2 hi = textureSize(src, 0) - ivec2(1);
ivec2 hlo = PIC_HLO(hi);
ivec2 hhi = PIC_HHI(hi);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TR_TC, TR_TR);
for (uint i = li; i < uint(TR_SH * TR_TC); i += 256u) {
    int r = int(i / uint(TR_TC)), c = int(i % uint(TR_TC));
    ivec2 sq = clamp(ivec2(org.x + c, org.y - TR_RL + r), hlo, hhi);
    tr_sc[i] = texelFetch(src, sq, 0).xy;
}
barrier();
for (int s = 0; s < TR_TR / 16; s++) {
    int ry = lid.y + 16 * s;
    ivec2 q = org + ivec2(lid.x, ry);
    if (q.x < size.x && q.y < size.y) {
        vec2 acc = vec2(0.0);
        for (int k = -R2; k <= R2; k++)
            acc.x += w2(k) * tr_sc[(ry + TR_RL + k) * TR_TC + lid.x].x;
        for (int k = -R3; k <= R3; k++)
            acc.y += w3(k) * tr_sc[(ry + TR_RL + k) * TR_TC + lid.x].y;
        imageStore(dst, q, vec4(acc, 0.0, 1.0));
    }
}
)GLSL";

		const char* const LOWV_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    vec2 acc = vec2(0.0);
    for (int i = -R2; i <= R2; i++)
        acc.x += w2(i) * texelFetch(src, clamp(q + ivec2(0, i), PIC_HLO(hi), PIC_HHI(hi)), 0).x;
    for (int i = -R3; i <= R3; i++)
        acc.y += w3(i) * texelFetch(src, clamp(q + ivec2(0, i), PIC_HLO(hi), PIC_HHI(hi)), 0).y;
    imageStore(dst, q, vec4(acc, 0.0, 1.0));
}
)GLSL";

		// P3-OPPORTUNITY-2: reuse localSplit's half-res (Gb, G6) codes texture by scaling to normalised units.
		const char* const SCALE_LOW_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec2 v = texelFetch(src, q, 0).xy * low_scale;
    imageStore(dst, q, vec4(v, 0.0, 1.0));
}
)GLSL";

		const char* const COPY_LOW_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec2 v = texelFetch(src, q, 0).xy;
    imageStore(dst, q, vec4(v, 0.0, 1.0));
}
)GLSL";

		// The half-resolution bands (L2, L3) at a full-resolution pixel: bilinear at p / 2.
		const char* const LOW_AT_GLSL = R"GLSL(
vec2 low_at(ivec2 p)
{
    ivec2 ls = textureSize(low, 0) - ivec2(1);
    vec2 h = (vec2(p) + vec2(0.5)) * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    vec2 a = texelFetch(low, clamp(i0, ivec2(0), ls), 0).xy;
    vec2 b = texelFetch(low, clamp(i0 + ivec2(1, 0), ivec2(0), ls), 0).xy;
    vec2 c = texelFetch(low, clamp(i0 + ivec2(0, 1), ivec2(0), ls), 0).xy;
    vec2 d = texelFetch(low, clamp(i0 + ivec2(1, 1), ivec2(0), ls), 0).xy;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
)GLSL";

		const char* const LOW_PREV_FIELD_GLSL = R"GLSL(
#ifdef PREV
// The previous frame's L2 at a continuous plane position (bilinear at p / 2, clamped).
float low_prev_at(vec2 pp)
{
    ivec2 ls = textureSize(low_prev, 0) - ivec2(1);
    vec2 h = pp * 0.5 - vec2(0.5);
    ivec2 i0 = ivec2(floor(h));
    vec2 f = h - vec2(i0);
    float a = texelFetch(low_prev, clamp(i0, ivec2(0), ls), 0).x;
    float b = texelFetch(low_prev, clamp(i0 + ivec2(1, 0), ivec2(0), ls), 0).x;
    float c = texelFetch(low_prev, clamp(i0 + ivec2(0, 1), ivec2(0), ls), 0).x;
    float d = texelFetch(low_prev, clamp(i0 + ivec2(1, 1), ivec2(0), ls), 0).x;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
#endif
#ifdef FIELD
// The trusted vector under a plane position, in plane px (0 on an untrusted block).
vec2 vec_at(vec2 pp)
{
    vec2 lp = pp * to_field;
    ivec2 fs = textureSize(field, 0);
    vec4 f = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0);
    return (all(notEqual(floatBitsToUint(f.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f.z > 0.5) ? f.xy / to_field : vec2(0.0);
}
#endif
)GLSL";

		// Shared P11 band-energy ingest pass (15c C3b): reads (e1, e2, e3) from P11 re_s2 and N from re_s4.w
		// over exact overlap with each TR tile, scales (10-bit codes)^2 -> normalised^2, and measures only
		// low-band change energy from half-resolution `low` against `low_prev`.
		const char* const P11_INGEST_BODY = R"GLSL(
ivec2 t = ivec2(gl_GlobalInvocationID.xy);
ivec2 ts = imageSize(stats_a);
if (t.x < ts.x && t.y < ts.y) {
    ivec2 t0 = t * TPX;
    ivec2 t1 = min(t0 + ivec2(TPX), plane_sz);
#ifdef PICT
    ivec2 pic0 = PIC_LO(plane_sz - ivec2(1));
    ivec2 pic1 = PIC_HI(plane_sz - ivec2(1)) + ivec2(1);
    t0 = max(t0, pic0);
    t1 = min(t1, pic1);
#endif
    if (t0.x >= t1.x || t0.y >= t1.y) {
        imageStore(stats_a, t, vec4(0.0));
#ifdef HAVE_P11_S4
        imageStore(grain_out, t, vec4(-1.0, -1.0, 0.0, 0.0));
#else
        imageStore(stats_b, t, vec4(-1.0, -1.0, 0.0, 0.0));
#endif
        return;
    }
#ifndef BLK_ORG
#define BLK_ORG ivec2(0)
#endif
    ivec2 b0 = max(t0 - BLK_ORG, ivec2(0)) / p11_block;
    ivec2 b1 = max(b0 + ivec2(1), (max(t1 - BLK_ORG, ivec2(0)) + ivec2(p11_block - 1)) / p11_block);
    vec3 e_acc = vec3(0.0);
    float n_acc = 0.0;
    float a_acc = 0.0;
    for (int by = b0.y; by < b1.y; ++by) {
        int oy = min(t1.y, BLK_ORG.y + (by + 1) * p11_block) - max(t0.y, BLK_ORG.y + by * p11_block);
        for (int bx = b0.x; bx < b1.x; ++bx) {
            int ox = min(t1.x, BLK_ORG.x + (bx + 1) * p11_block) - max(t0.x, BLK_ORG.x + bx * p11_block);
            float area = float(max(0, ox) * max(0, oy));
            if (!(area > 0.0)) continue;
            ivec2 q = clamp(ivec2(bx, by), ivec2(0), p11_grid - ivec2(1));
#ifdef FROM_P10_BLOCKS
            // B7 M-2 / RP-04: post-rebase / active-picture P10 blocks = (N, e3, e1, e2) in plane codes^2.
            vec4 blk = texelFetch(p10_blocks, q, 0);
            uvec4 ub = floatBitsToUint(blk) & uvec4(0x7f800000u);
            bool badBlk = any(equal(ub, uvec4(0x7f800000u))) || blk.x < 0.0;
            if (!badBlk) {
                e_acc += area * max(vec3(blk.z, blk.w, blk.y), vec3(0.0));
                n_acc += area * blk.x;
                a_acc += area;
            }
#else
            vec4 s2 = texelFetch(p11_s2, q, 0);
            if (any(equal(floatBitsToUint(s2.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u)))) continue;
#ifdef HAVE_P11_S4
            float nb = texelFetch(p11_s4, q, 0).w;
            if (((floatBitsToUint(nb) & 0x7f800000u) != 0x7f800000u) && nb >= 0.0) {
                e_acc += area * max(s2.xyz, vec3(0.0));
                n_acc += area * nb;
                a_acc += area;
            }
#else
            e_acc += area * max(s2.xyz, vec3(0.0));
            a_acc += area;
#endif
#endif
        }
    }
    if (!(a_acc > 0.0)) {
        imageStore(stats_a, t, vec4(0.0));
#ifdef HAVE_P11_S4
        imageStore(grain_out, t, vec4(-1.0, -1.0, 0.0, 0.0));
#else
        imageStore(stats_b, t, vec4(-1.0, -1.0, 0.0, 0.0));
#endif
        return;
    }
    ivec2 lsz = textureSize(low, 0);
    ivec2 h0 = t0 / 2;
    ivec2 h1 = min(lsz, max(h0 + ivec2(1), (t1 + ivec2(1)) / 2));
    float mu_acc = 0.0;
    float chg_acc = 0.0;
    float l_cnt = 0.0;
    for (int hy = h0.y; hy < h1.y; ++hy) {
        for (int hx = h0.x; hx < h1.x; ++hx) {
            float l2 = texelFetch(low, ivec2(hx, hy), 0).x;
            mu_acc += l2;
#ifdef PREV
            vec2 pp = vec2(float(hx) * 2.0 + 1.0, float(hy) * 2.0 + 1.0);
#ifdef FIELD
            pp -= vec_at(pp);
#endif
            float dc = l2 - low_prev_at(pp);
            chg_acc += dc * dc;
#endif
            l_cnt += 1.0;
        }
    }
    float mu_low = mu_acc / max(l_cnt, 1.0);
    float chg = chg_acc / max(l_cnt, 1.0);
    vec3 e = (e_acc / a_acc) * p11_e_scale;
    imageStore(stats_a, t, vec4(e, mu_low));
#ifdef HAVE_P11_S4
    float nv = (n_acc / a_acc) * p11_e_scale;
    imageStore(grain_out, t, vec4(nv * n1_share, nv * n2_share, chg, 1.0));
#else
    imageStore(stats_b, t, vec4(e.x, e.y, chg, 1.0));
#endif
}
)GLSL";

		// W6-CARBON BLOCKER-01: BAND_FALLBACK_HEADER/BODY and GRAIN_ABSENT_BODY removed; Apply gates off early before
		// any GPU pass when shared P11 (with re_s4) is unavailable.

		// The previous frame's position of a tile's content (FIELD: the de-judder's vector at the
		// tile centre, native px; false = an untrusted block) and bilinear reads of tile grids.
		const char* const CARRY_GLSL = R"GLSL(
#define DEFINE_TILEBI(NAME, TEX) \
vec4 NAME(vec2 uv, ivec2 tlo, ivec2 thi) \
{ \
    ivec2 i0 = ivec2(floor(uv)); \
    vec2 f = uv - vec2(i0); \
    vec4 a = texelFetch(TEX, clamp(i0, tlo, thi), 0); \
    vec4 b = texelFetch(TEX, clamp(i0 + ivec2(1, 0), tlo, thi), 0); \
    vec4 c = texelFetch(TEX, clamp(i0 + ivec2(0, 1), tlo, thi), 0); \
    vec4 d = texelFetch(TEX, clamp(i0 + ivec2(1, 1), tlo, thi), 0); \
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y); \
}
#ifdef FIELD
bool carry(ivec2 t, ivec2 plo, ivec2 phi, out vec2 uv)
{
    vec2 c = clamp((vec2(t) + vec2(0.5)) * float(TPX), vec2(plo) + vec2(0.5), max(vec2(plo), vec2(phi)) + vec2(0.5));
    vec2 lp = c * to_field;
    ivec2 fs = textureSize(field, 0);
    vec4 f = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0);
    uv = vec2(t);
    if (!(all(notEqual(floatBitsToUint(f.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f.z > 0.5))
        return false;
    uv = vec2(t) - f.xy / (to_field * float(TPX));
    return true;
}
#endif
)GLSL";

		const char* const REF_HEADER = R"GLSL(
DEFINE_TILEBI(ref_bi, ref_old)
)GLSL";
		const char* const REF_BODY = R"GLSL(
ivec2 t = ivec2(gl_GlobalInvocationID.xy);
ivec2 ts = textureSize(stats_cur, 0);
if (t.x < ts.x && t.y < ts.y) {
    vec4 gt = texelFetch(grain, t, 0);
    if (gt.x < 0.0) {
        // W23-IR-H1: tile wholly outside active picture -> neutral unit gains, zero reference energy.
        imageStore(ref_out, t, vec4(0.0));
        imageStore(gains_out, t, vec4(1.0, 1.0, 1.0, 0.0));
    } else {
        ivec2 tm = ts - ivec2(1);
        vec3 sE = vec3(0.0);
        vec2 sN = vec2(0.0);
        float wSum = 0.0;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                float wgt = (dx == 0 ? 0.5 : 0.25) * (dy == 0 ? 0.5 : 0.25);
                ivec2 q = clamp(t + ivec2(dx, dy), ivec2(0), tm);
                vec2 gn = texelFetch(grain, q, 0).xy;
                if (gn.x >= 0.0) {
                    sE += wgt * texelFetch(stats_cur, q, 0).xyz;
                    sN += wgt * gn;
                    wSum += wgt;
                }
            }
        if (wSum > 0.0) { sE /= wSum; sN /= wSum; }
        // Adapt Parseval white-noise band shares to spatially correlated (soft/optical) grain using
        // the quietest valid tile in the 5x5 neighbourhood (GRAIN_NB = kGrainNeighbourhood).
        // Optical blur shifts grain energy strictly from D1 toward D2, so clamping against white
        // shares leaves white/zero grain untouched while preventing soft-grain T1 wipeout and
        // false low-band change restarts.
        float qBest = -1.0;
        float qE1 = 0.0;
        float qE2 = 0.0;
        for (int dy = -GRAIN_NB; dy <= GRAIN_NB; dy++)
            for (int dx = -GRAIN_NB; dx <= GRAIN_NB; dx++) {
                ivec2 q = clamp(t + ivec2(dx, dy), ivec2(0), tm);
                vec2 qg = texelFetch(grain, q, 0).xy;
                if (qg.x >= 0.0) {
                    vec2 qe = texelFetch(stats_cur, q, 0).xy;
                    float qs = qe.x + qe.y;
                    if (qBest < 0.0 || qs < qBest) {
                        qBest = qs;
                        qE1 = qe.x;
                        qE2 = qe.y;
                    }
                }
            }
        float g2_local = gt.y;
        if (qBest > 0.0) {
            float f1 = qE1 / qBest;
            float f2 = qE2 / qBest;
            // Continuous discrete Parseval + D2 order-statistic soft-grain adaptation:
            // - White grain sits at (n1Share, n2Share) with WHITE_W2 = n2Share / WHITE_SUM and cross-band
            //   correlation RHO_W. As optical blur shifts grain from D1 into D2 (tSoft in [0, 1]), D1 and D2
            //   approach proportional Laplacians so rhoEff rises linearly from RHO_W to 1, and the quiet-4
            //   sub-block calibration shifts from kGrainCal1 (2.2) toward kGrainCal2 (3.8).
            // - By Parseval, E[D1^2] + E[D2^2] = E[(D1+D2)^2] / denomEff = (N * calD) / denomEff, which
            //   recovers exact white shares at f2 == WHITE_W2 with zero step discontinuity.
            // - BOTH sN.x and sN.y are gated smoothly on grain dominance
            //   (qBest * denomEff) / (N * calD + sig_floor) over [EXCESS, EXCESS + SIG_LO] (existing contract
            //   constants), so white grain over mid-band texture (ratio >> EXCESS + SIG_LO) leaves BOTH sN.x
            //   and sN.y untouched at their exact white Parseval shares. Inside the grain-dominated regime,
            //   sn2Target floors at qE2 so DCT dead-zoning of soft grain on defocused regions cannot
            //   leak T2 > SIG_LO*(sN.y+sig_floor); gDom already gates off on texture-dominated tiles
            //   and qE2 == sN.y on pure white grain (preserving exact C0 continuity at f2 == WHITE_W2).
            // - g2_local only sets the low-band change tolerance (never sN/T2/w), so it keeps the continuous
            //   Parseval partition (gtN * calD / denomEff) * f2 without false tile restarts on structured contrast drops.
            float tSoft = max(0.0, (f2 - WHITE_W2) / max(1.0 - WHITE_W2, 1e-6));
            float calD = 1.0 + tSoft * (CAL2_RATIO - 1.0);
            float rhoEff = RHO_W + tSoft * (1.0 - RHO_W);
            float denomEff = 1.0 + 2.0 * rhoEff * sqrt(max(0.0, f1 * f2));
            float gtN = (gt.x + gt.y) / WHITE_SUM;
            if (gtN > 0.0)
                g2_local = max(gt.y, (gtN * calD / denomEff) * f2);
            float sNSum = sN.x + sN.y;
            if (sNSum > 0.0) {
                float sNTotal = sNSum / WHITE_SUM;
                float gDom = 1.0 - smoothstep(EXCESS, EXCESS + SIG_LO, (qBest * denomEff) / max(sNTotal * calD + sig_floor, 1e-30));
                float sn1Target = min(sN.x, (sNTotal * calD / denomEff) * f1);
                float sn2Target = max(sN.y, max((sNTotal * calD / denomEff) * f2, qE2));
                sN.x = mix(sN.x, sn1Target, gDom);
                sN.y = mix(sN.y, sn2Target, gDom);
            }
        }
        float T1 = max(0.0, sE.x - EXCESS * sN.x);
        float T2 = max(0.0, sE.y - EXCESS * sN.y);
        float F = T2 / (T2 + sE.z + ft);
        float band_ratio = (sN.x > 1e-6 * fg) ? (sN.y / sN.x) : WHITE_R21;
        bool restart = restart_all > 0.5;
        vec4 old = vec4(0.0);
        if (!restart) {
            ivec2 hi_p = max(plane_sz - ivec2(1), ivec2(0));
            ivec2 plo = PIC_LO(hi_p), phi = PIC_HI(hi_p);
            ivec2 tlo = clamp(plo / TPX, ivec2(0), tm), thi = clamp(phi / TPX, tlo, tm);
            old = texelFetch(ref_old, clamp(t, tlo, thi), 0);
#ifdef FIELD
            vec2 uv;
            if (!carry(t, plo, phi, uv))
                restart = true;
            else
                old = ref_bi(uv, tlo, thi);
#endif
            for (int k = 0; k < 4; ++k) if ((floatBitsToUint(old[k]) & 0x7f800000u) == 0x7f800000u) old[k] = 0.0;
            old *= dec;
            old.xyz *= fade_keep2;   // U7 v3 partial reset: the energies only (w = F is a focus ratio, contrast-free); 1 off a fade
            // Exact AC low-band change energy ((1 - k) / k)^2 * sE.z expected under confirmed partial contrast scaling k = sqrt(fade_keep2) (0 off a fade).
            float fade_k = sqrt(clamp(fade_keep2, 1e-6, 1.0));
            float fade_ratio = (1.0 - fade_k) / fade_k;
            float fade_chg_allow = fade_ratio * fade_ratio * sE.z;
            // Low-band difference L2_cur - L2_prev carries grain variance from BOTH frames; transfer carried
            // previous-frame fine grain old.x into the mid band via the adapted physical band ratio sN.y / sN.x
            // (which equals n2Share / n1Share on white/structured tiles and f2 / f1 on soft-grain tiles).
            float g2_chg = max(g2_local, old.x * band_ratio);
            if (gt.z > allow2 + LOWN * g2_chg + fade_chg_allow) restart = true;
            if (F < PULL_LO * old.w) restart = true;
            if (T2 + ft < MID_LO * (old.z + ft)) restart = true;
        }
        vec4 cur = vec4(sN.x, T1, T2, F);
        vec4 r = restart ? cur : max(cur, old);
        imageStore(ref_out, t, r);
        // P-TD E4 (symmetric parity with DetailPulse): under a pure grain spike over static texture, the
        // held mid-band excess max(r.z - T2, 0) cannot exceed the physical white-grain D1->D2 spillover
        // d_grain * WHITE_R21, whereas real coded B-frame texture loss has (r.z - T2) >> d_grain * WHITE_R21.
        // Gate spillover subtraction on BOTH this Parseval mid-band consistency ratio over
        // [1/EXCESS, 1.0] and the D1 grain-jump ratio r.x / max(sN.x, fg) over [EXCESS, EXCESS + SIG_LO].
        float d_grain = max(r.x - sN.x, 0.0);
        float mid_unattenuated = smoothstep(1.0 / EXCESS, 1.0,
            (d_grain * WHITE_R21 + ft) / max(max(r.z - T2, 0.0) + ft, 1e-30));
        float jump_w = mid_unattenuated * smoothstep(EXCESS, EXCESS + SIG_LO, r.x / max(sN.x, fg));
        float r1_sig = max(r.y - jump_w * d_grain, T1);
        float r2_sig = max(r.z - jump_w * d_grain * WHITE_R21, T2);
        float r1_spill_w = smoothstep(EXCESS, EXCESS + SIG_LO, r.x / max(r.y, 1e-30));
        float r2_spill_w = r1_spill_w * smoothstep(EXCESS, EXCESS + SIG_LO, (r.x * WHITE_R21) / max(r.z, 1e-30));
        float grain_cap = min(cap, 1.0 + GRAIN_GAIN_BOUND);
        float gT1_cap = mix(cap, grain_cap, jump_w * r1_spill_w);
        float gT2_cap = mix(cap, grain_cap, jump_w * r2_spill_w);
        float gG = clamp(sqrt((r.x + fg) / ((sN.x + fg) * (1.0 + GRAIN_MARGIN))), 1.0, grain_cap);
        float gT1 = clamp(sqrt((r1_sig + ft) / (T1 + TEX_MARGIN * sN.x + ft)), 1.0, gT1_cap);
        float gT2 = clamp(sqrt((r2_sig + ft) / (T2 + TEX_MARGIN * sN.y + ft)), 1.0, gT2_cap);
        float w = smoothstep(FOCUS_LO, FOCUS_HI, F) * smoothstep(FOCUS_LO, FOCUS_HI, r.w) *
                  smoothstep(PULL_LO, PULL_HI, F / max(r.w, 1e-30)) *
                  smoothstep(MID_LO, MID_HI, (T2 + ft) / (r.z + ft)) *
                  smoothstep(SIG_LO, SIG_HI, r.z / (sN.y + sig_floor)) *
                  smoothstep(SIG_LO, SIG_HI, T2 / (sN.y + sig_floor));
        imageStore(gains_out, t, vec4(gG, 1.0 + (gT1 - 1.0) * w, 1.0 + (gT2 - 1.0) * w, sN.x));
    }
}
)GLSL";

		// 16 x 16 output px per workgroup: G1 over the block and a 1 px border (for the 3 x 3
		// local energy) from the R1 apron in shared memory.
		const char* const APPLY_HEADER = R"GLSL(
#define CH 16
#define AW (CH + 2)
#define AA (AW + 2 * R1)
shared float s_y[AA * AA];
shared float s_h[AA * AW];
shared float s_d[AW * AW];
vec4 gain_at(ivec2 p)
{
    ivec2 tm = textureSize(gains, 0) - ivec2(1);
    ivec2 hi = textureSize(src, 0) - ivec2(1);
#ifdef XGEO
    // Hunt 3: a picture of another geometry reads the decided tile grid at the same picture
    // position (decided plane px = this plane px x tile_ratio).
    // W23-NX-S5-L4: clamp tile sampling to active-picture tiles so bar tiles (gains.w = 0) never bleed across borders.
    ivec2 tlo = clamp(ivec2(floor((vec2(PIC_LO(hi)) + vec2(0.5)) * tile_ratio / float(TPX))), ivec2(0), tm);
    ivec2 thi = clamp(ivec2(floor((vec2(PIC_HI(hi)) + vec2(0.5)) * tile_ratio / float(TPX))), tlo, tm);
    vec2 uv = clamp((vec2(p) + vec2(0.5)) * tile_ratio / float(TPX) - vec2(0.5), vec2(tlo), vec2(thi));
#else
    ivec2 tlo = clamp(PIC_LO(hi) / TPX, ivec2(0), tm);
    ivec2 thi = clamp(PIC_HI(hi) / TPX, tlo, tm);
    vec2 uv = clamp((vec2(p) + vec2(0.5)) / float(TPX) - vec2(0.5), vec2(tlo), vec2(thi));
#endif
    ivec2 i0 = ivec2(floor(uv));
    vec2 f = uv - vec2(i0);
    vec4 a = texelFetch(gains, clamp(i0, tlo, thi), 0);
    vec4 b = texelFetch(gains, clamp(i0 + ivec2(1, 0), tlo, thi), 0);
    vec4 c = texelFetch(gains, clamp(i0 + ivec2(0, 1), tlo, thi), 0);
    vec4 d = texelFetch(gains, clamp(i0 + ivec2(1, 1), tlo, thi), 0);
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
)GLSL";
		const char* const APPLY_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 sz = textureSize(src, 0);
ivec2 hi = sz - ivec2(1);
ivec2 org = ivec2(gl_WorkGroupID.xy) * CH - ivec2(1 + R1);
for (uint i = li; i < uint(AA * AA); i += 256u)
    s_y[i] = tr_finite(texelFetch(src, clamp(org + ivec2(int(i % uint(AA)), int(i / uint(AA))), PIC_LO(hi), PIC_HI(hi)), 0).r);
barrier();
for (uint i = li; i < uint(AA * AW); i += 256u) {
    int r = int(i / uint(AW)), c = int(i % uint(AW));
    float acc = 0.0;
    for (int k = -R1; k <= R1; k++) acc += w1(k) * s_y[r * AA + c + R1 + k];
    s_h[i] = acc;
}
barrier();
for (uint i = li; i < uint(AW * AW); i += 256u) {
    int r = int(i / uint(AW)), c = int(i % uint(AW));
    float g = 0.0;
    for (int k = -R1; k <= R1; k++) g += w1(k) * s_h[(r + R1 + k) * AW + c];
    s_d[i] = s_y[(r + R1) * AA + c + R1] - g;
}
barrier();
ivec2 p = ivec2(gl_WorkGroupID.xy) * CH + lid;
if (p.x < sz.x && p.y < sz.y) {
    vec4 c = texelFetch(src, p, 0);
    if (!PIC_IN(p)) {
        imageStore(dst, p, c);
    } else {
        int ci = (lid.y + 1) * AW + lid.x + 1;
        float e1 = 0.0;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                float v = s_d[ci + dy * AW + dx];
                e1 += v * v;
            }
        e1 /= 9.0;
        float d1 = s_d[ci];
        float y = s_y[(lid.y + 1 + R1) * AA + lid.x + 1 + R1];
        float d2 = (y - d1) - low_at(p).x;
        vec4 g = gain_at(p);
        float f = clamp(1.0 - KAPPA * g.w / (e1 + eps), 0.0, 1.0);
        float o = y + (g.x - 1.0) * (1.0 - f) * d1 + (g.y - 1.0) * f * d1 + (g.z - 1.0) * f * d2;
#ifdef LOCAL_CLAMP
        if (f > 0.0) {
            int yc = lid.y + 1 + R1, xc = lid.x + 1 + R1;
            float y_lo = y, y_hi = y;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    float yn = s_y[(yc + dy) * AA + (xc + dx)];
                    y_lo = min(y_lo, yn);
                    y_hi = max(y_hi, yn);
                }
            // Gaussian median absolute / interquartile grain allowance sqrt(2 * ln(2) * N)
            float slack = sqrt(1.38629436 * max(g.w, 0.0));
            o = clamp(o, y_lo - slack, y_hi + slack);
        }
#endif
        if ((floatBitsToUint(o) & 0x7f800000u) == 0x7f800000u) o = y;
        imageStore(dst, p, vec4(o, c.yzw));
    }
}
)GLSL";

		// REP-06a: Active-picture crop coordinates passed as ivec4 uniforms (pic_bounds / pic_hbounds) so crop switches
		// never recompile shaders; #define PICT 1 remains strictly a boolean flag for P11_INGEST_BODY.
		const char* const PIC_NONE_GLSL =
			"#define PIC_LO(hi) ivec2(0)\n"
			"#define PIC_HI(hi) (hi)\n"
			"#define PIC_HLO(hi) ivec2(0)\n"
			"#define PIC_HHI(hi) (hi)\n"
			"#define PIC_IN(p) true\n";

		const char* const PIC_UNIFORM_GLSL =
			"#define PICT 1\n"
			"#define PIC_LO(hi) pic_bounds.xy\n"
			"#define PIC_HI(hi) pic_bounds.zw\n"
			"#define PIC_HLO(hi) pic_hbounds.xy\n"
			"#define PIC_HHI(hi) pic_hbounds.zw\n"
			"#define PIC_IN(p) ((p).x >= pic_bounds.x && (p).x <= pic_bounds.z && (p).y >= pic_bounds.y && (p).y <= pic_bounds.w)\n";

		const char* PictureDefGlsl(bool hasCrop)
		{
			return hasCrop ? PIC_UNIFORM_GLSL : PIC_NONE_GLSL;
		}

		using VpvGpu::Num;
		using VpvGpu::FloatFormat;
		using VpvGpu::StorableLike;
		using VpvGpu::Sampled;
		using VpvGpu::Storage;
		using VpvGpu::Pass;

		// float NAME(int k), k in -R..R.
		template <typename F>
		std::string WeightsGlsl(const char* name, const char* radiusName, int radius, F weight)
		{
			const std::string taps = std::to_string(2 * radius + 1);
			std::string s = "#define " + std::string(radiusName) + " " + std::to_string(radius) + "\nfloat " + name +
				"(int k)\n{\n    float w[" + taps + "] = float[" + taps + "](";
			for (int k = -radius; k <= radius; ++k)
			{
				s += Num(weight(k));
				if (k < radius) s += ", ";
			}
			return s + ");\n    return w[k + " + radiusName + "];\n}\n";
		}

		// SA1: opens the arena scope of one Apply / ApplyForeign call; closes it on every exit path.
		struct ArenaScopeGuard
		{
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena;
			bool opened = false;   // a refused (nested) scope is not ours to close
			ArenaScopeGuard(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* a, uint16_t scope) : arena(a) { if (arena) opened = arena->BeginScope(scope); }
			~ArenaScopeGuard() { if (arena && opened) arena->EndScope(); }
			ArenaScopeGuard(const ArenaScopeGuard&) = delete;
			ArenaScopeGuard& operator=(const ArenaScopeGuard&) = delete;
		};

		bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt, bool blitSrc = false)
		{
			const pl_tex_params tp = VpvGpu::MakeStorablePlaneParams(w, h, fmt, false, blitSrc);
			return fmt && pl_tex_recreate(gpu, &tex, &tp);
		}

		// Exact discrete Parseval impulse-response band shares live in TextureRestore::BandWhiteShares below.

		bool TryAcquireP11Bands(const Params& params, int w, int h, bool upstreamModified, VpSkeleton::AcquireResult& pin,
			VpLaneProducts::P11BandTextures& texOut, int& p11BlockOut, std::string& why)
		{
			texOut = VpLaneProducts::P11BandTextures();
			p11BlockOut = 0;
			if (upstreamModified)
			{
				why = "input plane modified by upstream entrance stage (pipelineStage > 0)";
				return false;
			}
			if (params.fieldScale != 1.0 || (params.fieldScaleX > 0.0 && params.fieldScaleX != 1.0))
			{
				why = "input plane rescaled relative to native P11 grid (ScalingRebase active)";
				return false;
			}
			int picBounds[4] = {};
			if (PictureBounds(params.picture, w, h, picBounds))
			{
				why = "cropped active-picture border (P11 spans frame rect)";
				return false;
			}
			if (params.memo == nullptr || params.sequence == 0u)
			{
				why = params.memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
				return false;
			}
			pin = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, params.sequence, VpSkeleton::AcquireForm::Gpu);
			// CF-D A: no lane slot answered the default key (analysis_lane off): the owner's SIZED full-plane key, the compute the debander
			// and the detail pulse share (one per (frame, key)). A decline keeps the visible reason of the default key below.
			GrainSplit::Gpu::ActiveRect fullRect;
			fullRect.x1 = w;
			fullRect.y1 = h;
			bool fullOwner = false;
			if (!pin.Ok() || !pin.gpu.Valid())
			{
				VpSkeleton::AcquireResult sized = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, params.sequence,
					VpSkeleton::AcquireForm::Gpu, Vpv::Regions::P11VariantFor(w, h));
				const Vpv::Regions::P11CropProduct* sp = Vpv::Regions::P11CropOf(sized);
				if (sp != nullptr && Vpv::Regions::P11CropMatches(*sp, fullRect))
				{
					pin = std::move(sized);
					fullOwner = true;
				}
			}
			if (!pin.Ok() || !pin.gpu.Valid())
			{
				why = std::string("P11 unavailable (") + VpSkeleton::Token(pin.cause) + ")";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			const int p11B = RegionEvidence::BlockSizeFor(h);
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(w, h, p11B);
			VpLaneProducts::P11BandTextures bt;
			if (fullOwner)
			{
				const Vpv::Regions::P11CropProduct* fp = Vpv::Regions::P11CropOf(pin);
				if (fp->block != p11B || !fp->bands)
				{
					why = "P11 full-plane product has another block size or no grain-split bands (" + fp->note + ")";
					pin = VpSkeleton::AcquireResult();
					return false;
				}
				bt = Vpv::Regions::BandTexturesOf(*fp);
			}
			else
				bt = VpLaneProducts::ExtractP11BandTextures(pin);
			if (bt.s2 == nullptr || bt.s2->params.w != g.gw || bt.s2->params.h != g.gh)
			{
				why = "P11 re_s2 missing or grid mismatch";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			if (!bt.hasBands)
			{
				why = "P11 published without P10 bands (re_have_split == 0)";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			if (bt.s4 == nullptr || bt.s4->params.w != g.gw || bt.s4->params.h != g.gh)
			{
				why = "P11 re_s4 missing or grid mismatch (required for grain level N)";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			texOut = bt;
			p11BlockOut = p11B;
			return true;
		}

		// B7 M-2 / RP-04 / HIGH-NEW-01 (REPAIR #33) / P3-OPPORTUNITY-1b: when P11 cannot serve an uncropped rebased/non-P11 plane,
		// acquire shared P10 (kP10GrainSplit) whose blocks texture carries (N, e3, e1, e2) with zero duplicate band pass.
		// E3a: on a cropped active-picture plane it asks the owner for the CROP variant of that picture rect (the lane's P10 is
		// always uncropped and never fits; CheckFit demands the same rect), so the bars never enter the grain measure.
		// E1: a deband-processed plane still reads the shared SOURCE product (keyed by sequence, high band passed through);
		// refuses only a non-rebased upstreamModified plane.
		// On uncropped 8-bit/12-bit limited-range UNORM planes, reuses Q6-normalised LaneSlot P10 and sets `fromLaneQ6Out = true`
		// so the caller scales block energies by (cu * GrainSplit::DepthScale(colorDepth))^2 (exact 0% error for R8 and R16).
		bool TryAcquireP10Blocks(const Params& params, const pl_frame& source, pl_tex luma, int w, int h, double scale, double cu,
			bool upstreamModified, bool rescaled, VpSkeleton::AcquireResult& pin, const GrainSplit::Gpu::Frame*& p10Out, bool& fromLaneQ6Out)
		{
			p10Out = nullptr;
			fromLaneQ6Out = false;
			int picBounds[4] = {};
			GrainSplit::Gpu::ActiveRect picRect;
			if (PictureBounds(params.picture, w, h, picBounds))
			{
				picRect.x0 = picBounds[0];
				picRect.y0 = picBounds[1];
				picRect.x1 = picBounds[2] + 1;
				picRect.y1 = picBounds[3] + 1;
			}
			if ((upstreamModified && !rescaled) || params.memo == nullptr || params.sequence == 0u)
				return false;
			const bool unorm1 = luma != nullptr && luma->params.format != nullptr
				&& luma->params.format->type == PL_FMT_UNORM && luma->params.format->num_components == 1;
			const int compDepth = unorm1 ? luma->params.format->component_depth[0] : 0;
			const int sampleDepth = (source.repr.bits.sample_depth > 0)
				? source.repr.bits.sample_depth
				: compDepth;
			const int bitShift = source.repr.bits.bit_shift;
			const int safeDepth = (std::max)(8, (std::min)(16, params.colorDepth));
			const bool q6DepthLayoutOk = unorm1 && source.repr.levels != PL_COLOR_LEVELS_FULL && (
				(safeDepth == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4) ||
				(safeDepth == 8 && ((compDepth == 16 && sampleDepth == 16 && bitShift == 8) ||
					(compDepth == 8 && sampleDepth == 8 && bitShift == 0))));
			constexpr double kLaneQ6CodeUnit = 64.0 / 65535.0;

			// A1 / S7 / F34 Review Point 2: ONE shared range stamp and ONE FrameSplitFormOf helper across all P10 readers.
			const uint8_t sourceRange = GrainSplit::Gpu::RangeStampOf(source.repr.levels);
			const VpSkeleton::FrameSplitForm latchedForm = GrainSplit::Gpu::FrameSplitFormOf(*params.memo, params.sequence);

			auto tryScale = [&](double candScale) -> bool {
				const int candB = GrainSplit::Gpu::BlockFor(candScale);
				const VpSkeleton::VariantKey key = GrainSplit::Gpu::VariantFor(
					w, h, candScale, safeDepth, picRect, uint8_t(0),
					sourceRange, VpSkeleton::kPlaneFormDefault, latchedForm.splitLaw);
				VpSkeleton::AcquireResult res = params.memo->Acquire(
					VpSkeleton::kP10GrainSplit, params.sequence, VpSkeleton::AcquireForm::Gpu, key);
				if (!res.Ok() || res.gpu.resource == nullptr)
					return false;
				const GrainSplit::Gpu::Frame* f = GrainSplit::Gpu::FrameOf(res);
				bool laneQ6 = false;
				if (GrainSplit::Gpu::CheckFit(f, w, h, candB, candScale, cu, 0, params.sequence, picRect) != GrainSplit::Gpu::FitResult::Fits)
				{
					if (!(res.source == VpSkeleton::AcquireSource::LaneSlot && q6DepthLayoutOk
						&& GrainSplit::Gpu::CheckFit(f, w, h, candB, candScale, kLaneQ6CodeUnit, 0, params.sequence, picRect)
							== GrainSplit::Gpu::FitResult::Fits))
						return false;
					laneQ6 = true;
				}
				if (f->blocks == nullptr || f->blocks->params.w != f->bw || f->blocks->params.h != f->bh)
					return false;
				// F34 M4: TextureRestore reads ONLY block energies (f->blocks), never pixel D.
				// When latched Multi is returned, declare that visibly via the frame pin's splitLaw check.
				pin = std::move(res);
				p10Out = f;
				fromLaneQ6Out = laneQ6;
				return true;
			};
			// A2 / F17: ONE shared luma split-scale law (>= 1.0 at <= 1080p, 2.0 at 4K, 4.0 at 8K).
			const double laneScale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
			if (params.memo->LaneBound() && tryScale(laneScale))
				return true;
			if (tryScale(scale))
				return true;
			if (!params.memo->LaneBound() && laneScale != scale && tryScale(laneScale))
				return true;
			return false;
		}
	}

	void BandWhiteShares(double scale, float& n1Share, float& n2Share, float& rhoW)
	{
		// Exact discrete 1D-separable Parseval impulse-response transfer of G1 (BandWeight) and
		// Low2 (2x2 box -> HalfBlur(sigma2) -> bilinear upsample), averaged over even/odd input phases.
		const double s1 = VpUnit::BandFromBase::kSigmaFine * scale;
		const double s2 = VpUnit::BandFromBase::kSigmaBase * scale;
		const int r1 = VpUnit::BandFromBase::BandRadius(s1);
		const int r2 = HalfRadius(s2);
		std::vector<double> w1(static_cast<size_t>(2 * r1 + 1));
		for (int k = -r1; k <= r1; ++k)
			w1[static_cast<size_t>(k + r1)] = VpUnit::BandFromBase::BandWeight(k, s1);
		std::vector<double> w2(static_cast<size_t>(2 * r2 + 1));
		for (int k = -r2; k <= r2; ++k)
			w2[static_cast<size_t>(k + r2)] = HalfWeight(k, s2);

		const int halfSpan = (std::max)(r1, 2 * r2 + 4) + 4;
		const int M = 4 * ((halfSpan + 1) / 2 * 2);
		const int c = M / 2;
		const int hn = M / 2;

		double s11Mean = 0.0, s22Mean = 0.0, s12Mean = 0.0, h10Mean = 0.0, h20Mean = 0.0;
		std::vector<double> imp(static_cast<size_t>(M), 0.0);
		std::vector<double> g1(static_cast<size_t>(M), 0.0);
		std::vector<double> hBox(static_cast<size_t>(hn), 0.0);
		std::vector<double> hBlur(static_cast<size_t>(hn), 0.0);
		std::vector<double> g2(static_cast<size_t>(M), 0.0);

		for (int phase = 0; phase < 2; ++phase)
		{
			std::fill(imp.begin(), imp.end(), 0.0);
			imp[static_cast<size_t>(c + phase)] = 1.0;
			for (int i = 0; i < M; ++i)
			{
				double acc = 0.0;
				for (int k = -r1; k <= r1; ++k)
				{
					const int idx = (std::max)(0, (std::min)(M - 1, i + k));
					acc += w1[static_cast<size_t>(k + r1)] * imp[static_cast<size_t>(idx)];
				}
				g1[static_cast<size_t>(i)] = acc;
			}
			for (int hi = 0; hi < hn; ++hi)
				hBox[static_cast<size_t>(hi)] = 0.5 * (imp[static_cast<size_t>(2 * hi)] + imp[static_cast<size_t>(2 * hi + 1)]);
			for (int hi = 0; hi < hn; ++hi)
			{
				double acc = 0.0;
				for (int k = -r2; k <= r2; ++k)
				{
					const int idx = (std::max)(0, (std::min)(hn - 1, hi + k));
					acc += w2[static_cast<size_t>(k + r2)] * hBox[static_cast<size_t>(idx)];
				}
				hBlur[static_cast<size_t>(hi)] = acc;
			}
			for (int i = 0; i < M; ++i)
			{
				const double hx = (static_cast<double>(i) + 0.5) * 0.5 - 0.5;
				const int i0 = static_cast<int>(std::floor(hx));
				const double fx = hx - static_cast<double>(i0);
				const int a = (std::max)(0, (std::min)(hn - 1, i0));
				const int b = (std::max)(0, (std::min)(hn - 1, i0 + 1));
				g2[static_cast<size_t>(i)] = hBlur[static_cast<size_t>(a)] * (1.0 - fx) + hBlur[static_cast<size_t>(b)] * fx;
			}
			double p11 = 0.0, p22 = 0.0, p12 = 0.0;
			for (int i = 0; i < M; ++i)
			{
				p11 += g1[static_cast<size_t>(i)] * g1[static_cast<size_t>(i)];
				p22 += g2[static_cast<size_t>(i)] * g2[static_cast<size_t>(i)];
				p12 += g1[static_cast<size_t>(i)] * g2[static_cast<size_t>(i)];
			}
			s11Mean += 0.5 * p11;
			s22Mean += 0.5 * p22;
			s12Mean += 0.5 * p12;
			h10Mean += 0.5 * g1[static_cast<size_t>(c + phase)];
			h20Mean += 0.5 * g2[static_cast<size_t>(c + phase)];
		}
		const double s11 = s11Mean * s11Mean;
		const double s22 = s22Mean * s22Mean;
		const double s12 = s12Mean * s12Mean;
		const double g10 = h10Mean * h10Mean;
		const double g20 = h20Mean * h20Mean;
		const double a1 = (std::max)(1e-6, 1.0 - 2.0 * g10 + s11);
		const double a2 = (std::max)(1e-6, s11 - 2.0 * s12 + s22);
		const double a12 = (std::max)(1e-6, 1.0 - 2.0 * g20 + s22);
		const double cov12 = (std::max)(0.0, 0.5 * (a12 - a1 - a2));
		n1Share = static_cast<float>(a1 / a12);
		n2Share = static_cast<float>(a2 / a12);
		rhoW = static_cast<float>(Clamp(cov12 / std::sqrt(a1 * a2), 0.0, 1.0));
	}

	std::vector<VpSkeleton::ArenaRequest> ArenaRequests(pl_gpu gpu, int planeW, int planeH, int foreignW, int foreignH, bool localSplitFallback)
	{
		std::vector<VpSkeleton::ArenaRequest> r;
		VpSkeleton::TexFormat t2{};
		if (!gpu || planeW <= 0 || planeH <= 0 ||
			!VpSkeleton::PlTexBackend::FormatOf(FloatFormat(gpu, 2), &t2))
			return r;
		auto add = [&](uint16_t scope, const char* owner, int w, int h, VpSkeleton::TexFormat f, uint8_t count) {
			VpSkeleton::ArenaRequest q;
			q.scope = scope;
			q.owner = owner;
			q.tier = VpSkeleton::Tier::T1;
			q.shape = VpSkeleton::TexShape{ uint32_t((w + 1) / 2), uint32_t((h + 1) / 2), f };
			q.count = count;
			r.push_back(q);
		};
		add(kArenaScopeApply, "texture_restore", planeW, planeH, t2, 1);
		if (localSplitFallback)
		{
			const int gsB = GrainSplit::Gpu::BlockFor(Scale(planeH));
			std::vector<VpSkeleton::ArenaRequest> gs = GrainSplit::Gpu::Splitter::ArenaRequests(gpu, planeW, planeH, gsB, GrainSplit::Storage::Compact);
			for (VpSkeleton::ArenaRequest& q : gs)
			{
				q.tier = VpSkeleton::Tier::T1;
				r.push_back(q);
			}
		}
		if (foreignW > 0 && foreignH > 0)
		{
			add(kArenaScopeForeign, "texture_restore_foreign", foreignW, foreignH, t2, 2);
		}
		return r;
	}

	namespace
	{
		uint64_t DoubleBits(double v)
		{
			uint64_t bits = 0;
			std::memcpy(&bits, &v, sizeof(bits));
			return bits;
		}

		// REP-07: per-scale/tile cached Parseval shares, Gaussian tap tables, and pass headers (zero steady-state allocs).
		struct ScaleCache
		{
			bool valid = false;
			uint64_t scaleBits = 0;
			int tile = 0;
			bool foreign = false;
			int r1 = 0, rl = 0;
			float n1Share = 0.0f, n2Share = 0.0f, rhoW = 0.0f;
			std::string fusedHHeader[2];
			std::string fusedHUnsharedHeader[2];
			std::string tiledVHeader[2];
			std::string lowVUnsharedHeader[2];
			std::string applyHeader[4];
			std::string refHeader[4];
			std::string ingestHeader[32];

			void Ensure(double scale, int tilePx, bool isForeign)
			{
				const uint64_t sb = DoubleBits(scale);
				if (valid && scaleBits == sb && tile == tilePx && foreign == isForeign)
					return;
				valid = true;
				scaleBits = sb;
				tile = tilePx;
				foreign = isForeign;

				const double fineSigma = VpUnit::BandFromBase::kSigmaFine * scale;
				r1 = VpUnit::BandFromBase::BandRadius(fineSigma);
				const std::string w1 = WeightsGlsl("w1", "R1", r1, [&](int k) { return VpUnit::BandFromBase::BandWeight(k, fineSigma); });
				const double s2 = VpUnit::BandFromBase::kSigmaBase * scale;
				const double s3 = VpUnit::BandFromBase::kSigmaLow * scale;
				const int r2 = HalfRadius(s2);
				const int r3 = HalfRadius(s3);
				rl = (std::max)(r2, r3);
				const std::string w23 = WeightsGlsl("w2", "R2", r2, [&](int k) { return HalfWeight(k, s2); }) +
					WeightsGlsl("w3", "R3", r3, [&](int k) { return HalfWeight(k, s3); });
				const std::string rlDef = "#define TR_RL " + std::to_string(rl) + "\n";
				const std::string tileDef = "#define TPX " + std::to_string(tilePx) + "\n";
				const std::string kappaDef = "#define KAPPA " + Num(kWienerKappa) + "\n";
				for (int c = 0; c < 2; ++c)
				{
					const char* pic = PictureDefGlsl(c != 0);
					fusedHHeader[c] = std::string(pic) + rlDef + FINITE_GLSL + w23 + FUSED_HALF_LOWH_HEADER;
					fusedHUnsharedHeader[c] = std::string(pic) + rlDef + FINITE_GLSL + w23;
					tiledVHeader[c] = std::string(pic) + rlDef + w23 + TILED_LOWV_HEADER;
					lowVUnsharedHeader[c] = std::string(pic) + w23;
					const std::string baseApply = (isForeign ? std::string("#define XGEO 1\n") : std::string()) +
						tileDef + kappaDef + pic + FINITE_GLSL + w1 + LOW_AT_GLSL + APPLY_HEADER;
					applyHeader[c] = baseApply;
					applyHeader[c + 2] = std::string("#define LOCAL_CLAMP 1\n") + baseApply;
				}
				for (int m = 0; m < 32; ++m)
					ingestHeader[m].clear();

				if (!isForeign)
				{
					BandWhiteShares(scale, n1Share, n2Share, rhoW);
					const float whiteSum = n1Share + n2Share;
					const float whiteW2 = n2Share / (std::max)(whiteSum, 1e-6f);
					const float whiteR21 = n2Share / (std::max)(n1Share, 1e-6f);
					const float cal2Ratio = static_cast<float>(kGrainCal2 / kGrainCal1);
					const std::string lowDef = "#define LOWN " + Num(kLowChangeNoise) + "\n";
					const std::string refTail =
						"#define GRAIN_NB " + std::to_string(kGrainNeighbourhood) +
						"\n#define WHITE_SUM " + Num(whiteSum) + "\n#define WHITE_W2 " + Num(whiteW2) +
						"\n#define WHITE_R21 " + Num(whiteR21) + "\n#define RHO_W " + Num(rhoW) + "\n#define CAL2_RATIO " + Num(cal2Ratio) +
						"\n#define EXCESS " + Num(kGrainExcess) + "\n#define GRAIN_MARGIN " + Num(kGrainMargin) +
						"\n#define GRAIN_GAIN_BOUND " + Num(kGrainGainBound) + "\n#define TEX_MARGIN " + Num(kTextureMargin) +
						"\n#define FOCUS_LO " + Num(kFocusLo) + "\n#define FOCUS_HI " + Num(kFocusHi) + "\n#define PULL_LO " + Num(kPullLo) +
						"\n#define PULL_HI " + Num(kPullHi) + "\n#define MID_LO " + Num(kMidLossLo) + "\n#define MID_HI " + Num(kMidLossHi) +
						"\n#define SIG_LO " + Num(kTextureSigLo) + "\n#define SIG_HI " + Num(kTextureSigHi) + "\n" + CARRY_GLSL + REF_HEADER;
					for (int c = 0; c < 4; ++c)
						refHeader[c] = std::string(PictureDefGlsl((c & 2) != 0)) + tileDef + ((c & 1) ? "#define FIELD 1\n" : "") + lowDef + refTail;
				}
				else
				{
					for (std::string& s : refHeader) s.clear();
				}
			}

			const std::string& IngestHeader(bool useField, bool hasPrev, bool fromP10, bool hasCrop, bool hasOrigin)
			{
				const int mask = (useField ? 1 : 0) | (hasPrev ? 2 : 0) | (fromP10 ? 4 : 0) | (hasCrop ? 8 : 0) | (hasOrigin ? 16 : 0);
				std::string& h = ingestHeader[mask];
				if (h.empty())
				{
					h = "#define TPX " + std::to_string(tile) + "\n"
						+ (useField ? "#define FIELD 1\n" : "")
						+ (hasPrev ? "#define PREV 1\n" : "")
						+ "#define HAVE_P11_S4 1\n"
						+ (fromP10 ? "#define FROM_P10_BLOCKS 1\n" : "")
						+ (hasOrigin ? "#define BLK_ORG p10_org\n" : "")
						+ PictureDefGlsl(hasCrop)
						+ LOW_PREV_FIELD_GLSL;
				}
				return h;
			}
		};

		bool DispatchLowBands(pl_gpu gpu, pl_dispatch dispatch, const ScaleCache& cache, pl_tex luma, pl_tex tmpTex, pl_tex lowTex,
			int hw, int hh, bool hasCrop, const int picBounds[4], const int picHBounds[4], bool foreignLabel)
		{
			const int cropIdx = hasCrop ? 1 : 0;
			const size_t maxShmem = gpu->glsl.max_shmem_size;
			const bool group64x4Ok = gpu->glsl.max_group_size[0] >= 64u && gpu->glsl.max_group_size[1] >= 4u
				&& gpu->glsl.max_group_threads >= 256u;
			const size_t hRowCap = maxShmem / (sizeof(float) * 4u);
			const bool useShmemH = group64x4Ok && cache.rl > 0 && hRowCap > 64u && static_cast<size_t>(cache.rl) <= (hRowCap - 64u) / 2u;
			const size_t shmemH = useShmemH ? sizeof(float) * 4u * static_cast<size_t>(64 + 2 * cache.rl) : 0u;

			const size_t vColCap = maxShmem / (sizeof(float) * 2u * 16u);
			const bool useShmemV = cache.rl > 0 && vColCap > 64u && static_cast<size_t>(cache.rl) <= (vColCap - 64u) / 2u;
			const size_t shmemV = useShmemV ? sizeof(float) * 2u * 16u * static_cast<size_t>(64 + 2 * cache.rl) : 0u;

			const pl_shader_desc dx[2] = { Sampled("src", luma), Storage("dst", tmpTex) };
			const pl_shader_desc dy[2] = { Sampled("src", tmpTex), Storage("dst", lowTex) };
			const pl_shader_var vh[2] = {
				{ pl_var_ivec4("pic_bounds"), picBounds, true },
				{ pl_var_ivec4("pic_hbounds"), picHBounds, true }
			};
			const pl_shader_var vv[1] = {
				{ pl_var_ivec4("pic_hbounds"), picHBounds, true }
			};
			const char* const halfAcrossLabel = foreignLabel ?
				"VideoProcessor texture restore: half + low bands across (other geometry)" :
				"VideoProcessor texture restore: half + low bands (across)";
			const bool okH = useShmemH
				? Pass(dispatch, halfAcrossLabel,
					cache.fusedHHeader[cropIdx], FUSED_HALF_LOWH_BODY, dx, 2, hasCrop ? vh : nullptr, hasCrop ? 2 : 0,
					(hw + 63) / 64, (hh + 3) / 4, shmemH, 64, 4)
				: Pass(dispatch, halfAcrossLabel,
					cache.fusedHUnsharedHeader[cropIdx], FUSED_HALF_LOWH_UNSHARED_BODY, dx, 2, hasCrop ? vh : nullptr, hasCrop ? 2 : 0,
					(hw + 15) / 16, (hh + 15) / 16, 0, 16, 16);
			if (!okH)
				return false;
			return useShmemV
				? Pass(dispatch, foreignLabel ? "VideoProcessor texture restore: low bands down (other geometry)" : "VideoProcessor texture restore: low bands (down)",
					cache.tiledVHeader[cropIdx], TILED_LOWV_BODY, dy, 2, hasCrop ? vv : nullptr, hasCrop ? 1 : 0,
					(hw + 15) / 16, (hh + 63) / 64, shmemV, 16, 16)
				: Pass(dispatch, foreignLabel ? "VideoProcessor texture restore: low bands down (other geometry)" : "VideoProcessor texture restore: low bands (down)",
					cache.lowVUnsharedHeader[cropIdx], LOWV_BODY, dy, 2, hasCrop ? vv : nullptr, hasCrop ? 1 : 0,
					(hw + 15) / 16, (hh + 15) / 16, 0, 16, 16);
		}
	}

	struct Module::Impl
	{
		pl_gpu ownerGpu = nullptr;
		pl_tex out = nullptr, tmp = nullptr, low[2] = {};
		pl_tex lowRepeat = nullptr;                                    // a repeat's own low bands (F7)
		pl_tex fOut = nullptr, fTmp = nullptr, fLow = nullptr;         // ApplyForeign's
		pl_tex statsA = nullptr, grain = nullptr, ref[2] = {}, gains = nullptr;
		GrainSplit::Gpu::Splitter localSplit;   // B7 M-2 / RP-04: visible fallback on purely rebased planes without shared P10
		ScaleCache applyCache;                  // REP-07: main-geometry cached weights / Parseval shares / pass headers
		ScaleCache foreignCache;                // REP-07: separate foreign-geometry cache (no crossfade thrash)
		int cur = 0;                // low / ref of the last frame that advanced
		bool have = false, forget = false;
		uint64_t sequence = 0;
		int w = 0, h = 0, tile = 0, tw = 0, th = 0;
		bool hasCrop = false;
		int picBounds[4] = {};
	};

	Module::~Module()
	{
		// Textures belong to the gpu (Release); only the bookkeeping is freed here.
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "texture_restore", kReferenceHz);
		delete impl;
	}

	void Module::Forget()
	{
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "texture_restore", kReferenceHz);
		softWatch.Forget();   // cut_soft_reset M3: a stage that starts over judges confirmation afresh
		// GF-P5 S5: a stage that starts over has no scene verdict yet: no stale scene-judge fallback or keep on the status line.
		sceneUnavailable = false;
		sceneWhy = nullptr;
		lastHistoryKeep = 1.0f;
		if (impl) impl->forget = true;
	}

	uint64_t Module::HistorySequence() const { return impl && impl->have && !impl->forget ? impl->sequence : 0; }
	unsigned long long Module::P11EnergyHits() const { return p11EnergyHits; }
	unsigned long long Module::P11EnergyFallbacks() const { return p11EnergyFallbacks; }
	unsigned long long Module::LocalSplitRuns() const { return localSplitRuns; }
	unsigned long long Module::PulseYields() const { return pulseYields; }
	bool Module::LastYieldedToPulse() const { return lastYieldedToPulse; }
	const std::string& Module::LastP11EnergyFallback() const { return lastP11EnergyFallback; }
	unsigned long long Module::SceneVectorVetoes() const { return sceneVectorVetoes; }

	bool Module::HoldsTextures() const
	{
		// The Impl owns every texture (including the local split's); Release() deletes it, so its presence is "holds".
		return impl != nullptr;
	}

	void Module::Release(pl_gpu gpu)
	{
		if (impl && gpu && (!impl->ownerGpu || impl->ownerGpu == gpu))
		{
			impl->localSplit.Release(gpu);
			for (pl_tex* t : { &impl->out, &impl->tmp, &impl->low[0], &impl->low[1], &impl->statsA,
				&impl->grain, &impl->ref[0], &impl->ref[1], &impl->gains,
				&impl->lowRepeat, &impl->fOut, &impl->fTmp, &impl->fLow })
				if (*t) pl_tex_destroy(gpu, t);
		}
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "texture_restore", kReferenceHz);
		delete impl;
		impl = nullptr;
	}

	bool Module::ApplyForeign(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result)
	{
		error.clear();
		scratchShort = false;
		if (!gpu || !dispatch || source.num_planes <= 0)
		{
			error = "nothing to restore";
			return false;
		}
		if (!(EffectiveCap(params.cap) > 1.0))
		{
			result = source;   // cap 1.0: the input itself, as Apply
			return true;
		}
		if (!impl || !impl->have || impl->forget || !impl->gains || (impl->ownerGpu && impl->ownerGpu != gpu))
		{
			error = "no gains held";
			return false;
		}
		const pl_tex luma = source.planes[0].texture;
		if (!luma || !luma->params.sampleable || !pl_color_system_is_ycbcr_like(source.repr.sys) ||
			source.planes[0].component_mapping[0] != PL_CHANNEL_Y)
		{
			error = "plane 0 is not luma";
			++failures;
			return false;
		}
		Impl& m = *impl;
		const int w = luma->params.w, h = luma->params.h;
		const double scale = Scale(params.planeLines > 0.0 ? params.planeLines : h);
		const int hw = (w + 1) / 2, hh = (h + 1) / 2;
		const pl_fmt f2 = FloatFormat(gpu, 2);
		ArenaScopeGuard guard(params.arena, kArenaScopeForeign);
		pl_tex fTmpTex = nullptr, fLowTex = nullptr;
		if (params.arena)
		{
			// The private temporaries of the non-arena path are not used any more: free them.
			for (pl_tex* t : { &m.fTmp, &m.fLow })
				if (*t) pl_tex_destroy(gpu, t);
			if (!Ensure(gpu, m.fOut, w, h, StorableLike(gpu, luma->params.format), true))
			{
				error = "no float texture for the other geometry";
				++failures;
				return false;
			}
			VpSkeleton::TexFormat t2{};
			if (VpSkeleton::PlTexBackend::FormatOf(f2, &t2))
			{
				const VpSkeleton::TexShape s2{ uint32_t(hw), uint32_t(hh), t2 };
				fTmpTex = params.arena->Acquire("texture_restore_foreign", s2);
				fLowTex = params.arena->Acquire("texture_restore_foreign", s2);
			}
			if (!fTmpTex || !fLowTex)
			{
				error = "scratch memory short (texture restore, other geometry)";
				scratchShort = true;
				++failures;
				return false;
			}
		}
		else
		{
			if (!Ensure(gpu, m.fOut, w, h, StorableLike(gpu, luma->params.format), true) ||
				!Ensure(gpu, m.fTmp, hw, hh, f2) || !Ensure(gpu, m.fLow, hw, hh, f2))
			{
				error = "no float texture for the other geometry";
				++failures;
				return false;
			}
			fTmpTex = m.fTmp;
			fLowTex = m.fLow;
		}
		const int safeDepth = (std::max)(8, (std::min)(16, params.colorDepth));
		const double cu = VpvGpu::CodeUnit(luma, source.repr.bits, safeDepth);
		m.foreignCache.Ensure(scale, m.tile, true);
		int picBounds[4] = {};
		const bool hasCrop = PictureBounds(params.picture, w, h, picBounds);
		const int picHBounds[4] = { picBounds[0] / 2, picBounds[1] / 2, picBounds[2] / 2, picBounds[3] / 2 };
		if (!DispatchLowBands(gpu, dispatch, m.foreignCache, luma, fTmpTex, fLowTex, hw, hh, hasCrop, picBounds, picHBounds, true))
		{
			error = "the low band passes failed";
			++failures;
			return false;
		}
		{
			// The decided tile size (the gains' grid), this picture's own bands.
			const float eps = static_cast<float>(kEnergyEps * cu * cu);
			const float ratio[2] = { static_cast<float>(m.w) / w, static_cast<float>(m.h) / h };
			const int aw = 18, aa = aw + 2 * m.foreignCache.r1;
			const size_t shmem = sizeof(float) * (aa * aa + aa * aw + aw * aw);
			const pl_shader_desc d[4] = { Sampled("src", luma), Sampled("low", fLowTex), Sampled("gains", m.gains), Storage("dst", m.fOut) };
			pl_shader_var v[3];
			int nv = 0;
			v[nv++] = { pl_var_float("eps"), &eps, true };
			v[nv++] = { pl_var_vec2("tile_ratio"), ratio, true };
			if (hasCrop)
				v[nv++] = { pl_var_ivec4("pic_bounds"), picBounds, true };
			if (!Pass(dispatch, "VideoProcessor texture restore (other geometry)", m.foreignCache.applyHeader[(hasCrop ? 1 : 0) + (params.localExtremaClamp ? 2 : 0)],
				APPLY_BODY, d, 4, v, nv, (w + 15) / 16, (h + 15) / 16, shmem))
			{
				error = "the apply pass failed";
				++failures;
				return false;
			}
		}
		pl_frame frame = source;
		VpvGpu::AnchorOutputFrameBitEncoding(luma, frame.repr.bits);
		frame.planes[0].texture = m.fOut;
		result = frame;
		return true;
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result, bool upstreamModified)
	{
		error.clear();
		scratchShort = false;
		lastYieldedToPulse = false;
		if (!gpu || !dispatch || source.num_planes <= 0)
		{
			error = "nothing to restore";
			return false;
		}
		auto clearHeld = [&]() { if (impl) impl->forget = true; if (rateNotice.InFallback()) GeneralRate::NoteFallback(rateNotice, true, "texture_restore", kReferenceHz); sceneUnavailable = false; sceneWhy = nullptr; };
		const double cap = EffectiveCap(params.cap);
		if (!(cap > 1.0))
		{
			// cap 1.0: the input itself, bit for bit; the references restart when it rises.
			// W23-IR-B1: clear sceneUnavailable so "texture restore scene judge" does not stay stuck when cap == 1.0.
			clearHeld();
			result = source;
			return true;
		}
		const pl_tex luma = source.planes[0].texture;
		if (!luma || !luma->params.sampleable)
		{
			error = "the luma plane is not sampleable";
			++failures;
			return false;
		}
		if (!pl_color_system_is_ycbcr_like(source.repr.sys) || source.planes[0].component_mapping[0] != PL_CHANNEL_Y)
		{
			error = "plane 0 is not luma";
			++failures;
			return false;
		}
		if (impl && impl->ownerGpu && impl->ownerGpu != gpu)
		{
			// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
			delete impl;
			impl = nullptr;
		}
		if (!impl) impl = new Impl();
		Impl& m = *impl;
		m.ownerGpu = gpu;
		const int w = luma->params.w, h = luma->params.h;
		const double scale = Scale(params.planeLines > 0.0 ? params.planeLines : h);
		const int T = TilePx(scale);
		const int tw = (w + T - 1) / T, th = (h + T - 1) / T;
		int picBounds[4] = {};
		const bool hasCrop = PictureBounds(params.picture, w, h, picBounds);
		const bool sameCrop = (hasCrop == m.hasCrop) &&
			(!hasCrop || (picBounds[0] == m.picBounds[0] && picBounds[1] == m.picBounds[1] &&
			              picBounds[2] == m.picBounds[2] && picBounds[3] == m.picBounds[3]));
		const bool sameSize = m.have && w == m.w && h == m.h && T == m.tile && sameCrop;
		const bool repeat = sameSize && !m.forget && params.sequence != 0 && params.sequence == m.sequence;
		const bool restartAll = !repeat && (!m.have || !sameSize || m.forget || params.sequence == 0 || params.sequence != m.sequence + 1);
		// One code of the signal in the plane texture's normalised units (shared VpvGpu::CodeUnit).
		const int safeDepth = (std::max)(8, (std::min)(16, params.colorDepth));
		const double cu = VpvGpu::CodeUnit(luma, source.repr.bits, safeDepth);
		// W6-CARBON BLOCKER-01 + B7 M-2 (REPAIR #33): acquire shared P11 (with re_s4) or, on cropped/rebased planes
		// where P11 does not span the plane, post-rebase/active-picture P10 (kP10GrainSplit blocks) BEFORE allocating
		// any textures or dispatching any GPU passes. When an upstream entrance stage (deband/pulse) processed the
		// plane, read the shared SOURCE products (E1) and never re-estimate grain from a processed plane. After detail pulse
		// this frame yields (same fine bands; not a fallback: no fallback counter, no fallback text).
		if (params.pulseRan)
		{
			clearHeld();
			++pulseYields;
			lastYieldedToPulse = true;
			lastP11EnergyFallback.clear();
			result = source;
			return true;
		}
		const int hw = (w + 1) / 2, hh = (h + 1) / 2;
		const pl_fmt f4 = FloatFormat(gpu, 4), f2 = FloatFormat(gpu, 2);
		const int next = repeat ? m.cur : 1 - m.cur;
		const int picHBounds[4] = { picBounds[0] / 2, picBounds[1] / 2, picBounds[2] / 2, picBounds[3] / 2 };

		VpSkeleton::AcquireResult memoP11;
		VpLaneProducts::P11BandTextures p11Tex;
		const GrainSplit::Gpu::Frame* p10Frame = nullptr;
		bool p10FromLaneQ6 = false;
		int p11Block = 0;
		std::string p11Why;
		std::string localSplitFallbackReason;
		bool usedLocalSplit = false;
		bool reusedLocalLow = false;
		pl_tex localLowTarget = nullptr;
		if (!repeat)
		{
			const bool rescaled = (params.fieldScale != 1.0 || (params.fieldScaleX > 0.0 && params.fieldScaleX != 1.0));
			const bool useP11 = TryAcquireP11Bands(params, w, h, upstreamModified, memoP11, p11Tex, p11Block, p11Why);
			bool useP10 = false;
			if (!useP11 || p11Tex.s4 == nullptr)
			{
				memoP11 = VpSkeleton::AcquireResult();
				// E3a: a cropped picture asks for the P10 crop variant of its PictureBounds rect (inside TryAcquireP10Blocks).
				useP10 = TryAcquireP10Blocks(params, source, luma, w, h, scale, cu, upstreamModified, rescaled, memoP11, p10Frame, p10FromLaneQ6);
			}
			const bool memoHasP10Source = params.memo != nullptr && params.sequence != 0u
				&& (params.memo->LaneBound() || params.memo->HasOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu));
			const bool allowLocalSplit = !params.upstreamProcessed && !(upstreamModified && !rescaled)
				&& ((hasCrop && memoHasP10Source) || (upstreamModified && rescaled));
			if ((!useP11 || p11Tex.s4 == nullptr) && !useP10 && allowLocalSplit)
			{
				// B7 M-2 / RP-04 / HIGH-NEW-01: active-picture cropped plane (shared P11/P10 span full frame with no
				// crop axis) or purely rebased plane without shared post-rebase P10. Run on-plane GrainSplit honoring
				// PictureBounds and params.arena using Compact storage (TextureRestore reads only blocks, avoiding the
				// rgba32f Full split texture; ChooseStorage downgrades float planes cleanly) as a visible fallback
				// (counted in p11EnergyFallbacks below; never a silent hit).
				GrainSplit::Params gsLaw = GrainSplit::DefaultParams();
				gsLaw.sourceBits = safeDepth;
				GrainSplit::Gpu::Options gsOpts;
				gsOpts.storage = GrainSplit::Storage::Compact;
				gsOpts.seq = params.sequence;
				gsOpts.arena = params.arena;
				if (hasCrop)
				{
					gsOpts.activeX0 = picBounds[0];
					gsOpts.activeY0 = picBounds[1];
					gsOpts.activeX1 = picBounds[2] + 1;
					gsOpts.activeY1 = picBounds[3] + 1;
				}
				// P3-OPPORTUNITY-2: on UNORM planes (guaranteed finite), capture localSplit's half-res (Gb, G6)
				// directly so TextureRestore skips its own FUSED_HALF_LOWH + TILED_LOWV blur passes.
				// Float planes keep TextureRestore's tr_finite-guarded low-band pass.
				const bool canReuseLocalLow = (luma->params.format != nullptr && luma->params.format->type != PL_FMT_FLOAT && f2 != nullptr);
				if (canReuseLocalLow)
				{
					if (params.arena)
					{
						if (Ensure(gpu, m.low[next], hw, hh, f2))
							localLowTarget = m.low[next];
					}
					else
					{
						if (Ensure(gpu, m.tmp, hw, hh, f2))
							localLowTarget = m.tmp;
					}
					gsOpts.targets.low = localLowTarget;
				}
				const int gsB = GrainSplit::Gpu::BlockFor(scale);
				++localSplitRuns;
				if (!m.localSplit.Compute(gpu, dispatch, luma, 0, cu, scale, gsB, gsLaw, gsOpts))
				{
					if (m.localSplit.ScratchShort())
						scratchShort = true;
					++p11EnergyFallbacks;
					lastP11EnergyFallback = std::string("on-plane GrainSplit fallback failed (")
						+ (hasCrop ? (rescaled ? "cropped+rebased" : "cropped") : "rebased")
						+ "): " + m.localSplit.LastError();
					error = m.localSplit.LastError();
					++failures;
					m.have = false;
					return false;
				}
				p10Frame = &m.localSplit.Out();
				useP10 = (p10Frame != nullptr && p10Frame->blocks != nullptr);
				usedLocalSplit = useP10;
				reusedLocalLow = (usedLocalSplit && localLowTarget != nullptr && p10Frame->low == localLowTarget);
				if (usedLocalSplit)
				{
					localSplitFallbackReason = hasCrop
						? (rescaled
							? "on-plane GrainSplit fallback (active-picture crop + rebased; shared P11/P10 uncropped)"
							: "on-plane GrainSplit fallback (active-picture crop; shared P11/P10 uncropped)")
						: "on-plane GrainSplit fallback (rebased, no shared P10)";
				}
			}
			if ((!useP11 || p11Tex.s4 == nullptr) && !useP10)
			{
				clearHeld();
				++p11EnergyFallbacks;
				lastP11EnergyFallback = useP11 ? "P11 re_s4 absent: inactive (neutral gain; shared P11 unavailable)" : p11Why;
				if (params.upstreamProcessed)
					lastP11EnergyFallback = "shared P11/P10 unavailable and the plane was processed upstream (no re-estimate)";
				result = source;
				return true;
			}
		}
		auto fail = [&](const char* what) {
			error = what;
			++failures;
			m.have = false;   // the next frame restarts
			return false;
		};
		if (!Ensure(gpu, m.out, w, h, StorableLike(gpu, luma->params.format), true))
			return fail("no storable texture for the luma plane");
		ArenaScopeGuard guard(params.arena, kArenaScopeApply);
		pl_tex tmpTex = nullptr;
		if (params.arena)
		{
			if (m.tmp) pl_tex_destroy(gpu, &m.tmp);   // the private temporary of the non-arena path: free it
			if (!Ensure(gpu, m.low[0], hw, hh, f2) || !Ensure(gpu, m.low[1], hw, hh, f2))
				return fail("no float texture for the low bands");
			VpSkeleton::TexFormat t2{};
			if (VpSkeleton::PlTexBackend::FormatOf(f2, &t2))
				tmpTex = params.arena->Acquire("texture_restore", VpSkeleton::TexShape{ uint32_t(hw), uint32_t(hh), t2 });
			if (!tmpTex)
			{
				scratchShort = true;
				return fail("scratch memory short (texture restore)");
			}
		}
		else
		{
			if (!Ensure(gpu, m.tmp, hw, hh, f2) || !Ensure(gpu, m.low[0], hw, hh, f2) || !Ensure(gpu, m.low[1], hw, hh, f2))
				return fail("no float texture for the low bands");
			tmpTex = m.tmp;
		}
		if (!Ensure(gpu, m.statsA, tw, th, f4) ||
			!Ensure(gpu, m.grain, tw, th, f4) || !Ensure(gpu, m.ref[0], tw, th, f4) || !Ensure(gpu, m.ref[1], tw, th, f4) ||
			!Ensure(gpu, m.gains, tw, th, f4))
			return fail("no float texture for the tile statistics");
		// (A repeat implies m.have: `repeat` needs sameSize, which needs m.have, and `fail` returns.)

		m.applyCache.Ensure(scale, T, false);

		// The frame's own textures: a new frame writes the other set and reads the previous one;
		// a repeat reuses its frame's gains with its own low bands (hunt 3 F7: its picture may be
		// another one, and m.low[m.cur] stays the one the next new frame compares against).
		if (repeat && !Ensure(gpu, m.lowRepeat, hw, hh, f2))
			return fail("no float texture for the low bands");
		const pl_tex low = repeat ? m.lowRepeat : m.low[next];

		// 1-2: the half-resolution low bands (either rescaled from localSplit's low or fused HALF+LOWH + tiled LOWV).
		if (reusedLocalLow)
		{
			const int gx = (hw + 15) / 16, gy = (hh + 15) / 16;
			const float lowScale = static_cast<float>(cu);
			const pl_shader_var lv[1] = { { pl_var_float("low_scale"), &lowScale, true } };
			if (localLowTarget == low)
			{
				const pl_shader_desc ds[2] = { Sampled("src", low), Storage("dst", tmpTex) };
				const pl_shader_desc dc[2] = { Sampled("src", tmpTex), Storage("dst", low) };
				if (!Pass(dispatch, "VideoProcessor texture restore: scale reused low bands", "", SCALE_LOW_BODY, ds, 2, lv, 1, gx, gy, 0) ||
					!Pass(dispatch, "VideoProcessor texture restore: copy reused low bands", "", COPY_LOW_BODY, dc, 2, nullptr, 0, gx, gy, 0))
					return fail("the low band passes failed");
			}
			else
			{
				const pl_shader_desc ds[2] = { Sampled("src", localLowTarget), Storage("dst", low) };
				if (!Pass(dispatch, "VideoProcessor texture restore: scale reused low bands", "", SCALE_LOW_BODY, ds, 2, lv, 1, gx, gy, 0))
					return fail("the low band passes failed");
			}
		}
		else if (!DispatchLowBands(gpu, dispatch, m.applyCache, luma, tmpTex, low, hw, hh, hasCrop, picBounds, picHBounds, false))
		{
			return fail("the low band passes failed");
		}

		if (!repeat)
		{
			const double eight = EightBitStep(safeDepth);
			const double allowCodes = MeanAllowanceCodes(params.bitrateQuality, safeDepth);
			const float allow2 = static_cast<float>(allowCodes * allowCodes * cu * cu);
			// The cut / fade verdict: the shared judge's, from the scene group (U7 over P4; registered fix D8). A frame with no
			// readable group restarts (no private fallback) and is counted. U7 v3: a fade is a partial reset: the references (energies)
			// (energies, old.xyz) are reduced by the frame's fade keep squared, one more decay step (fade_keep2 below; the focus ratio
			// old.w is contrast-free and keeps its own decay); a fade group without a keep restarts, shown.
			// cut_soft_reset (Params::softReset): a soft reset takes the SAME keep path (historyKeep = SoftResetKeep), counted apart.
			bool sceneRestart = false;
			double historyKeep2 = 1.0;
			if (!restartAll)
			{
				const VpDetailRestore::SceneRestartAnswer scene = VpDetailRestore::SceneRestartOf(params.sequence, params.sceneReader,
					params.softReset, params.vectorVeto, params.vectorTrustReader, params.memo);
				sceneRestart = scene.restart;
				sceneUnavailable = !scene.fromRecord || scene.fadeWithoutKeep;
				sceneWhy = scene.fadeWithoutKeep ? VpDetailRestore::SceneFadeWithoutKeepWhy() : nullptr;
				if (!scene.fromRecord)
					++sceneMissing;
				if (scene.fadeWithoutKeep)
					++sceneFadeRestarts;
				if (scene.vectorVetoed)
					++sceneVectorVetoes;
				if (scene.fadePartial || scene.softPartial)
					historyKeep2 = static_cast<double>(scene.historyKeep) * scene.historyKeep;
				if (scene.fadePartial)
					++scenePartials;
				if (scene.softPartial)
				{
					++sceneSoftResets;
					sceneSoftStrengthSum += scene.strength;
				}
				softWatch.Note(scene);   // M3: provisional groups only = the switch is inert, shown on the status line
				lastHistoryKeep = scene.historyKeep;
			}
			else
			{
				// GF-P5 S5: a self-restart frame (restartAll) asks no scene verdict: the last frame's is not carried over.
				sceneUnavailable = false;
				sceneWhy = nullptr;
				lastHistoryKeep = 0.0f;
			}
			const float restartF = restartAll || sceneRestart ? 1.0f : 0.0f;
			const float fg = static_cast<float>(std::pow(kGrainFloorCodes8 * eight * cu, 2.0));
			const float ft = static_cast<float>(std::pow(kTextureFloorCodes8 * eight * cu, 2.0));
			GeneralRate::NoteFallback(rateNotice, params.sourceHz > 0.0, "texture_restore", kReferenceHz);
			const float dec = static_cast<float>(Decay(params.sourceHz));
			const float fadeKeep2 = static_cast<float>(historyKeep2);   // U7 v3: the fade keep^2 on the energies (1 off a fade)
			const float sigFloor = static_cast<float>(std::pow(CodingNoiseCodes8(params.bitrateQuality) * eight * cu, 2.0));
			const float capF = static_cast<float>(cap);
			const double fsY = (std::isfinite(params.fieldScale) && params.fieldScale > 0.0) ? params.fieldScale : 1.0;
			const double fsX = (std::isfinite(params.fieldScaleX) && params.fieldScaleX > 0.0) ? params.fieldScaleX : fsY;
			const float toField[2] = { static_cast<float>(fsX), static_cast<float>(fsY) };
			const bool useField = params.field != nullptr && !restartAll;

			const float n1Share = m.applyCache.n1Share;
			const float n2Share = m.applyCache.n2Share;

			// 4-5: Band energies and grain level N from shared P11 (kP11RegionBlockStats: re_s2 + re_s4),
			// shared active-picture/post-rebase P10 (kP10GrainSplit blocks), or visible on-plane GrainSplit
			// fallback when a purely rebased frame has no shared P10 on memo (Rule 4: never silently claim a hit).
			{
				if (usedLocalSplit)
				{
					++p11EnergyFallbacks;
					lastP11EnergyFallback = localSplitFallbackReason;
				}
				else
				{
					m.localSplit.Release(gpu);
					++p11EnergyHits;
					// F34 M4: visibly declare when TextureRestore receives a Multi-latched P10 frame (reads blocks only).
					lastP11EnergyFallback = (p10Frame != nullptr && p10Frame->HasMultiFrameSplit())
						? std::string("texture restore: blocks only (multi-frame pixel D not consumed)")
						: std::string();
				}
				const bool fromP10 = (p10Frame != nullptr);
				const int planeSz[2] = { w, h };
				const int p11Grid[2] = { fromP10 ? p10Frame->bw : p11Tex.s2->params.w, fromP10 ? p10Frame->bh : p11Tex.s2->params.h };
				const int blkSize = fromP10 ? p10Frame->B : p11Block;
				const double codeStep = fromP10
					? (p10FromLaneQ6 ? (cu * GrainSplit::DepthScale(safeDepth)) : p10Frame->codeUnit)
					: (cu * std::pow(2.0, safeDepth - 10));
				const float p11EScale = static_cast<float>(codeStep * codeStep);
				// B2: a crop P10 split's blocks start at its rect origin; plane splits and the P11 grid keep the plane-anchored lattice.
				const GrainSplit::Gpu::ActiveRect p10Org = fromP10 ? GrainSplit::Gpu::BlockOrigin(*p10Frame) : GrainSplit::Gpu::ActiveRect{};
				const bool hasOrigin = hasCrop && (p10Org.x0 != 0 || p10Org.y0 != 0);
				const int p10OrgPx[2] = { p10Org.x0, p10Org.y0 };
				const std::string& header = m.applyCache.IngestHeader(useField, !restartAll, fromP10, hasCrop, hasOrigin);
				pl_shader_desc d[7];
				int nd = 0;
				if (fromP10)
				{
					d[nd++] = Sampled("p10_blocks", p10Frame->blocks);
				}
				else
				{
					d[nd++] = Sampled("p11_s2", p11Tex.s2);
					d[nd++] = Sampled("p11_s4", p11Tex.s4);
				}
				d[nd++] = Sampled("low", low);
				d[nd++] = Storage("stats_a", m.statsA);
				d[nd++] = Storage("grain_out", m.grain);
				if (!restartAll) d[nd++] = Sampled("low_prev", m.low[m.cur]);
				if (useField) d[nd++] = Sampled("field", params.field);
				pl_shader_var v[9];
				int nv = 0;
				v[nv++] = { pl_var_ivec2("plane_sz"), planeSz, true };
				v[nv++] = { pl_var_ivec2("p11_grid"), p11Grid, true };
				v[nv++] = { pl_var_int("p11_block"), &blkSize, true };
				v[nv++] = { pl_var_float("p11_e_scale"), &p11EScale, true };
				v[nv++] = { pl_var_float("n1_share"), &n1Share, true };
				v[nv++] = { pl_var_float("n2_share"), &n2Share, true };
				if (useField) v[nv++] = { pl_var_vec2("to_field"), toField, true };
				if (hasCrop) v[nv++] = { pl_var_ivec4("pic_bounds"), picBounds, true };
				if (hasOrigin) v[nv++] = { pl_var_ivec2("p10_org"), p10OrgPx, true };
				if (!Pass(dispatch, fromP10 ? "VideoProcessor texture restore: P10 band energies" : "VideoProcessor texture restore: P11 band energies",
					header, P11_INGEST_BODY, d, nd, v, nv,
					(tw + 15) / 16, (th + 15) / 16, 0))
					return fail("the P11 band energy pass failed");
			}
			// 6: REF (restart_all passed directly as a uniform; legacy 1x1 FRAME pass retired).
			{
				pl_shader_desc d[6];
				int nd = 0;
				d[nd++] = Sampled("stats_cur", m.statsA);
				d[nd++] = Sampled("grain", m.grain);
				d[nd++] = Sampled("ref_old", m.ref[m.cur]);
				d[nd++] = Storage("ref_out", m.ref[next]);
				d[nd++] = Storage("gains_out", m.gains);
				if (useField) d[nd++] = Sampled("field", params.field);
				const int refSz[2] = { w, h };
				pl_shader_var v[11];
				int nv = 0;
				v[nv++] = { pl_var_float("restart_all"), &restartF, true };
				v[nv++] = { pl_var_float("allow2"), &allow2, true };
				v[nv++] = { pl_var_float("fade_keep2"), &fadeKeep2, true };
				v[nv++] = { pl_var_float("fg"), &fg, true };
				v[nv++] = { pl_var_float("ft"), &ft, true };
				v[nv++] = { pl_var_float("dec"), &dec, true };
				v[nv++] = { pl_var_float("cap"), &capF, true };
				v[nv++] = { pl_var_float("sig_floor"), &sigFloor, true };
				v[nv++] = { pl_var_ivec2("plane_sz"), refSz, true };
				if (useField) v[nv++] = { pl_var_vec2("to_field"), toField, true };
				if (hasCrop) v[nv++] = { pl_var_ivec4("pic_bounds"), picBounds, true };
				if (!Pass(dispatch, "VideoProcessor texture restore: references and gains", m.applyCache.refHeader[(useField ? 1 : 0) + (hasCrop ? 2 : 0)],
					REF_BODY, d, nd, v, nv, (tw + 15) / 16, (th + 15) / 16, 0))
					return fail("the reference pass failed");
			}
		}

		// 7: APPLY.
		{
			const float eps = static_cast<float>(kEnergyEps * cu * cu);
			const int aw = 18, aa = aw + 2 * m.applyCache.r1;
			const size_t shmem = sizeof(float) * (aa * aa + aa * aw + aw * aw);
			const pl_shader_desc d[4] = { Sampled("src", luma), Sampled("low", low), Sampled("gains", m.gains), Storage("dst", m.out) };
			pl_shader_var v[2];
			int nv = 0;
			v[nv++] = { pl_var_float("eps"), &eps, true };
			if (hasCrop)
				v[nv++] = { pl_var_ivec4("pic_bounds"), picBounds, true };
			const int applyIdx = (hasCrop ? 1 : 0) + (params.localExtremaClamp ? 2 : 0);
			if (!Pass(dispatch, "VideoProcessor texture restore", m.applyCache.applyHeader[applyIdx],
				APPLY_BODY, d, 4, v, nv, (w + 15) / 16, (h + 15) / 16, shmem))
				return fail("the apply pass failed");
		}

		if (!repeat)
		{
			m.cur = next;
			m.sequence = params.sequence;
			m.have = true;
			m.forget = false;
			m.w = w;
			m.h = h;
			m.tile = T;
			m.tw = tw;
			m.th = th;
			m.hasCrop = hasCrop;
			for (int i = 0; i < 4; ++i)
				m.picBounds[i] = hasCrop ? picBounds[i] : 0;
		}
		++frames;
		pl_frame frame = source;
		VpvGpu::AnchorOutputFrameBitEncoding(luma, frame.repr.bits);
		frame.planes[0].texture = m.out;
		result = frame;
		return true;
	}

	namespace
	{
		CpuBandResult AcquireCpuBandForKey(const std::vector<float>& plane, int w, int h, const VpUnit::BandMemo::BandKey& key,
			VpSkeleton::SkeletonMemo* memo, uint64_t seq)
		{
			CpuBandResult out;
			if (w <= 0 || h <= 0)
			{
				out.fallbackReason = "empty plane dimensions";
				return out;
			}
			const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(h);
			if (memo != nullptr && seq != 0u)
			{
				if (!VpUnit::BandMemo::Encodable(key))
				{
					out.fallbackReason = "band key outside BandMemo codec (factor/eps)";
				}
				else
				{
					const VpSkeleton::AcquireResult res = memo->Acquire(
						VpSkeleton::kBandMemo, seq, VpSkeleton::AcquireForm::Cpu, VpUnit::BandMemo::ToVariant(key));
					if (res.Ok() && res.cpu != nullptr && res.cpuBytes == expected * sizeof(float))
					{
						out.samples.resize(expected);
						std::memcpy(out.samples.data(), res.cpu, res.cpuBytes);
						out.fromBandMemo = true;
						return out;
					}
					const std::string detail = memo->LastFallbackCause(VpSkeleton::kBandMemo);
					out.fallbackReason = std::string("kBandMemo CPU unavailable (") + VpSkeleton::Token(res.cause)
						+ (detail.empty() ? ")" : ": " + detail + ")");
				}
			}
			else
			{
				out.fallbackReason = memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
			}
			if (plane.size() == expected)
				out.samples = VpUnit::BandMemo::CpuBand<float>(plane, w, h, key);
			return out;
		}
	}

	CpuBandResult AcquireFineCpuBand(const std::vector<float>& plane, int w, int h, double scale,
		VpSkeleton::SkeletonMemo* memo, uint64_t seq)
	{
		VpUnit::BandMemo::BandKey key;
		key.resolution = VpUnit::BandMemo::Stage::Full;
		key.width = w > 0 ? static_cast<uint32_t>(w) : 0u;
		key.height = h > 0 ? static_cast<uint32_t>(h) : 0u;
		key.sigmaPx = VpUnit::BandFromBase::kSigmaFine * scale;
		key.law = VpUnit::BandMemo::Law::Taps;
		key.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
		key.factor = 3.0;
		key.minOne = true;
		key.eps = 0.0;
		return AcquireCpuBandForKey(plane, w, h, key, memo, seq);
	}

	CpuBandResult AcquireHalfCpuBand(const std::vector<float>& halfPlane, int hw, int hh, double fullSigmaPx,
		VpSkeleton::SkeletonMemo* memo, uint64_t seq)
	{
		VpUnit::BandMemo::BandKey key;
		key.resolution = VpUnit::BandMemo::Stage::Half;
		key.width = hw > 0 ? static_cast<uint32_t>(hw) : 0u;
		key.height = hh > 0 ? static_cast<uint32_t>(hh) : 0u;
		key.sigmaPx = VpUnit::BandFromBase::HalfSigma(fullSigmaPx);
		key.law = VpUnit::BandMemo::Law::Taps;
		key.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
		key.factor = 3.5;
		key.minOne = true;
		key.eps = 1e-9;
		return AcquireCpuBandForKey(halfPlane, hw, hh, key, memo, seq);
	}
}
