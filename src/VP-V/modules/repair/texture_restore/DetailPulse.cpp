// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>

#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

// detail_pulse_stabilise (DetailPulse.h has the maths). Three compute passes per new source
// frame, two of them at the plane's resolution:
//  1. measure (one 16 x 16 workgroup per 32 x 32 tile): the plane's codes around the tile and
//     the 2x2 boxes around its half-resolution block go into shared memory; the fine Gaussian
//     and the wide half-resolution low band are done there (separable); the tile's band
//     energies, low-band mean and spread, untrusted share and veto weight are written.
//  2. reduce (one workgroup): the frame's energies from the tiles, the cut and fade checks,
//     the reference from the ring, the gains; the frame's entry into the ring.
//  3. apply (one workgroup per 32 x 32 block): the bands of the picture being drawn (both,
//     in shared memory, as the measure pass has them), the gains times the tile weight
//     (bilinear between tile centres), added to the source sample.
// A repeat runs the apply pass alone, with the stored decision and the bands of the picture
// it is given (hunt 3 F6: a Stage B phase picture, a gap fill or a de-judder extra is another
// picture than A; A's stored low band on it was a ghost of A). A picture of another geometry
// (the crossfade's path being left) reads the tile weights at the same picture position.
// One-plane RGB (hunt 3 F8 / F9): the luma of R, G, B in the source's codes, the same delta on
// all three. The CPU keeps only which ring slot is whose and how many consecutive frames stand
// behind it; every value lives on the GPU (no readback).
// detail_pulse_fast (default on; Params::fast, off = the passes above): a low band pass at half
// resolution first (once per picture, into an fp32 texture), then the measure, reduce and
// apply passes reading it back; a repeat or another geometry runs the low band pass and the
// apply pass. See "detail_pulse_fast" below and docs/agent-reports/detail-pulse-perf.md.
namespace DetailPulse
{
	namespace
	{
		// Shared by the measure and apply passes: SW x SW codes around the 32 x 32 block
		// (fine band), RB x RB half-resolution boxes around its 16 x 16 half block and the
		// separable low band on them, HL x HL low-band texels (the half block and a one-texel
		// border: the bilinear read-back of every pixel of the block).
		const char* const BAND_HEADER = R"GLSL(
#define BLK 32
#define HB 16
#define SW (BLK + 2 * R1)
#define HL (HB + 2)
#define RB (HL + 2 * VPU_BAND_FROM_BASE_R)
shared float sy[SW * SW];
shared float sh[SW * BLK];
shared float slow[HL * HL];
shared float rd[1024];

// W23-IR-L1: FXC-safe non-finite input guard so NaN/Inf texels cannot poison ring/EMA tile state.
float dp_finite(float x)
{
    uint u = floatBitsToUint(x);
    return ((u & 0x7F800000u) == 0x7F800000u) ? 0.0 : x;
}

// The plane's code at p: the luma plane's sample, or (one-plane RGB) the luma of R, G, B in
// the source's codes.
float code_at(ivec2 p)
{
#ifdef DP_RGB
    vec4 t = texelFetch(src, p, 0);
    return dp_finite(luma_mul * dot(t.rgb, luma_w) + luma_add);
#else
    return dp_finite(code_scale * texelFetch(src, p, 0).r);
#endif
}

// The fine band's vertical half on this block's pixel o (sh holds the horizontal half).
float fine_at(ivec2 o)
{
    float a = 0.0;
    for (int k = -R1; k <= R1; k++)
        a += fw(k) * sh[(o.y + R1 + k) * BLK + o.x];
    return a;
}

// The low band at the block's pixel o: bilinear in slow at (o + 0.5) / 2 (GrainModel::LowAt).
float low_at(ivec2 o)
{
    vec2 g = (vec2(o) + 0.5) * 0.5 - 0.5;
    ivec2 i0 = ivec2(floor(g));
    vec2 f = g - vec2(i0);
    ivec2 j = i0 + ivec2(1);
    float top = slow[j.y * HL + j.x] * (1.0 - f.x) + slow[j.y * HL + j.x + 1] * f.x;
    float bottom = slow[(j.y + 1) * HL + j.x] * (1.0 - f.x) + slow[(j.y + 1) * HL + j.x + 1] * f.x;
    return top * (1.0 - f.y) + bottom * f.y;
}

// The sum over the workgroup (every invocation gets it).
vec4 reduce4(vec4 v)
{
    uint li = gl_LocalInvocationIndex;
    barrier();
    rd[li * 4u] = v.x;
    rd[li * 4u + 1u] = v.y;
    rd[li * 4u + 2u] = v.z;
    rd[li * 4u + 3u] = v.w;
    barrier();
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (li < s) {
            rd[li * 4u] += rd[(li + s) * 4u];
            rd[li * 4u + 1u] += rd[(li + s) * 4u + 1u];
            rd[li * 4u + 2u] += rd[(li + s) * 4u + 2u];
            rd[li * 4u + 3u] += rd[(li + s) * 4u + 3u];
        }
        barrier();
    }
    return vec4(rd[0], rd[1], rd[2], rd[3]);
}

// The block's codes (and their horizontal fine half) into shared memory.
void load_block(ivec2 origin, ivec2 hi)
{
    uint li = gl_LocalInvocationIndex;
    for (int i = int(li); i < SW * SW; i += 256)
        sy[i] = code_at(clamp(origin - ivec2(R1) + ivec2(i % SW, i / SW), PIC_LO(hi), PIC_HI(hi)));
    barrier();
    for (int i = int(li); i < SW * BLK; i += 256) {
        int r = i / BLK, c = i % BLK;
        float a = 0.0;
        for (int k = -R1; k <= R1; k++)
            a += fw(k) * sy[r * SW + c + R1 + k];
        sh[i] = a;
    }
}
)GLSL";

		// The half-resolution low band around a block's half block, in shared memory (the
		// measure and the apply pass: every pass reads the picture it is given).
		const char* const LOW_HEADER = R"GLSL(
shared float sbox[RB * RB];
shared float shor[RB * HL];

// slow = the low band over the half block qb and a one-texel border (GrainModel::Low: the
// 2x2 boxes at the clamped half-resolution positions, then the separable Gaussian, edges
// clamped at each step). Ends without a barrier: the caller's next one covers slow.
void load_low(ivec2 qb, ivec2 hi, ivec2 hhi)
{
    uint li = gl_LocalInvocationIndex;
    ivec2 ob = qb - ivec2(1 + VPU_BAND_FROM_BASE_R);
    for (int i = int(li); i < RB * RB; i += 256) {
        ivec2 b = clamp(ob + ivec2(i % RB, i / RB), ivec2(0), hhi) * 2;
        sbox[i] = vpu_half_luma_mean4(code_at(clamp(b, PIC_LO(hi), PIC_HI(hi))), code_at(clamp(b + ivec2(1, 0), PIC_LO(hi), PIC_HI(hi))),
                                      code_at(clamp(b + ivec2(0, 1), PIC_LO(hi), PIC_HI(hi))), code_at(clamp(b + ivec2(1, 1), PIC_LO(hi), PIC_HI(hi))));
    }
    barrier();
    for (int i = int(li); i < RB * HL; i += 256) {
        int r = i / HL, c = i % HL;
        int x = clamp(qb.x - 1 + c, 0, hhi.x) - ob.x;
        float a = 0.0;
        for (int k = -VPU_BAND_FROM_BASE_R; k <= VPU_BAND_FROM_BASE_R; k++)
            a += vpu_band_from_base_w(k) * sbox[r * RB + x + k];
        shor[i] = a;
    }
    barrier();
    for (int i = int(li); i < HL * HL; i += 256) {
        int r = i / HL, c = i % HL;
        int y = clamp(qb.y - 1 + r, 0, hhi.y) - ob.y;
        float a = 0.0;
        for (int k = -VPU_BAND_FROM_BASE_R; k <= VPU_BAND_FROM_BASE_R; k++)
            a += vpu_band_from_base_w(k) * shor[(y + k) * HL + c];
        slow[i] = a;
    }
}
)GLSL";

		const char* const MEASURE_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 sz = textureSize(src, 0);
ivec2 hi = sz - ivec2(1);
ivec2 hsz = (sz + ivec2(1)) / 2;
ivec2 hhi = hsz - ivec2(1);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 origin = blk * BLK;
ivec2 qb = blk * HB;
load_low(qb, hi, hhi);
load_block(origin, hi);
barrier();
// The bands' energies over this invocation's 2 x 2 pixels.
vec4 acc = vec4(0.0);   // D1^2, D2^2, pixels, untrusted pixels
for (int q = 0; q < 4; q++) {
    ivec2 o = lid * 2 + ivec2(q & 1, q >> 1);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y && PIC_IN(p)) {
        float g1 = fine_at(o);
        float d1 = sy[(o.y + R1) * SW + o.x + R1] - g1;
        float d2 = g1 - low_at(o);
        acc += vec4(d1 * d1, d2 * d2, 1.0, 0.0);
    }
}
#ifdef FIELD
// The de-judder's block under the centre of this invocation's 2 x 2 cell (by its pixels).
if (acc.z > 0.0) {
    vec2 lp = vec2(origin + lid * 2 + ivec2(1)) * to_field;
    ivec2 fs = textureSize(field, 0);
    vec4 f = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0);
    if (!(((floatBitsToUint(f.z) & 0x7f800000u) != 0x7f800000u) && (f.z > trust_min)))
        acc.w = acc.z;
}
#endif
// The low band over the half block: mean and spread (about the block's centre texel).
ivec2 hl = ivec2(int(li % 16u), int(li / 16u));
ivec2 hq = qb + hl;
float shift = slow[9 * HL + 9];
vec4 hacc = vec4(0.0);
if (hq.x < hsz.x && hq.y < hsz.y && PIC_HALF_IN(hq)) {
    float l = slow[(hl.y + 1) * HL + hl.x + 1];
    hacc = vec4(l - shift, (l - shift) * (l - shift), 1.0, 0.0);
}
vec4 tot = reduce4(acc);
vec4 htot = reduce4(hacc);
#define TILE_PIXELS tot.z
if (li == 0u) {
    float n = max(tot.z, 1.0);
    float hn = max(htot.z, 1.0);
    float e1_tile = tot.x / n;
    float e2_tile = tot.y / n;
    float hm = htot.x / hn;
    float mean_l = shift + hm;
    float var_l = htot.y / hn - hm * hm;
    bool e_ok = all(notEqual(floatBitsToUint(vec2(e1_tile, e2_tile)) & uvec2(0x7f800000u), uvec2(0x7f800000u)));
    bool l_ok = ((floatBitsToUint(mean_l) & 0x7f800000u) != 0x7f800000u) && ((floatBitsToUint(var_l) & 0x7f800000u) != 0x7f800000u);
    if (!e_ok) { e1_tile = 0.0; e2_tile = 0.0; }
    if (!l_ok) { mean_l = 0.0; var_l = 0.0; }
    float spread = sqrt(max(var_l, 0.0));
    imageStore(stats_out, blk, vec4(e1_tile, e2_tile, mean_l, spread));
    float u = tot.w / n;
    float change = 0.0;
    float w = 1.0;
    float measurable = (e_ok && l_ok) ? 1.0 : 0.0;
#ifdef PREV
    vec4 pv = texelFetch(prev_stats, blk, 0);
    bool pv_ok = all(notEqual(floatBitsToUint(pv) & uvec4(0x7f800000u), uvec4(0x7f800000u)));
    if (pv_ok && l_ok) {
        change = max(abs(mean_l - pv.z), abs(spread - pv.w));
        // A tile whose band energy jumped (either way) since the previous frame shows new content
        // (an edge moving in, a flash): left out of the frame's energy.
        float en = e1_tile + e2_tile, ep = pv.x + pv.y;
        if (!e_ok || en > energy_jump * ep || ep > energy_jump * en)
            measurable = 0.0;
    } else {
        measurable = 0.0;
    }
#endif
#ifdef FIELD
    w = 1.0 - smoothstep(0.0, untrusted_share, u);
#elif defined(PREV)
    w = 1.0 - smoothstep(veto_codes, 2.0 * veto_codes, change);
#endif
#ifdef PICT
    if (TILE_PIXELS == 0.0) {
        // A tile wholly in the bars: not in the frame's statistics. Weight 1 (no veto: its
        // change is not picture evidence), so the picture pixels beside it interpolate between
        // their own tiles' weights and 1, as when bar tiles measured as static before.
        w = 1.0;
        u = 0.0;
        change = 0.0;
        measurable = -1.0;
    }
#endif
    imageStore(weight_out, blk, vec4(w, u, change, measurable));
}
)GLSL";

		// One workgroup: the frame from the tiles, then (thread 0) the decision.
		const char* const REDUCE_HEADER = R"GLSL(
shared float rd[1024];
vec4 reduce4(vec4 v)
{
    uint li = gl_LocalInvocationIndex;
    barrier();
    rd[li * 4u] = v.x;
    rd[li * 4u + 1u] = v.y;
    rd[li * 4u + 2u] = v.z;
    rd[li * 4u + 3u] = v.w;
    barrier();
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (li < s) {
            rd[li * 4u] += rd[(li + s) * 4u];
            rd[li * 4u + 1u] += rd[(li + s) * 4u + 1u];
            rd[li * 4u + 2u] += rd[(li + s) * 4u + 2u];
            rd[li * 4u + 3u] += rd[(li + s) * 4u + 3u];
        }
        barrier();
    }
    return vec4(rd[0], rd[1], rd[2], rd[3]);
}
bool dp_is_finite(float x)
{
    return (floatBitsToUint(x) & 0x7f800000u) != 0x7f800000u;
}
bool dp_is_finite2(vec2 v)
{
    return all(notEqual(floatBitsToUint(v) & uvec2(0x7f800000u), uvec2(0x7f800000u)));
}
float gain_law(float r, float e, float lim)
{
    if (!dp_is_finite(r) || !dp_is_finite(e) || !(e > 0.0))
        return 1.0;
    float q = r / e;
    if (q <= 1.0 + dead_zone)
        return 1.0;
    return clamp(sqrt(q / (1.0 + dead_zone)), 1.0, lim);
}
)GLSL";

		const char* const REDUCE_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 nt = textureSize(stats_in, 0);
int n = nt.x * nt.y;
vec4 a1 = vec4(0.0), a2 = vec4(0.0);
for (int i = int(li); i < n; i += 256) {
    ivec2 t = ivec2(i % nt.x, i / nt.x);
    vec4 s = texelFetch(stats_in, t, 0);
    vec4 b = texelFetch(weight_in, t, 0);
    bool s_xy_ok = dp_is_finite2(s.xy) && dp_is_finite(s.x + s.y);
    if (s_xy_ok && s.x + s.y >= floor_energy && b.x >= 0.5 && b.w > 0.5)
        a1 += vec4(s.x, s.y, 1.0, 0.0);
    if (b.w > -0.5 && dp_is_finite(s.z))
        a2 += vec4(s.z, 0.0, 0.0, 1.0);
}
vec4 t1 = reduce4(a1);
vec4 t2 = reduce4(a2);
float m1 = dp_is_finite(t1.x) ? (t1.x / max(t1.z, 1.0)) : 0.0;
float m2 = dp_is_finite(t1.y) ? (t1.y / max(t1.z, 1.0)) : 0.0;
vec4 a3 = vec4(0.0);
for (int i = int(li); i < n; i += 256) {
    ivec2 t = ivec2(i % nt.x, i / nt.x);
    vec4 s = texelFetch(stats_in, t, 0);
    vec4 b = texelFetch(weight_in, t, 0);
    bool s_xy_ok = dp_is_finite2(s.xy) && dp_is_finite(s.x + s.y);
    if (s_xy_ok && s.x + s.y >= floor_energy && b.x >= 0.5 && b.w > 0.5) {
        float wx = dp_is_finite(winsorise * m1) ? min(s.x, winsorise * m1) : s.x;
        float wy = dp_is_finite(winsorise * m2) ? min(s.y, winsorise * m2) : s.y;
        a3 += vec4(wx, wy, 0.0, 0.0);
    }
}
vec4 t3 = reduce4(a3);
if (li == 0u) {
    bool measured = t1.z > 0.0 && dp_is_finite2(t3.xy);
    float e1 = measured ? t3.x / t1.z : 0.0;
    float e2 = measured ? t3.y / t1.z : 0.0;
    if (!dp_is_finite2(vec2(e1, e2))) { e1 = 0.0; e2 = 0.0; measured = false; }
    float my = dp_is_finite(t2.x) ? (t2.x / max(t2.w, 1.0)) : 0.0;
    if (!dp_is_finite(my)) my = 0.0;
#ifdef AHEAD
    imageStore(ring, ivec2(RING + 1, 0), vec4(e1, e2, my, measured ? 1.0 : 0.0));
#else
    // The cut verdict is the shared judge's (scene_restart, from the P4 scene group); no private judge here. A fade is no
    // restart (U7 v3 partial reset): a reference of age j is scaled by the product of the fade keeps squared (e holds energies)
    // of the j frames after it, i.e. this frame's fade_keep2 and the keep2 each newer ring slot stored in row 1 when it was
    // written: exactly the history the fade has reduced. The look-ahead reference takes this frame's step; 1 = none.
    bool restart = n_valid == 0 || scene_restart > 0;
    vec2 e = vec2(e1, e2);
    vec2 r = e;
    if (!restart) {
        float dec = 1.0;
        float kp = dp_is_finite(fade_keep2) ? fade_keep2 : 1.0;   // the keep2 of the frame after the reference (this frame first)
        for (int j = 1; j <= n_use; j++) {
            vec4 s = imageLoad(ring, ivec2((cur + RING - j) % RING, 0));
            dec *= decay * kp;
            if (!dp_is_finite(s.w) || s.w < 0.5)
                break;
            if (dp_is_finite2(s.xy) && dp_is_finite(dec))
                r = max(r, s.xy * dec);
            if (s.w > 1.5)
                break;
            float nextKp = imageLoad(ring, ivec2((cur + RING - j) % RING, 1)).x;   // that slot's own keep2, for the next older reference
            kp = dp_is_finite(nextKp) ? nextKp : 1.0;
        }
        if (ahead_valid > 0) {
            vec4 a = imageLoad(ring, ivec2(RING + 1, 0));
            if (dp_is_finite(a.w) && a.w >= 0.5 && dp_is_finite2(a.xy) && dp_is_finite(a.x + a.y)) {
                float ra = (a.x + a.y) / max(e1 + e2, 1e-20);
                if (dp_is_finite(ra) && ra <= ahead_ratio && ra * ahead_ratio >= 1.0)
                    r = max(r, a.xy * decay * ahead_keep2);
            }
        }
    }
    vec2 g = vec2(1.0);
    if (!restart && measured) {
        // P-TD E4: fine band carries white grain directly -> bounded by fine_cap = min(cap, 1 + grain_bound)
        // without ever being starved by g.y. Subtract white-grain reference spillover grain_share.z * max(r.x - e.x, 0)
        // from (r.y - e.y) so a grain burst in d1 never induces a spurious mid-band boost in d2, and enforce the
        // exact combined white-grain impulse bound (g.x - 1)*c1 + (g.y - 1)*c2 <= grain_bound*(c1 + c2) < grain_bound
        // on g.y (gives <= 1 + grain_bound when g.x is at fine_cap, and full cap when g.x == 1 on clean mid-band texture).
        float c1 = max(grain_share.x, 1e-6);
        float c2 = max(grain_share.y, 1e-6);
        float gx = gain_law(r.x, e.x, fine_cap);
        float r2_sig = e.y + max((r.y - e.y) - grain_share.z * max(r.x - e.x, 0.0), 0.0);
        float rem_y = max(0.0, grain_bound * (c1 + c2) - max(gx - 1.0, 0.0) * c1);
        float mid_cap = min(cap, 1.0 + rem_y / c2);
        float gy = gain_law(r2_sig, e.y, mid_cap);
        g = vec2(gx, gy);
    }
    imageStore(ring, ivec2(cur, 0), vec4(e1, e2, my, restart ? 2.0 : 1.0));
    imageStore(ring, ivec2(cur, 1), vec4(restart ? 1.0 : fade_keep2, 0.0, 0.0, 0.0));   // U7 v3: this frame's keep2 (row 1)
    imageStore(ring, ivec2(RING, 0), vec4(g, restart ? 1.0 : 0.0, 0.0));
#endif
}
)GLSL";

		const char* const APPLY_HEADER = R"GLSL(
shared float stile[9];
)GLSL";

		const char* const APPLY_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 sz = textureSize(src, 0);
ivec2 hi = sz - ivec2(1);
ivec2 hhi = (sz + ivec2(1)) / 2 - ivec2(1);
ivec2 nt = textureSize(weight_in, 0);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 origin = blk * BLK;
ivec2 qb = blk * HB;
#ifndef XGEO
if (li < 9u)
    stile[li] = texelFetch(weight_in, clamp(blk - ivec2(1) + ivec2(int(li % 3u), int(li / 3u)), ivec2(0), nt - ivec2(1)), 0).x;
#endif
// This picture's own bands (hunt 3 F6): its low band, then its codes and the fine band.
load_low(qb, hi, hhi);
load_block(origin, hi);
barrier();
vec2 gm = texelFetch(ring, ivec2(RING, 0), 0).xy - vec2(1.0);
for (int q = 0; q < 4; q++) {
    ivec2 o = lid * 2 + ivec2(q & 1, q >> 1);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y) {
#ifdef PICT
        if (!PIC_IN(p)) {
            // Outside the active picture (the bars): the source sample, untouched.
#ifdef DP_RGB
            imageStore(dst, p, texelFetch(src, p, 0));
#else
            imageStore(dst, p, vec4(texelFetch(src, p, 0).r, 0.0, 0.0, 1.0));
#endif
            continue;
        }
#endif
        float g1 = fine_at(o);
        float d1 = sy[(o.y + R1) * SW + o.x + R1] - g1;
        float d2 = g1 - low_at(o);
#ifdef XGEO
        // Another geometry: the decided tile grid at the same picture position (decided plane
        // px = this plane px x tile_ratio), bilinear between tile centres (edges clamped).
        vec2 tp = (vec2(p) + 0.5) * tile_ratio / float(BLK) - 0.5;
        ivec2 t0 = ivec2(floor(tp));
        vec2 tf = tp - vec2(t0);
        ivec2 a = clamp(t0, ivec2(0), nt - ivec2(1));
        ivec2 b = clamp(t0 + ivec2(1), ivec2(0), nt - ivec2(1));
        float top = texelFetch(weight_in, a, 0).x * (1.0 - tf.x) + texelFetch(weight_in, ivec2(b.x, a.y), 0).x * tf.x;
        float bottom = texelFetch(weight_in, ivec2(a.x, b.y), 0).x * (1.0 - tf.x) + texelFetch(weight_in, b, 0).x * tf.x;
#else
        // The tile weight, bilinear between tile centres (edges clamped).
        vec2 tp = (vec2(p) + 0.5) / float(BLK) - 0.5;
        ivec2 t0 = ivec2(floor(tp));
        vec2 tf = tp - vec2(t0);
        ivec2 a = clamp(t0, ivec2(0), nt - ivec2(1)) - blk + ivec2(1);
        ivec2 b = clamp(t0 + ivec2(1), ivec2(0), nt - ivec2(1)) - blk + ivec2(1);
        float top = stile[a.y * 3 + a.x] * (1.0 - tf.x) + stile[a.y * 3 + b.x] * tf.x;
        float bottom = stile[b.y * 3 + a.x] * (1.0 - tf.x) + stile[b.y * 3 + b.x] * tf.x;
#endif
        float w = top * (1.0 - tf.y) + bottom * tf.y;
        float delta = w * (gm.x * d1 + gm.y * d2);
#ifdef LOCAL_CLAMP
        {
            int yc = o.y + R1, xc = o.x + R1;
            float y0 = sy[yc * SW + xc];
            float y_lo = y0, y_hi = y0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    float yn = sy[(yc + dy) * SW + (xc + dx)];
                    y_lo = min(y_lo, yn);
                    y_hi = max(y_hi, yn);
                }
            delta = clamp(y0 + delta, y_lo, y_hi) - y0;
        }
#endif
        if ((floatBitsToUint(delta) & 0x7f800000u) == 0x7f800000u) delta = 0.0;
        // Added to the source sample itself: a gain of 1 gives it back exactly.
#ifdef DP_RGB
        // The same delta on R, G and B: the luma moves by it, Cb and Cr stay.
        vec4 t = texelFetch(src, p, 0);
        imageStore(dst, p, vec4(t.rgb + vec3(delta / luma_mul), t.a));
#else
        imageStore(dst, p, vec4(texelFetch(src, p, 0).r + delta / code_scale, 0.0, 0.0, 1.0));
#endif
    }
}
)GLSL";

		// ---- detail_pulse_fast (2026-10-18): the same maths, fewer reads and less repeated work ----
		//  - The low band has its own pass at half resolution (32 x 32 texels per workgroup, so
		//    its Gaussian's border is read 1.7 times per texel instead of 3), once per picture into
		//    an fp32 texture; the measure and apply passes read their 18 x 18 texels back. The
		//    value at a position is computed exactly as before (the 2x2 box at the clamped half
		//    position, the separable Gaussian at clamped positions, the same order of sums).
		//  - The plane's codes come in 2 x 2 quads by textureGather (one read for four codes;
		//    clamp-to-edge addressing = code_at's clamped positions).
		//  - The filters run register-blocked with literal weights (a thread computes 8 adjacent
		//    horizontal or 4 adjacent vertical outputs from shared memory with odd row pitches),
		//    each output's sum in the original order.
		//  - The measure pass's sums: three strided steps instead of two 9-step trees (another
		//    fp32 summation order: the tile energies move by ~1e-7 relative).
		//  - An apply block whose gains are exactly 1 or whose tile weights are all exactly 0 is
		//    a copy of the source (the delta is exactly 0 there): dead zone, restart, untrusted.
		// Shared memory: one array carved by offsets; the reduction scratch reuses the codes'.
		constexpr int kLowTile = 32;   // LT in the low pass
		const char* const QUAD_FUNCS = R"GLSL(
float dp_finite(float x)
{
    uint u = floatBitsToUint(x);
    return ((u & 0x7F800000u) == 0x7F800000u) ? 0.0 : x;
}

float code_at(ivec2 p)
{
#ifdef DP_RGB
    vec4 t = texelFetch(src, p, 0);
    return dp_finite(luma_mul * dot(t.rgb, luma_w) + luma_add);
#else
    return dp_finite(code_scale * texelFetch(src, p, 0).r);
#endif
}

// The codes of the 2 x 2 texels from p: (0,0), (1,0), (0,1), (1,1).
vec4 quad_codes(ivec2 p, vec2 isz)
{
#ifdef PICT
    // A quad crossing the active picture's edge: the codes clamped to the picture (the edge
    // acts as the plane's border); a quad inside it reads as before.
    if (any(lessThan(p, PIC_LO(p))) || any(greaterThan(p + ivec2(1), PIC_HI(p))))
        return vec4(code_at(clamp(p, PIC_LO(p), PIC_HI(p))), code_at(clamp(p + ivec2(1, 0), PIC_LO(p), PIC_HI(p))),
                    code_at(clamp(p + ivec2(0, 1), PIC_LO(p), PIC_HI(p))), code_at(clamp(p + ivec2(1, 1), PIC_LO(p), PIC_HI(p))));
#endif
#ifdef GATHER
    vec2 uv = vec2(p + ivec2(1)) * isz;
#ifdef DP_RGB
    vec4 r = textureGather(src, uv, 0);
    vec4 g = textureGather(src, uv, 1);
    vec4 b = textureGather(src, uv, 2);
    // textureGather: x (0,1), y (1,1), z (1,0), w (0,0)
    return vec4(dp_finite(luma_mul * dot(vec3(r.w, g.w, b.w), luma_w) + luma_add),
                dp_finite(luma_mul * dot(vec3(r.z, g.z, b.z), luma_w) + luma_add),
                dp_finite(luma_mul * dot(vec3(r.x, g.x, b.x), luma_w) + luma_add),
                dp_finite(luma_mul * dot(vec3(r.y, g.y, b.y), luma_w) + luma_add));
#else
    vec4 t = textureGather(src, uv, 0);
    return vec4(dp_finite(code_scale * t.w), dp_finite(code_scale * t.z), dp_finite(code_scale * t.x), dp_finite(code_scale * t.y));
#endif
#else
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    return vec4(code_at(clamp(p, PIC_LO(hi), PIC_HI(hi))), code_at(clamp(p + ivec2(1, 0), PIC_LO(hi), PIC_HI(hi))),
                code_at(clamp(p + ivec2(0, 1), PIC_LO(hi), PIC_HI(hi))), code_at(clamp(p + ivec2(1, 1), PIC_LO(hi), PIC_HI(hi))));
#endif
}
)GLSL";

		// The low band pass: LT x LT half-resolution texels per workgroup.
		const char* const LOW_HEADER_FAST = R"GLSL(
#define LT 32
#define LR (LT + 2 * GP_R)
// Odd row pitches (a warp reading down a column hits 32 banks).
#define LRP (LR + 1)
#define LTP (LT + 1)
#define O_HOR (LR * LRP)
shared float sm[LR * LRP + LR * LTP];
)GLSL";

		const char* const LOW_BODY_FAST = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 sz = textureSize(src, 0);
vec2 isz = vec2(1.0) / vec2(sz);
ivec2 hsz = (sz + ivec2(1)) / 2;
ivec2 hhi = hsz - ivec2(1);
ivec2 q0 = ivec2(gl_WorkGroupID.xy) * LT;
ivec2 ob = q0 - ivec2(GP_R);
// The 2x2 boxes at the clamped half-resolution positions (GrainModel::Low).
for (int i = int(li); i < LR * LR; i += 256) {
    vec4 q = quad_codes(clamp(ob + ivec2(i % LR, i / LR), ivec2(0), hhi) * 2, isz);
    sm[(i / LR) * LRP + i % LR] = vpu_half_luma_mean4(q.x, q.y, q.z, q.w);
}
barrier();
// The horizontal Gaussian on every box row, at this block's columns: a thread per row and 8
// columns (LR * LT / 8 <= 256 items).
for (int i = int(li); i < LR * (LT / 8); i += 256) {
    int r = i % LR, g = i / LR;
    gp_across8(r * LRP + 8 * g, O_HOR + r * LTP + 8 * g);
}
barrier();
// The vertical Gaussian (the low band): a thread per column and 4 rows.
{
    int c = int(li % 32u), r0 = 4 * int(li / 32u);
    vec4 l = gp_down4(O_HOR + r0 * LTP + c);
    for (int k = 0; k < 4; k++) {
        ivec2 p = q0 + ivec2(c, r0 + k);
        if (p.x < hsz.x && p.y < hsz.y)
            imageStore(low_out, p, vec4(l[k], 0.0, 0.0, 1.0));
    }
}
)GLSL";

		const char* const BAND_DECL_FAST = R"GLSL(
#define BLK 32
#define HB 16
#define SW (BLK + 2 * R1)
#define HL (HB + 2)
// Odd row pitches: a warp reading down a column (one row per lane) hits 32 banks.
#define SWP (SW + 1)
#define BLKP (BLK + 1)
#define O_SY 0
#define O_SH (O_SY + SW * SWP)
#define O_SLOW (O_SH + SW * BLKP)
shared float sm[O_SLOW + HL * HL];
)GLSL";

		const char* const BAND_FUNCS_FAST = R"GLSL(
// The low band around the half block qb (and a one-texel border), from the low pass.
void low_fetch(ivec2 qb, ivec2 hhi, int n)
{
#if defined(LOW_NORMALISED) && defined(PICT)
    ivec2 hlo = clamp((ivec2(pic_rect.xy) + ivec2(1)) / 2, ivec2(0), hhi);
    ivec2 hhi_pic = clamp((ivec2(pic_rect.zw) + ivec2(1)) / 2 - ivec2(1), hlo, hhi);
#endif
    for (int i = int(gl_LocalInvocationIndex); i < n; i += 256)
#if defined(LOW_NORMALISED) && defined(PICT)
        sm[O_SLOW + i] = dp_finite(code_scale * texelFetch(low_in, clamp(qb - ivec2(1) + ivec2(i % HL, i / HL), hlo, hhi_pic), 0).r);
#elif defined(LOW_NORMALISED)
        sm[O_SLOW + i] = dp_finite(code_scale * texelFetch(low_in, clamp(qb - ivec2(1) + ivec2(i % HL, i / HL), ivec2(0), hhi), 0).r);
#else
        sm[O_SLOW + i] = dp_finite(texelFetch(low_in, clamp(qb - ivec2(1) + ivec2(i % HL, i / HL), ivec2(0), hhi), 0).r);
#endif
}
// The block's codes by quads.
void block_codes(ivec2 origin, vec2 isz, int n)
{
    for (int i = int(gl_LocalInvocationIndex); i < n; i += 256) {
        int gx = i % (SW / 2), gy = i / (SW / 2);
        vec4 q = quad_codes(origin - ivec2(R1) + 2 * ivec2(gx, gy), isz);
        int b = O_SY + 2 * gy * SWP + 2 * gx;
        sm[b] = q.x;
        sm[b + 1] = q.y;
        sm[b + SWP] = q.z;
        sm[b + SWP + 1] = q.w;
    }
}
// Their horizontal fine half: a thread per row and 8 columns (n = SW * BLK / 8 <= 256, or 0).
void block_across(int n)
{
    for (int i = int(gl_LocalInvocationIndex); i < n; i += 256) {
        int r = i % SW, g = i / SW;
        across8(O_SY + r * SWP + 8 * g, O_SH + r * BLKP + 8 * g);
    }
}
// The bands of this thread's 4 pixels: column x, rows y0 .. y0 + 3 (y0 a multiple of 4). The
// same arithmetic per pixel as before (fine: the vertical sum in the same order; low: the
// bilinear read-back with its weights 0.75 / 0.25), the shared loads held in registers.
void bands4(int x, int y0, out vec4 d1, out vec4 d2)
{
    vec4 g1 = fine4(O_SH + y0 * BLKP + x);
    float gx = (float(x) + 0.5) * 0.5 - 0.5;
    int ix = int(floor(gx));
    float fx = gx - float(ix);
    int b = O_SLOW + (y0 / 2) * HL + ix + 1;
    float h0 = sm[b] * (1.0 - fx) + sm[b + 1] * fx;
    float h1 = sm[b + HL] * (1.0 - fx) + sm[b + HL + 1] * fx;
    float h2 = sm[b + 2 * HL] * (1.0 - fx) + sm[b + 2 * HL + 1] * fx;
    float h3 = sm[b + 3 * HL] * (1.0 - fx) + sm[b + 3 * HL + 1] * fx;
    vec4 low = vec4(h0 * (1.0 - 0.75) + h1 * 0.75, h1 * (1.0 - 0.25) + h2 * 0.25,
                    h1 * (1.0 - 0.75) + h2 * 0.75, h2 * (1.0 - 0.25) + h3 * 0.25);
    int c = O_SY + (y0 + R1) * SWP + x + R1;
    vec4 y = vec4(sm[c], sm[c + SWP], sm[c + 2 * SWP], sm[c + 3 * SWP]);
    d1 = y - g1;
    d2 = g1 - low;
}
)GLSL";

		const char* const FAST_MEASURE_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 sz = textureSize(src, 0);
vec2 isz = vec2(1.0) / vec2(sz);
ivec2 hsz = (sz + ivec2(1)) / 2;
ivec2 hhi = hsz - ivec2(1);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 origin = blk * BLK;
ivec2 qb = blk * HB;
low_fetch(qb, hhi, HL * HL);
block_codes(origin, isz, (SW / 2) * (SW / 2));
barrier();
block_across(SW * (BLK / 8));
barrier();
// A warp reads 32 px rows of the block (no shared-memory bank conflicts), each thread a column
// of 4 rows.
vec4 acc = vec4(0.0);   // D1^2, D2^2, pixels, untrusted pixels
#ifdef FIELD
ivec2 fs = textureSize(field, 0);
#endif
int px = int(li % 32u), py0 = 4 * int(li / 32u);
vec4 d1s, d2s;
bands4(px, py0, d1s, d2s);
for (int q = 0; q < 4; q++) {
    ivec2 o = ivec2(px, py0 + q);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y && PIC_IN(p)) {
        float d1 = d1s[q];
        float d2 = d2s[q];
        float untrusted = 0.0;
#ifdef FIELD
        // The de-judder's block under the centre of the pixel's 2 x 2 cell (as before).
        vec2 lp = vec2(origin + (o / 2) * 2 + ivec2(1)) * to_field;
        float fz = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0).z;
        if (!(((floatBitsToUint(fz) & 0x7f800000u) != 0x7f800000u) && (fz > trust_min)))
            untrusted = 1.0;
#endif
        acc += vec4(d1 * d1, d2 * d2, 1.0, untrusted);
    }
}
ivec2 hl = ivec2(int(li % 16u), int(li / 16u));
ivec2 hq = qb + hl;
float shift = sm[O_SLOW + 9 * HL + 9];
vec4 hacc = vec4(0.0);
if (hq.x < hsz.x && hq.y < hsz.y && PIC_HALF_IN(hq)) {
    float l = sm[O_SLOW + (hl.y + 1) * HL + hl.x + 1];
    hacc = vec4(l - shift, (l - shift) * (l - shift), 1.0, 0.0);
}
// The sums over the workgroup: 5 values (d1^2, d2^2, untrusted, low - shift, its square) in
// three strided steps (3 barriers instead of a 9-step tree); the pixel counts are the tile's
// own sizes. fp32 sums in another order than the original tree's (well inside fp32 for 1024
// terms; the gains differ by ~1e-7 at most).
barrier();
sm[li] = acc.x;
sm[256u + li] = acc.y;
sm[512u + li] = acc.w;
sm[768u + li] = hacc.x;
sm[1024u + li] = hacc.y;
barrier();
if (li < 160u) {
    uint b = (li / 32u) * 256u + li % 32u;
    float a = 0.0;
    for (uint k = 0u; k < 256u; k += 32u)
        a += sm[b + k];
    sm[1280u + li] = a;
}
barrier();
if (li < 20u) {
    uint b = 1280u + (li / 4u) * 32u + li % 4u;
    float a = 0.0;
    for (uint k = 0u; k < 32u; k += 4u)
        a += sm[b + k];
    sm[1440u + li] = a;
}
barrier();
if (li == 0u) {
    vec4 tot = vec4(0.0);
    vec3 htot = vec3(0.0);
    tot.x = sm[1440] + sm[1441] + sm[1442] + sm[1443];
    tot.y = sm[1444] + sm[1445] + sm[1446] + sm[1447];
    tot.w = sm[1448] + sm[1449] + sm[1450] + sm[1451];
    htot.x = sm[1452] + sm[1453] + sm[1454] + sm[1455];
    htot.y = sm[1456] + sm[1457] + sm[1458] + sm[1459];
#ifdef PICT
    // The tile's pixels inside the active picture, and its half texels overlapping the active picture.
    ivec2 tlo = max(origin, PIC_LO(sz));
    ivec2 thi = min(min(origin + ivec2(BLK - 1), sz - ivec2(1)), PIC_HI(sz));
    ivec2 tn = max(thi - tlo + ivec2(1), ivec2(0));
    ivec2 hlo = max(qb, PIC_LO(sz) / 2);
    ivec2 hhi2 = min(min(qb + ivec2(HB - 1), hsz - ivec2(1)), PIC_HI(sz) / 2);
    ivec2 hn2 = max(hhi2 - hlo + ivec2(1), ivec2(0));
    float n = max(float(tn.x * tn.y), 1.0);
    float hn = max(float(hn2.x * hn2.y), 1.0);
#define TILE_PIXELS float(tn.x * tn.y)
#else
    ivec2 tn = min(ivec2(BLK), sz - origin);
    ivec2 hn2 = min(ivec2(HB), hsz - qb);
    float n = float(tn.x * tn.y);
    float hn = float(hn2.x * hn2.y);
#endif
    float e1_tile = tot.x / n;
    float e2_tile = tot.y / n;
    float hm = htot.x / hn;
    float mean_l = shift + hm;
    float var_l = htot.y / hn - hm * hm;
    bool e_ok = all(notEqual(floatBitsToUint(vec2(e1_tile, e2_tile)) & uvec2(0x7f800000u), uvec2(0x7f800000u)));
    bool l_ok = ((floatBitsToUint(mean_l) & 0x7f800000u) != 0x7f800000u) && ((floatBitsToUint(var_l) & 0x7f800000u) != 0x7f800000u);
    if (!e_ok) { e1_tile = 0.0; e2_tile = 0.0; }
    if (!l_ok) { mean_l = 0.0; var_l = 0.0; }
    float spread = sqrt(max(var_l, 0.0));
    imageStore(stats_out, blk, vec4(e1_tile, e2_tile, mean_l, spread));
    float u = tot.w / n;
    float change = 0.0;
    float w = 1.0;
    float measurable = (e_ok && l_ok) ? 1.0 : 0.0;
#ifdef PREV
    vec4 pv = texelFetch(prev_stats, blk, 0);
    bool pv_ok = all(notEqual(floatBitsToUint(pv) & uvec4(0x7f800000u), uvec4(0x7f800000u)));
    if (pv_ok && l_ok) {
        change = max(abs(mean_l - pv.z), abs(spread - pv.w));
        float en = e1_tile + e2_tile, ep = pv.x + pv.y;
        if (!e_ok || en > energy_jump * ep || ep > energy_jump * en)
            measurable = 0.0;
    } else {
        measurable = 0.0;
    }
#endif
#ifdef FIELD
    w = 1.0 - smoothstep(0.0, untrusted_share, u);
#elif defined(PREV)
    w = 1.0 - smoothstep(veto_codes, 2.0 * veto_codes, change);
#endif
#ifdef PICT
    if (TILE_PIXELS == 0.0) {
        // A tile wholly in the bars: not in the frame's statistics. Weight 1 (no veto: its
        // change is not picture evidence), so the picture pixels beside it interpolate between
        // their own tiles' weights and 1, as when bar tiles measured as static before.
        w = 1.0;
        u = 0.0;
        change = 0.0;
        measurable = -1.0;
    }
#endif
    imageStore(weight_out, blk, vec4(w, u, change, measurable));
}
)GLSL";

		// Shared P11 band-energy measure pass (15c C3b): reads (e1, e2) from P11 re_s2 (and validates re_s4.w >= 0 when present)
		// instead of recomputing per-pixel D1/D2 energies; measures only low-band mean/spread and optional FIELD untrusted share.
		const char* const P11_MEASURE_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 sz = textureSize(src, 0);
ivec2 hi = sz - ivec2(1);
ivec2 hsz = (sz + ivec2(1)) / 2;
ivec2 hhi = hsz - ivec2(1);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 origin = blk * BLK;
ivec2 qb = blk * HB;
#ifdef P11_FAST_LOW
low_fetch(qb, hhi, HL * HL);
barrier();
float acc_u = 0.0;
#ifdef FIELD
ivec2 fs = textureSize(field, 0);
for (int q = 0; q < 4; q++) {
    ivec2 o = lid * 2 + ivec2(q & 1, q >> 1);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y && PIC_IN(p)) {
        vec2 lp = vec2(origin + lid * 2 + ivec2(1)) * to_field;
        float fz = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0).z;
        if (!(((floatBitsToUint(fz) & 0x7f800000u) != 0x7f800000u) && (fz > trust_min)))
            acc_u += 1.0;
    }
}
#endif
ivec2 hl = ivec2(int(li % 16u), int(li / 16u));
ivec2 hq = qb + hl;
float shift = sm[O_SLOW + 9 * HL + 9];
vec2 hacc = vec2(0.0);
if (hq.x < hsz.x && hq.y < hsz.y && PIC_HALF_IN(hq)) {
    float l = sm[O_SLOW + (hl.y + 1) * HL + hl.x + 1];
    hacc = vec2(l - shift, (l - shift) * (l - shift));
}
barrier();
sm[li] = acc_u;
sm[256u + li] = hacc.x;
sm[512u + li] = hacc.y;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u) {
    if (li < s) {
        sm[li] += sm[li + s];
        sm[256u + li] += sm[256u + li + s];
        sm[512u + li] += sm[512u + li + s];
    }
    barrier();
}
if (li == 0u) {
#ifdef PICT
    // The tile's pixels inside the active picture, and its half texels overlapping the active picture (matching FAST_MEASURE_BODY).
    ivec2 tlo = max(origin, PIC_LO(sz));
    ivec2 thi = min(min(origin + ivec2(BLK - 1), sz - ivec2(1)), PIC_HI(sz));
    ivec2 tn = max(thi - tlo + ivec2(1), ivec2(0));
    ivec2 hlo = max(qb, PIC_LO(sz) / 2);
    ivec2 hhi2 = min(min(qb + ivec2(HB - 1), hsz - ivec2(1)), PIC_HI(sz) / 2);
    ivec2 hn2 = max(hhi2 - hlo + ivec2(1), ivec2(0));
    float tile_pixels = float(tn.x * tn.y);
    float n = max(tile_pixels, 1.0);
    float hn = max(float(hn2.x * hn2.y), 1.0);
#else
    ivec2 tn = min(ivec2(BLK), sz - origin);
    ivec2 hn2 = min(ivec2(HB), hsz - qb);
    float tile_pixels = float(tn.x * tn.y);
    float n = max(tile_pixels, 1.0);
    float hn = max(float(hn2.x * hn2.y), 1.0);
#endif
    float hm = sm[256] / hn;
    float mean_l = shift + hm;
    float var_l = sm[512] / hn - hm * hm;
    bool l_ok = ((floatBitsToUint(mean_l) & 0x7f800000u) != 0x7f800000u) && ((floatBitsToUint(var_l) & 0x7f800000u) != 0x7f800000u);
    if (!l_ok) { mean_l = 0.0; var_l = 0.0; }
    float spread = sqrt(max(var_l, 0.0));
    float u = sm[0] / n;
#else
load_low(qb, hi, hhi);
barrier();
vec4 acc = vec4(0.0);
for (int q = 0; q < 4; q++) {
    ivec2 o = lid * 2 + ivec2(q & 1, q >> 1);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y && PIC_IN(p))
        acc.z += 1.0;
}
#ifdef FIELD
if (acc.z > 0.0) {
    vec2 lp = vec2(origin + lid * 2 + ivec2(1)) * to_field;
    ivec2 fs = textureSize(field, 0);
    vec4 f = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0);
    if (!(((floatBitsToUint(f.z) & 0x7f800000u) != 0x7f800000u) && (f.z > trust_min)))
        acc.w = acc.z;
}
#endif
ivec2 hl = ivec2(int(li % 16u), int(li / 16u));
ivec2 hq = qb + hl;
float shift = slow[9 * HL + 9];
vec4 hacc = vec4(0.0);
if (hq.x < hsz.x && hq.y < hsz.y && PIC_HALF_IN(hq)) {
    float l = slow[(hl.y + 1) * HL + hl.x + 1];
    hacc = vec4(l - shift, (l - shift) * (l - shift), 1.0, 0.0);
}
vec4 tot = reduce4(acc);
vec4 htot = reduce4(hacc);
if (li == 0u) {
    float tile_pixels = tot.z;
    float n = max(tile_pixels, 1.0);
    float hn = max(htot.z, 1.0);
    float hm = htot.x / hn;
    float mean_l = shift + hm;
    float var_l = htot.y / hn - hm * hm;
    bool l_ok = ((floatBitsToUint(mean_l) & 0x7f800000u) != 0x7f800000u) && ((floatBitsToUint(var_l) & 0x7f800000u) != 0x7f800000u);
    if (!l_ok) { mean_l = 0.0; var_l = 0.0; }
    float spread = sqrt(max(var_l, 0.0));
    float u = tot.w / n;
#endif
    ivec2 t0 = origin;
    ivec2 t1 = min(origin + ivec2(BLK), sz);
    ivec2 b0 = t0 / p11_block;
    ivec2 b1 = max(b0 + ivec2(1), (t1 + ivec2(p11_block - 1)) / p11_block);
    vec2 e_acc = vec2(0.0);
    float a_acc = 0.0;
    for (int by = b0.y; by < b1.y; ++by) {
        int oy = min(t1.y, (by + 1) * p11_block) - max(t0.y, by * p11_block);
        for (int bx = b0.x; bx < b1.x; ++bx) {
            int ox = min(t1.x, (bx + 1) * p11_block) - max(t0.x, bx * p11_block);
            float area = float(max(0, ox) * max(0, oy));
            if (!(area > 0.0)) continue;
            ivec2 q = clamp(ivec2(bx, by), ivec2(0), p11_grid - ivec2(1));
            vec4 s2 = texelFetch(p11_s2, q, 0);
            bool s2Ok = all(notEqual(floatBitsToUint(s2.xy) & uvec2(0x7f800000u), uvec2(0x7f800000u)));
#ifdef HAVE_P11_S4
            float nb = texelFetch(p11_s4, q, 0).w;
            if (s2Ok && ((floatBitsToUint(nb) & 0x7f800000u) != 0x7f800000u) && nb >= 0.0) {
                e_acc += area * max(s2.xy, vec2(0.0));
                a_acc += area;
            }
#else
            if (s2Ok) {
                e_acc += area * max(s2.xy, vec2(0.0));
                a_acc += area;
            }
#endif
        }
    }
    vec2 e12 = a_acc > 0.0 ? (e_acc / a_acc) * p11_code_scale2 : vec2(0.0);
    bool e_ok = all(notEqual(floatBitsToUint(e12) & uvec2(0x7f800000u), uvec2(0x7f800000u)));
    if (!e_ok) e12 = vec2(0.0);
    imageStore(stats_out, blk, vec4(e12.x, e12.y, mean_l, spread));
    float change = 0.0;
    float w = 1.0;
    float measurable = (e_ok && l_ok) ? 1.0 : 0.0;
#ifdef PREV
    vec4 pv = texelFetch(prev_stats, blk, 0);
    bool pv_ok = all(notEqual(floatBitsToUint(pv) & uvec4(0x7f800000u), uvec4(0x7f800000u)));
    if (pv_ok && l_ok) {
        change = max(abs(mean_l - pv.z), abs(spread - pv.w));
        float en = e12.x + e12.y, ep = pv.x + pv.y;
        if (!e_ok || en > energy_jump * ep || ep > energy_jump * en)
            measurable = 0.0;
    } else {
        measurable = 0.0;
    }
#endif
#ifdef FIELD
    w = 1.0 - smoothstep(0.0, untrusted_share, u);
#elif defined(PREV)
    w = 1.0 - smoothstep(veto_codes, 2.0 * veto_codes, change);
#endif
#ifdef PICT
    if (tile_pixels == 0.0) {
        // A tile wholly in the bars: not in the frame's statistics. Weight 1 (no veto: its
        // change is not picture evidence), matching MEASURE_BODY / FAST_MEASURE_BODY.
        w = 1.0;
        u = 0.0;
        change = 0.0;
        measurable = -1.0;
    }
#endif
    imageStore(weight_out, blk, vec4(w, u, change, measurable));
}
)GLSL";

		const char* const FAST_APPLY_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 sz = textureSize(src, 0);
vec2 isz = vec2(1.0) / vec2(sz);
ivec2 hhi = (sz + ivec2(1)) / 2 - ivec2(1);
ivec2 nt = textureSize(weight_in, 0);
ivec2 blk = ivec2(gl_WorkGroupID.xy);
ivec2 origin = blk * BLK;
ivec2 qb = blk * HB;
#ifndef XGEO
if (li < 9u)
    stile[li] = texelFetch(weight_in, clamp(blk - ivec2(1) + ivec2(int(li % 3u), int(li / 3u)), ivec2(0), nt - ivec2(1)), 0).x;
#endif
vec2 gm = texelFetch(ring, ivec2(RING, 0), 0).xy - vec2(1.0);
barrier();
// Gains of exactly 1, or a weight of exactly 0 on every tile this block reads: the delta is
// exactly 0 on every pixel, the block is the source (bit for bit).
bool work = gm.x != 0.0 || gm.y != 0.0;
#ifndef XGEO
float wmax = 0.0;
for (int i = 0; i < 9; i++)
    wmax = max(wmax, stile[i]);
work = work && wmax > 0.0;
#endif
low_fetch(qb, hhi, work ? HL * HL : 0);
block_codes(origin, isz, work ? (SW / 2) * (SW / 2) : 0);
barrier();
block_across(work ? SW * (BLK / 8) : 0);
barrier();
int px = int(li % 32u), py0 = 4 * int(li / 32u);
vec4 d1s = vec4(0.0), d2s = vec4(0.0);
if (work)
    bands4(px, py0, d1s, d2s);
for (int q = 0; q < 4; q++) {
    ivec2 o = ivec2(px, py0 + q);
    ivec2 p = origin + o;
    if (p.x < sz.x && p.y < sz.y) {
        // Outside the active picture (the bars): the source sample, untouched (PIC_IN is
        // always true without one).
        if (work && PIC_IN(p)) {
            float d1 = d1s[q];
            float d2 = d2s[q];
#ifdef XGEO
            vec2 tp = (vec2(p) + 0.5) * tile_ratio / float(BLK) - 0.5;
            ivec2 t0 = ivec2(floor(tp));
            vec2 tf = tp - vec2(t0);
            ivec2 a = clamp(t0, ivec2(0), nt - ivec2(1));
            ivec2 b = clamp(t0 + ivec2(1), ivec2(0), nt - ivec2(1));
            float top = texelFetch(weight_in, a, 0).x * (1.0 - tf.x) + texelFetch(weight_in, ivec2(b.x, a.y), 0).x * tf.x;
            float bottom = texelFetch(weight_in, ivec2(a.x, b.y), 0).x * (1.0 - tf.x) + texelFetch(weight_in, b, 0).x * tf.x;
#else
            vec2 tp = (vec2(p) + 0.5) / float(BLK) - 0.5;
            ivec2 t0 = ivec2(floor(tp));
            vec2 tf = tp - vec2(t0);
            ivec2 a = clamp(t0, ivec2(0), nt - ivec2(1)) - blk + ivec2(1);
            ivec2 b = clamp(t0 + ivec2(1), ivec2(0), nt - ivec2(1)) - blk + ivec2(1);
            float top = stile[a.y * 3 + a.x] * (1.0 - tf.x) + stile[a.y * 3 + b.x] * tf.x;
            float bottom = stile[b.y * 3 + a.x] * (1.0 - tf.x) + stile[b.y * 3 + b.x] * tf.x;
#endif
            float w = top * (1.0 - tf.y) + bottom * tf.y;
            float delta = w * (gm.x * d1 + gm.y * d2);
#ifdef LOCAL_CLAMP
            {
                int yc = o.y + R1, xc = o.x + R1;
                float y0 = sm[O_SY + yc * SWP + xc];
                float y_lo = y0, y_hi = y0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        float yn = sm[O_SY + (yc + dy) * SWP + (xc + dx)];
                        y_lo = min(y_lo, yn);
                        y_hi = max(y_hi, yn);
                    }
                delta = clamp(y0 + delta, y_lo, y_hi) - y0;
            }
#endif
            if ((floatBitsToUint(delta) & 0x7f800000u) == 0x7f800000u) delta = 0.0;
#ifdef DP_RGB
            vec4 t = texelFetch(src, p, 0);
            imageStore(dst, p, vec4(t.rgb + vec3(delta / luma_mul), t.a));
#else
            imageStore(dst, p, vec4(texelFetch(src, p, 0).r + delta / code_scale, 0.0, 0.0, 1.0));
#endif
        } else {
#ifdef DP_RGB
            imageStore(dst, p, texelFetch(src, p, 0));
#else
            imageStore(dst, p, vec4(texelFetch(src, p, 0).r, 0.0, 0.0, 1.0));
#endif
        }
    }
}
)GLSL";

		double LowWeightAt(int i, double sigma) { return GrainPreserve::LowWeight(i, sigma); }

		// A blocked convolution: `outputs` sums, consecutive along `stride`, each in the
		// sum-of-w(k)-x(k) order of fw_conv / gp_conv, from outputs + 2 radius loads. Stored to
		// sm[o + j] (store) or returned as a vec4 (4 outputs).
		std::string BlockedConvGlsl(const char* name, int radius, double (*weight)(int, double), double param,
			int outputs, const char* stride, bool store)
		{
			std::string s = store ? std::string("void ") + name + "(int b, int o)\n{\n" : std::string("vec4 ") + name + "(int b)\n{\n";
			for (int i = 0; i < outputs + 2 * radius; ++i)
				s += "    float v" + std::to_string(i) + " = sm[b + " + std::to_string(i) + " * " + stride + "];\n";
			s += store ? "    float a;\n" : "    vec4 g;\n    float a;\n";
			const char* comp = "xyzw";
			for (int j = 0; j < outputs; ++j)
			{
				s += "    a = 0.0;\n";
				for (int k = -radius; k <= radius; ++k)
				{
					char line[96];
					snprintf(line, sizeof(line), "    a += %.9g * v%d;\n", weight(k, param), j + k + radius);
					s += line;
				}
				s += store ? "    sm[o + " + std::to_string(j) + "] = a;\n" : std::string("    g.") + comp[j] + " = a;\n";
			}
			return s + (store ? "}\n" : "    return g;\n}\n");
		}

		std::string WeightsGlsl(const char* name, const char* radiusName, int radius, double (*weight)(int, double), double scale)
		{
			const std::string taps = std::to_string(2 * radius + 1);
			std::string s = std::string("#define ") + radiusName + " " + std::to_string(radius) + "\nfloat " + name + "(int i)\n{\n    float w[" + taps + "] = float[" + taps + "](";
			for (int i = -radius; i <= radius; ++i)
			{
				char number[32];
				snprintf(number, sizeof(number), "%.9g", weight(i, scale));
				s += number;
				if (i < radius)
					s += ", ";
			}
			return s + ");\n    return w[i + " + radiusName + "];\n}\n";
		}

		using VpvGpu::Sampled;
		using VpvGpu::Storage;
		using VpvGpu::StorableLike;

		// 32-bit float, `components` or the next wider: the low band in codes needs fp32 (fp16
		// would round it by a quarter of a 10-bit code), and the ring is read-write.
		pl_fmt Float32(pl_gpu gpu, int components) { return VpvGpu::FloatFormat(gpu, components, 32); }

		bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt, bool blitSrc = false)
		{
			const pl_tex_params tp = VpvGpu::MakeStorablePlaneParams(w, h, fmt, false, blitSrc);
			return fmt && pl_tex_recreate(gpu, &tex, &tp);
		}

		// Diagnostics (SetPassTimers): GPU time per pass kind (measure, reduce, apply).
		struct PassTimers
		{
			pl_gpu gpu = nullptr;
			pl_timer timer[4] = {};
			double ns[4] = {};
			int count[4] = {};
			void Drain()
			{
				if (!gpu) return;
				for (int i = 0; i < 4; ++i)
					if (timer[i])
						for (uint64_t t; (t = pl_timer_query(gpu, timer[i])) != 0;) { ns[i] += static_cast<double>(t); ++count[i]; }
			}
			void ForgetIfOwner(pl_gpu deadGpu)
			{
				if (deadGpu && gpu == deadGpu)
				{
					gpu = nullptr;
					for (int i = 0; i < 4; ++i) timer[i] = nullptr;
				}
			}
			void DestroyIfOwner(pl_gpu targetGpu)
			{
				if (targetGpu && gpu == targetGpu)
				{
					for (pl_timer& t : timer)
						if (t) pl_timer_destroy(targetGpu, &t);
					gpu = nullptr;
				}
			}
		};
		std::mutex g_timersMutex;
		PassTimers g_timers;

		bool Compute(pl_dispatch dispatch, const char* description, const std::string& header, const char* body,
			const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, size_t shmem, int groupsX, int groupsY,
			int pass = -1, pl_gpu activeGpu = nullptr)
		{
			pl_timer timer = nullptr;
			if (pass >= 0 && pass < 4)
			{
				std::lock_guard<std::mutex> lock(g_timersMutex);
				if (g_timers.gpu && activeGpu && g_timers.gpu == activeGpu)
				{
					g_timers.Drain();
					timer = g_timers.timer[pass];
				}
			}
			return VpvGpu::Pass(dispatch, description, header, body, desc, numDesc, vars, numVars,
				groupsX, groupsY, shmem, 16, 16, timer);
		}

		// The plane's geometry and band layout (the history belongs to one).
		struct Geometry
		{
			int w = 0, h = 0;
			double scale = 0.0;
			bool pict = false;
			int picBounds[4] = {};
			bool operator==(const Geometry& o) const
			{
				if (w != o.w || h != o.h || scale != o.scale || pict != o.pict)
					return false;
				return !pict || (picBounds[0] == o.picBounds[0] && picBounds[1] == o.picBounds[1] &&
				                 picBounds[2] == o.picBounds[2] && picBounds[3] == o.picBounds[3]);
			}
		};


		// Bug hunt 33 F1: the active picture. With one (PICT), every code read is clamped to it
		// (its edge acts as the plane's border), only its pixels are measured and changed; the
		// bars are the source exactly. Without one the macros expand to the old expressions.
		const char* const PICT_MACROS = R"GLSL(
#define PIC_LO(hi) ivec2(pic_rect.xy)
#define PIC_HI(hi) ivec2(pic_rect.zw)
#define PIC_IN(p) (all(greaterThanEqual(p, ivec2(pic_rect.xy))) && all(lessThanEqual(p, ivec2(pic_rect.zw))))
#define PIC_HALF_IN(q) (all(greaterThanEqual(2 * (q) + ivec2(1), ivec2(pic_rect.xy))) && all(lessThanEqual(2 * (q), ivec2(pic_rect.zw))))
)GLSL";
		const char* const NO_PICT_MACROS = R"GLSL(
#define PIC_LO(hi) ivec2(0)
#define PIC_HI(hi) (hi)
#define PIC_IN(p) true
#define PIC_HALF_IN(q) true
)GLSL";

		const std::string& DefinesFor(bool rgb, bool pict)
		{
			static const std::string kDefs[4] = {
				std::string(NO_PICT_MACROS),
				std::string("#define DP_RGB 1\n") + NO_PICT_MACROS,
				std::string("#define PICT 1\n") + PICT_MACROS,
				std::string("#define DP_RGB 1\n#define PICT 1\n") + PICT_MACROS
			};
			return kDefs[(rgb ? 1 : 0) | (pict ? 2 : 0)];
		}

		const std::string& ReduceHeaderFor(bool ahead, bool useField)
		{
			static const std::string kBase = "#define RING " + std::to_string(kRingSlots) + "\n" + REDUCE_HEADER;
			static const std::string kReduce[4] = {
				kBase,
				std::string("#define AHEAD 1\n") + kBase,
				std::string("#define FIELD 1\n") + kBase,
				std::string("#define FIELD 1\n#define AHEAD 1\n") + kBase
			};
			return kReduce[(ahead ? 1 : 0) | (useField ? 2 : 0)];
		}

		// REP-07: scale + gatherable keyed cache of BlockedConvGlsl / WeightsGlsl / BandMemo headers and composed pass headers
		// so Prepare(), LowPass(), MeasureAndReduce(), and ApplyPass() perform zero steady-state string/vector allocations.
		struct CachedPulseHeaders
		{
			int r1 = 0, gpR = 0;
			std::string bandHeader;
			std::string fastHeader;
			std::string lowHeader;
			std::string lowPassHeader[4];

			struct SubEntry
			{
				uint32_t mask = 0;
				std::shared_ptr<const std::string> text;
			};
			mutable std::mutex subMutex;
			mutable SubEntry measureCache[32];
			mutable size_t measureCount = 0;
			mutable size_t measureNext = 0;
			mutable SubEntry applyCache[32];
			mutable size_t applyCount = 0;
			mutable size_t applyNext = 0;

			std::shared_ptr<const std::string> MeasureHeader(bool rgb, bool pict, bool fast, bool lowNormalised,
				bool ahead, bool usePrev, bool useField, bool useP11, bool haveP11S4) const
			{
				const bool p11FastLow = useP11 && fast;
				const uint32_t mask = (rgb ? 1u : 0u) | (pict ? 2u : 0u) | (fast ? 4u : 0u) | (lowNormalised ? 8u : 0u)
					| (ahead ? 16u : 0u) | (usePrev ? 32u : 0u) | (useField ? 64u : 0u) | (p11FastLow ? 128u : 0u)
					| (haveP11S4 ? 256u : 0u);
				std::lock_guard<std::mutex> lock(subMutex);
				for (size_t i = 0; i < measureCount; ++i)
					if (measureCache[i].mask == mask)
						return measureCache[i].text;
				std::string h;
				if (haveP11S4) h += "#define HAVE_P11_S4 1\n";
				if (p11FastLow) h += "#define P11_FAST_LOW 1\n";
				if (useField) h += "#define FIELD 1\n";
				if (usePrev) h += "#define PREV 1\n";
				if (ahead) h += "#define AHEAD 1\n";
				if (lowNormalised) h += "#define LOW_NORMALISED 1\n";
				h += DefinesFor(rgb, pict);
				h += fast ? fastHeader : bandHeader;
				std::shared_ptr<const std::string> built = std::make_shared<const std::string>(std::move(h));
				const size_t slot = (measureCount < 32u) ? measureCount++ : (measureNext++ % 32u);
				measureCache[slot] = SubEntry{ mask, built };
				return built;
			}

			std::shared_ptr<const std::string> ApplyHeader(bool rgb, bool pict, bool fast, bool lowNormalised, bool xgeo,
				bool localClamp = false) const
			{
				const uint32_t mask = (rgb ? 1u : 0u) | (pict ? 2u : 0u) | (fast ? 4u : 0u) | (lowNormalised ? 8u : 0u)
					| (xgeo ? 16u : 0u) | (localClamp ? 32u : 0u);
				std::lock_guard<std::mutex> lock(subMutex);
				for (size_t i = 0; i < applyCount; ++i)
					if (applyCache[i].mask == mask)
						return applyCache[i].text;
				std::string h;
				if (localClamp) h += "#define LOCAL_CLAMP 1\n";
				if (xgeo) h += "#define XGEO 1\n";
				if (lowNormalised) h += "#define LOW_NORMALISED 1\n";
				h += DefinesFor(rgb, pict);
				if (fast)
				{
					h += APPLY_HEADER;
					h += fastHeader;
				}
				else
				{
					h += bandHeader;
					h += APPLY_HEADER;
				}
				std::shared_ptr<const std::string> built = std::make_shared<const std::string>(std::move(h));
				const size_t slot = (applyCount < 32u) ? applyCount++ : (applyNext++ % 32u);
				applyCache[slot] = SubEntry{ mask, built };
				return built;
			}
		};

		std::shared_ptr<const CachedPulseHeaders> CachedHeadersFor(double scale, bool gatherable)
		{
			uint64_t scaleBits = 0;
			std::memcpy(&scaleBits, &scale, sizeof(scaleBits));
			struct Entry
			{
				uint64_t scaleBits = 0;
				bool gatherable = false;
				std::shared_ptr<const CachedPulseHeaders> val;
			};
			static std::mutex s_mutex;
			static Entry s_entries[16];
			static size_t s_count = 0;
			static size_t s_next = 0;
			{
				std::lock_guard<std::mutex> lock(s_mutex);
				for (size_t i = 0; i < s_count; ++i)
					if (s_entries[i].scaleBits == scaleBits && s_entries[i].gatherable == gatherable)
						return s_entries[i].val;
			}
			std::shared_ptr<CachedPulseHeaders> h = std::make_shared<CachedPulseHeaders>();
			h->r1 = FineRadius(scale);
			h->gpR = GrainPreserve::LowRadius(WideSigma(scale));
			VpUnit::BandMemo::BandKey lowKey;
			lowKey.resolution = VpUnit::BandMemo::Stage::Half;
			lowKey.sigmaPx = WideSigma(scale);
			lowKey.law = VpUnit::BandMemo::Law::Low;
			lowKey.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			h->bandHeader = "#define R1 " + std::to_string(h->r1) + "\n" + "#define RING " + std::to_string(kRingSlots) + "\n" +
				WeightsGlsl("fw", "FW_R", h->r1, FineWeight, scale) +
				VpUnit::BandMemo::GlslOf(lowKey) + BAND_HEADER + VpUnit::HalfLuma::GlslMean4() + LOW_HEADER;
			const std::string gather = gatherable ? "#define GATHER 1\n" : "";
			h->fastHeader = "#define R1 " + std::to_string(h->r1) + "\n#define RING " + std::to_string(kRingSlots) + "\n" + gather +
				BAND_DECL_FAST + BlockedConvGlsl("across8", h->r1, FineWeight, scale, 8, "1", true) +
				BlockedConvGlsl("fine4", h->r1, FineWeight, scale, 4, "BLKP", false) +
				QUAD_FUNCS + BAND_FUNCS_FAST;
			h->lowHeader = "#define GP_R " + std::to_string(h->gpR) + "\n" + gather + LOW_HEADER_FAST +
				BlockedConvGlsl("gp_across8", h->gpR, LowWeightAt, WideSigma(scale), 8, "1", true) +
				BlockedConvGlsl("gp_down4", h->gpR, LowWeightAt, WideSigma(scale), 4, "LTP", false) + QUAD_FUNCS +
				VpUnit::HalfLuma::GlslMean4();
			for (int i = 0; i < 4; ++i)
				h->lowPassHeader[i] = DefinesFor((i & 1) != 0, (i & 2) != 0) + h->lowHeader;

			std::shared_ptr<const CachedPulseHeaders> res = h;
			{
				std::lock_guard<std::mutex> lock(s_mutex);
				for (size_t i = 0; i < s_count; ++i)
					if (s_entries[i].scaleBits == scaleBits && s_entries[i].gatherable == gatherable)
						return s_entries[i].val;
				const size_t slot = (s_count < 16u) ? s_count++ : (s_next++ % 16u);
				s_entries[slot] = Entry{ scaleBits, gatherable, res };
			}
			return res;
		}

		struct Constants
		{
			pl_gpu activeGpu = nullptr;
			Geometry geometry;
			int r1 = 0, gpR = 0;
			int tilesX = 0, tilesY = 0;
			std::shared_ptr<const CachedPulseHeaders> headers;
			size_t bandShmem = 0;
			size_t fastShmem = 0, lowShmem = 0;
			int halfW = 0, halfH = 0, lowTilesX = 0, lowTilesY = 0;
			float codeScale = 1.0f;
			// Hunt 3 F8 / F9: a one-plane RGB picture (code = lumaMul x dot(rgb, lumaW) + lumaAdd).
			bool rgb = false;
			float lumaMul = 1.0f, lumaAdd = 0.0f;
			float lumaW[3] = { 0.0f, 0.0f, 0.0f };
			// Bug hunt 33 F1: the active picture in plane px (inclusive), when it is not the plane.
			bool pict = false;
			float picRect[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			bool localClamp = false;
		};

		// E3b-2: where a P11 CROP product sits in the plane (its grid is rect-anchored): the rect origin and size in luma pixels.
		struct P11CropGeom
		{
			bool crop = false;
			int org[2] = { 0, 0 };
			int size[2] = { 0, 0 };
			std::string note;   // M3: the status-line text for a crop product read ("" = no crop product was read)
			bool bandsMissing = false;   // M3: the crop product carries no grain-split bands (the only crop state that is a fallback)
		};

		// The P11 measure body for a crop grid: the same text with the tile clipped to the rect and re-based on its origin (the
		// crop grid starts at the rect). Built once; a missing pattern appends #error (visible), never a silent change.
		inline const char* P11CropMeasureBody()
		{
			static const std::string body = RegionEvidence::GlslReplaceOnce(RegionEvidence::GlslReplaceOnce(std::string(P11_MEASURE_BODY),
				"ivec2 t0 = origin;", "ivec2 t0 = max(origin, p11_org) - p11_org;"),
				"ivec2 t1 = min(origin + ivec2(BLK), sz);",
				"ivec2 t1 = max(min(min(origin + ivec2(BLK), sz), p11_org + p11_rect_size) - p11_org, t0);");
			return body.c_str();
		}
	}

	struct Module::Impl
	{
		pl_gpu ownerGpu = nullptr;
		pl_tex out = nullptr;            // the stabilised plane (a new frame or a repeat)
		pl_tex outForeign = nullptr;     // ApplyForeign's (the crossfade's path being left)
		pl_tex stats[2] = {};            // per tile: E1, E2, low mean, low spread (this frame's and the previous one's)
		pl_tex weight = nullptr;         // per tile: veto weight, untrusted share, change
		pl_tex aheadStats = nullptr, aheadWeight = nullptr;
		pl_tex ring = nullptr;           // kRingSlots entries, then the decision, then the look-ahead
		pl_tex low = nullptr;            // detail_pulse_fast: the last picture's half-resolution low band (fp32 scratch)
		pl_tex lowForeign = nullptr;     // ApplyForeign's
		int statsIndex = 0;              // stats[statsIndex] = lastSequence's
		int cur = 0;                     // ring slot of lastSequence
		int behind = 0;                  // consecutive frames in the ring behind lastSequence
		bool decided = false;            // the ring's decision is lastSequence's
		uint64_t lastSequence = 0;
		Geometry geometry;
		uint64_t aheadSequence = 0;
		Geometry aheadGeometry;
		float codeScale = 0.0f;          // the last luma-plane Apply's (MeasureAhead on a bare texture reads the same signal)
	};

	namespace
	{
		// What plane 0 of a frame is to the pulse: 0 a luma plane, 1 a one-plane RGB(A) picture,
		// -1 neither.
		int PlaneKind(const pl_frame& source)
		{
			const pl_plane& p = source.planes[0];
			if (p.components == 1 && p.component_mapping[0] == PL_CHANNEL_Y)
				return 0;
			if (source.num_planes == 1 && p.components >= 3 && p.component_mapping[0] == PL_CHANNEL_R &&
				p.component_mapping[1] == PL_CHANNEL_G && p.component_mapping[2] == PL_CHANNEL_B &&
				!pl_color_system_is_ycbcr_like(source.repr.sys))
				return 1;
			return -1;
		}

		void Prepare(pl_tex luma, const Params& params, Constants& c, const pl_frame* frame, pl_gpu gpu = nullptr)
		{
			c.activeGpu = gpu;
			c.localClamp = params.localExtremaClamp;
			c.geometry.w = luma->params.w;
			c.geometry.h = luma->params.h;
			c.geometry.scale = Scale((std::isfinite(params.planeLines) && params.planeLines > 0.0) ? params.planeLines : luma->params.h);
			while (gpu && gpu->glsl.max_shmem_size && c.geometry.scale > 1.0)
			{
				const int r1s = FineRadius(c.geometry.scale), gprs = GrainPreserve::LowRadius(WideSigma(c.geometry.scale));
				const int a = kTilePx + 2 * r1s, hl = kTilePx / 2 + 2, b = hl + 2 * gprs;
				const size_t need = params.fast
					? (std::max)(sizeof(float) * (a * (a + 1) + a * (kTilePx + 1) + hl * hl + 9),
					             sizeof(float) * ((kLowTile + 2 * gprs) * (kLowTile + 2 * gprs + 1) + (kLowTile + 2 * gprs) * (kLowTile + 1)))
					: sizeof(float) * (a * a + a * kTilePx + hl * hl + 1024 + b * b + b * hl + 9);
				if (need <= gpu->glsl.max_shmem_size) break;
				c.geometry.scale = (std::max)(1.0, c.geometry.scale - 0.25);
			}
			c.headers = CachedHeadersFor(c.geometry.scale, luma->params.format->gatherable);
			c.r1 = c.headers->r1;
			c.gpR = c.headers->gpR;
			c.tilesX = (c.geometry.w + kTilePx - 1) / kTilePx;
			c.tilesY = (c.geometry.h + kTilePx - 1) / kTilePx;
			const int sw = kTilePx + 2 * c.r1, hl = kTilePx / 2 + 2, rb = hl + 2 * c.gpR;
			c.bandShmem = sizeof(float) * (sw * sw + sw * kTilePx + hl * hl + 1024 + rb * rb + rb * hl);
			c.halfW = (c.geometry.w + 1) / 2;
			c.halfH = (c.geometry.h + 1) / 2;
			c.fastShmem = sizeof(float) * (sw * (sw + 1) + sw * (kTilePx + 1) + hl * hl + 9);
			const int lr = kLowTile + 2 * c.gpR;
			c.lowShmem = sizeof(float) * (lr * (lr + 1) + lr * (kLowTile + 1));
			c.lowTilesX = (c.halfW + kLowTile - 1) / kLowTile;
			c.lowTilesY = (c.halfH + kLowTile - 1) / kLowTile;
			// One code of the signal in the plane texture's normalised units (shared VpvGpu::CodeUnit).
			const int safeDepth = (std::max)(8, (std::min)(16, params.colorDepth));
			const bool isFloat = luma->params.format->type == PL_FMT_FLOAT;
			const double codeUnit = VpvGpu::CodeUnit(luma, frame ? frame->repr.bits : pl_bit_encoding{}, safeDepth);
			c.codeScale = static_cast<float>(1.0 / codeUnit);
			int bounds[4];
			c.pict = PictureBounds(params.picture, c.geometry.w, c.geometry.h, bounds);
			c.geometry.pict = c.pict;
			for (int i = 0; i < 4; ++i)
			{
				c.geometry.picBounds[i] = c.pict ? bounds[i] : 0;
				c.picRect[i] = static_cast<float>(bounds[i]);
			}
			c.rgb = frame && PlaneKind(*frame) == 1;
			if (c.rgb)
			{
				double k[3];
				LumaWeights(params.lumaSystem, frame->color.primaries, k);
				for (int i = 0; i < 3; ++i) c.lumaW[i] = static_cast<float>(k[i]);
				if (isFloat)
				{
					// A float picture holds normalised decoded values: back to the source's codes
					// (a composed picture reads the codes of the planes it was made from).
					enum pl_color_levels levels = params.codeLevels;
					if (levels == PL_COLOR_LEVELS_UNKNOWN)
						levels = pl_color_levels_guess(&frame->repr);
					const double step = std::pow(2.0, safeDepth - 8);
					if (levels == PL_COLOR_LEVELS_LIMITED)
					{
						c.lumaMul = static_cast<float>(219.0 * step);
						c.lumaAdd = static_cast<float>(16.0 * step);
					}
					else
					{
						c.lumaMul = static_cast<float>(std::pow(2.0, safeDepth) - 1.0);
						c.lumaAdd = 0.0f;
					}
				}
				else
				{
					c.lumaMul = c.codeScale;   // an integer RGB plane: its own codes
					c.lumaAdd = 0.0f;
				}
			}
		}

		// The plane-reading variables (code_scale, or the RGB luma's).
		int CodeVars(const Constants& c, pl_shader_var* v)
		{
			int n = 0;
			if (!c.rgb)
				v[n++] = { pl_var_float("code_scale"), &c.codeScale, true };
			else
			{
				v[n++] = { pl_var_float("luma_mul"), &c.lumaMul, true };
				v[n++] = { pl_var_float("luma_add"), &c.lumaAdd, true };
				v[n++] = { pl_var_vec3("luma_w"), c.lumaW, true };
			}
			if (c.pict)
				v[n++] = { pl_var_vec4("pic_rect"), c.picRect, true };
			return n;
		}

		size_t MeasureShmem(const Constants& c)
		{
			return c.bandShmem;
		}

		bool EnsureRing(pl_gpu gpu, pl_tex& ring)
		{
			if (ring) return true;
			pl_fmt f = VpvGpu::FloatFormat(gpu, 4);
			if (!f) return false;
			// Row 0: the ring, the decision, the look-ahead. Row 1 (U7 v3 partial reset): each ring slot's fade keep^2.
			std::string zero(sizeof(float) * 4 * (kRingSlots + 2) * 2, '\0');
			pl_tex_params tp = VpvGpu::MakeStorablePlaneParams(kRingSlots + 2, 2, f);
			tp.initial_data = zero.data();
			ring = pl_tex_create(gpu, &tp);
			return ring != nullptr;
		}

		// detail_pulse_fast: the picture's half-resolution low band into lowOut (fp32).
		bool LowPass(pl_dispatch dispatch, pl_tex luma, const Constants& c, pl_tex lowOut, bool timed, std::string& error)
		{
			const pl_shader_desc d[2] = { Sampled("src", luma), Storage("low_out", lowOut) };
			pl_shader_var v[4];
			const int nv = CodeVars(c, v);
			const int defIdx = (c.rgb ? 1 : 0) | (c.pict ? 2 : 0);
			if (!Compute(dispatch, "VideoProcessor detail pulse: low band", c.headers->lowPassHeader[defIdx], LOW_BODY_FAST, d, 2, v, nv,
				c.lowShmem, c.lowTilesX, c.lowTilesY, timed ? 3 : -1, c.activeGpu))
			{
				error = "the low band pass failed";
				return false;
			}
			return true;
		}

		// Acquire shared kBandMemo GPU wide low band for uncropped single-component luma; false = visible fallback reason in `why`.
		bool TryAcquireBandMemo(const Params& params, uint64_t seq, const Constants& c, pl_tex luma, bool skipReasonRepeat,
			bool upstreamModified, VpSkeleton::AcquireResult& pin, pl_tex& texOut, std::string& why)
		{
			texOut = nullptr;
			if (skipReasonRepeat)
			{
				why = "repeat frame (picture may differ from source seq)";
				return false;
			}
			if (upstreamModified)
			{
				why = "input plane modified by upstream entrance stage (pipelineStage > 0)";
				return false;
			}
			if (c.rgb || luma->params.format->num_components != 1)
			{
				why = "RGB/multi-component plane (band_memo serves YCbCr luma only)";
				return false;
			}
			if (params.memo == nullptr || seq == 0u)
			{
				why = params.memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
				return false;
			}
			VpUnit::BandMemo::BandKey key;
			key.resolution = VpUnit::BandMemo::Stage::Half;
			key.pipelineStage = 0;
			key.plane = 0;
			key.width = static_cast<uint32_t>(c.halfW);
			key.height = static_cast<uint32_t>(c.halfH);
			key.sigmaPx = WideSigma(c.geometry.scale);
			key.law = VpUnit::BandMemo::Law::Low;
			key.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			// E3b: a cropped picture asks for the crop variant over the half samples wholly inside the picture
			// (the shader masks the others with PIC_HALF_IN); the texture stays half-plane sized, 0 outside the rect.
			GrainSplit::Gpu::ActiveRect halfRect;
			if (c.pict)
			{
				if ((static_cast<int>(c.picRect[0]) & 1) != 0 || (static_cast<int>(c.picRect[1]) & 1) != 0 ||
					((static_cast<int>(c.picRect[2]) + 1) & 1) != 0 || ((static_cast<int>(c.picRect[3]) + 1) & 1) != 0)
				{
					why = "odd-aligned active-picture crop border straddles half-resolution band_memo grid";
					return false;
				}
				halfRect.x0 = (static_cast<int>(c.picRect[0]) + 1) / 2;
				halfRect.y0 = (static_cast<int>(c.picRect[1]) + 1) / 2;
				halfRect.x1 = (std::min)(c.halfW, (static_cast<int>(c.picRect[2]) + 1) / 2);
				halfRect.y1 = (std::min)(c.halfH, (static_cast<int>(c.picRect[3]) + 1) / 2);
				if (halfRect.x1 <= halfRect.x0 || halfRect.y1 <= halfRect.y0)
				{
					why = "active-picture crop leaves no half-resolution samples for band_memo";
					return false;
				}
			}
			pin = params.memo->Acquire(VpSkeleton::kBandMemo, seq, VpSkeleton::AcquireForm::Gpu,
				c.pict ? Vpv::GrainBand::BandMemoVariantFor(key, halfRect) : VpUnit::BandMemo::ToVariant(key));
			if (!pin.Ok() || !pin.gpu.Valid() || pin.gpu.resource == nullptr)
			{
				const std::string detail = params.memo->LastFallbackCause(VpSkeleton::kBandMemo);
				why = std::string("kBandMemo unavailable (") + VpSkeleton::Token(pin.cause)
					+ (detail.empty() ? ")" : ": " + detail + ")");
				return false;
			}
			pl_tex t = static_cast<pl_tex>(pin.gpu.resource);
			if (t->params.w != c.halfW || t->params.h != c.halfH || !t->params.sampleable)
			{
				why = "kBandMemo texture layout mismatch";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			texOut = t;
			return true;
		}

		// Acquire shared kP11RegionBlockStats band energies (re_s2 = (e1, e2, e3, off_lap), optional re_s4.w = N);
		// false = visible fallback reason in `why` (15c C3b, Rule 4).
		bool TryAcquireP11BandEnergies(const Params& params, uint64_t seq, const Constants& c, pl_tex luma,
			bool skipReasonRepeat, bool didDeband, VpSkeleton::AcquireResult& pin,
			VpLaneProducts::P11BandTextures& texOut, int& p11BlockOut, P11CropGeom& cropOut, std::string& why)
		{
			texOut = VpLaneProducts::P11BandTextures();
			p11BlockOut = 0;
			cropOut = P11CropGeom();
			if (skipReasonRepeat)
			{
				why = "repeat frame (picture may differ from source seq)";
				return false;
			}
			if (didDeband)
			{
				why = "input plane modified by upstream entrance stage (pipelineStage > 0)";
				return false;
			}
			if (c.rgb || luma->params.format->num_components != 1)
			{
				why = "RGB/multi-component plane (P11 serves YCbCr luma only)";
				return false;
			}
			if (params.fieldScale != 1.0 || (params.fieldScaleX > 0.0 && params.fieldScaleX != 1.0))
			{
				why = "input plane rescaled relative to native P11 grid (ScalingRebase active)";
				return false;
			}
			if (params.memo == nullptr || seq == 0u)
			{
				why = params.memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
				return false;
			}
			// E3b-2: an active picture crop asks the P11 CROP variant of its rect (luma pixels; picRect is inclusive); the crop product's
			// grid is rect-anchored and its bands come from the P10 crop blocks of the same rect. A full-plane rect is the plain key.
			GrainSplit::Gpu::ActiveRect rect;
			if (c.pict)
			{
				rect.x0 = static_cast<int>(c.picRect[0]);
				rect.y0 = static_cast<int>(c.picRect[1]);
				rect.x1 = static_cast<int>(c.picRect[2]) + 1;
				rect.y1 = static_cast<int>(c.picRect[3]) + 1;
			}
			const bool cropped = c.pict && !GrainSplit::Gpu::IsFull(rect, c.geometry.w, c.geometry.h);
			pin = cropped ? params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::P11VariantFor(c.geometry.w, c.geometry.h, rect))
				: params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Gpu);
			// CF-D A: no lane slot answered the default key (analysis_lane off): ask the owner's SIZED full-plane key, the same compute the
			// debander reads (one per (frame, key)). A decline keeps the visible reason of the default key below.
			GrainSplit::Gpu::ActiveRect fullRect;
			fullRect.x1 = c.geometry.w;
			fullRect.y1 = c.geometry.h;
			bool fullOwner = false;
			if (!cropped && (!pin.Ok() || !pin.gpu.Valid()))
			{
				VpSkeleton::AcquireResult sized = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::P11VariantFor(c.geometry.w, c.geometry.h));
				const Vpv::Regions::P11CropProduct* sp = Vpv::Regions::P11CropOf(sized);
				if (sp != nullptr && Vpv::Regions::P11CropMatches(*sp, fullRect))
				{
					pin = std::move(sized);
					fullOwner = true;
				}
			}
			if (!pin.Ok() || !pin.gpu.Valid())
			{
				uint16_t p11Prod = VpSkeleton::kSkeletonProductEnd;
				for (uint8_t pid = 0; pid < VpSkeleton::kSkeletonProductEnd; ++pid)
				{
					if (static_cast<uint16_t>(pid) == VpSkeleton::kP11RegionBlockStats)
					{
						p11Prod = static_cast<uint16_t>(pid);
						break;
					}
				}
				const std::string detail = (cropped && p11Prod < VpSkeleton::kSkeletonProductEnd) ? params.memo->LastFallbackCause(p11Prod) : std::string();
				why = std::string(cropped ? "active-picture crop: P11 crop variant unavailable (" : "P11 unavailable (")
					+ VpSkeleton::Token(pin.cause) + (detail.empty() ? ")" : ": " + detail + ")");
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			const int p11B = RegionEvidence::BlockSizeFor(c.geometry.h);
			RegionEvidence::Grid g = RegionEvidence::MakeGrid(c.geometry.w, c.geometry.h, p11B);
			VpLaneProducts::P11BandTextures bt;
			if (cropped)
			{
				const Vpv::Regions::P11CropProduct* cp = Vpv::Regions::P11CropOf(pin);
				if (cp == nullptr || !Vpv::Regions::P11CropMatches(*cp, rect) || cp->block != p11B)
				{
					why = "active-picture crop: the P11 crop product is stamped for another rect or block size (not read)";
					pin = VpSkeleton::AcquireResult();
					return false;
				}
				if (!cp->bands)
				{
					why = "active-picture crop: the P11 crop product has no grain-split bands (" + cp->note + "); private path";
					cropOut.note = "P11 crop rect (" + std::to_string(rect.x0) + "," + std::to_string(rect.y0) + ")-("
						+ std::to_string(rect.x1) + "," + std::to_string(rect.y1) + ") block " + std::to_string(p11B) + ": " + cp->note;
					cropOut.bandsMissing = true;
					pin = VpSkeleton::AcquireResult();
					return false;
				}
				bt = Vpv::Regions::BandTexturesOf(*cp);
				g.gw = cp->gw;
				g.gh = cp->gh;
				cropOut.crop = true;
				cropOut.org[0] = rect.x0;
				cropOut.org[1] = rect.y0;
				cropOut.size[0] = rect.x1 - rect.x0;
				cropOut.size[1] = rect.y1 - rect.y0;
				cropOut.note = "P11 crop rect (" + std::to_string(rect.x0) + "," + std::to_string(rect.y0) + ")-("
					+ std::to_string(rect.x1) + "," + std::to_string(rect.y1) + ") block " + std::to_string(p11B) + ": " + cp->note;
				cropOut.bandsMissing = !cp->bands;
			}
			else if (fullOwner)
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
				why = cropped ? "active-picture crop: P11 crop re_s2 missing or grid mismatch" : "P11 re_s2 missing or grid mismatch";
				pin = VpSkeleton::AcquireResult();
				cropOut = P11CropGeom();
				return false;
			}
			if (!bt.hasBands)
			{
				why = "P11 published without P10 bands (re_have_split == 0)";
				pin = VpSkeleton::AcquireResult();
				cropOut = P11CropGeom();
				return false;
			}
			if (bt.s4 == nullptr || bt.s4->params.w != g.gw || bt.s4->params.h != g.gh)
			{
				why = "P11 re_s4 missing or grid mismatch";
				pin = VpSkeleton::AcquireResult();
				cropOut = P11CropGeom();
				return false;
			}
			texOut = bt;
			p11BlockOut = p11B;
			return true;
		}

		// Measure (pass 1) and reduce (pass 2). ahead: the look-ahead (no previous frame, no
		// field; the ring's look-ahead entry). detail_pulse_fast / kBandMemo: when lowTex is given,
		// either read precomputed kBandMemo (lowPrecomputed=true, scaled by code_scale when lowNormalised)
		// or compute the low pass into lowTex first. When p11Tex.s2 != nullptr, reads (e1, e2) from P11 re_s2.
		bool MeasureAndReduce(pl_dispatch dispatch, pl_tex luma, const Params& params, const Constants& c,
			pl_tex statsOut, pl_tex weightOut, pl_tex prevStats, pl_tex ring,
			bool ahead, int cur, int nValid, int nUse, int sceneRestart, bool aheadValid, std::string& error, pl_tex lowTex = nullptr,
			float historyKeep2 = 1.0f, bool lowPrecomputed = false, bool lowNormalised = false,
			const VpLaneProducts::P11BandTextures* p11Tex = nullptr, int p11Block = 0, float aheadKeep2 = 1.0f,
			const P11CropGeom* p11Crop = nullptr)
		{
			const bool fast = (params.fast || lowPrecomputed) && lowTex != nullptr;
			if (fast && !lowPrecomputed && !LowPass(dispatch, luma, c, lowTex, !ahead, error))
				return false;
			const bool useP11 = p11Tex != nullptr && p11Tex->s2 != nullptr && p11Block > 0;
			const bool haveP11S4 = useP11 && p11Tex->s4 != nullptr;
			const bool useField = !ahead && params.field != nullptr;
			const bool usePrev = !ahead && prevStats != nullptr;
			const double fsY = (std::isfinite(params.fieldScale) && params.fieldScale > 0.0) ? params.fieldScale : 1.0;
			const double fsX = (std::isfinite(params.fieldScaleX) && params.fieldScaleX > 0.0) ? params.fieldScaleX : fsY;
			const float toField[2] = { static_cast<float>(fsX), static_cast<float>(fsY) };
			const float trustMin = static_cast<float>(kTrustMin);
			const float untrustedShare = static_cast<float>(kVetoUntrustedShare);
			const int safeDepth = (std::max)(8, (std::min)(16, params.colorDepth));
			const float vetoCodes = static_cast<float>(VetoCodes(params.bitrateQuality, safeDepth));
			const float energyJump = static_cast<float>(kTileEnergyJump);
			const bool p11Cropped = useP11 && p11Crop != nullptr && p11Crop->crop;
			const int p11Grid[2] = { useP11 ? p11Tex->s2->params.w : 0, useP11 ? p11Tex->s2->params.h : 0 };
			const float p11CodeScale2 = static_cast<float>(std::pow(2.0, 2 * (safeDepth - 10)));
			{
				pl_shader_desc d[8];
				int nd = 0;
				d[nd++] = Sampled("src", luma);
				d[nd++] = Storage("stats_out", statsOut);
				d[nd++] = Storage("weight_out", weightOut);
				if (fast) d[nd++] = Sampled("low_in", lowTex);
				if (usePrev) d[nd++] = Sampled("prev_stats", prevStats);
				if (useField) d[nd++] = Sampled("field", params.field);
				if (useP11) d[nd++] = Sampled("p11_s2", p11Tex->s2);
				if (haveP11S4) d[nd++] = Sampled("p11_s4", p11Tex->s4);
				pl_shader_var v[16];
				int nv = CodeVars(c, v);
				if (usePrev && !useField) v[nv++] = { pl_var_float("veto_codes"), &vetoCodes, true };
				if (usePrev) v[nv++] = { pl_var_float("energy_jump"), &energyJump, true };
				if (useField)
				{
					v[nv++] = { pl_var_vec2("to_field"), toField, true };
					v[nv++] = { pl_var_float("trust_min"), &trustMin, true };
					v[nv++] = { pl_var_float("untrusted_share"), &untrustedShare, true };
				}
				if (useP11)
				{
					v[nv++] = { pl_var_ivec2("p11_grid"), p11Grid, true };
					v[nv++] = { pl_var_int("p11_block"), &p11Block, true };
					v[nv++] = { pl_var_float("p11_code_scale2"), &p11CodeScale2, true };
				}
				if (p11Cropped)
				{
					v[nv++] = { pl_var_ivec2("p11_org"), p11Crop->org, true };
					v[nv++] = { pl_var_ivec2("p11_rect_size"), p11Crop->size, true };
				}
				const std::shared_ptr<const std::string> header = c.headers->MeasureHeader(
					c.rgb, c.pict, fast, lowNormalised, ahead, usePrev, useField, useP11, haveP11S4);
				const char* body = p11Cropped ? P11CropMeasureBody() : (useP11 ? P11_MEASURE_BODY : (fast ? FAST_MEASURE_BODY : MEASURE_BODY));
				if (!Compute(dispatch, ahead ? "VideoProcessor detail pulse: measure (look-ahead)" : "VideoProcessor detail pulse: measure",
					*header, body, d, nd, v, nv, fast ? c.fastShmem : MeasureShmem(c), c.tilesX, c.tilesY, ahead ? -1 : 0, c.activeGpu))
				{
					error = "the measure pass failed";
					return false;
				}
			}
			{
				const float floorEnergy = static_cast<float>(FloorEnergy(safeDepth));
				const float winsorise = static_cast<float>(kWinsorise);
				const float decay = static_cast<float>(DecayPerFrame(params.sourceHz));
				const float deadZone = static_cast<float>(kDeadZone);
				const float cap = static_cast<float>(ClampCap(params.cap));
				const float fineCap = static_cast<float>(FineBandCap(params.cap));   // P-TD E4: grain bound on the fine band
				double c1Share = 1.0, c2Share = 0.0;
				GrainImpulseShares(c.geometry.scale, c1Share, c2Share);
				const float grainShare[3] = {
					static_cast<float>(c1Share),
					static_cast<float>(c2Share),
					static_cast<float>(GrainBandEnergyRatio()) };
				const float grainBound = static_cast<float>(kGrainGainBound);
				const float aheadRatio = static_cast<float>(kAheadMaxRatio);
				const int aheadOn = aheadValid ? 1 : 0;
				const pl_shader_desc d[3] = { Sampled("stats_in", statsOut), Sampled("weight_in", weightOut),
					Storage("ring", ring, PL_DESC_ACCESS_READWRITE) };
				const float fadeKeep2 = historyKeep2;
				const pl_shader_var v[16] = {
					{ pl_var_float("floor_energy"), &floorEnergy, true },
					{ pl_var_float("winsorise"), &winsorise, true },
					{ pl_var_float("ahead_keep2"), &aheadKeep2, true },
					{ pl_var_float("decay"), &decay, true },
					{ pl_var_float("dead_zone"), &deadZone, true },
					{ pl_var_float("cap"), &cap, true },
					{ pl_var_float("fine_cap"), &fineCap, true },
					{ pl_var_vec3("grain_share"), grainShare, true },
					{ pl_var_float("grain_bound"), &grainBound, true },
					{ pl_var_float("ahead_ratio"), &aheadRatio, true },
					{ pl_var_int("cur"), &cur, true },
					{ pl_var_int("n_valid"), &nValid, true },
					{ pl_var_int("scene_restart"), &sceneRestart, true },
					{ pl_var_int("n_use"), &nUse, true },
					{ pl_var_int("ahead_valid"), &aheadOn, true },
					{ pl_var_float("fade_keep2"), &fadeKeep2, true } };
				if (!Compute(dispatch, ahead ? "VideoProcessor detail pulse: reduce (look-ahead)" : "VideoProcessor detail pulse: reduce",
					ReduceHeaderFor(ahead, useField), REDUCE_BODY, d, 3, v, 16, sizeof(float) * 1024, 1, 1, ahead ? -1 : 1, c.activeGpu))
				{
					error = "the reduce pass failed";
					return false;
				}
			}
			return true;
		}

		// The apply pass: the held decision on `luma`'s own bands into dst. tileRatio: the decided
		// geometry per this picture's px (null: this picture is the decided geometry).
		// detail_pulse_fast when lowTex is given: the picture's low band read from it, computed
		// into it first when computeLow (a repeat or another geometry; a new frame's measure pass
		// computed it already).
		bool ApplyPass(pl_dispatch dispatch, pl_tex luma, pl_tex dst, pl_tex weight, pl_tex ring, const Constants& c,
			const float* tileRatio, std::string& error, pl_tex lowTex = nullptr, bool computeLow = false, bool lowNormalised = false)
		{
			const bool fast = lowTex != nullptr;
			if (fast && computeLow && !LowPass(dispatch, luma, c, lowTex, tileRatio == nullptr, error))
				return false;
			pl_shader_desc d[5] = { Sampled("src", luma), Storage("dst", dst), Sampled("weight_in", weight), Sampled("ring", ring) };
			int nd = 4;
			if (fast) d[nd++] = Sampled("low_in", lowTex);
			pl_shader_var v[5];
			int nv = CodeVars(c, v);
			if (tileRatio) v[nv++] = { pl_var_vec2("tile_ratio"), tileRatio, true };
			const std::shared_ptr<const std::string> header = c.headers->ApplyHeader(
				c.rgb, c.pict, fast, lowNormalised, tileRatio != nullptr, c.localClamp);
			const size_t shmem = fast ? c.fastShmem : c.bandShmem + sizeof(float) * 9;
			if (!Compute(dispatch, tileRatio ? "VideoProcessor detail pulse: apply (other geometry)" : "VideoProcessor detail pulse: apply",
				*header, fast ? FAST_APPLY_BODY : APPLY_BODY, d, nd, v, nv, shmem, c.tilesX, c.tilesY, tileRatio ? -1 : 2, c.activeGpu))
			{
				error = "the apply pass failed";
				return false;
			}
			return true;
		}
	}

	void SetPassTimers(pl_gpu gpu, bool on)
	{
		std::lock_guard<std::mutex> lock(g_timersMutex);
		if (g_timers.gpu)
			for (pl_timer& t : g_timers.timer)
				if (t) pl_timer_destroy(g_timers.gpu, &t);
		g_timers = PassTimers();
		if (on && gpu)
		{
			g_timers.gpu = gpu;
			for (pl_timer& t : g_timers.timer) t = pl_timer_create(gpu);
		}
	}

	void PassTimes(double ms[4], bool reset)
	{
		std::lock_guard<std::mutex> lock(g_timersMutex);
		g_timers.Drain();
		for (int i = 0; i < 4; ++i)
			ms[i] = g_timers.count[i] > 0 ? g_timers.ns[i] / g_timers.count[i] / 1e6 : 0.0;
		if (reset)
			for (int i = 0; i < 4; ++i) { g_timers.ns[i] = 0.0; g_timers.count[i] = 0; }
	}

	Module::~Module()
	{
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "detail_pulse", kReferenceHz);
		delete impl;
	}

	uint64_t Module::HistorySequence() const { return impl && impl->decided ? impl->lastSequence : 0; }
	int Module::HistoryFrames() const { return impl && impl->decided ? impl->behind : 0; }
	unsigned long long Module::BandMemoHits() const { return bandMemoHits; }
	unsigned long long Module::BandMemoFallbacks() const { return bandMemoFallbacks; }
	const std::string& Module::LastBandMemoFallback() const { return lastBandMemoFallback; }
	unsigned long long Module::P11EnergyHits() const { return p11EnergyHits; }
	unsigned long long Module::P11EnergyFallbacks() const { return p11EnergyFallbacks; }
	const std::string& Module::LastP11EnergyFallback() const { return lastP11EnergyFallback; }
	const std::string& Module::LastP11CropNote() const { return lastP11CropNote; }
	bool Module::LastP11CropBandsMissing() const { return lastP11CropBandsMissing; }
	unsigned long long Module::SceneVectorVetoes() const { return sceneVectorVetoes; }
	unsigned long long Module::AheadSceneHits() const { return aheadSceneHits; }
	unsigned long long Module::AheadSceneRestarts() const { return aheadSceneRestarts; }
	unsigned long long Module::AheadSceneFallbacks() const { return aheadSceneFallbacks; }
	const std::string& Module::LastAheadSceneFallback() const { return lastAheadSceneFallback; }

	void Module::Forget()
	{
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "detail_pulse", kReferenceHz);
		softWatch.Forget();   // cut_soft_reset M3: a stage that starts over judges confirmation afresh
		// GF-P5 S5: a stage that starts over has no scene verdict yet: no stale scene-judge fallback or keep on the status line.
		sceneUnavailable = false;
		sceneWhy = nullptr;
		lastHistoryKeep = 1.0f;
		lastAheadSceneFallback.clear();
		if (!impl) return;
		impl->decided = false;
		impl->behind = 0;
		impl->aheadSequence = 0;
	}

	bool Module::HoldsTextures() const
	{
		if (!impl)
			return false;
		for (const pl_tex tex : { impl->out, impl->outForeign, impl->stats[0], impl->stats[1], impl->weight,
			impl->aheadStats, impl->aheadWeight, impl->ring, impl->low, impl->lowForeign })
			if (tex)
				return true;
		return false;
	}

	void Module::Release(pl_gpu gpu)
	{
		if (impl)
		{
			const bool sameGpu = gpu != nullptr && (impl->ownerGpu == nullptr || impl->ownerGpu == gpu);
			{
				std::lock_guard<std::mutex> lock(g_timersMutex);
				if (sameGpu)
					g_timers.DestroyIfOwner(gpu);
				else if (impl->ownerGpu)
					g_timers.ForgetIfOwner(impl->ownerGpu);
			}
			for (pl_tex* tex : { &impl->out, &impl->outForeign, &impl->stats[0], &impl->stats[1], &impl->weight,
				&impl->aheadStats, &impl->aheadWeight, &impl->ring, &impl->low, &impl->lowForeign })
			{
				if (*tex && sameGpu) pl_tex_destroy(gpu, tex);
				*tex = nullptr;
			}
		}
		if (rateNotice.InFallback())
			GeneralRate::NoteFallback(rateNotice, true, "detail_pulse", kReferenceHz);
		delete impl;
		impl = nullptr;
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result, bool upstreamModified)
	{
		error.clear();
		if (!gpu || !dispatch || source.num_planes <= 0)
		{
			error = "nothing to stabilise";
			return false;
		}
		const pl_tex luma = source.planes[0].texture;
		if (!luma || !luma->params.sampleable)
		{
			error = "no sampleable luma plane";
			++failures;
			return false;
		}
		// Hunt 3 F8: counted (the renderer reports the stage inactive), never a silent no-op.
		if (PlaneKind(source) < 0)
		{
			error = "the first plane is neither luma nor one-plane RGB";
			++failures;
			return false;
		}
		if (impl && impl->ownerGpu && impl->ownerGpu != gpu)
		{
			// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
			{
				std::lock_guard<std::mutex> lock(g_timersMutex);
				g_timers.ForgetIfOwner(impl->ownerGpu);
			}
			delete impl;
			impl = nullptr;
		}
		if (!impl) impl = new Impl();
		Impl& m = *impl;
		m.ownerGpu = gpu;
		Constants c;
		Prepare(luma, params, c, &source, gpu);
		if (!c.rgb)
			m.codeScale = c.codeScale;
		const bool sameGeometry = m.decided && c.geometry == m.geometry;
		const bool repeat = sameGeometry && params.sequence != 0 && params.sequence == m.lastSequence;
		const bool consecutive = sameGeometry && m.lastSequence != 0 && params.sequence == m.lastSequence + 1;
		VpSkeleton::AcquireResult memoBand;
		pl_tex memoLowTex = nullptr;
		if (!repeat)
		{
			std::string why;
			if (TryAcquireBandMemo(params, params.sequence, c, luma, false, upstreamModified, memoBand, memoLowTex, why))
			{
				++bandMemoHits;
				lastBandMemoFallback.clear();
			}
			else
			{
				++bandMemoFallbacks;
				lastBandMemoFallback = why;
			}
		}
		const bool needLocalLow = memoLowTex == nullptr && params.fast;
		pl_fmt f4 = Float32(gpu, 4);
		if (!Ensure(gpu, m.out, c.geometry.w, c.geometry.h, StorableLike(gpu, luma->params.format), true) ||
			!f4 || !EnsureRing(gpu, m.ring) || (needLocalLow && !Ensure(gpu, m.low, c.halfW, c.halfH, Float32(gpu, 1))))
		{
			error = "no storable textures";
			++failures;
			return false;
		}
		pl_tex activeLow = memoLowTex ? memoLowTex : (params.fast ? m.low : nullptr);
		const bool lowFromMemo = memoLowTex != nullptr;
		if (!repeat)
		{
			const int next = 1 - m.statsIndex;
			if (!Ensure(gpu, m.stats[next], c.tilesX, c.tilesY, f4) || !Ensure(gpu, m.weight, c.tilesX, c.tilesY, f4))
			{
				error = "no storable textures";
				++failures;
				m.decided = false;
				return false;
			}
			const int slot = m.decided ? (m.cur + 1) % kRingSlots : 0;
			const int nValid = consecutive ? (std::min)(m.behind + 1, kRingSlots - 2) : 0;
			GeneralRate::NoteFallback(rateNotice, params.sourceHz > 0.0, "detail_pulse", kReferenceHz);
			const int nUse = (std::min)(nValid, WindowFrames(params.sourceHz));
			const bool aheadValid = m.aheadSequence != 0 && params.sequence != 0 && m.aheadSequence == params.sequence + 1 &&
				m.aheadGeometry == c.geometry;
			// The cut / fade verdict: the shared judge's, read from the scene group (U7 over P4; registered fix D8). A frame
			// with no readable group restarts (no private fallback) and is counted. U7 v3: a fade is a partial reset (the history
			// reduced by its keep, squared for the energies the ring holds); a fade group without a keep restarts, shown.
			// cut_soft_reset (Params::softReset): a soft reset takes the SAME keep path (historyKeep = SoftResetKeep), counted apart.
			int sceneRestart = 0;
			float historyKeep2 = 1.0f;
			if (nValid > 0)
			{
				const VpDetailRestore::SceneRestartAnswer scene = VpDetailRestore::SceneRestartOf(params.sequence, params.sceneReader,
					params.softReset, params.vectorVeto, params.vectorTrustReader, params.memo);
				sceneRestart = scene.restart ? 1 : 0;
				sceneUnavailable = !scene.fromRecord || scene.fadeWithoutKeep;
				sceneWhy = scene.fadeWithoutKeep ? VpDetailRestore::SceneFadeWithoutKeepWhy() : nullptr;
				if (!scene.fromRecord)
					++sceneMissing;
				if (scene.fadeWithoutKeep)
					++sceneFadeRestarts;
				if (scene.vectorVetoed)
					++sceneVectorVetoes;
				if (scene.fadePartial || scene.softPartial)
					historyKeep2 = scene.historyKeep * scene.historyKeep;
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
				// GF-P5 S5: a self-restart frame (no valid history) asks no scene verdict: the last frame's is not carried over.
				sceneUnavailable = false;
				sceneWhy = nullptr;
				lastHistoryKeep = 0.0f;
			}
			bool aheadAllowed = false;
			// W23-IR-M2: aheadKeep2 is the attenuation across t -> t+1 (independent of historyKeep2 for t-1 -> t).
			float aheadKeep2 = 1.0f;
			if (aheadValid && nValid > 0 && sceneRestart == 0)
			{
				const VpDetailRestore::SceneRestartAnswer aheadScene = VpDetailRestore::SceneRestartOf(m.aheadSequence,
					params.sceneReader, params.softReset, params.vectorVeto, params.vectorTrustReader, params.memo);
				if (!aheadScene.fromRecord)
				{
					aheadAllowed = false;
					++aheadSceneFallbacks;
					const char* why = VpDetailRestore::SceneUnavailableWhy();
					lastAheadSceneFallback = why ? why : "scene unavailable";
				}
				else if (aheadScene.restart)
				{
					aheadAllowed = false;
					++aheadSceneRestarts;
					lastAheadSceneFallback.clear();
				}
				else
				{
					aheadAllowed = true;
					++aheadSceneHits;
					lastAheadSceneFallback.clear();
					aheadKeep2 = (aheadScene.fadePartial || aheadScene.softPartial)
						? (aheadScene.historyKeep * aheadScene.historyKeep)
						: 1.0f;
				}
			}
			VpSkeleton::AcquireResult memoP11;
			VpLaneProducts::P11BandTextures p11Tex;
			int p11Block = 0;
			P11CropGeom p11Crop;
			{
				std::string p11Why;
				if (TryAcquireP11BandEnergies(params, params.sequence, c, luma, false, upstreamModified, memoP11, p11Tex, p11Block, p11Crop,
						p11Why))
				{
					++p11EnergyHits;
					lastP11EnergyFallback.clear();
					lastP11CropNote = p11Crop.note;
					lastP11CropBandsMissing = p11Crop.bandsMissing;
				}
				else
				{
					++p11EnergyFallbacks;
					lastP11EnergyFallback = p11Why;
					lastP11CropNote = p11Crop.bandsMissing ? p11Crop.note : std::string();
					lastP11CropBandsMissing = p11Crop.bandsMissing;
				}
			}
			if (!MeasureAndReduce(dispatch, luma, params, c, m.stats[next], m.weight,
				consecutive && m.stats[m.statsIndex] ? m.stats[m.statsIndex] : nullptr, m.ring,
				false, slot, nValid, nUse, sceneRestart, aheadAllowed, error, activeLow, historyKeep2, lowFromMemo, lowFromMemo,
				p11Tex.s2 ? &p11Tex : nullptr, p11Block, aheadKeep2, &p11Crop))
			{
				++failures;
				m.decided = false;
				return false;
			}
			m.statsIndex = next;
			m.cur = slot;
			m.behind = nValid;
			m.lastSequence = params.sequence;
			m.geometry = c.geometry;
			m.decided = true;
			if (aheadAllowed) ++aheadUsed;
		}
		// detail_pulse_fast / kBandMemo: a new frame reads back the low band from kBandMemo or its measure pass;
		// a repeat (another picture: hunt 3 F6) computes its own.
		if (!ApplyPass(dispatch, luma, m.out, m.weight, m.ring, c, nullptr, error, activeLow, !lowFromMemo && repeat, lowFromMemo))
		{
			++failures;
			m.decided = false;
			return false;
		}
		pl_frame frame = source;
		VpvGpu::AnchorOutputFrameBitEncoding(luma, frame.repr.bits);
		frame.planes[0].texture = m.out;
		result = frame;
		++frames;
		return true;
	}

	bool Module::ApplyForeign(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result)
	{
		error.clear();
		if (!gpu || !dispatch || source.num_planes <= 0 || !impl || !impl->decided || !impl->ring || !impl->weight ||
			(impl->ownerGpu && impl->ownerGpu != gpu))
		{
			error = "no decision held";
			return false;
		}
		const pl_tex luma = source.planes[0].texture;
		if (!luma || !luma->params.sampleable || PlaneKind(source) < 0)
		{
			error = "the first plane is neither luma nor one-plane RGB";
			++failures;
			return false;
		}
		Impl& m = *impl;
		Constants c;
		Prepare(luma, params, c, &source, gpu);
		if (!Ensure(gpu, m.outForeign, c.geometry.w, c.geometry.h, StorableLike(gpu, luma->params.format), true) ||
			(params.fast && !Ensure(gpu, m.lowForeign, c.halfW, c.halfH, Float32(gpu, 1))))
		{
			error = "no storable textures";
			++failures;
			return false;
		}
		const float ratio[2] = { static_cast<float>(m.geometry.w) / c.geometry.w, static_cast<float>(m.geometry.h) / c.geometry.h };
		if (!ApplyPass(dispatch, luma, m.outForeign, m.weight, m.ring, c, ratio, error, params.fast ? m.lowForeign : nullptr, true))
		{
			++failures;
			return false;
		}
		pl_frame frame = source;
		VpvGpu::AnchorOutputFrameBitEncoding(luma, frame.repr.bits);
		frame.planes[0].texture = m.outForeign;
		result = frame;
		return true;
	}

	bool Module::MeasureAhead(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& next, uint64_t sequence, const Params& params,
		VpDebander::Module* debander, const VpDebander::Params* deband)
	{
		error.clear();
		if (!gpu || !dispatch || next.num_planes <= 0 || !next.planes[0].texture || sequence == 0 || PlaneKind(next) != 0)
		{
			error = "nothing to measure ahead";
			return false;
		}
		pl_frame measured = next;
		bool didDeband = false;
		if (debander && deband && deband->thresholdCodes > 0.0)
		{
			// Hunt 3 F4: as Apply's frame - the debander first, per picture (no hold along a
			// field that belongs to the current frame), in its look-ahead slot.
			VpDebander::Params p = *deband;
			p.field = nullptr;
			p.grainError = nullptr;
			p.sequence = sequence;
			pl_frame debanded{};
			if (!debander->Apply(gpu, dispatch, next, p, debanded, VpDebander::Module::kSlotLookAhead))
			{
				error = "the look-ahead deband failed (" + debander->LastError() + ")";
				return false;
			}
			measured = debanded;
			didDeband = true;
		}
		if (impl && impl->ownerGpu && impl->ownerGpu != gpu)
		{
			std::lock_guard<std::mutex> lock(g_timersMutex);
			g_timers.ForgetIfOwner(impl->ownerGpu);
			delete impl;
			impl = nullptr;
		}
		if (!impl) impl = new Impl();
		Impl& m = *impl;
		m.ownerGpu = gpu;
		const pl_tex luma = measured.planes[0].texture;
		Constants c;
		Prepare(luma, params, c, &measured, gpu);
		VpSkeleton::AcquireResult memoBand;
		pl_tex memoLowTex = nullptr;
		{
			std::string why;
			if (TryAcquireBandMemo(params, sequence, c, luma, false, didDeband, memoBand, memoLowTex, why))
			{
				++bandMemoHits;
			}
		}
		const bool lowFromMemo = memoLowTex != nullptr;
		pl_fmt f4 = Float32(gpu, 4);
		if (!f4 || !EnsureRing(gpu, m.ring) || !Ensure(gpu, m.aheadStats, c.tilesX, c.tilesY, f4) ||
			!Ensure(gpu, m.aheadWeight, c.tilesX, c.tilesY, f4) || (!lowFromMemo && params.fast && !Ensure(gpu, m.low, c.halfW, c.halfH, Float32(gpu, 1))))
		{
			error = "no storable textures";
			++failures;
			return false;
		}
		VpSkeleton::AcquireResult memoP11;
		VpLaneProducts::P11BandTextures p11Tex;
		int p11Block = 0;
		P11CropGeom p11Crop;
		{
			std::string p11Why;
			if (TryAcquireP11BandEnergies(params, sequence, c, luma, false, didDeband, memoP11, p11Tex, p11Block, p11Crop, p11Why))
			{
				++p11EnergyHits;
			}
		}
		m.aheadSequence = 0;
		if (!MeasureAndReduce(dispatch, luma, params, c, m.aheadStats, m.aheadWeight, nullptr, m.ring,
			true, 0, 0, 0, 0, false, error, lowFromMemo ? memoLowTex : (params.fast ? m.low : nullptr), 1.0f, lowFromMemo, lowFromMemo,
			p11Tex.s2 ? &p11Tex : nullptr, p11Block, 1.0f, &p11Crop))
		{
			++failures;
			return false;
		}
		m.aheadSequence = sequence;
		m.aheadGeometry = c.geometry;
		return true;
	}

	bool Module::MeasureAhead(pl_gpu gpu, pl_dispatch dispatch, pl_tex luma, uint64_t sequence, const Params& params)
	{
		error.clear();
		if (!gpu || !dispatch || !luma || !luma->params.sampleable || sequence == 0)
		{
			error = "nothing to measure ahead";
			return false;
		}
		if (impl && impl->ownerGpu && impl->ownerGpu != gpu)
		{
			std::lock_guard<std::mutex> lock(g_timersMutex);
			g_timers.ForgetIfOwner(impl->ownerGpu);
			delete impl;
			impl = nullptr;
		}
		if (!impl) impl = new Impl();
		Impl& m = *impl;
		m.ownerGpu = gpu;
		// The next frame shares the current one's representation: the code scale is the last
		// luma-plane Apply's (a bare texture does not say where its signal's bits sit).
		if (!(m.codeScale > 0.0f))
		{
			error = "no frame applied yet";
			return false;
		}
		Constants c;
		Prepare(luma, params, c, nullptr, gpu);
		c.codeScale = m.codeScale;
		VpSkeleton::AcquireResult memoBand;
		pl_tex memoLowTex = nullptr;
		{
			std::string why;
			if (TryAcquireBandMemo(params, sequence, c, luma, false, false, memoBand, memoLowTex, why))
			{
				++bandMemoHits;
			}
		}
		const bool lowFromMemo = memoLowTex != nullptr;
		pl_fmt f4 = Float32(gpu, 4);
		if (!f4 || !EnsureRing(gpu, m.ring) || !Ensure(gpu, m.aheadStats, c.tilesX, c.tilesY, f4) ||
			!Ensure(gpu, m.aheadWeight, c.tilesX, c.tilesY, f4) || (!lowFromMemo && params.fast && !Ensure(gpu, m.low, c.halfW, c.halfH, Float32(gpu, 1))))
		{
			error = "no storable textures";
			++failures;
			return false;
		}
		VpSkeleton::AcquireResult memoP11;
		VpLaneProducts::P11BandTextures p11Tex;
		int p11Block = 0;
		P11CropGeom p11Crop;
		{
			std::string p11Why;
			if (TryAcquireP11BandEnergies(params, sequence, c, luma, false, false, memoP11, p11Tex, p11Block, p11Crop, p11Why))
			{
				++p11EnergyHits;
			}
		}
		m.aheadSequence = 0;
		if (!MeasureAndReduce(dispatch, luma, params, c, m.aheadStats, m.aheadWeight, nullptr, m.ring,
			true, 0, 0, 0, 0, false, error, lowFromMemo ? memoLowTex : (params.fast ? m.low : nullptr), 1.0f, lowFromMemo, lowFromMemo,
			p11Tex.s2 ? &p11Tex : nullptr, p11Block, 1.0f, &p11Crop))
		{
			++failures;
			return false;
		}
		m.aheadSequence = sequence;
		m.aheadGeometry = c.geometry;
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

	CpuBandResult AcquireWideCpuBand(const std::vector<float>& halfPlane, int hw, int hh, double scale,
		VpSkeleton::SkeletonMemo* memo, uint64_t seq)
	{
		VpUnit::BandMemo::BandKey key;
		key.resolution = VpUnit::BandMemo::Stage::Half;
		key.width = hw > 0 ? static_cast<uint32_t>(hw) : 0u;
		key.height = hh > 0 ? static_cast<uint32_t>(hh) : 0u;
		key.sigmaPx = WideSigma(scale);
		key.law = VpUnit::BandMemo::Law::Low;
		key.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
		return AcquireCpuBandForKey(halfPlane, hw, hh, key, memo, seq);
	}
}
