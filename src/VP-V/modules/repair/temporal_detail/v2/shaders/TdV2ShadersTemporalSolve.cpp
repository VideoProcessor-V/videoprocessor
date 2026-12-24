// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Shaders — Pass 2A Cell Stats, Pass 2B Headers, Pass 2-EB Prep/Reduce/History, DPB Kalman.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>

namespace TdV2
{
namespace Gpu
{
namespace Shaders
{
	// ---- PASS 2A (Speedup 2): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per cell).
	// Reads curBands, refBands[0..K-1], packed ref_flags (R16), motion_gate, cell_prior ONCE per pixel.
	// Outputs: cell_focus (cw x ch RGBA32F: focusFlags[bit0=focusChange, bit1=isDefocused], cellOwnGrainVar, spatialDetailRms, isFace),
	//          warp_diag  (cw x ch RG32F: borderBilinCount, warpBadRefMask),
	//          cell_stats (3*cw x 3*ch RGBA32F: per band b, row0=(n,mu0,mu1,mu2), row1=(S00,S01,S02,S11), row2=(S12,S22,0,0)).
	// Shared band-fetch helpers used by Pass 1-ANC (td_v2_p1_anchor_heldout) and Pass 2A (td_v2_p2a_cell_stats).
	extern const char* const kBandFetchHelpers = R"GLSL(
vec4 td_fetch_cur_band(ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
    vec2 ld3 = td_sample_half_ld3(cur_bands_ld3, p, halfActive);
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    return texelFetch(cur_bands, p, 0);
#endif
}

vec4 td_fetch_ref_band(int k, ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = vec2(0.0);
    vec2 ld3 = vec2(0.0);
    if (k == 0) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_0, p, halfActive); }
    else if (k == 1) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_1, p, halfActive); }
    else { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_2, p, halfActive); }
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    if (k == 0) return texelFetch(ref_bands_0, p, 0);
    if (k == 1) return texelFetch(ref_bands_1, p, 0);
    return texelFetch(ref_bands_2, p, 0);
#endif
}

float td_band_comp(vec4 v, int b)
{
    if (b == 0) return v.x;
    if (b == 1) return v.y;
    return v.z;
}
)GLSL";

	// Carbon LOW-2: Stride-65 padding (30 * 65 = 1950 floats, +120 B LDS) eliminates 24-way/32-way LDS bank conflicts!
	extern const char* const kPass2CellStatsHeader = R"GLSL(
shared float td_p2a_sh[1950];
shared uint td_p2a_m[64];
shared float td_p2a_meta[12];

void td_welford_add(inout float n, inout vec3 mu, inout vec4 sA, inout vec2 sB, vec3 x)
{
    float nNew = n + 1.0;
    float invN = 1.0 / nNew;
    vec3 d = x - mu;
    float w = n * invN;
    mu += d * invN;
    vec3 dw = d * w;
#if defined(TD_REF_K) && (TD_REF_K == 1)
    sA.x += d.x * dw.x;
#elif defined(TD_REF_K) && (TD_REF_K == 2)
    sA.xy += vec2(d.x * dw.x, d.x * dw.y);
    sA.w += d.y * dw.y;
#else
    sA += vec4(d.x * dw.x, d.x * dw.y, d.x * dw.z, d.y * dw.y);
    sB += vec2(d.y * dw.z, d.z * dw.z);
#endif
    n = nNew;
}

void td_cp_merge(inout float nA, inout vec3 muA, inout vec4 sAA, inout vec2 sBA,
                 float nB, vec3 muB, vec4 sAB, vec2 sBB)
{
    if (nB <= 0.5) return;
    if (nA <= 0.5)
    {
        nA = nB; muA = muB; sAA = sAB; sBA = sBB;
        return;
    }
    float nNew = nA + nB;
    float invNew = 1.0 / nNew;
    vec3 d = muB - muA;
    float w = (nA * nB) * invNew;
    muA += d * (nB * invNew);
#if defined(TD_REF_K) && (TD_REF_K == 1)
    sAA.x += sAB.x + (d.x * d.x) * w;
#elif defined(TD_REF_K) && (TD_REF_K == 2)
    sAA.xy += sAB.xy + vec2(d.x * d.x, d.x * d.y) * w;
    sAA.w += sAB.w + (d.y * d.y) * w;
#else
    sAA += sAB + vec4(d.x * d.x, d.x * d.y, d.x * d.z, d.y * d.y) * w;
    sBA += sBB + vec2(d.y * d.z, d.z * d.z) * w;
#endif
    nA = nNew;
}

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
vec2 td_p2a_ld3_lds_eval(int bL, int i00, int i10, int i01, int i11, vec2 f)
{
    int bD = 400 + bL;
    float lTop = td_p2a_sh[bL + i00] + (td_p2a_sh[bL + i10] - td_p2a_sh[bL + i00]) * f.x;
    float lBot = td_p2a_sh[bL + i01] + (td_p2a_sh[bL + i11] - td_p2a_sh[bL + i01]) * f.x;
    float dTop = td_p2a_sh[bD + i00] + (td_p2a_sh[bD + i10] - td_p2a_sh[bD + i00]) * f.x;
    float dBot = td_p2a_sh[bD + i01] + (td_p2a_sh[bD + i11] - td_p2a_sh[bD + i01]) * f.x;
    return vec2(lTop + (lBot - lTop) * f.y, dTop + (dBot - dTop) * f.y);
}
#endif
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	// Dispatch: TD_CW x TD_CH workgroups of 16x4 (64 threads/cell, 16-wide coalesced loads, 7.8 KB LDS, zero local arrays!).
	extern const char* const kPass2CellStatsPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int K = int(round(u_k));
int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
ivec2 hLo = halfActive.xy;
ivec2 hHi = max(halfActive.xy, halfActive.zw - ivec2(1));
ivec2 hBase = ivec2(cell.x * 8 - 1, cell.y * 8 - 1);

int x0 = max(ax0, cell.x * TD_CELL_PX);
int y0 = max(ay0, cell.y * TD_CELL_PX);
int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX);
int y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);

int ancIdx = int(round(u_anchor_ref_idx));
bool cellAncBarred = (u_has_cell_drift > 0.5) && (ancIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);
bool rtLmOnly = (u_realtime_lm_only > 0.5);
int cellGateMaskL = 0;
int cellGateMaskMH = 0;
int cellGateMaskH = 0;
if (K > 0 && !(0 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 1; if (mg.y > 0.0) cellGateMaskMH |= 1; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 1; }
if (K > 1 && !(1 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 2; if (mg.y > 0.0) cellGateMaskMH |= 2; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 2; }
if (K > 2 && !(2 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 4; if (mg.y > 0.0) cellGateMaskMH |= 4; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 4; }
int cellAnyMask = cellGateMaskL | cellGateMaskMH | cellGateMaskH;

// Pass 3A Phase A zero-loss cell early-out (BLOCKER-C FXC cs_5_0 X3663 safe!):
// ONLY pure-uniform `earlyBar` (gl_WorkGroupID + cbuffer only) returns early before barrier().
// PROD-9.3 (C22): `earlyFace` skips ONLY reference fetches (keeping current-frame stats for td.maps F4/F6),
// and gate-rejected cells still compute focus-change & F4/F6 diagnostics matching CPU 1:1.
// Rank 0 GA107 <=64 VGPR fix: fetch face_mask ONCE and eliminate duplicate 8-UAV early-store block
// so empty/bar and face cells skip Welford loops cleanly and exit through the single epilogue store.
bool cellIsFaceOnce = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
bool phaseASkipCell = false;
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    bool earlyBar = (x0 >= x1) || (y0 >= y1);
    if (earlyBar)
    {
        if (tid == 0)
        {
            imageStore(cell_focus, cell, vec4(0.0, 0.0, 0.0, 0.0));
            imageStore(warp_diag, cell, vec4(0.0, 0.0, 0.0, 0.0));
            imageStore(cell_ref_energy, ivec2(cell.x, cell.y), vec4(0.0));
            imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), vec4(0.0, 0.0, 0.0, 1.0));
            imageStore(cell_ref_energy, ivec2(cell.x, TD_CH + cell.y), vec4(0.0));
            imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
#if TD_EXPORT_FOCUS_MAP
            imageStore(luma_focus_map_out, cell, vec4(0.0, 1.0, 0.0, 0.0));
#endif
#if TD_NEED_REGION_AUX
            imageStore(cell_region_aux, ivec2(cell.x, cell.y), vec4(1.0, 0.0, 0.0, 0.0));
            imageStore(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), vec4(0.0));
#endif
        }
        if (tid < 3)
        {
            int b = tid;
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(0.0));
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(0.0));
        }
        return;
    }
    phaseASkipCell = cellIsFaceOnce;
}
#endif

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
bool ldsHalfOk = (hBase.x <= hHi.x && hBase.x + 9 >= hLo.x && hBase.y <= hHi.y && hBase.y + 9 >= hLo.y);
if (ldsHalfOk)
{
    for (int idx = tid; idx < 100; idx += 64)
    {
        int hy = idx / 10;
        int hx = idx - hy * 10;
        ivec2 hq = clamp(ivec2(hBase.x + hx, hBase.y + hy), hLo, hHi);
        vec2 cLd = td_unpack_band_ld3(texelFetch(cur_bands_ld3, hq, 0).xy);
        td_p2a_sh[idx] = cLd.x;
        td_p2a_sh[400 + idx] = cLd.y;
        if (!phaseASkipCell)
        {
            if (K > 0 && (cellAnyMask & 1) != 0) { vec2 r0 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_0, hq, 0).xy); td_p2a_sh[100 + idx] = r0.x; td_p2a_sh[500 + idx] = r0.y; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (K > 1 && (cellAnyMask & 2) != 0) { vec2 r1 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_1, hq, 0).xy); td_p2a_sh[200 + idx] = r1.x; td_p2a_sh[600 + idx] = r1.y; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (K > 2 && (cellAnyMask & 4) != 0) { vec2 r2 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_2, hq, 0).xy); td_p2a_sh[300 + idx] = r2.x; td_p2a_sh[700 + idx] = r2.y; }
#endif
        }
    }
}
memoryBarrierShared();
barrier();
#endif

float curM2 = 0.0, curD3_2 = 0.0, curH2 = 0.0, curOg2 = 0.0;
float activeCnt = 0.0, borderCnt = 0.0;
float muY = 0.0, sY = 0.0;
uint badMask = 0u;
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
float refM2_0 = 0.0, refM2_1 = 0.0, refM2_2 = 0.0;
float refD3_0 = 0.0, refD3_1 = 0.0, refD3_2 = 0.0;
float refH2_0 = 0.0, refH2_1 = 0.0, refH2_2 = 0.0;

float n0 = 0.0, n1 = 0.0, n2 = 0.0;
vec3 mu0 = vec3(0.0), mu1 = vec3(0.0), mu2 = vec3(0.0);
vec4 sA0 = vec4(0.0), sA1 = vec4(0.0), sA2 = vec4(0.0);
vec2 sB0 = vec2(0.0), sB1 = vec2(0.0), sB2 = vec2(0.0);

for (int oy = ly; oy < TD_CELL_PX; oy += 4)
{
    int py = cell.y * TD_CELL_PX + oy;
    if (py < y0 || py >= y1) continue;
    for (int ox = lx; ox < TD_CELL_PX; ox += 16)
    {
#if defined(TD_CHECKERBOARD_STATS) && TD_CHECKERBOARD_STATS
        if (((ox ^ oy) & 1) != 0) continue;
#endif
        int px = cell.x * TD_CELL_PX + ox;
        if (px < x0 || px >= x1) continue;

        ivec2 p = ivec2(px, py);
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
        int ldI00 = 0, ldI10 = 0, ldI01 = 0, ldI11 = 0;
        vec2 ldF = vec2(0.0);
        if (ldsHalfOk)
        {
            vec2 hc = clamp((vec2(p) - vec2(0.5)) * 0.5, vec2(hLo), vec2(hHi));
            ivec2 hi0 = ivec2(floor(hc));
            ivec2 hi1 = min(hHi, hi0 + ivec2(1));
            int rx0 = hi0.x - hBase.x; int rx1 = hi1.x - hBase.x;
            int ry0 = hi0.y - hBase.y; int ry1 = hi1.y - hBase.y;
            ldF = hc - vec2(hi0);
            ldI00 = ry0 * 10 + rx0; ldI10 = ry0 * 10 + rx1;
            ldI01 = ry1 * 10 + rx0; ldI11 = ry1 * 10 + rx1;
        }
        vec2 cMh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
        vec2 cLd3 = ldsHalfOk ? td_p2a_ld3_lds_eval(0, ldI00, ldI10, ldI01, ldI11, ldF)
                              : td_sample_half_ld3(cur_bands_ld3, p, halfActive);
        vec4 cb = vec4(cLd3.x, cMh.x - cLd3.x, cMh.y, cLd3.y);
#else
        vec4 cb = td_fetch_cur_band(p, halfActive);
#endif
        activeCnt += 1.0;
#if TD_NEED_LUMA_STATS
        {
            float cleanYVal = cb.x + cb.y + cb.z;
            float dY = cleanYVal - muY;
            muY += dY / activeCnt;
            sY += dY * (cleanYVal - muY);
        }
#endif
        curM2 += cb.y * cb.y;
        curD3_2 += cb.w * cb.w;
        curH2 += cb.z * cb.z;
        {
            float rv = td_rec_code(texelFetch(rec_y, p, 0).x);
            float cv = sameCleanRec ? rv : td_in_code(texelFetch(cur_clean, p, 0).x);
            if (td_is_bad(rv) || td_is_bad(cv))
                badMask |= 32u;
            else if (hasCleanSplit && !sameCleanRec)
            {
                float og = rv - cv;
                curOg2 += og * og;
            }
        }
        if (phaseASkipCell) continue; // PROD-9.3 (C22): face cell keeps current-frame F4/F6 stats only

        uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
        if ((packedFl & 512u) != 0u) badMask |= 16u;
        int refValidMask = 0;
        vec4 rb0 = vec4(0.0), rb1 = vec4(0.0), rb2 = vec4(0.0);
        if (K > 0)
        {
            int fl = td_unpack_ref_flags(packedFl, 0);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 1u;
            if ((cellAnyMask & 1) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 1;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(100, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_0, p, halfActive);
                rb0 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb0 = td_fetch_ref_band(0, p, halfActive);
#endif
                refM2_0 += rb0.y * rb0.y; refD3_0 += rb0.w * rb0.w; refH2_0 += rb0.z * rb0.z;
            }
        }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
        if (K > 1)
        {
            int fl = td_unpack_ref_flags(packedFl, 1);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 2u;
            if ((cellAnyMask & 2) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 2;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(200, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_1, p, halfActive);
                rb1 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb1 = td_fetch_ref_band(1, p, halfActive);
#endif
                refM2_1 += rb1.y * rb1.y; refD3_1 += rb1.w * rb1.w; refH2_1 += rb1.z * rb1.z;
            }
        }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
        if (K > 2)
        {
            int fl = td_unpack_ref_flags(packedFl, 2);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 4u;
            if ((cellAnyMask & 4) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 4;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(300, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_2, p, halfActive);
                rb2 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb2 = td_fetch_ref_band(2, p, halfActive);
#endif
                refM2_2 += rb2.y * rb2.y; refD3_2 += rb2.w * rb2.w; refH2_2 += rb2.z * rb2.z;
            }
        }
#endif

        if (cellGateMaskL != 0 && (refValidMask & cellGateMaskL) == cellGateMaskL)
        {
            vec3 d = vec3(0.0); bool ok = true;
#if defined(TD_BAND_NORM16) && TD_BAND_NORM16
            // RG16 UNORM reads are hardware-clamped finite in [0, 1]; NaNs are already trapped in p1_warp packedFl.
            if ((cellGateMaskL & 1) != 0) d.x = cb.x - rb0.x;
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if ((cellGateMaskL & 2) != 0) d.y = cb.x - rb1.x;
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if ((cellGateMaskL & 4) != 0) d.z = cb.x - rb2.x;
#endif
            td_welford_add(n0, mu0, sA0, sB0, d);
#else
            if ((cellGateMaskL & 1) != 0) { float v = cb.x - rb0.x; if (td_is_bad(v)) ok = false; else d.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (ok && (cellGateMaskL & 2) != 0) { float v = cb.x - rb1.x; if (td_is_bad(v)) ok = false; else d.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (ok && (cellGateMaskL & 4) != 0) { float v = cb.x - rb2.x; if (td_is_bad(v)) ok = false; else d.z = v; }
#endif
            if (ok) td_welford_add(n0, mu0, sA0, sB0, d);
#endif
        }
        if (cellGateMaskMH != 0 && (refValidMask & cellGateMaskMH) == cellGateMaskMH)
        {
            vec3 dM = vec3(0.0); bool okM = true;
#if defined(TD_BAND_NORM16) && TD_BAND_NORM16
            if ((cellGateMaskMH & 1) != 0) dM.x = cb.y - rb0.y;
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if ((cellGateMaskMH & 2) != 0) dM.y = cb.y - rb1.y;
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if ((cellGateMaskMH & 4) != 0) dM.z = cb.y - rb2.y;
#endif
            td_welford_add(n1, mu1, sA1, sB1, dM);
#else
            if ((cellGateMaskMH & 1) != 0) { float v = cb.y - rb0.y; if (td_is_bad(v)) okM = false; else dM.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (okM && (cellGateMaskMH & 2) != 0) { float v = cb.y - rb1.y; if (td_is_bad(v)) okM = false; else dM.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (okM && (cellGateMaskMH & 4) != 0) { float v = cb.y - rb2.y; if (td_is_bad(v)) okM = false; else dM.z = v; }
#endif
            if (okM) td_welford_add(n1, mu1, sA1, sB1, dM);
#endif
        }
        if (!rtLmOnly && cellGateMaskH != 0 && (refValidMask & cellGateMaskH) == cellGateMaskH)
        {
            vec3 dH = vec3(0.0); bool okH = true;
#if defined(TD_BAND_NORM16) && TD_BAND_NORM16
            if ((cellGateMaskH & 1) != 0) dH.x = cb.z - rb0.z;
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if ((cellGateMaskH & 2) != 0) dH.y = cb.z - rb1.z;
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if ((cellGateMaskH & 4) != 0) dH.z = cb.z - rb2.z;
#endif
            td_welford_add(n2, mu2, sA2, sB2, dH);
#else
            if ((cellGateMaskH & 1) != 0) { float v = cb.z - rb0.z; if (td_is_bad(v)) okH = false; else dH.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (okH && (cellGateMaskH & 2) != 0) { float v = cb.z - rb1.z; if (td_is_bad(v)) okH = false; else dH.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (okH && (cellGateMaskH & 4) != 0) { float v = cb.z - rb2.z; if (td_is_bad(v)) okH = false; else dH.z = v; }
#endif
            if (okH) td_welford_add(n2, mu2, sA2, sB2, dH);
#endif
        }
    }
}
)GLSL";

	extern const char* const kPass2CellStatsPart2a = R"GLSL(
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
memoryBarrierShared();
barrier();
#endif

// Phase 2: 30-thread parallel reduction of ALL 15 diag/focus/refH2 sums (1 reduction barrier; stride-65 bank-conflict-free!).
td_p2a_sh[0 * 65 + tid] = curM2;
td_p2a_sh[1 * 65 + tid] = curD3_2;
td_p2a_sh[2 * 65 + tid] = curH2;
td_p2a_sh[3 * 65 + tid] = activeCnt;
td_p2a_sh[4 * 65 + tid] = refM2_0;
td_p2a_sh[5 * 65 + tid] = refD3_0;
td_p2a_sh[6 * 65 + tid] = refM2_1;
td_p2a_sh[7 * 65 + tid] = refD3_1;
td_p2a_sh[8 * 65 + tid] = refM2_2;
td_p2a_sh[9 * 65 + tid] = refD3_2;
td_p2a_sh[10 * 65 + tid] = borderCnt;
td_p2a_sh[11 * 65 + tid] = curOg2;
td_p2a_sh[12 * 65 + tid] = refH2_0;
td_p2a_sh[13 * 65 + tid] = refH2_1;
td_p2a_sh[14 * 65 + tid] = refH2_2;
#if TD_NEED_LUMA_STATS
td_p2a_sh[15 * 65 + tid] = activeCnt;
td_p2a_sh[16 * 65 + tid] = muY;
td_p2a_sh[17 * 65 + tid] = sY;
#endif
td_p2a_m[tid] = badMask;
memoryBarrierShared();
barrier();

if (tid < 30)
{
    int s = tid % 15;
    int halfIdx = tid / 15;
    int bo = s * 65 + halfIdx * 32;
    float acc = 0.0;
    for (int i = 0; i < 32; ++i)
        acc += td_p2a_sh[bo + i];
    td_p2a_sh[bo] = acc;
}
else if (tid < 32)
{
    int bo = (tid - 30) * 32;
    uint ma = 0u;
    for (int i = 0; i < 32; ++i) ma |= td_p2a_m[bo + i];
    td_p2a_m[bo] = ma;
}
#if TD_NEED_LUMA_STATS
else if (tid < 40)
{
    int g = tid - 32;
    int go = g * 8;
    float rNY = 0.0, rMuY = 0.0, rSY = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        float nb = td_p2a_sh[15 * 65 + go + i];
        if (nb > 0.5)
        {
            float mb = td_p2a_sh[16 * 65 + go + i];
            float sb = td_p2a_sh[17 * 65 + go + i];
            if (rNY <= 0.5) { rNY = nb; rMuY = mb; rSY = sb; }
            else { float nn = rNY + nb; float d = mb - rMuY; rMuY += d * (nb / nn); rSY += sb + d * d * (rNY * nb / nn); rNY = nn; }
        }
    }
    td_p2a_sh[15 * 65 + go] = rNY;
    td_p2a_sh[16 * 65 + go] = rMuY;
    td_p2a_sh[17 * 65 + go] = rSY;
}
#endif
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float t0  = td_p2a_sh[0 * 65]  + td_p2a_sh[0 * 65 + 32];
    float t1  = td_p2a_sh[1 * 65]  + td_p2a_sh[1 * 65 + 32];
    float t2  = td_p2a_sh[2 * 65]  + td_p2a_sh[2 * 65 + 32];
    float t3  = td_p2a_sh[3 * 65]  + td_p2a_sh[3 * 65 + 32];
    float t4  = td_p2a_sh[4 * 65]  + td_p2a_sh[4 * 65 + 32];
    float t5  = td_p2a_sh[5 * 65]  + td_p2a_sh[5 * 65 + 32];
    float t6  = td_p2a_sh[6 * 65]  + td_p2a_sh[6 * 65 + 32];
    float t7  = td_p2a_sh[7 * 65]  + td_p2a_sh[7 * 65 + 32];
    float t8  = td_p2a_sh[8 * 65]  + td_p2a_sh[8 * 65 + 32];
    float t9  = td_p2a_sh[9 * 65]  + td_p2a_sh[9 * 65 + 32];
    float t10 = td_p2a_sh[10 * 65] + td_p2a_sh[10 * 65 + 32];
    float t11 = td_p2a_sh[11 * 65] + td_p2a_sh[11 * 65 + 32];
    float t12 = td_p2a_sh[12 * 65] + td_p2a_sh[12 * 65 + 32];
    float t13 = td_p2a_sh[13 * 65] + td_p2a_sh[13 * 65 + 32];
    float t14 = td_p2a_sh[14 * 65] + td_p2a_sh[14 * 65 + 32];
    uint totBadMask = td_p2a_m[0] | td_p2a_m[32];

    float cellMeanCleanY = 0.0;
    float cellStdCleanY = 0.0;
#if TD_NEED_LUMA_STATS
    {
        float tNY = 0.0, tMuY = 0.0, tSY = 0.0;
        for (int g = 0; g < 8; ++g)
        {
            int go = g * 8;
            float nb = td_p2a_sh[15 * 65 + go];
            if (nb > 0.5)
            {
                float mb = td_p2a_sh[16 * 65 + go];
                float sb = td_p2a_sh[17 * 65 + go];
                if (tNY <= 0.5) { tNY = nb; tMuY = mb; tSY = sb; }
                else { float nn = tNY + nb; float d = mb - tMuY; tMuY += d * (nb / nn); tSY += sb + d * d * (tNY * nb / nn); tNY = nn; }
            }
        }
        cellMeanCleanY = tMuY;
        cellStdCleanY = (tNY > 0.5) ? sqrt(max(0.0, tSY / tNY)) : 0.0;
    }
#endif

    float totAct = t3;
    float cellOwnGrainVar = (hasCleanSplit && totAct > 0.5) ? (t11 / totAct) : 0.0;
    float curEnergy = 0.0, cM2 = 0.0, curF = 1.0, spatialDetailRms = 0.0;
    if (totAct > 0.5)
    {
        float invC = 1.0 / totAct;
        cM2 = t0 * invC;
        float cM3 = t1 * invC;
        curEnergy = cM2 + cM3;
        curF = (curEnergy > TD_NUM_FLOOR) ? (cM2 / (curEnergy + TD_NUM_FLOOR)) : 1.0;
        spatialDetailRms = sqrt(max(0.0, t2 * invC));
    }

    vec4 priorT = texelFetch(cell_prior, cell, 0);
    float rawSc = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
    float cellScale = (!td_is_bad(rawSc) && rawSc > 0.0) ? clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
    float cellStepScaleSq = cellScale * cellScale;
    float cellStepNoiseVar = max(0.0, u_step_noise_var) * cellStepScaleSq;
    float cellStructureFloor = u_structure_floor * cellStepScaleSq;
    float quantMidRmsBound = TD_PIXEL_BOUND_SIGMA * sqrt(cellStepNoiseVar) * TD_HM_PEAK;

    float cM3Val = max(0.0, curEnergy - cM2);
    float cleanM2 = max(0.0, cM2 - cellStepNoiseVar * TD_GAIN_MID);
    float cleanM3 = max(0.0, cM3Val - cellStepNoiseVar * TD_GAIN_D3);
    float curFDebiased = (cleanM2 + cleanM3 > TD_NUM_FLOOR) ? (cleanM2 / (cleanM2 + cleanM3 + TD_NUM_FLOOR)) : curF;
    bool opticalDefoc = (curEnergy > cellStructureFloor && curFDebiased <= TD_F_DEFOCUS);

    int expFocusBits = int(round(priorT.y));
    bool explicitFocusChange = ((expFocusBits & 1) != 0);
    bool focusChange = explicitFocusChange;
    float rFDeb0 = 1.0, rFDeb1 = 1.0, rFDeb2 = 1.0;
    float rE0 = 0.0, rE1 = 0.0, rE2 = 0.0;
    float rM2_0 = 0.0, rM2_1 = 0.0, rM2_2 = 0.0;
    float rM2Raw_0 = 0.0, rM2Raw_1 = 0.0, rM2Raw_2 = 0.0;
    float rH2_0 = 0.0, rH2_1 = 0.0, rH2_2 = 0.0;
    if (totAct > 0.5 && K > 0)
    {
        float invC = 1.0 / totAct;
        rM2Raw_0 = (K > 0) ? (t4 * invC) : 0.0;
        rM2Raw_1 = (K > 1) ? (t6 * invC) : 0.0;
        rM2Raw_2 = (K > 2) ? (t8 * invC) : 0.0;
        rH2_0 = (K > 0) ? (t12 * invC) : 0.0;
        rH2_1 = (K > 1) ? (t13 * invC) : 0.0;
        rH2_2 = (K > 2) ? (t14 * invC) : 0.0;
        for (int k = 0; k < K; ++k)
        {
            if ((cellAnyMask & (1 << k)) == 0)
                continue;
            float rM2 = ((k == 0) ? t4 : ((k == 1) ? t6 : t8)) * invC;
            float rM3 = ((k == 0) ? t5 : ((k == 1) ? t7 : t9)) * invC;
            float rEnergy = rM2 + rM3;
            float rF = (rEnergy > TD_NUM_FLOOR) ? (rM2 / (rEnergy + TD_NUM_FLOOR)) : 1.0;
            float mgZk = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z;
            float betaMk = (mgZk >= 0.0 && mgZk <= 0.45) ? clamp(1.0 - (mgZk / 0.45), 0.05, 1.0) : 1.0;
            float cleanRefM2Raw = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID * betaMk);
            float cleanRefM2Deb = cleanRefM2Raw / max(0.05, betaMk);
            float cleanRefM3 = max(0.0, rM3 - TD_BASE_QUANT_VAR * TD_GAIN_D3);
            float refFDebiasedRaw = (cleanRefM2Raw + cleanRefM3 > TD_NUM_FLOOR) ? (cleanRefM2Raw / (cleanRefM2Raw + cleanRefM3 + TD_NUM_FLOOR)) : rF;
            float refFDebiased = (cleanRefM2Deb + cleanRefM3 > TD_NUM_FLOOR) ? (cleanRefM2Deb / (cleanRefM2Deb + cleanRefM3 + TD_NUM_FLOOR)) : rF;
            float rM2Deb = TD_BASE_QUANT_VAR * TD_GAIN_MID + cleanRefM2Deb;
            float rEDeb = rM2Deb + rM3;
            if (k == 0) { rFDeb0 = refFDebiased; rE0 = rEDeb; rM2_0 = rM2Deb; }
            else if (k == 1) { rFDeb1 = refFDebiased; rE1 = rEDeb; rM2_1 = rM2Deb; }
            else { rFDeb2 = refFDebiased; rE2 = rEDeb; rM2_2 = rM2Deb; }
            if (!focusChange && rEnergy > cellStructureFloor && cM2 < rM2 && curFDebiased < TD_F_SHARP &&
                (refFDebiasedRaw - curFDebiased) > TD_F_SHIFT_DELTA &&
                (sqrt(rM2) - sqrt(cM2)) > quantMidRmsBound)
            {
                focusChange = true;
            }
        }
    }

    bool isDefocused = ((expFocusBits & 2) != 0);
    bool isFace = cellIsFaceOnce;
    float focusFlags = (focusChange ? 1.0 : 0.0) + (isDefocused ? 2.0 : 0.0) +
                       (explicitFocusChange ? 4.0 : 0.0) + (opticalDefoc ? 8.0 : 0.0);
    float effNoiseV = max(TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
    float regStructFloor = 2.0 * (TD_GAIN_MID + TD_GAIN_D3) * effNoiseV * cellStepScaleSq;
    float rawCurF = td_smoothstep_c1(TD_F_DEFOCUS, TD_F_SHARP, curFDebiased);
    float curMidRms = sqrt(max(0.0, cM2));
    float bokehFocusConf = 1.0;
)GLSL";

	extern const char* const kPass2CellStatsPart2b = R"GLSL(
#if TD_NEED_REGION_AUX
    // H1/H3/L1/M1 + Pass 4 quantMidRmsBound: Pre-evaluate P11 focus descriptors & active/EB masks once in Pass 2A.
    vec4 extF = (u_has_region_focus > 0.5) ? texelFetch(region_focus_in, cell, 0) : vec4(-1.0);
    bool regFocusBad = (u_has_region_focus > 0.5) &&
        (td_is_bad(extF.x) || (K > 0 && td_is_bad(extF.y)) || (K > 1 && td_is_bad(extF.z)) || (K > 2 && td_is_bad(extF.w)));
    bool hasExtCurF = (!td_is_bad(extF.x) && extF.x >= 0.0);
    float regFocusConf = 1.0;
    if (hasExtCurF)
        regFocusConf = clamp(extF.x, 0.0, 1.0);
    else if (isDefocused)
        regFocusConf = 0.0;
    else
    {
        float eConf = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        regFocusConf = 1.0 - eConf * (1.0 - rawCurF);
    }
    bool regCurOutOfFocus = isDefocused || (!hasExtCurF && opticalDefoc) || (regFocusConf < 0.5);
    float fCurBase = hasExtCurF ? clamp(extF.x, 0.0, 1.0) : rawCurF;
    float quantProtFocus = regFocusConf;
    float regFD0 = 0.0, regFD1 = 0.0, regFD2 = 0.0;
    for (int kk = 0; kk < K; ++kk)
    {
        if ((cellAnyMask & (1 << kk)) == 0)
            continue;
        float extRk = (kk == 0) ? extF.y : ((kk == 1) ? extF.z : extF.w);
        float rEk = (kk == 0) ? rE0 : ((kk == 1) ? rE1 : rE2);
        float rFDk = (kk == 0) ? rFDeb0 : ((kk == 1) ? rFDeb1 : rFDeb2);
        float rM2k = (kk == 0) ? rM2_0 : ((kk == 1) ? rM2_1 : rM2_2);
        bool hR = (!td_is_bad(extRk) && extRk >= 0.0);
        float fdVal = 0.0;
        if (hasExtCurF && hR)
        {
            fdVal = abs(clamp(extRk, 0.0, 1.0) - fCurBase);
        }
        else
        {
            float pC = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, max(curEnergy, rEk));
            float fR = hR ? clamp(extRk, 0.0, 1.0) : td_smoothstep_c1(TD_F_DEFOCUS, TD_F_SHARP, rFDk);
            bool withinQ = (!hasExtCurF && !hR && quantMidRmsBound > TD_NUM_FLOOR &&
                            !isDefocused && !opticalDefoc && fR > fCurBase &&
                            (sqrt(max(0.0, rM2k)) - curMidRms) <= quantMidRmsBound);
            if (withinQ)
            {
                fdVal = 0.0;
                quantProtFocus = max(quantProtFocus, fR);
            }
            else
            {
                fdVal = pC * abs(fR - fCurBase);
            }
        }
        if (kk == 0) regFD0 = fdVal;
        else if (kk == 1) regFD1 = fdVal;
        else regFD2 = fdVal;
    }
    if (!hasExtCurF && !isDefocused && !opticalDefoc)
        regFocusConf = quantProtFocus;
    if (isDefocused || regFocusBad)
        bokehFocusConf = 0.0;
    else if (hasExtCurF)
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, clamp(extF.x, 0.0, 1.0));
#if TD_FOCUS_MAP_BOKEH_GATE
    else
    {
        float eConfB = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        float localInFocusB = 1.0 - eConfB * (1.0 - rawCurF);
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, localInFocusB);
    }
#else
    else if (u_enable_focus_standin_feed > 0.5 && opticalDefoc)
        bokehFocusConf = 0.0;
    else
        bokehFocusConf = 1.0;
#endif
    float bmd = max(0.0, u_bokeh_match_delta);
    bool bokehAllowL = (u_bokeh_mode > 0.5);
    bool bokehAllowM = (u_bokeh_mode > 1.5);
    bool vetoL = (bmd > 0.0) ? explicitFocusChange : (focusChange || (isDefocused && !bokehAllowL));
    bool vetoMH = (bmd > 0.0) ? (explicitFocusChange || (regCurOutOfFocus && !bokehAllowM)) : (focusChange || (isDefocused && !bokehAllowM));
    bool vetoH = vetoMH || rtLmOnly || (isDefocused && bokehAllowM) || (u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
    int effMaskL = 0, effMaskMH = 0, effMaskH = 0, ebMaskL = 0, ebMaskMH = 0, ebMaskH = 0;
    if (!isFace && !regFocusBad)
    {
        for (int kk = 0; kk < K; ++kk)
        {
            int bit = 1 << kk;
            float fdK = (kk == 0) ? regFD0 : ((kk == 1) ? regFD1 : regFD2);
            bool matchAct = (bmd <= 0.0) || (fdK < bmd);
            bool matchEb = (bmd <= 0.0) || (fdK < 0.5 * bmd);
            if (!vetoL && ((cellGateMaskL & bit) != 0) && matchAct)
            {
                effMaskL |= bit;
                if (matchEb) ebMaskL |= bit;
            }
            if (!vetoMH && ((cellGateMaskMH & bit) != 0) && matchAct)
            {
                effMaskMH |= bit;
                if (matchEb) ebMaskMH |= bit;
            }
            if (!vetoH && ((cellGateMaskH & bit) != 0) && matchAct)
            {
                effMaskH |= bit;
                if (matchEb) ebMaskH |= bit;
            }
        }
    }
    float packedMasks = float(effMaskL | (effMaskMH << 3) | (ebMaskL << 6) | (ebMaskMH << 9) | (effMaskH << 12) | (ebMaskH << 15));
    focusFlags += (regCurOutOfFocus ? 16.0 : 0.0) + (regFocusBad ? 32.0 : 0.0);
    imageStore(cell_region_aux, ivec2(cell.x, cell.y), vec4(regFocusConf, regFD0, regFD1, regFD2));
    imageStore(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), vec4(packedMasks, curEnergy, 0.0, 0.0));
    td_p2a_m[1] = uint(effMaskL);
    td_p2a_m[2] = uint(effMaskMH);
    td_p2a_m[3] = uint(effMaskH);
    uint hasBorderBadBit = ((t10 > 0.5) || ((totBadMask & ~16u) != 0u)) ? 64u : 0u;
#else
    bool hasCurExtF = false;
    bool extFocusBad = false;
    if (isDefocused)
        bokehFocusConf = 0.0;
#if TD_HAS_EXT_FOCUS
    else if (u_has_region_focus > 0.5)
    {
        float extF0 = texelFetch(region_focus_in, cell, 0).x;
        if (td_is_bad(extF0))
        {
            bokehFocusConf = 0.0;
            focusFlags += 32.0;
            hasCurExtF = true;
            extFocusBad = true;
        }
        else if (extF0 >= 0.0)
        {
            bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, clamp(extF0, 0.0, 1.0));
            hasCurExtF = true;
        }
    }
#endif
    if (!isDefocused && !hasCurExtF)
    {
#if TD_FOCUS_MAP_BOKEH_GATE
        float eConfB = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        float localInFocusB = 1.0 - eConfB * (1.0 - rawCurF);
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, localInFocusB);
#else
        bokehFocusConf = (u_enable_focus_standin_feed > 0.5 && opticalDefoc) ? 0.0 : 1.0;
#endif
    }
    uint hasBorderBadBit = 0u;
#endif
    bool cellNonFinP2a = ((totBadMask & ~16u) != 0u) || (td_is_bad(priorT.x) || priorT.x < 0.0) ||
                         (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(rawSc) || !(rawSc > 0.0)));
#if TD_NEED_REGION_AUX
    cellNonFinP2a = cellNonFinP2a || regFocusBad;
#else
    cellNonFinP2a = cellNonFinP2a || extFocusBad;
#endif
    for (int kkNf = 0; kkNf < K; ++kkNf)
    {
        if (texelFetch(motion_gate, ivec2(kkNf * TD_CW + cell.x, cell.y), 0).z > 0.5)
            cellNonFinP2a = true;
    }
    focusFlags += (bokehFocusConf <= TD_NUM_FLOOR) ? 64.0 : 0.0;
    focusFlags += cellNonFinP2a ? 128.0 : 0.0;
    imageStore(cell_ref_energy, ivec2(cell.x, cell.y), vec4(rM2Raw_0, rM2Raw_1, rM2Raw_2, cM2));
    imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), vec4(rH2_0, rH2_1, rH2_2, bokehFocusConf));
    imageStore(cell_focus, cell, vec4(focusFlags, cellOwnGrainVar, spatialDetailRms, isFace ? 1.0 : 0.0));
#if TD_EXPORT_FOCUS_MAP
    imageStore(luma_focus_map_out, cell, vec4(focusChange ? 1.0 : 0.0, bokehFocusConf, isDefocused ? 1.0 : 0.0, cellNonFinP2a ? 1.0 : 0.0));
#endif
    uint diagMask = (totBadMask & 7u) | (isFace ? 8u : 0u) | (totBadMask & 48u);
    imageStore(warp_diag, cell, vec4(t10, float(diagMask), 0.0, 0.0));
    td_p2a_m[0] = (focusChange ? 1u : 0u) | (isFace ? 2u : 0u) | (isDefocused ? 4u : 0u) | (explicitFocusChange ? 8u : 0u) |
                  ((bokehFocusConf <= TD_NUM_FLOOR) ? 16u : 0u) | hasBorderBadBit | (cellNonFinP2a ? 128u : 0u);
    td_p2a_meta[0] = cellMeanCleanY;
    td_p2a_meta[1] = cellStdCleanY;
    td_p2a_meta[2] = cM2;
    td_p2a_meta[3] = totAct;
    td_p2a_meta[4] = (totAct > 0.5) ? (t2 / totAct) : 0.0;
    td_p2a_meta[5] = rM2Raw_0;
    td_p2a_meta[6] = rM2Raw_1;
    td_p2a_meta[7] = rM2Raw_2;
    td_p2a_meta[8] = rH2_0;
    td_p2a_meta[9] = rH2_1;
    td_p2a_meta[10] = rH2_2;
    td_p2a_m[4] = totBadMask;
    td_p2a_m[5] = 0u;
    td_p2a_m[6] = 0u;
}
memoryBarrierShared();
barrier();

#if TD_NEED_REGION_AUX
// Rare border/bad-pixel exact parity guard when rack-focus veto drops a ref that also had out-of-bounds/NaN pixels.
if ((td_p2a_m[0] & 64u) != 0u)
{
    int effL = int(td_p2a_m[1]);
    int effMH = int(td_p2a_m[2]);
    int effH = int(td_p2a_m[3]);
    bool reaccL = (effL != 0) && (effL != cellGateMaskL);
    bool reaccM = (effMH != 0) && (effMH != cellGateMaskMH);
    bool reaccH = !rtLmOnly && (effH != 0) && (effH != cellGateMaskH);
    if (reaccL || reaccM || reaccH)
    {
        if (reaccL) { n0 = 0.0; mu0 = vec3(0.0); sA0 = vec4(0.0); sB0 = vec2(0.0); }
        if (reaccM) { n1 = 0.0; mu1 = vec3(0.0); sA1 = vec4(0.0); sB1 = vec2(0.0); }
        if (reaccH) { n2 = 0.0; mu2 = vec3(0.0); sA2 = vec4(0.0); sB2 = vec2(0.0); }
        for (int oy = ly; oy < TD_CELL_PX; oy += 4)
        {
            int py = cell.y * TD_CELL_PX + oy;
            if (py < y0 || py >= y1) continue;
            for (int ox = lx; ox < TD_CELL_PX; ox += 16)
            {
#if defined(TD_CHECKERBOARD_STATS) && TD_CHECKERBOARD_STATS
                if (((ox ^ oy) & 1) != 0) continue;
#endif
                int px = cell.x * TD_CELL_PX + ox;
                if (px < x0 || px >= x1) continue;
                ivec2 p = ivec2(px, py);
                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                int refValidMask = 0;
                if (K > 0 && ((td_unpack_ref_flags(packedFl, 0) & 1) != 0)) refValidMask |= 1;
                if (K > 1 && ((td_unpack_ref_flags(packedFl, 1) & 1) != 0)) refValidMask |= 2;
                if (K > 2 && ((td_unpack_ref_flags(packedFl, 2) & 1) != 0)) refValidMask |= 4;
                bool needL = reaccL && ((refValidMask & effL) == effL);
                bool needM = reaccM && ((refValidMask & effMH) == effMH);
                bool needH = reaccH && ((refValidMask & effH) == effH);
                if (!needL && !needM && !needH) continue;
                vec4 cb = td_fetch_cur_band(p, halfActive);
                int unionM = (needL ? effL : 0) | (needM ? effMH : 0) | (needH ? effH : 0);
                vec4 rb0 = ((unionM & 1) != 0) ? td_fetch_ref_band(0, p, halfActive) : vec4(0.0);
                vec4 rb1 = ((unionM & 2) != 0) ? td_fetch_ref_band(1, p, halfActive) : vec4(0.0);
                vec4 rb2 = ((unionM & 4) != 0) ? td_fetch_ref_band(2, p, halfActive) : vec4(0.0);
                if (needL)
                {
                    vec3 d = vec3(0.0); bool ok = true;
                    if ((effL & 1) != 0) { float v = cb.x - rb0.x; if (td_is_bad(v)) ok = false; else d.x = v; }
                    if (ok && (effL & 2) != 0) { float v = cb.x - rb1.x; if (td_is_bad(v)) ok = false; else d.y = v; }
                    if (ok && (effL & 4) != 0) { float v = cb.x - rb2.x; if (td_is_bad(v)) ok = false; else d.z = v; }
                    if (ok) td_welford_add(n0, mu0, sA0, sB0, d);
                }
                if (needM)
                {
                    vec3 dM = vec3(0.0); bool okM = true;
                    if ((effMH & 1) != 0) { float v = cb.y - rb0.y; if (td_is_bad(v)) okM = false; else dM.x = v; }
                    if (okM && (effMH & 2) != 0) { float v = cb.y - rb1.y; if (td_is_bad(v)) okM = false; else dM.y = v; }
                    if (okM && (effMH & 4) != 0) { float v = cb.y - rb2.y; if (td_is_bad(v)) okM = false; else dM.z = v; }
                    if (okM) td_welford_add(n1, mu1, sA1, sB1, dM);
                }
                if (needH)
                {
                    vec3 dH = vec3(0.0); bool okH = true;
                    if ((effH & 1) != 0) { float v = cb.z - rb0.z; if (td_is_bad(v)) okH = false; else dH.x = v; }
                    if (okH && (effH & 2) != 0) { float v = cb.z - rb1.z; if (td_is_bad(v)) okH = false; else dH.y = v; }
                    if (okH && (effH & 4) != 0) { float v = cb.z - rb2.z; if (td_is_bad(v)) okH = false; else dH.z = v; }
                    if (okH) td_welford_add(n2, mu2, sA2, sB2, dH);
                }
            }
        }
    }
}
#endif
)GLSL";

	extern const char* const kPass2CellStatsPart3 = R"GLSL(
// Phase 3: 24-thread warp-0 parallel 3-band Chan-Pebay reduction (2 barriers total; stride-65 bank-conflict-free!).
td_p2a_sh[0 * 65 + tid] = n0;   td_p2a_sh[1 * 65 + tid] = mu0.x; td_p2a_sh[2 * 65 + tid] = mu0.y; td_p2a_sh[3 * 65 + tid] = mu0.z;
td_p2a_sh[4 * 65 + tid] = sA0.x; td_p2a_sh[5 * 65 + tid] = sA0.y; td_p2a_sh[6 * 65 + tid] = sA0.z; td_p2a_sh[7 * 65 + tid] = sA0.w;
td_p2a_sh[8 * 65 + tid] = sB0.x; td_p2a_sh[9 * 65 + tid] = sB0.y;
td_p2a_sh[10 * 65 + tid] = n1;   td_p2a_sh[11 * 65 + tid] = mu1.x; td_p2a_sh[12 * 65 + tid] = mu1.y; td_p2a_sh[13 * 65 + tid] = mu1.z;
td_p2a_sh[14 * 65 + tid] = sA1.x; td_p2a_sh[15 * 65 + tid] = sA1.y; td_p2a_sh[16 * 65 + tid] = sA1.z; td_p2a_sh[17 * 65 + tid] = sA1.w;
td_p2a_sh[18 * 65 + tid] = sB1.x; td_p2a_sh[19 * 65 + tid] = sB1.y;
td_p2a_sh[20 * 65 + tid] = n2;   td_p2a_sh[21 * 65 + tid] = mu2.x; td_p2a_sh[22 * 65 + tid] = mu2.y; td_p2a_sh[23 * 65 + tid] = mu2.z;
td_p2a_sh[24 * 65 + tid] = sA2.x; td_p2a_sh[25 * 65 + tid] = sA2.y; td_p2a_sh[26 * 65 + tid] = sA2.z; td_p2a_sh[27 * 65 + tid] = sA2.w;
td_p2a_sh[28 * 65 + tid] = sB2.x; td_p2a_sh[29 * 65 + tid] = sB2.y;
memoryBarrierShared();
barrier();

if (tid < 24)
{
    int b = tid / 8;
    int g = tid - b * 8;
    int bs = b * 10;
    int go = g * 8;
    float rN = 0.0; vec3 rMu = vec3(0.0); vec4 rSA = vec4(0.0); vec2 rSB = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        int pIdx = go + i;
        td_cp_merge(rN, rMu, rSA, rSB,
            td_p2a_sh[(bs + 0) * 65 + pIdx],
            vec3(td_p2a_sh[(bs + 1) * 65 + pIdx], td_p2a_sh[(bs + 2) * 65 + pIdx], td_p2a_sh[(bs + 3) * 65 + pIdx]),
            vec4(td_p2a_sh[(bs + 4) * 65 + pIdx], td_p2a_sh[(bs + 5) * 65 + pIdx], td_p2a_sh[(bs + 6) * 65 + pIdx], td_p2a_sh[(bs + 7) * 65 + pIdx]),
            vec2(td_p2a_sh[(bs + 8) * 65 + pIdx], td_p2a_sh[(bs + 9) * 65 + pIdx]));
    }
    td_p2a_sh[(bs + 0) * 65 + go] = rN;
    td_p2a_sh[(bs + 1) * 65 + go] = rMu.x; td_p2a_sh[(bs + 2) * 65 + go] = rMu.y; td_p2a_sh[(bs + 3) * 65 + go] = rMu.z;
    td_p2a_sh[(bs + 4) * 65 + go] = rSA.x; td_p2a_sh[(bs + 5) * 65 + go] = rSA.y; td_p2a_sh[(bs + 6) * 65 + go] = rSA.z; td_p2a_sh[(bs + 7) * 65 + go] = rSA.w;
    td_p2a_sh[(bs + 8) * 65 + go] = rSB.x; td_p2a_sh[(bs + 9) * 65 + go] = rSB.y;
}
memoryBarrierShared();
barrier();

if (tid < 3)
{
    int b = tid;
    bool cellNonFinM = (td_p2a_m[0] & 128u) != 0u;
#if TD_NEED_REGION_AUX
    int effL = int(td_p2a_m[1]);
    int effMH = int(td_p2a_m[2]);
    int effH = int(td_p2a_m[3]);
    bool skipMoments = cellNonFinM || (((b == 0) ? effL : ((b == 1) ? effMH : effH)) == 0);
    float fMaskL = float(effL);
    float fMaskMH = float(effMH);
    float fMaskH = float(effH);
#else
    uint cellMaskFlags = td_p2a_m[0];
    bool cellFocusChange = (cellMaskFlags & 1u) != 0u;
    bool cellIsFace = (cellMaskFlags & 2u) != 0u;
    bool cellIsDefocused = (cellMaskFlags & 4u) != 0u;
    bool cellBokehSkipH = (cellMaskFlags & 16u) != 0u;
    bool bokehAllowL = (u_bokeh_mode > 0.5);
    bool skipHByBokeh = (u_skip_fine_in_bokeh > 0.5) && cellBokehSkipH;
    bool skipMoments = cellNonFinM || cellIsFace || cellFocusChange ||
                       (cellIsDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                       ((rtLmOnly || skipHByBokeh) && b == 2);
    float fMaskL = float(cellGateMaskL);
    float fMaskMH = float(cellGateMaskMH);
    float fMaskH = (rtLmOnly || skipHByBokeh) ? 0.0 : float(cellGateMaskH);
#endif
    float cellMeanCleanY = td_p2a_meta[0];
    float cellStdCleanY = td_p2a_meta[1];
    float cellMidVar = td_p2a_meta[2];

    float tN = 0.0; vec3 tMu = vec3(0.0); vec4 tSA = vec4(0.0); vec2 tSB = vec2(0.0);
    if (!skipMoments)
    {
        int bs = b * 10;
        for (int g = 0; g < 8; ++g)
        {
            int pIdx = g * 8;
            td_cp_merge(tN, tMu, tSA, tSB,
                td_p2a_sh[(bs + 0) * 65 + pIdx],
                vec3(td_p2a_sh[(bs + 1) * 65 + pIdx], td_p2a_sh[(bs + 2) * 65 + pIdx], td_p2a_sh[(bs + 3) * 65 + pIdx]),
                vec4(td_p2a_sh[(bs + 4) * 65 + pIdx], td_p2a_sh[(bs + 5) * 65 + pIdx], td_p2a_sh[(bs + 6) * 65 + pIdx], td_p2a_sh[(bs + 7) * 65 + pIdx]),
                vec2(td_p2a_sh[(bs + 8) * 65 + pIdx], td_p2a_sh[(bs + 9) * 65 + pIdx]));
        }
    }

    if (skipMoments || tN <= 0.5)
    {
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(0.0));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y),
                   (b == 0) ? vec4(0.0, 0.0, cellMeanCleanY, cellStdCleanY)
                            : ((b == 1) ? vec4(0.0, 0.0, cellMidVar, fMaskMH) : vec4(0.0, 0.0, fMaskL, fMaskH)));
        if (b >= 1)
            imageStore(cell_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + cell.x, TD_CH + cell.y), vec4(0.0));
    }
    else
    {
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(tN, tMu.x, tMu.y, tMu.z));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), tSA);
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y),
                   (b == 0) ? vec4(tSB.xy, cellMeanCleanY, cellStdCleanY)
                            : ((b == 1) ? vec4(tSB.xy, cellMidVar, fMaskMH) : vec4(tSB.xy, fMaskL, fMaskH)));
        if (b >= 1)
        {
            if (tN >= td_p2a_meta[3] - 0.5 && (td_p2a_m[4] & ~16u) == 0u)
            {
                if (b == 1)
                    imageStore(cell_ref_energy, ivec2(cell.x, TD_CH + cell.y),
                               vec4(td_p2a_meta[5], td_p2a_meta[6], td_p2a_meta[7], td_p2a_meta[2]));
                else
                    imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, TD_CH + cell.y),
                               vec4(td_p2a_meta[8], td_p2a_meta[9], td_p2a_meta[10], td_p2a_meta[4]));
            }
            else
            {
                td_p2a_m[4 + b] = uint(round((b == 1) ? fMaskMH : fMaskH));
            }
        }
    }
}
memoryBarrierShared();
barrier();
// PROD-07: Rare partial-OOB/bad-pixel border-only loop for exact allValid M/H band energies (0 extra Part1 registers!).
{
    int bMaskM = int(td_p2a_m[5]);
    int bMaskH = int(td_p2a_m[6]);
    if ((bMaskM | bMaskH) != 0)
    {
        vec4 eM = vec4(0.0);
        float cM = 0.0;
        vec4 eH = vec4(0.0);
        float cH = 0.0;
        for (int oy = ly; oy < TD_CELL_PX; oy += 4)
        {
            int py = cell.y * TD_CELL_PX + oy;
            if (py < y0 || py >= y1) continue;
            for (int ox = lx; ox < TD_CELL_PX; ox += 16)
            {
#if defined(TD_CHECKERBOARD_STATS) && TD_CHECKERBOARD_STATS
                if (((ox ^ oy) & 1) != 0) continue;
#endif
                int px = cell.x * TD_CELL_PX + ox;
                if (px < x0 || px >= x1) continue;
                ivec2 p = ivec2(px, py);
                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                int refValidMask = 0;
                if (K > 0 && ((td_unpack_ref_flags(packedFl, 0) & 1) != 0)) refValidMask |= 1;
                if (K > 1 && ((td_unpack_ref_flags(packedFl, 1) & 1) != 0)) refValidMask |= 2;
                if (K > 2 && ((td_unpack_ref_flags(packedFl, 2) & 1) != 0)) refValidMask |= 4;
                bool doM = (bMaskM != 0) && ((refValidMask & bMaskM) == bMaskM);
                bool doH = (bMaskH != 0) && ((refValidMask & bMaskH) == bMaskH);
                if (!doM && !doH) continue;
                vec4 cb = td_fetch_cur_band(p, halfActive);
                int unionM = (doM ? bMaskM : 0) | (doH ? bMaskH : 0);
                vec4 rb0 = ((unionM & 1) != 0) ? td_fetch_ref_band(0, p, halfActive) : vec4(0.0);
                vec4 rb1 = ((unionM & 2) != 0) ? td_fetch_ref_band(1, p, halfActive) : vec4(0.0);
                vec4 rb2 = ((unionM & 4) != 0) ? td_fetch_ref_band(2, p, halfActive) : vec4(0.0);
                if (doM && !td_is_bad(cb.y))
                {
                    bool okM = true;
                    if ((bMaskM & 1) != 0 && td_is_bad(rb0.y)) okM = false;
                    if ((bMaskM & 2) != 0 && td_is_bad(rb1.y)) okM = false;
                    if ((bMaskM & 4) != 0 && td_is_bad(rb2.y)) okM = false;
                    if (okM)
                    {
                        eM += vec4(((bMaskM & 1) != 0) ? rb0.y * rb0.y : 0.0,
                                   ((bMaskM & 2) != 0) ? rb1.y * rb1.y : 0.0,
                                   ((bMaskM & 4) != 0) ? rb2.y * rb2.y : 0.0,
                                   cb.y * cb.y);
                        cM += 1.0;
                    }
                }
                if (doH && !td_is_bad(cb.z))
                {
                    bool okH = true;
                    if ((bMaskH & 1) != 0 && td_is_bad(rb0.z)) okH = false;
                    if ((bMaskH & 2) != 0 && td_is_bad(rb1.z)) okH = false;
                    if ((bMaskH & 4) != 0 && td_is_bad(rb2.z)) okH = false;
                    if (okH)
                    {
                        eH += vec4(((bMaskH & 1) != 0) ? rb0.z * rb0.z : 0.0,
                                   ((bMaskH & 2) != 0) ? rb1.z * rb1.z : 0.0,
                                   ((bMaskH & 4) != 0) ? rb2.z * rb2.z : 0.0,
                                   cb.z * cb.z);
                        cH += 1.0;
                    }
                }
            }
        }
        td_p2a_sh[0 * 65 + tid] = eM.x; td_p2a_sh[1 * 65 + tid] = eM.y;
        td_p2a_sh[2 * 65 + tid] = eM.z; td_p2a_sh[3 * 65 + tid] = eM.w; td_p2a_sh[4 * 65 + tid] = cM;
        td_p2a_sh[5 * 65 + tid] = eH.x; td_p2a_sh[6 * 65 + tid] = eH.y;
        td_p2a_sh[7 * 65 + tid] = eH.z; td_p2a_sh[8 * 65 + tid] = eH.w; td_p2a_sh[9 * 65 + tid] = cH;
        memoryBarrierShared();
        barrier();
        if (tid < 10)
        {
            float acc = 0.0;
            int bo = tid * 65;
            for (int i = 0; i < 64; ++i) acc += td_p2a_sh[bo + i];
            td_p2a_sh[bo] = acc;
        }
        memoryBarrierShared();
        barrier();
        if (tid == 0)
        {
            if (bMaskM != 0)
            {
                float cntM = td_p2a_sh[4 * 65];
                vec4 outM = (cntM > 0.5)
                    ? vec4(td_p2a_sh[0 * 65], td_p2a_sh[1 * 65], td_p2a_sh[2 * 65], td_p2a_sh[3 * 65]) / cntM
                    : vec4(0.0);
                imageStore(cell_ref_energy, ivec2(cell.x, TD_CH + cell.y), outM);
            }
            if (bMaskH != 0)
            {
                float cntH = td_p2a_sh[9 * 65];
                vec4 outH = (cntH > 0.5)
                    ? vec4(td_p2a_sh[5 * 65], td_p2a_sh[6 * 65], td_p2a_sh[7 * 65], td_p2a_sh[8 * 65]) / cntH
                    : vec4(0.0);
                imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, TD_CH + cell.y), outH);
            }
        }
    }
}
)GLSL";

	const std::string& CachedPass2CellStatsBody()
	{
		static const std::string cached =
			std::string(kPass2CellStatsPart1) + kPass2CellStatsPart2a + kPass2CellStatsPart2b + kPass2CellStatsPart3;
		return cached;
	}

	std::string BuildPass2CellStatsBody()
	{
		return CachedPass2CellStatsBody();
	}

	// ---- PASS 2B (Speedup 2): Exact Chan-Pebay 3x3 Moment Merge + Blind A1/A2/A3 + KxK Solve + TdMaps ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8.
	// Inputs: cell_stats, cell_focus, motion_gate, cell_prior.
	// Outputs: cell_weights (3*cw x ch RGBA32F), cell_diag_c (3*cw x ch RGBA32F),
	//          td_maps (cw x 3*ch RGBA32F), cell_diag_flags (cw x ch RGBA32F).
	// Shared cancellation-free FP32 Parseval H-band / DoG warp variance transfer helper (luma P2B, chroma C2B, & QualityEvidence).
	// Factors g_t x g_t - g_f x g_f = 0.5 * (d x s + s x d) with d = g_t - g_f and s = g_t + g_f BEFORE squaring,
	// eliminating O(1) - O(1) FP32 catastrophic cancellation all the way across sigmaTop in (0.0, 1.0).
	extern const char* const kFineHpWarpGainHelpers = R"GLSL(
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
void td_hp_band_warp_axis(float v, out float outWW, out float outUd2, out float outUs2, out float outUds, out float outDd, out float outSs, out float outDs)
{
    float f = v - floor(v);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 w = vec4(0.0, 1.0 - f, f, 0.0);
#else
    vec4 w = td_cubic_weights(f);
#endif
    outWW = dot(w, w);
    int rMax = max(TD_RAD_TOP, TD_RAD_FINE);
    outDd = 0.0;
    outSs = 0.0;
    outDs = 0.0;
    for (int k = -rMax; k <= rMax; ++k)
    {
        float vt = (abs(k) <= TD_RAD_TOP) ? TD_TAP_TOP[k + TD_RAD_TOP] : 0.0;
        float vf = (abs(k) <= TD_RAD_FINE) ? TD_TAP_FINE[k + TD_RAD_FINE] : 0.0;
        float dk = vt - vf;
        float sk = vt + vf;
        outDd += dk * dk;
        outSs += sk * sk;
        outDs += dk * sk;
    }
    outUd2 = 0.0;
    outUs2 = 0.0;
    outUds = 0.0;
    for (int m = -rMax - 1; m <= rMax + 2; ++m)
    {
        float ud = 0.0;
        float us = 0.0;
        for (int i = 0; i < 4; ++i)
        {
            int k = m - (i - 1);
            if (abs(k) <= rMax)
            {
                float vt = (abs(k) <= TD_RAD_TOP) ? TD_TAP_TOP[k + TD_RAD_TOP] : 0.0;
                float vf = (abs(k) <= TD_RAD_FINE) ? TD_TAP_FINE[k + TD_RAD_FINE] : 0.0;
                ud += w[i] * (vt - vf);
                us += w[i] * (vt + vf);
            }
        }
        outUd2 += ud * ud;
        outUs2 += us * us;
        outUds += ud * us;
    }
}

float td_fine_hp_warp_gain(vec2 mv)
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    float wwX = 0.0, ud2X = 0.0, us2X = 0.0, udsX = 0.0, ddX = 0.0, ssX = 0.0, dsX = 0.0;
    float wwY = 0.0, ud2Y = 0.0, us2Y = 0.0, udsY = 0.0, ddY = 0.0, ssY = 0.0, dsY = 0.0;
    td_hp_band_warp_axis(mv.x, wwX, ud2X, us2X, udsX, ddX, ssX, dsX);
    td_hp_band_warp_axis(mv.y, wwY, ud2Y, us2Y, udsY, ddY, ssY, dsY);
    float den = 0.5 * (ddX * ssY + dsX * dsY);
    if (!(den > 0.0))
        return clamp(wwX * wwY, 0.0, 1.0);
    float num = 0.25 * (ud2X * us2Y + 2.0 * udsX * udsY + us2X * ud2Y);
    float ratio = num / den;
    return td_is_bad(ratio) ? clamp(wwX * wwY, 0.0, 1.0) : clamp(ratio, 0.0, 1.0);
}
#else
void td_hp_warp_axis(float v, out float outWW, out float outUU, out float outWU, out float outGG, out float outG0)
{
    float f = v - floor(v);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 w = vec4(0.0, 1.0 - f, f, 0.0);
#else
    vec4 w = td_cubic_weights(f);
#endif
    float c0 = dot(w, w);
    float c1 = 2.0 * (w.x * w.y + w.y * w.z + w.z * w.w);
    float c2 = 2.0 * (w.x * w.z + w.y * w.w);
    float c3 = 2.0 * (w.x * w.w);
    outWW = c0;
    outGG = TD_AC_FF0;
    outG0 = TD_TAP_F0;
    outUU = c0 * TD_AC_FF0 + c1 * TD_AC_FF1 + c2 * TD_AC_FF2 + c3 * TD_AC_FF3;
    outWU = c0 * TD_TAP_F0 + c1 * TD_TAP_F1 + c2 * TD_TAP_F2 + c3 * TD_TAP_F3;
}

float td_fine_hp_warp_gain(vec2 mv)
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    float wwX = 0.0, uuX = 0.0, wuX = 0.0, ggX = 0.0, g0X = 0.0;
    float wwY = 0.0, uuY = 0.0, wuY = 0.0, ggY = 0.0, g0Y = 0.0;
    td_hp_warp_axis(mv.x, wwX, uuX, wuX, ggX, g0X);
    td_hp_warp_axis(mv.y, wwY, uuY, wuY, ggY, g0Y);
    float den = 1.0 - 2.0 * g0X * g0Y + ggX * ggY;
    if (!(den > TD_NUM_FLOOR))
        return clamp(wwX * wwY, 0.0, 1.0);
    float num = wwX * wwY - 2.0 * wuX * wuY + uuX * uuY;
    float ratio = num / den;
    return td_is_bad(ratio) ? clamp(wwX * wwY, 0.0, 1.0) : clamp(ratio, 0.0, 1.0);
}
#endif
)GLSL";

	// Split Pass-2B merge/solve shared header into Part1 + Part2 (< 6 KB each) so every literal stays far below MSVC's 16,380 B C2026 limit.
	extern const char* const kPass2MergeSolveHeaderPart1 = R"GLSL(
float td_band_gain(int b)
{
    if (b == 0) return TD_GAIN_LOW;
    if (b == 1) return TD_GAIN_MID;
    return TD_GAIN_FINE;
}

float td_eff_low_band_base_grain_var(float rawRetG, float ownG, float gainLow, float gate, bool hasCleanSplit)
{
    float retG = (!td_is_bad(rawRetG) && rawRetG > 0.0) ? rawRetG : 0.0;
    float g = (!td_is_bad(gate) && gate > 0.0) ? min(1.0, gate) : 0.0;
    if (!hasCleanSplit)
        return retG * g;
    float og = (!td_is_bad(ownG) && ownG > 0.0) ? ownG : 0.0;
    if (td_is_bad(gainLow) || !(gainLow > 0.0) || !((1.0 - gainLow) > TD_NUM_FLOOR))
        return retG * g;
    if (retG * (1.0 - gainLow) < gainLow * og)
        return g * (retG + (og / (1.0 - gainLow)));
    return retG * g;
}

float td_band_origin(int b)
{
    if (b == 0) return TD_ORIGIN_LOW;
    if (b == 1) return TD_ORIGIN_MID;
    return TD_ORIGIN_FINE;
}

float td_a2_band_peak_sq(int b)
{
    return (b == 1) ? TD_A2_PEAK_MID_SQ : 1.0;
}

bool td_is_exact_copy(int k)
{
    if (k == 0) return u_exact_copy_0 > 0.5;
    if (k == 1) return u_exact_copy_1 > 0.5;
    return u_exact_copy_2 > 0.5;
}

int td_ref_role(int k)
{
    if (k == 0) return int(round(u_ref_role_0));
    if (k == 1) return int(round(u_ref_role_1));
    return int(round(u_ref_role_2));
}

int td_p2b_motion_slot(int rk)
{
    if (rk == 0) return int(round(u_ref_motion_slot_0));
    if (rk == 1) return int(round(u_ref_motion_slot_1));
    return int(round(u_ref_motion_slot_2));
}

float td_band_warp_gain(int b, vec2 mv)
{
    if (b <= 0 || td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    if (b == 2)
        return clamp(td_fine_hp_warp_gain(mv), 0.05, 1.0);
#if defined(TD_RAD_BASE)
    if (!(TD_DEN_M > TD_NUM_FLOOR))
        return 1.0;
    float fx = mv.x - floor(mv.x);
    float fy = mv.y - floor(mv.y);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 wx = vec4(0.0, 1.0 - fx, fx, 0.0);
    vec4 wy = vec4(0.0, 1.0 - fy, fy, 0.0);
#else
    vec4 wx = td_cubic_weights(fx);
    vec4 wy = td_cubic_weights(fy);
#endif
    float cx0 = dot(wx, wx);
    float cx1 = 2.0 * (wx.x * wx.y + wx.y * wx.z + wx.z * wx.w);
    float cx2 = 2.0 * (wx.x * wx.z + wx.y * wx.w);
    float cx3 = 2.0 * (wx.x * wx.w);
    float ufx  = cx0 * TD_AC_FF0 + cx1 * TD_AC_FF1 + cx2 * TD_AC_FF2 + cx3 * TD_AC_FF3;
    float ubx  = cx0 * TD_AC_BB0 + cx1 * TD_AC_BB1 + cx2 * TD_AC_BB2 + cx3 * TD_AC_BB3;
    float cfbx = cx0 * TD_AC_FB0 + cx1 * TD_AC_FB1 + cx2 * TD_AC_FB2 + cx3 * TD_AC_FB3;
    float cy0 = dot(wy, wy);
    float cy1 = 2.0 * (wy.x * wy.y + wy.y * wy.z + wy.z * wy.w);
    float cy2 = 2.0 * (wy.x * wy.z + wy.y * wy.w);
    float cy3 = 2.0 * (wy.x * wy.w);
    float ufy  = cy0 * TD_AC_FF0 + cy1 * TD_AC_FF1 + cy2 * TD_AC_FF2 + cy3 * TD_AC_FF3;
    float uby  = cy0 * TD_AC_BB0 + cy1 * TD_AC_BB1 + cy2 * TD_AC_BB2 + cy3 * TD_AC_BB3;
    float cfby = cy0 * TD_AC_FB0 + cy1 * TD_AC_FB1 + cy2 * TD_AC_FB2 + cy3 * TD_AC_FB3;
    float ratio = (ufx * ufy - 2.0 * cfbx * cfby + ubx * uby) / TD_DEN_M;
    return td_is_bad(ratio) ? 1.0 : clamp(ratio, 0.05, 1.0);
#else
    return clamp(td_fine_hp_warp_gain(mv), 0.05, 1.0);
#endif
}

float td_subpixel_band_atten_bias(int b, vec2 mvP, vec2 mvQ, float curBandVar, float grainBandVar)
{
    if (b <= 0 || td_is_bad(mvP.x) || td_is_bad(mvP.y) || td_is_bad(mvQ.x) || td_is_bad(mvQ.y) ||
        td_is_bad(curBandVar) || td_is_bad(grainBandVar))
        return 0.0;
    float gainP = (b == 2) ? max(0.05, td_fine_hp_warp_gain(mvP)) : td_band_warp_gain(b, mvP);
    float gainQ = (b == 2) ? max(0.05, td_fine_hp_warp_gain(mvQ)) : td_band_warp_gain(b, mvQ);
    float alphaP = sqrt(max(0.0, gainP));
    float alphaQ = sqrt(max(0.0, gainQ));
    float texVar = max(0.0, curBandVar - max(0.0, grainBandVar));
    float bias = (1.0 - alphaP) * (1.0 - alphaQ) * texVar;
    return (!td_is_bad(bias) && bias > 0.0) ? bias : 0.0;
}

float td_subpixel_h_atten_bias(vec2 mvP, vec2 mvQ, float curHVar, float grainHVar)
{
    return td_subpixel_band_atten_bias(2, mvP, mvQ, curHVar, grainHVar);
}
)GLSL"
	R"GLSL(
// Mirrors TdV2ReferenceEngine::findIndependentA1Partner (plan s1.1 L70, RED-BUG-6/7b):
// Canonical RefRole numbering matching TdV2Config.h: 0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry.
// Carry (role == 3) NEVER instruments another reference in A1 (shares recursive past error).
// Any reference cleared in activeMask (motionGate <= 0, drift-barred, or held-out-rejected) is strictly excluded.
int td_find_independent_a1_partner_masked(int K, int k, int activeMask)
{
    int myRole = td_ref_role(k);
    int primary = -1;
    int secondary = -1;
    for (int j = 0; j < K; ++j)
    {
        if (j == k) continue;
        if ((activeMask & (1 << j)) == 0) continue;
        int other = td_ref_role(j);
        if (other == 3) continue;
        if (myRole == 0)
        {
            if (other == 1) primary = j;
            else if (other == 2) secondary = j;
        }
        else if (myRole == 1)
        {
            if (other == 0) primary = j;
            else if (other == 2) secondary = j;
        }
        else if (myRole == 2)
        {
            if (other == 1) primary = j;
            else if (other == 0) secondary = j;
        }
        else if (myRole == 3)
        {
            if (other == 1) primary = j;
        }
    }
    return (primary >= 0) ? primary : secondary;
}

int td_find_independent_a1_partner(int K, int k)
{
    return td_find_independent_a1_partner_masked(K, k, 7);
}

// RED-BUG-7a / PROD-ALGO-BUG-10: Detect collinear/duplicate references where E[(d_k - d_j)^2] = C_kk + C_jj - 2*C_kj ~ 0.
// Uses physics-derived floor 0.01 * baseQuantVar * bandGain + 1e-6 * max(C_kk, C_jj) so exact/near-duplicate
// copies (|R0-R1| < 0.05 LSB) are rejected while genuinely independent clean peaks on damaged B-frames are preserved.
bool td_refs_collinear(float ckk, float cjj, float ckj, float bandGain)
{
    float mx = max(ckk, cjj);
    if (!(mx > TD_NUM_FLOOR))
        return false;
    float floorTerm = 0.01 * TD_BASE_QUANT_VAR * max(0.0, bandGain) + 1e-6 * mx;
    return (ckk + cjj - 2.0 * ckj) <= floorTerm;
}

// Pass 4 Fix 1: Orthogonal Bi-Prediction Residual U_perp^clean + Asymmetric Parseval Clean-Energy Deficit (1:1 CPU parity).
float td_est_ortho_bipred(float ckk, float cjj, float ckj, float retG, float bGain, float psdScale, float subBias)
{
    float denom = ckk + cjj - 2.0 * ckj;
    if (!(denom > TD_NUM_FLOOR))
        return 0.0;
    float alpha = clamp((cjj - ckj) / denom, 0.0, 1.0);
    float oneMA = 1.0 - alpha;
    float uPerp = alpha * alpha * ckk + oneMA * oneMA * cjj + 2.0 * alpha * oneMA * ckj;
    float gTerm = max(0.0, retG) * max(0.0, bGain) * max(0.0, psdScale);
    float grainProj = (1.0 + alpha * alpha + oneMA * oneMA) * gTerm;
    return max(0.0, uPerp - grainProj - max(0.0, subBias));
}

float td_hilbert_inner_cap(float curE, float refERaw, float ckk, float ownCkk, float grainBandVar, float betaW, float nEffOwn, float quantFloorBand, float subBias)
{
    if (td_is_bad(curE) || td_is_bad(refERaw) || td_is_bad(ckk) || td_is_bad(ownCkk))
        return (!td_is_bad(ckk) && ckk > 0.0) ? ckk : 0.0;
    float gVar = (!td_is_bad(grainBandVar) && grainBandVar > 0.0) ? grainBandVar : 0.0;
    float bw = (!td_is_bad(betaW) && betaW > 0.05) ? min(betaW, 1.0) : 0.05;
    float gamma = sqrt(bw);
    float subB = (!td_is_bad(subBias) && subBias > 0.0) ? subBias : 0.0;
    float eCur = max(0.0, curE - gVar);
    float eRef = max(0.0, refERaw - bw * gVar);
    float ckkClean = max(0.0, ckk - (1.0 + bw) * gVar - subB);
    float ownClean = max(0.0, ownCkk - (1.0 + bw) * gVar - subB);
    float innerClean = 0.5 * (eCur + eRef - ownClean);
    float dDeb = max(0.0, innerClean) / gamma;
    float uPol = max(0.0, eCur - dDeb);
    float qFloor = (!td_is_bad(quantFloorBand) && quantFloorBand > 1e-12) ? quantFloorBand : 1e-12;
    float cRdo = (max(0.0, dDeb - eCur) * max(0.0, gamma * dDeb - eCur)) / max(eCur, qFloor);
    float nEff = (!td_is_bad(nEffOwn) && nEffOwn > 1.0) ? nEffOwn : 1.0;
    float sePol = sqrt((ownClean * eCur) / (nEff * bw));
    float cap = min(ckkClean, uPol + cRdo + 2.0 * sePol);
    return (!td_is_bad(cap) && cap > 0.0) ? cap : 0.0;
}

// Exact Parseval coherent reference signal energy (1:1 CPU ComputeCoherentRefBandEnergy, Rule 1):
float td_coherent_ref_band_energy(float curBandE, float refBandE, float ownCkk, float gCurTerm, float gRefTerm, float warpGain)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandE) || td_is_bad(ownCkk))
        return 0.0;
    float curE = max(0.0, curBandE);
    float refE = max(0.0, refBandE);
    float ckk = max(0.0, ownCkk);
    float gCur = (!td_is_bad(gCurTerm) && gCurTerm > 0.0) ? gCurTerm : 0.0;
    float gRef = (!td_is_bad(gRefTerm) && gRefTerm >= 0.0) ? gRefTerm : gCur;
    float cleanCur = max(0.0, curE - gCur);
    float cleanRefRaw = max(0.0, refE - gRef);
    if (!(cleanCur > TD_NUM_FLOOR))
        return cleanRefRaw;
    float innerXR = 0.5 * (curE + refE - ckk);
    if (!(innerXR > 0.0))
        return 0.0;
    float cohRef = (innerXR * innerXR) / cleanCur;
    return min(cohRef, cleanRefRaw);
}

float td_coherent_ref_band_energy(float curBandE, float refBandE, float ownCkk, float gCurTerm, float gRefTerm)
{
    return td_coherent_ref_band_energy(curBandE, refBandE, ownCkk, gCurTerm, gRefTerm, 1.0);
}

float td_coherent_ref_band_energy(float curBandE, float refBandE, float ownCkk, float gCurTerm)
{
    return td_coherent_ref_band_energy(curBandE, refBandE, ownCkk, gCurTerm, gCurTerm, 1.0);
}

// Phase 3 (P4): Dead-zone-safe warp-debiased Parseval deficit (matches CPU ComputeWarpDebiasedParsevalDeficitC 1:1).
float td_warp_debiased_parseval_deficit(
    float curBandE, float refBandERaw, float ownCkk, float gTerm, float qMargin, float nEffOwn, float warpGain)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandERaw) || td_is_bad(ownCkk) ||
        td_is_bad(gTerm) || td_is_bad(qMargin) || td_is_bad(nEffOwn) || td_is_bad(warpGain))
        return 0.0;
    float curE = max(0.0, curBandE - max(0.0, gTerm));
    float bw = clamp(warpGain, 0.05, 1.0);
    float innerXR = 0.5 * (curBandE + refBandERaw - ownCkk);
    if (curE > TD_NUM_FLOOR && !(innerXR > 0.0))
        return 0.0;
    float qCoh = min(max(0.0, qMargin), max(0.0, innerXR - curE));
    float gCurCoh = max(0.0, gTerm) + qCoh;
    float refERaw = td_coherent_ref_band_energy(curBandE, refBandERaw, ownCkk, gCurCoh, gTerm, bw);
    if (!(refERaw > TD_NUM_FLOOR))
        return 0.0;
    float hatS = refERaw / bw;
    if (hatS <= curE)
        return 0.0;
    float alpha = sqrt(min(1.0, curE / max(hatS, TD_NUM_FLOOR)));
    if (bw <= alpha * alpha)
        return 0.0;
    float cleanExcess = hatS - curE;
    float qM = max(TD_NUM_FLOOR, qMargin);
    float nEff = max(1.0, nEffOwn);
    float seH0 = sqrt(2.0 / nEff) * (curE / bw);
    float gateFloor = max(qM, 2.0 * seH0);
    if (cleanExcess <= gateFloor)
        return 0.0;
    float dropGate = td_smoothstep_c1(0.25, 0.50, cleanExcess / hatS);
    float snrGate = td_smoothstep_c1(gateFloor, 2.0 * gateFloor, cleanExcess);
    float sqrtTerm = sqrt(hatS) - sqrt(bw * curE);
    if (!(sqrtTerm > 0.0))
        return 0.0;
    float dE = (1.0 - alpha) * sqrtTerm * sqrt(refERaw * bw) * dropGate * snrGate;
    return (!td_is_bad(dE) && dE > 0.0) ? dE : 0.0;
}

float td_nonsharper_excess_ref_noise(float curE, float refERaw, float ownCkk, float grainBandVar, float betaW, float nEffOwn, float subBias)
{
    if (td_is_bad(curE) || td_is_bad(refERaw) || td_is_bad(ownCkk))
        return 0.0;
    float gVar = (!td_is_bad(grainBandVar) && grainBandVar > 0.0) ? grainBandVar : 0.0;
    float bw = (!td_is_bad(betaW) && betaW > 0.05) ? min(betaW, 1.0) : 0.05;
    float gamma = sqrt(bw);
    float subB = (!td_is_bad(subBias) && subBias > 0.0) ? subBias : 0.0;
    float eCur = max(0.0, curE - gVar);
    float eRef = max(0.0, refERaw - bw * gVar);
    float ownClean = max(0.0, ownCkk - (1.0 + bw) * gVar - subB);
    float innerClean = 0.5 * (eCur + eRef - ownClean);
    float dDeb = max(0.0, innerClean) / gamma;
    if (dDeb > eCur)
        return 0.0;
    float eRefDeb = eRef / bw;
    float nEff = (!td_is_bad(nEffOwn) && nEffOwn > 1.0) ? nEffOwn : 1.0;
    float seDiff = sqrt(2.0 * (eRefDeb * eRefDeb + eCur * eCur) / nEff);
    float excess = eRefDeb - eCur - 2.0 * seDiff;
    return (!td_is_bad(excess) && excess > 0.0) ? excess : 0.0;
}

float td_bipred_indicator(float ckk, float cjj, float ckj, float nEff, float seFloor)
{
    if (!(ckj < 0.0))
        return 0.0;
    float se0 = max(sqrt(max(0.0, (max(0.0, ckk) * max(0.0, cjj)) / max(1.0, nEff))), max(0.0, seFloor));
    if (!(se0 > TD_SOLVE_FLOOR))
        return 1.0;
    return td_smoothstep_c1(1.0, 2.0, (-ckj) / se0);
}

float td_est_energy_deficit(float refBandE, float curBandE, float retG, float bGain, float psdScale)
{
    float gTerm = max(0.0, retG) * max(0.0, bGain) * max(0.0, psdScale);
    float cleanRef = max(0.0, refBandE - gTerm);
    float cleanCur = max(0.0, curBandE - gTerm);
    return max(0.0, cleanRef - cleanCur);
}

// Exact Pythagorean / Hilbert-space blur detector (1:1 CPU IsRefSpatiallyBlurrier, Rule 1):
// 2*<X_b - Y_kb, Y_kb> = (E[X_b^2] - E[Y_kb^2]) - E[(X_b - Y_kb)^2], 2-sigma null SE = 4*sqrt(ownCkk*refE/nEffOwn).
bool td_ref_spatially_blurrier(float curBandE, float refBandE, float ownCkk, float gTerm, float qMargin, float nEffOwn, float warpGain)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandE) || td_is_bad(ownCkk) ||
        td_is_bad(gTerm) || td_is_bad(qMargin) || td_is_bad(nEffOwn))
        return false;
    float curE = max(0.0, curBandE);
    float refE = max(0.0, refBandE);
    float ckk = max(0.0, ownCkk);
    float gT = max(0.0, gTerm);
    float effGain = (!td_is_bad(warpGain) && warpGain > 0.05 && warpGain <= 1.0) ? warpGain : 1.0;
    float curCleanE = max(0.0, curE - gT);
    float refCleanE = max(0.0, refE - gT);
    float expCurCleanE = effGain * curCleanE;
    float effN = max(1.0, nEffOwn);
    if (!(expCurCleanE > refCleanE + qMargin) || !(4.0 * refCleanE < 3.0 * expCurCleanE))
        return false;
    float blurExcess = (effGain * (curE - ckk)) - refE + (1.0 - effGain) * gT;
    float seMargin = 4.0 * sqrt((ckk * refE) / effN);
    return blurExcess > max(qMargin, seMargin);
}
)GLSL";

	extern const char* const kPass2MergeSolveHeaderPart2 = R"GLSL(
bool td_ref_spatially_blurrier(float curBandE, float refBandE, float ownCkk, float gTerm, float qMargin, float nEffOwn)
{
    return td_ref_spatially_blurrier(curBandE, refBandE, ownCkk, gTerm, qMargin, nEffOwn, 1.0);
}

// Derived C^1 M-band phase-alignment gate for bi-prediction recovery (1:1 CPU ComputeBiPredRefAlignGate, Rule 1):
float td_bipred_ref_align_gate(float refMidEk, float refMidEp, float ownCkkM, float ownCppM, float ownCkpM, float midNoiseFloor)
{
    if (td_is_bad(refMidEk) || td_is_bad(refMidEp) || td_is_bad(ownCkkM) || td_is_bad(ownCppM) || td_is_bad(ownCkpM))
        return 0.0;
    float ek = max(0.0, refMidEk);
    float ep = max(0.0, refMidEp);
    if (ek <= midNoiseFloor || ep <= midNoiseFloor)
        return 1.0;
    float diffSq = max(0.0, ownCkkM + ownCppM - 2.0 * ownCkpM);
    float dotKP = 0.5 * (ek + ep - diffSq);
    float rho = dotKP / sqrt(ek * ep);
    return td_smoothstep_c1(0.25, 0.5, rho);
}

float td_psd_scale(int b)
{
    if (b == 0) return u_psd_low;
    if (b == 1) return u_psd_mid;
    return u_psd_fine;
}

float td_est_c_a1(float crossPN, float cPP, float cNN, float retGVar, float bandShare, float psdScale, float subpixelBias)
{
    if (td_is_bad(crossPN) || td_is_bad(cPP) || td_is_bad(cNN) || td_is_bad(retGVar) ||
        td_is_bad(bandShare) || td_is_bad(psdScale) || td_is_bad(subpixelBias))
        return 0.0;
    float upper = max(0.0, min(cPP, cNN));
    float gTerm = max(0.0, retGVar) * max(0.0, bandShare) * max(0.0, psdScale);
    float raw = crossPN - gTerm - max(0.0, subpixelBias);
    if (raw <= 0.0) return 0.0;
    return min(raw, upper);
}

// TD-U4 (H-3): Derived effective independent samples & Empirical-Bayes shrinkage helpers (1:1 CPU parity).
float td_effective_samples_for_band(int b, float sampleCountPx)
{
    if (td_is_bad(sampleCountPx) || sampleCountPx <= 0.0)
        return 1.0;
    float sigma = (b == 0) ? 2.5 : ((b == 1) ? 1.0 : TD_SIGMA_H);
    float corrArea = 6.283185307179586 * sigma * sigma;
    return max(1.0, sampleCountPx / corrArea);
}

float td_sampling_var_cross_moment(float cPP, float cNN, float cPN, float nEff)
{
    if (td_is_bad(cPP) || td_is_bad(cNN) || td_is_bad(cPN) || td_is_bad(nEff))
        return 0.0;
    float effN = max(1.0, nEff);
    float pp = max(0.0, cPP);
    float nn = max(0.0, cNN);
    float v = (pp * nn + cPN * cPN) / effN;
    return (!td_is_bad(v) && v > 0.0) ? v : 0.0;
}

float td_eb_shrink_c(float cRaw, float seSq, float priorU, float tauSq, float upperCap)
{
    if (td_is_bad(cRaw) || td_is_bad(seSq) || td_is_bad(priorU) || td_is_bad(tauSq) || td_is_bad(upperCap))
        return 0.0;
    float cap = max(0.0, upperCap);
    float u = max(0.0, priorU);
    float t2 = max(0.0, tauSq);
    float s2 = max(0.0, seSq);
    float denom = t2 + s2;
    float B = (denom > TD_NUM_FLOOR) ? clamp(t2 / denom, 0.0, 1.0) : 0.0;
    float shrunk = u + B * (cRaw - u);
    float bounded = min(cRaw, shrunk);
    if (td_is_bad(bounded) || bounded <= 0.0)
        return 0.0;
    return min(bounded, cap);
}

float td_select_blind_c(int estMode, float cA1, float cA2)
{
    if (estMode == 0)
        return (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    if (estMode == 1)
        return (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    if (td_is_bad(cA1) || td_is_bad(cA2))
        return 0.0;
    return max(0.0, min(cA1, cA2));
}

float td_select_blind_c_bipred(int estMode, float cA1, float cA2, float betaBiPred)
{
    if (estMode != 2)
        return td_select_blind_c(estMode, cA1, cA2);
    float a1 = (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    float a2 = (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    float cMin = min(a1, a2);
    float b = (!td_is_bad(betaBiPred) && betaBiPred > 0.0) ? min(1.0, betaBiPred) : 0.0;
    return cMin + b * (a1 - cMin);
}

float td_select_blind_c_own_bipred(int estMode, float cA1, float cA2, float cOwn, float betaBiPred)
{
    if (estMode != 2)
        return td_select_blind_c(estMode, cA1, cA2);
    float a1 = (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    float a2 = (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    float cMin = min(a1, a2);
    float b = (!td_is_bad(betaBiPred) && betaBiPred > 0.0) ? min(1.0, betaBiPred) : 0.0;
    if (!(b > 0.0))
        return cMin;
    float own = (!td_is_bad(cOwn) && cOwn > 0.0) ? cOwn : 0.0;
    return cMin + b * (own - cMin);
}

float td_asymmetric_parseval_deficit_c(
    float curBandE, float refBandE, float ownCkk, float pooledCkk,
    float gTerm, float qMargin, float nEffOwn)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandE) || td_is_bad(ownCkk) ||
        td_is_bad(pooledCkk) || td_is_bad(gTerm) || td_is_bad(qMargin) || td_is_bad(nEffOwn))
        return 0.0;
    float curE = max(0.0, curBandE);
    float refE = max(0.0, refBandE);
    float ckkOwn = max(0.0, ownCkk);
    float ckkPool = max(0.0, pooledCkk);
    float gT = max(0.0, gTerm);
    float qM = max(0.0, qMargin);
    float effN = max(1.0, nEffOwn);
    float cleanCurE = max(0.0, curE - gT);
    float cleanRefE = max(0.0, refE - gT);
    if (!(cleanRefE > cleanCurE + qM) || !(curE > TD_NUM_FLOOR))
        return 0.0;
    float sharpExcess = (refE - curE) - ckkOwn;
    float seMargin = 4.0 * sqrt((ckkOwn * curE) / effN);
    float threshold = max(qM, seMargin);
    if (!(sharpExcess > threshold))
        return 0.0;
    float p = 0.5 * sharpExcess;
    float ramp = td_smoothstep_c1(threshold, 2.0 * threshold, sharpExcess);
    float cProj = ((p * p) / curE) * ramp;
    return min(cProj, min(ckkOwn, ckkPool));
}
)GLSL";

	const std::string& CachedPass2MergeSolveHeader()
	{
		static const std::string cached =
			std::string(kFineHpWarpGainHelpers) + kPass2MergeSolveHeaderPart1 + kPass2MergeSolveHeaderPart2;
		return cached;
	}

	std::string BuildPass2MergeSolveHeader()
	{
		return CachedPass2MergeSolveHeader();
	}

	// Split solver header into Part1 + Part2 (CHR-LOW-2 / UPG-MED-1: stay well below MSVC C2026 16,380 B limit!).
	extern const char* const kPass2SolverHeaderPart1 = R"GLSL(
bool td_cholesky_solve_3(float L[3][3], float rhs[3], int sz, out float outX[3])
{
    outX[0] = 0.0; outX[1] = 0.0; outX[2] = 0.0;
    float y[3];
    y[0] = 0.0; y[1] = 0.0; y[2] = 0.0;
    for (int i = 0; i < sz; ++i)
    {
        float s = rhs[i];
        for (int p = 0; p < i; ++p)
            s -= L[i][p] * y[p];
        y[i] = s / L[i][i];
        if (td_is_bad(y[i]))
            return false;
    }
    for (int i = sz - 1; i >= 0; --i)
    {
        float s = y[i];
        for (int p = i + 1; p < sz; ++p)
            s -= L[p][i] * outX[p];
        outX[i] = s / L[i][i];
        if (td_is_bad(outX[i]))
            return false;
    }
    return true;
}

// TD-U2 (H-2): Constrained convex QP solver (solverMode 0 = ActiveSetExact, 1 = LegacyClipRescale).
// Returns 0 = ok, 1 = singular, 2 = non-finite.
int td_solve_convex(int K, float C[3][3], float cVec[3], int solverMode, out float outW[3])
{
    outW[0] = 0.0; outW[1] = 0.0; outW[2] = 0.0;
    float diagSum = 0.0;
    for (int i = 0; i < K; ++i)
    {
        if (td_is_bad(cVec[i]))
            return 2;
        for (int j = 0; j < K; ++j)
        {
            if (td_is_bad(C[i][j]))
                return 2;
        }
        diagSum += max(0.0, C[i][i]);
    }
    if (diagSum <= TD_SOLVE_FLOOR)
        return 0;

    float meanDiag = diagSum / float(K);
    float reg = max(TD_TRACE_REG * meanDiag, TD_SOLVE_FLOOR);
    float pivotFloor = max(TD_PIVOT_FLOOR, TD_PIVOT_FLOOR * meanDiag);

    if (solverMode == 1)
    {
        float a[3][4];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j)
                a[i][j] = 0.0;
        for (int i = 0; i < K; ++i)
        {
            for (int j = 0; j < K; ++j)
                a[i][j] = C[i][j] + ((i == j) ? reg : 0.0);
            a[i][K] = cVec[i];
        }
        for (int col = 0; col < K; ++col)
        {
            int pivotRow = col;
            float pivotAbs = abs(a[col][col]);
            for (int r = col + 1; r < K; ++r)
            {
                float cand = abs(a[r][col]);
                if (cand > pivotAbs)
                {
                    pivotAbs = cand;
                    pivotRow = r;
                }
            }
            if (pivotAbs <= pivotFloor)
                return 1;
            if (pivotRow != col)
            {
                for (int j = col; j <= K; ++j)
                {
                    float tmp = a[col][j];
                    a[col][j] = a[pivotRow][j];
                    a[pivotRow][j] = tmp;
                }
            }
            float invPivot = 1.0 / a[col][col];
            for (int r = col + 1; r < K; ++r)
            {
                float factor = a[r][col] * invPivot;
                for (int j = col; j <= K; ++j)
                    a[r][j] -= factor * a[col][j];
            }
        }
        float w[3];
        w[0] = 0.0; w[1] = 0.0; w[2] = 0.0;
        for (int i = K - 1; i >= 0; --i)
        {
            float rhs = a[i][K];
            for (int j = i + 1; j < K; ++j)
                rhs -= a[i][j] * w[j];
            w[i] = rhs / a[i][i];
            if (td_is_bad(w[i]))
                return 2;
        }
        float sumW = 0.0;
        for (int i = 0; i < K; ++i)
        {
            outW[i] = max(0.0, w[i]);
            sumW += outW[i];
        }
        if (sumW > 1.0)
        {
            float invSum = 1.0 / sumW;
            for (int i = 0; i < K; ++i)
                outW[i] *= invSum;
        }
        return 0;
    }

    // ActiveSetExact: symmetrize regularized A = 0.5*(C + C') + reg*I and verify full SPD via Cholesky.
)GLSL";

	extern const char* const kPass2SolverHeaderPart2 = R"GLSL(
    float A[3][3];
    float Lf[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
        {
            A[i][j] = 0.0;
            Lf[i][j] = 0.0;
        }
    for (int i = 0; i < K; ++i)
        for (int j = 0; j < K; ++j)
            A[i][j] = 0.5 * (C[i][j] + C[j][i]) + ((i == j) ? reg : 0.0);

    for (int i = 0; i < K; ++i)
    {
        for (int j = 0; j < i; ++j)
        {
            float s = A[i][j];
            for (int p = 0; p < j; ++p)
                s -= Lf[i][p] * Lf[j][p];
            Lf[i][j] = s / Lf[j][j];
        }
        float d = A[i][i];
        for (int p = 0; p < i; ++p)
            d -= Lf[i][p] * Lf[i][p];
        if (td_is_bad(d) || d <= pivotFloor)
            return 1;
        Lf[i][i] = sqrt(d);
    }

    float bestW[3];
    bestW[0] = 0.0; bestW[1] = 0.0; bestW[2] = 0.0;
    float bestObj = 0.0;
    int bestMask = 0;

    int totalMasks = 1 << K;
    for (int mask = 1; mask < totalMasks; ++mask)
    {
        int idx[3];
        idx[0] = 0; idx[1] = 0; idx[2] = 0;
        int sz = 0;
        for (int i = 0; i < K; ++i)
        {
            if ((mask & (1 << i)) != 0)
            {
                idx[sz] = i;
                sz += 1;
            }
        }

        float Ls[3][3];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                Ls[i][j] = 0.0;
        bool subOk = true;
        for (int i = 0; i < sz && subOk; ++i)
        {
            for (int j = 0; j < i; ++j)
            {
                float s = A[idx[i]][idx[j]];
                for (int p = 0; p < j; ++p)
                    s -= Ls[i][p] * Ls[j][p];
                Ls[i][j] = s / Ls[j][j];
            }
            float d = A[idx[i]][idx[i]];
            for (int p = 0; p < i; ++p)
                d -= Ls[i][p] * Ls[i][p];
            if (td_is_bad(d) || d <= pivotFloor)
                subOk = false;
            else
                Ls[i][i] = sqrt(d);
        }
        if (!subOk)
            continue;

        float cSub[3];
        cSub[0] = 0.0; cSub[1] = 0.0; cSub[2] = 0.0;
        for (int i = 0; i < sz; ++i)
            cSub[i] = cVec[idx[i]];

        float uSub[3];
        if (!td_cholesky_solve_3(Ls, cSub, sz, uSub))
            continue;

        // Candidate A: unconstrained on subset S; Candidate B: simplex sum==1 KKT border on S.
        for (int pass = 0; pass < 2; ++pass)
        {
            float cand[3];
            cand[0] = 0.0; cand[1] = 0.0; cand[2] = 0.0;
            bool hasCand = false;
            if (pass == 0)
            {
                for (int i = 0; i < sz; ++i)
                    cand[idx[i]] = uSub[i];
                hasCand = true;
            }
            else if (sz == 1)
            {
                cand[idx[0]] = 1.0;
                hasCand = true;
            }
            else if (sz == 2)
            {
                // Reduced-simplex nullspace solve (w_i0 = 1 - z1): avoids FP32 cancellation in uSub - mu * vSub
                // when A_S is near-singular along (1, 1)^T (e.g. anti-correlated bi-prediction).
                int i0 = idx[0];
                int i1 = idx[1];
                float h00 = A[i0][i0] + A[i1][i1] - 2.0 * A[i0][i1];
                float g0 = (cVec[i1] - cVec[i0]) + (A[i0][i0] - A[i0][i1]);
                if (!td_is_bad(h00) && h00 > pivotFloor)
                {
                    float z1 = g0 / h00;
                    cand[i0] = 1.0 - z1;
                    cand[i1] = z1;
                    hasCand = true;
                }
            }
            else
            {
                // sz == 3 reduced-simplex nullspace solve (w_i0 = 1 - z1 - z2) via 2x2 SPD Cholesky.
                int i0 = idx[0];
                int i1 = idx[1];
                int i2 = idx[2];
                float h00 = A[i0][i0] + A[i1][i1] - 2.0 * A[i0][i1];
                float h11 = A[i0][i0] + A[i2][i2] - 2.0 * A[i0][i2];
                float h01 = A[i0][i0] - A[i0][i1] - A[i0][i2] + A[i1][i2];
                float g0 = (cVec[i1] - cVec[i0]) + (A[i0][i0] - A[i0][i1]);
                float g1 = (cVec[i2] - cVec[i0]) + (A[i0][i0] - A[i0][i2]);
                if (!td_is_bad(h00) && h00 > pivotFloor)
                {
                    float l00 = sqrt(h00);
                    float l10 = h01 / l00;
                    float d1 = h11 - l10 * l10;
                    if (!td_is_bad(d1) && d1 > pivotFloor)
                    {
                        float l11 = sqrt(d1);
                        float y0 = g0 / l00;
                        float y1 = (g1 - l10 * y0) / l11;
                        float z2 = y1 / l11;
                        float z1 = (y0 - l10 * z2) / l00;
                        cand[i0] = 1.0 - z1 - z2;
                        cand[i1] = z1;
                        cand[i2] = z2;
                        hasCand = true;
                    }
                }
            }
            if (!hasCand)
                continue;

            bool feas = true;
            float sumC = 0.0;
            for (int i = 0; i < K; ++i)
            {
                if (td_is_bad(cand[i]) || cand[i] < -1e-6)
                {
                    feas = false;
                    break;
                }
                cand[i] = max(0.0, cand[i]);
                sumC += cand[i];
            }
            if (!feas || sumC > 1.0 + 1e-5)
                continue;
            bool unscaledCand = (sumC <= 1.0);
            if (sumC > 1.0)
            {
                float invS = 1.0 / sumC;
                for (int i = 0; i < K; ++i)
                    cand[i] *= invS;
            }
            float quad = 0.0;
            float lin = 0.0;
            for (int i = 0; i < K; ++i)
            {
                lin += cand[i] * cVec[i];
                for (int j = 0; j < K; ++j)
                    quad += cand[i] * A[i][j] * cand[j];
            }
            float obj = quad - 2.0 * lin;
            // Exact SPD KKT superset optimality: for SPD A, a strictly feasible unscaled unconstrained minimizer
            // u_S (pass == 0) over S satisfies f(w) - f(u_S) = (w - u_S)^T A (w - u_S) >= 0 for every w supported
            // on any proper subset of S, even when that positive gap is below FP32 ULP of |quad - 2*lin|.
            bool strictSupersetUnc = (pass == 0) && unscaledCand && (bestMask != 0) &&
                                     ((bestMask & mask) == bestMask) && (mask != bestMask);
            float fp32ObjTol = (64.0 * 1.1920929e-7) * max(1.0, abs(bestObj));
            if (!td_is_bad(obj) && (obj < bestObj || (strictSupersetUnc && obj <= bestObj + fp32ObjTol)))
            {
                bestObj = min(bestObj, obj);
                bestMask = mask;
                for (int i = 0; i < K; ++i)
                    bestW[i] = cand[i];
            }
        }
    }

    for (int i = 0; i < K; ++i)
        outW[i] = bestW[i];
    return 0;
}
)GLSL";

	const std::string& CachedPass2SolverHeader()
	{
		static const std::string cached = std::string(kPass2SolverHeaderPart1) + kPass2SolverHeaderPart2;
		return cached;
	}

	std::string BuildPass2SolverHeader()
	{
		return CachedPass2SolverHeader();
	}

	// ---- PASS 2-EB-PREP (TD-U4 / PROD-GPU-BUG-4 / PROD-GPU-BUG-5): Per-Cell Band-Pooled c_IV & Activity Class ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8 (100% parallel across all SMs, zero barriers).
	// Computes band-pooled (5x5 L / 3x3 M / 1x1 H) + optional 2-frame same-role merged C, subpixel H debias,
	// neighbor-gate mask parity ((nbrMask & centerMask) == centerMask), c_IV_raw, c_IV_clip, and seSq ONCE per cell.
	// Output: eb_scratch (3*cw x ch RGBA32F: (cClip, cRaw, seSq, valid ? (actClass + 1.0) : 0.0)).
	extern const char* const kPass2EbPriorPrepPart1 = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
bool mergePrevStats = (u_merge_prev_stats > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
int ancIdx = int(round(u_anchor_ref_idx));
bool cellAncBarred = (u_has_cell_drift > 0.5) && (ancIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);

vec4 fInfo = texelFetch(cell_focus, cell, 0);
int fFlags = int(round(fInfo.x));
bool focusChange = ((fFlags & 1) != 0);
bool isDefocused = ((fFlags & 2) != 0);
bool isFace = (fInfo.w > 0.5);

vec4 priorT = texelFetch(cell_prior, cell, 0);
bool cellNonFin = ((fFlags & (32 | 128)) != 0) || td_is_bad(priorT.x) || priorT.x < 0.0;
#if TD_NEED_REGION_AUX
int regPackedMasks = int(round(texelFetch(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), 0).x));
int regEffMaskL = regPackedMasks & 7;
int regEffMaskMH = (regPackedMasks >> 3) & 7;
int regEbMaskL = (regPackedMasks >> 6) & 7;
int regEbMaskMH = (regPackedMasks >> 9) & 7;
int regEffMaskH = (regPackedMasks >> 12) & 7;
int regEbMaskH = (regPackedMasks >> 15) & 7;
#endif
vec4 refE_M = texelFetch(cell_ref_energy, ivec2(cell.x, cell.y), 0);
vec4 refE_H = texelFetch(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), 0);
float bokehFocusConf = refE_H.w;
bool rtLmOnly = (u_realtime_lm_only > 0.5);
if (u_cell_prior_has_step_scale > 0.5)
{
    if (td_is_bad(priorT.z) || !(priorT.z > 0.0))
        cellNonFin = true;
}
for (int kk = 0; kk < K; ++kk)
{
    if (texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).z > 0.5)
        cellNonFin = true;
}

float rawRetG = (td_is_bad(priorT.x) || priorT.x < 0.0) ? 0.0 : priorT.x;
float ownGLuma = (u_has_clean_split > 0.5 && !td_is_bad(fInfo.y) && fInfo.y > 0.0) ? fInfo.y : 0.0;
float grainGateEb = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, ownGLuma + rawRetG);
float retG = rawRetG * grainGateEb;
float retGLow = td_eff_low_band_base_grain_var(rawRetG, ownGLuma, TD_GAIN_LOW, grainGateEb, u_has_clean_split > 0.5);
float mVar = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
float hVar = fInfo.z * fInfo.z;
float cleanTexMH = max(0.0, mVar - retG * TD_GAIN_MID * u_psd_mid) +
                   max(0.0, hVar - retG * TD_GAIN_FINE * u_psd_fine);
int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;

bool lowMotionForMerge = mergePrevStats;
if (lowMotionForMerge)
{
    float maxSpd = 0.5 * float(TD_CELL_PX);
    for (int kk = 0; kk < K; ++kk)
    {
        int slot = clamp(td_p2b_motion_slot(kk), 0, 2);
        vec2 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cell.x, cell.y), 0).xy;
        if (td_is_bad(mv.x) || td_is_bad(mv.y) || length(mv) >= maxSpd)
        {
            lowMotionForMerge = false;
            break;
        }
    }
}

bool refBlurrierM0 = false;
bool refBlurrierM1 = false;
bool refBlurrierM2 = false;
bool refBlurrierPoolM0 = false;
bool refBlurrierPoolM1 = false;
bool refBlurrierPoolM2 = false;
bool hAttEbM0 = false;
bool hAttEbM1 = false;
bool hAttEbM2 = false;
float ownNmEbPoolRef = 0.0;
float ownCMEb[3][3];
for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCMEb[oi][oj] = 0.0;
bool hasOwnCMEb = false;
bool asymEbPrep = (u_enable_asym_blind_c > 0.5);
vec3 ownDhEb = vec3(0.0);
if (asymEbPrep && !cellNonFin)
{
    vec4 hT0 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, cell.y), 0);
    if (hT0.x > 0.5)
    {
        vec4 hT1 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
        vec4 hT2 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
        float invNh = 1.0 / hT0.x;
        ownDhEb = vec3(
            max(0.0, hT1.x * invNh + hT0.y * hT0.y),
            max(0.0, hT1.w * invNh + hT0.z * hT0.z),
            max(0.0, hT2.y * invNh + hT0.w * hT0.w));
    }
}
{
    vec4 mT0 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, cell.y), 0);
    if (mT0.x > 0.5)
    {
        vec4 mT1 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
        vec4 mT2 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
        float invNm = 1.0 / mT0.x;
        vec3 ownDm = vec3(
            max(0.0, mT1.x * invNm + mT0.y * mT0.y),
            max(0.0, mT1.w * invNm + mT0.z * mT0.z),
            max(0.0, mT2.y * invNm + mT0.w * mT0.w));
        ownCMEb[0][0] = ownDm.x; ownCMEb[1][1] = ownDm.y; ownCMEb[2][2] = ownDm.z;
        ownCMEb[0][1] = mT1.y * invNm + mT0.y * mT0.z; ownCMEb[1][0] = ownCMEb[0][1];
        ownCMEb[0][2] = mT1.z * invNm + mT0.y * mT0.w; ownCMEb[2][0] = ownCMEb[0][2];
        ownCMEb[1][2] = mT2.x * invNm + mT0.z * mT0.w; ownCMEb[2][1] = ownCMEb[1][2];
        hasOwnCMEb = true;
        ownNmEbPoolRef = mT0.x;
        float curMVm = max(0.0, mT2.z);
        float gTermM = retG * TD_GAIN_MID * u_psd_mid;
        float gTermHM = retG * TD_GAIN_FINE * u_psd_fine;
        float ebStepScM = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(priorT.z) && priorT.z > 0.0)
            ? clamp(priorT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float effBlurNoiseM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
        float qMarginM = effBlurNoiseM * TD_GAIN_MID * ebStepScM * ebStepScM;
        float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
        float curCleanHM = max(0.0, hVar - gTermHM);
        float qMarginHM = effBlurNoiseM * TD_GAIN_FINE * ebStepScM * ebStepScM;
        if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv0Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM0 = td_band_warp_gain(1, mv0Eb), wgH0 = td_band_warp_gain(2, mv0Eb);
            bool hAtt0 = (max(0.0, refE_H.x - gTermHM) < wgH0 * curCleanHM) ||
                         (asymEbPrep && (((refE_H.x - wgH0 * hVar) - ownDhEb.x) <= qMarginHM));
            hAttEbM0 = hAtt0;
            refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(curMVm, refE_M.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
        }
        if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv1Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM1 = td_band_warp_gain(1, mv1Eb), wgH1 = td_band_warp_gain(2, mv1Eb);
            bool hAtt1 = (max(0.0, refE_H.y - gTermHM) < wgH1 * curCleanHM) ||
                         (asymEbPrep && (((refE_H.y - wgH1 * hVar) - ownDhEb.y) <= qMarginHM));
            hAttEbM1 = hAtt1;
            refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(curMVm, refE_M.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
        }
        if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv2Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM2 = td_band_warp_gain(1, mv2Eb), wgH2 = td_band_warp_gain(2, mv2Eb);
            bool hAtt2 = (max(0.0, refE_H.z - gTermHM) < wgH2 * curCleanHM) ||
                         (asymEbPrep && (((refE_H.z - wgH2 * hVar) - ownDhEb.z) <= qMarginHM));
            hAttEbM2 = hAtt2;
            refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(curMVm, refE_M.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
        }
    }
}
)GLSL";

	static const char* const kPass2EbPriorPrepPart1b = R"GLSL(
for (int bOrd = 0; bOrd < 3; ++bOrd)
{
    int b = (bOrd == 0) ? 1 : ((bOrd == 1) ? 2 : 0);
    vec4 outRec = vec4(0.0);
    vec4 outRecPerRef[4];
    outRecPerRef[0] = vec4(0.0);
    outRecPerRef[1] = vec4(0.0);
    outRecPerRef[2] = vec4(0.0);
    outRecPerRef[3] = vec4(0.0);
    if (rtLmOnly && b == 2)
    {
        if (asymEbPrep)
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 0 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 1 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 3 * TD_CH + cell.y), vec4(0.0));
        }
        else
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, cell.y), outRec);
        }
        continue;
    }
)GLSL";

	static const char* const kPass2EbPriorPrepPart1Tail = R"GLSL(
#if TD_NEED_REGION_AUX
    if (u_has_region_priors > 0.5)
    {
        vec4 cExtPEb = texelFetch(region_priors_in, cell, 0);
        if (td_is_bad(cExtPEb.x) || td_is_bad(cExtPEb.y))
            cellNonFin = true;
    }
    int centerMask = (b == 0) ? regEffMaskL : ((b == 1) ? regEffMaskMH : regEffMaskH);
    int centerEbMask = (b == 0) ? regEbMaskL : ((b == 1) ? regEbMaskMH : regEbMaskH);
    bool focusSkipEb = (centerMask == 0);
#else
    bool focusSkipEb = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                       (b == 2 && u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
#endif
    if (!cellNonFin && !isFace && !focusSkipEb)
    {
#if !TD_NEED_REGION_AUX
        int centerMask = 0;
        for (int kk = 0; kk < K; ++kk)
        {
            if (kk == ancIdx && cellAncBarred) continue;
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
#endif
        if (centerMask != 0)
        {
            int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
            float nPool = 0.0;
            vec3 muPool = vec3(0.0);
            float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
            float poolCurESum = 0.0;
            vec3 poolRefESum = vec3(0.0);
            float poolECnt = 0.0;
            float poolGrainSum = 0.0;
            float poolGrainCnt = 0.0;
            bool hasOwnEb = false;
            vec3 ownDiagEb = vec3(0.0);
            float ownNEb = 0.0;
            float centerTraceEb = 0.0;
            vec4 cT0Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), 0);
            if (cT0Eb.x > 0.5)
            {
                vec4 cT1Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
                vec4 cT2Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                float invC0Eb = 1.0 / cT0Eb.x;
                ownDiagEb = vec3(
                    max(0.0, cT1Eb.x * invC0Eb + cT0Eb.y * cT0Eb.y),
                    max(0.0, cT1Eb.w * invC0Eb + cT0Eb.z * cT0Eb.z),
                    max(0.0, cT2Eb.y * invC0Eb + cT0Eb.w * cT0Eb.w));
                ownNEb = cT0Eb.x;
                hasOwnEb = true;
                if ((centerMask & 1) != 0) centerTraceEb += ownDiagEb.x;
                if ((centerMask & 2) != 0) centerTraceEb += ownDiagEb.y;
                if ((centerMask & 4) != 0) centerTraceEb += ownDiagEb.z;
            }
            float centerGateScaleEb = max(centerTraceEb, TD_BASE_QUANT_VAR * td_band_gain(b));
            for (int dy = -2; dy <= 2; ++dy)
            {
                if (abs(dy) > bandPoolR) continue;
                int ncy = cell.y + dy;
                if (ncy < 0 || ncy >= TD_CH) continue;
                for (int dx = -2; dx <= 2; ++dx)
                {
                    if (abs(dx) > bandPoolR) continue;
                    int ncx = cell.x + dx;
                    if (ncx < 0 || ncx >= TD_CW) continue;
#if TD_NEED_REGION_AUX
                    if (u_has_region_priors > 0.5)
                    {
                        vec4 nExtPEb = texelFetch(region_priors_in, ivec2(ncx, ncy), 0);
                        if (td_is_bad(nExtPEb.x) || td_is_bad(nExtPEb.y)) continue;
                    }
#endif
                    vec4 t0 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                    float nc = t0.x;
                    if (nc <= 0.5) continue;
                    vec4 t2full = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                    int nbrMask = (b == 0)
                        ? int(round(texelFetch(cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                        : int(round(t2full.w));
                    if ((nbrMask & centerMask) != centerMask) continue;
                    vec3 muc = t0.yzw;
                    vec4 t1 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                    vec2 t2 = t2full.xy;
                    if (b != 1 && (dx != 0 || dy != 0) && hasOwnEb)
                    {
                        float invNcEb = 1.0 / nc;
                        float nTrEb = 0.0;
                        if ((centerMask & 1) != 0) nTrEb += max(0.0, t1.x * invNcEb + muc.x * muc.x);
                        if ((centerMask & 2) != 0) nTrEb += max(0.0, t1.w * invNcEb + muc.y * muc.y);
                        if ((centerMask & 4) != 0) nTrEb += max(0.0, t2.y * invNcEb + muc.z * muc.z);
                        if (nTrEb > 9.0 * centerGateScaleEb) continue;
                    }
                    {
                        vec4 nPriorEb = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
                        float nRawRetG = (td_is_bad(nPriorEb.x) || nPriorEb.x < 0.0) ? 0.0 : nPriorEb.x;
                        float nOwnGL = 0.0;
                        if (u_has_clean_split > 0.5)
                        {
                            float nFiY = texelFetch(cell_focus, ivec2(ncx, ncy), 0).y;
                            if (!td_is_bad(nFiY) && nFiY > 0.0) nOwnGL = nFiY;
                        }
                        float nGG = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, nOwnGL + nRawRetG);
                        float nBandG = (b == 0)
                            ? td_eff_low_band_base_grain_var(nRawRetG, nOwnGL, TD_GAIN_LOW, nGG, u_has_clean_split > 0.5)
                            : (nRawRetG * nGG);
                        poolGrainSum += nc * nBandG;
                        poolGrainCnt += nc;
                    }
                    if (b >= 1)
                    {
                        vec4 nRefEEb = texelFetch(cell_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, TD_CH + ncy), 0);
                        poolCurESum += nc * nRefEEb.w;
                        poolRefESum += nc * nRefEEb.xyz;
                        poolECnt += nc;
                    }
                    if (nPool <= 0.5)
                    {
                        nPool = nc; muPool = muc;
                        s00 = t1.x; s01 = t1.y; s02 = t1.z; s11 = t1.w; s12 = t2.x; s22 = t2.y;
                    }
                    else
                    {
                        float nNew = nPool + nc;
                        vec3 d = muc - muPool;
                        float w = (nPool * nc) / nNew;
                        muPool += d * (nc / nNew);
                        s00 += t1.x + d.x * d.x * w;
                        s01 += t1.y + d.x * d.y * w;
                        s02 += t1.z + d.x * d.z * w;
                        s11 += t1.w + d.y * d.y * w;
                        s12 += t2.x + d.y * d.z * w;
                        s22 += t2.y + d.z * d.z * w;
                        nPool = nNew;
                    }
                }
            }
            if (lowMotionForMerge && nPool > 0.5)
            {
                for (int dy = -2; dy <= 2; ++dy)
                {
                    if (abs(dy) > bandPoolR) continue;
                    int ncy = cell.y + dy;
                    if (ncy < 0 || ncy >= TD_CH) continue;
                    for (int dx = -2; dx <= 2; ++dx)
                    {
                        if (abs(dx) > bandPoolR) continue;
                        int ncx = cell.x + dx;
                        if (ncx < 0 || ncx >= TD_CW) continue;
                        vec4 pt0 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                        float pnc = pt0.x;
                        if (pnc <= 0.5) continue;
                        vec4 pt2full = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                        int pNbrMask = (b == 0)
                            ? int(round(texelFetch(prev_cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                            : int(round(pt2full.w));
                        if ((pNbrMask & centerMask) != centerMask) continue;
                        vec3 pmuc = pt0.yzw;
                        vec4 pt1 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                        vec2 pt2 = pt2full.xy;
                        if (b != 1 && (dx != 0 || dy != 0) && hasOwnEb)
                        {
                            float invPncEb = 1.0 / pnc;
                            float pTrEb = 0.0;
                            if ((centerMask & 1) != 0) pTrEb += max(0.0, pt1.x * invPncEb + pmuc.x * pmuc.x);
                            if ((centerMask & 2) != 0) pTrEb += max(0.0, pt1.w * invPncEb + pmuc.y * pmuc.y);
                            if ((centerMask & 4) != 0) pTrEb += max(0.0, pt2.y * invPncEb + pmuc.z * pmuc.z);
                            if (pTrEb > 9.0 * centerGateScaleEb) continue;
                        }
                        {
                            // MED-2: Read previous same-role frame's saved (effLowGrain, effRetainedGrain) snapshot.
                            vec2 prevGEb = texelFetch(prev_cell_ref_energy, ivec2(2 * TD_CW + ncx, ncy), 0).xy;
                            float pBandG = (b == 0) ? prevGEb.x : prevGEb.y;
                            poolGrainSum += pnc * pBandG;
                            poolGrainCnt += pnc;
                        }
                        if (b >= 1)
                        {
                            vec4 pRefEEb = texelFetch(prev_cell_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, ncy), 0);
                            poolCurESum += pnc * pRefEEb.w;
                            poolRefESum += pnc * pRefEEb.xyz;
                            poolECnt += pnc;
                        }
                        float nNew = nPool + pnc;
                        vec3 d = pmuc - muPool;
                        float w = (nPool * pnc) / nNew;
                        muPool += d * (pnc / nNew);
                        s00 += pt1.x + d.x * d.x * w;
                        s01 += pt1.y + d.x * d.y * w;
                        s02 += pt1.z + d.x * d.z * w;
                        s11 += pt1.w + d.y * d.y * w;
                        s12 += pt2.x + d.y * d.z * w;
                        s22 += pt2.y + d.z * d.z * w;
                        nPool = nNew;
                    }
                }
            }
)GLSL";

	extern const char* const kPass2EbPriorPrepPart2 = R"GLSL(
            if (nPool > 0.5)
            {
                float invN = 1.0 / nPool;
                float C[3][3];
                C[0][0] = max(0.0, s00 * invN + muPool.x * muPool.x);
                C[0][1] = s01 * invN + muPool.x * muPool.y;
                C[0][2] = s02 * invN + muPool.x * muPool.z;
                C[1][0] = C[0][1];
                C[1][1] = max(0.0, s11 * invN + muPool.y * muPool.y);
                C[1][2] = s12 * invN + muPool.y * muPool.z;
                C[2][0] = C[0][2];
                C[2][1] = C[1][2];
                C[2][2] = max(0.0, s22 * invN + muPool.z * muPool.z);
                float bGain = td_band_gain(b);
                float psdScale = td_psd_scale(b);
                float poolCurE = (b >= 1 && poolECnt > 0.5) ? (poolCurESum / poolECnt) : ((b == 1) ? mVar : hVar);
                vec3 poolRefE = (b >= 1 && poolECnt > 0.5) ? (poolRefESum / poolECnt) : ((b == 1) ? refE_M.xyz : refE_H.xyz);
                bool bestBlurrier = true;
                float bestCkk = 1e30;
                for (int k = 0; k < K; ++k)
                {
                    if (td_is_exact_copy(k) || (centerMask & (1 << k)) == 0) continue;
                    int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                    if (partner < 0) continue;
                    if (td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain)) continue;
#if TD_NEED_REGION_AUX
                    if (((centerEbMask & (1 << k)) == 0) || ((centerEbMask & (1 << partner)) == 0)) continue;
#endif
                    float effRetGEb = (b == 0) ? retGLow : retG;
                    float gTerm = effRetGEb * bGain * psdScale;
                    float poolBandGVarEb = (poolGrainCnt > 0.5) ? (poolGrainSum / poolGrainCnt) : effRetGEb;
                    float poolGTermEb = poolBandGVarEb * bGain * psdScale;
                    int skEb = clamp(td_p2b_motion_slot(k), 0, 2);
                    vec2 mvKEb = texelFetch(motion_vec, ivec2(skEb * TD_CW + cell.x, cell.y), 0).xy;
                    float subBias = 0.0;
                    if (b >= 1 && u_enable_subpixel_h_debias > 0.5)
                    {
                        int sp = clamp(td_p2b_motion_slot(partner), 0, 2);
                        vec2 mvP = texelFetch(motion_vec, ivec2(sp * TD_CW + cell.x, cell.y), 0).xy;
                        subBias = td_subpixel_band_atten_bias(b, mvKEb, mvP, (b == 1) ? mVar : hVar, gTerm);
                    }
                    float cRawBase = C[k][partner] - poolGTermEb - subBias;
                    float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                    float cRaw = cRawBase;
                    float nEff = td_effective_samples_for_band(b, nPool);
                    float betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                    if (betaBiPred > 0.0 && hasOwnCMEb)
                    {
                        float rEmK = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                        float rEmP = (partner == 0) ? refE_M.x : ((partner == 1) ? refE_M.y : refE_M.z);
                        betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCMEb[k][k], ownCMEb[partner][partner], ownCMEb[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    }
                    float ebStepSc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(priorT.z) && priorT.z > 0.0)
                        ? clamp(priorT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
                    float effBlurNoiseEb = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
                    float qMarginEb = effBlurNoiseEb * bGain * ebStepSc * ebStepSc;
                    float cleanCurEEb = 0.0;
                    float cleanRefEEb = 0.0;
                    bool blurrierEb = (k == 0)
                        ? (refBlurrierM0 || (b >= 1 && refBlurrierPoolM0))
                        : ((k == 1) ? (refBlurrierM1 || (b >= 1 && refBlurrierPoolM1))
                                    : (refBlurrierM2 || (b >= 1 && refBlurrierPoolM2)));
                    if (b == 1)
                    {
                        float refBandE = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                        float ownCkkEb1 = hasOwnCMEb ? ownCMEb[k][k] : C[k][k];
                        cleanCurEEb = max(0.0, mVar - gTerm);
                        cleanRefEEb = td_coherent_ref_band_energy(mVar, refBandE, ownCkkEb1, gTerm);
                        if (!blurrierEb && hasOwnCMEb && asymEbPrep && nPool > ownNmEbPoolRef + 0.5)
                        {
                            bool hAttEbK = (k == 0) ? hAttEbM0 : ((k == 1) ? hAttEbM1 : hAttEbM2);
                            if (hAttEbK)
                            {
                                float wgMEbPool = td_band_warp_gain(1, mvKEb);
                                float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                                float nEffPoolEb = td_effective_samples_for_band(1, nPool);
                                blurrierEb = td_ref_spatially_blurrier(poolCurE, poolRefEK, C[k][k], gTerm, qMarginEb, nEffPoolEb, wgMEbPool);
                                if (blurrierEb)
                                {
                                    if (k == 0) refBlurrierPoolM0 = true;
                                    else if (k == 1) refBlurrierPoolM1 = true;
                                    else refBlurrierPoolM2 = true;
                                }
                            }
                        }
                        if (!hasOwnCMEb)
                        {
                            float wgMEb = td_band_warp_gain(1, mvKEb), wgHEb = td_band_warp_gain(2, mvKEb);
                            float refBandHEb = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                            float gTermHEb = retG * TD_GAIN_FINE * u_psd_fine;
                            float qMarginHEb = effBlurNoiseEb * TD_GAIN_FINE * ebStepSc * ebStepSc;
                            float ownDhEbK = (k == 0) ? ownDhEb.x : ((k == 1) ? ownDhEb.y : ownDhEb.z);
                            bool hAlsoAttenEb = (max(0.0, refBandHEb - gTermHEb) < wgHEb * max(0.0, hVar - gTermHEb)) ||
                                                (asymEbPrep && (((refBandHEb - wgHEb * hVar) - ownDhEbK) <= qMarginHEb));
                            float nEffOwnEb = td_effective_samples_for_band(1, nPool);
                            blurrierEb = hAlsoAttenEb && td_ref_spatially_blurrier(mVar, refBandE, C[k][k], gTerm, qMarginEb, nEffOwnEb, wgMEb);
                            if (blurrierEb)
                            {
                                if (k == 0) refBlurrierM0 = true;
                                else if (k == 1) refBlurrierM1 = true;
                                else refBlurrierM2 = true;
                            }
                        }
                    }
                    else if (b == 2)
                    {
                        float refBandE = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                        float ownCkkEb2 = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                        cleanCurEEb = max(0.0, hVar - gTerm);
                        cleanRefEEb = td_coherent_ref_band_energy(hVar, refBandE, ownCkkEb2, gTerm);
                        if (!blurrierEb && betaBiPred > 0.0)
                        {
                            float wgHEb = td_band_warp_gain(2, mvKEb);
                            float nEffOwnEb = td_effective_samples_for_band(2, hasOwnEb ? ownNEb : nPool);
                            blurrierEb = td_ref_spatially_blurrier(hVar, refBandE, ownCkkEb2, gTerm, qMarginEb, nEffOwnEb, wgHEb);
                        }
                    }
                    if (betaBiPred > 0.0)
                    {
                        float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], poolBandGVarEb, bGain, psdScale, subBias);
                        float vExKBi = 0.0;
                        if (b >= 1)
                        {
                            float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                            float poolRefEP = (partner == 0) ? poolRefE.x : ((partner == 1) ? poolRefE.y : poolRefE.z);
                            int spBi = clamp(td_p2b_motion_slot(partner), 0, 2);
                            vec2 mvPBi = texelFetch(motion_vec, ivec2(spBi * TD_CW + cell.x, cell.y), 0).xy;
                            float bwK = td_band_warp_gain(b, mvKEb);
                            float bwP = td_band_warp_gain(b, mvPBi);
                            float vExK = td_nonsharper_excess_ref_noise(poolCurE, poolRefEK, C[k][k], poolGTermEb, bwK, nEff, subBias);
                            float vExP = td_nonsharper_excess_ref_noise(poolCurE, poolRefEP, C[partner][partner], poolGTermEb, bwP, nEff, subBias);
                            vExKBi = vExK;
                            float denomA = C[k][k] + C[partner][partner] - 2.0 * C[k][partner];
                            float aStar = (denomA > TD_NUM_FLOOR) ? clamp((C[partner][partner] - C[k][partner]) / denomA, 0.0, 1.0) : 0.5;
                            float exTerm = aStar * aStar * vExK + (1.0 - aStar) * (1.0 - aStar) * vExP;
                            uPerpClean = max(0.0, uPerpClean - exTerm);
                        }
                        float cBiPred = uPerpClean;
                        float cSelfCap = max(0.0, C[k][k]);
                        if (b >= 1)
                        {
                            float curBandEBi = (b == 1) ? mVar : hVar;
                            float refBandEBi = (b == 1)
                                ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                                : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                            float ownCkkBi = (b == 1)
                                ? (hasOwnCMEb ? ownCMEb[k][k] : C[k][k])
                                : (hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k]);
                            float cohRefBiEb = td_coherent_ref_band_energy(curBandEBi, refBandEBi, ownCkkBi, gTerm + uPerpClean, gTerm);
                            if (cohRefBiEb >= cleanCurEEb)
                            {
                                float deltaE = max(0.0, (cohRefBiEb - cleanCurEEb) - vExKBi);
                                cBiPred = max(uPerpClean, deltaE);
                                cSelfCap = min(cSelfCap, uPerpClean + deltaE);
                            }
                            else if (blurrierEb)
                            {
                                cBiPred = 0.0;
                                cSelfCap = 0.0;
                            }
                            else
                            {
                                cSelfCap = min(cSelfCap, uPerpClean);
                            }
                        }
                        cBiPred = min(cBiPred, cSelfCap);
                        cRaw = mix(cRawBase, cBiPred, betaBiPred);
                        upperCap = mix(upperCap, cSelfCap, betaBiPred);
                    }
                    if (asymEbPrep && b >= 1 && !blurrierEb)
                    {
                        float curBandEEb = (b == 1) ? mVar : hVar;
                        float refBandEEb = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        float ownCkkAsym = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                        float nEffOwnAsym = td_effective_samples_for_band(b, hasOwnEb ? ownNEb : nPool);
                        float cAsymEb = td_asymmetric_parseval_deficit_c(curBandEEb, refBandEEb, ownCkkAsym, C[k][k], gTerm, qMarginEb, nEffOwnAsym);
                        if (cAsymEb > 0.0)
                        {
                            cRaw = max(cRaw, cAsymEb);
                            upperCap = max(upperCap, cAsymEb);
                        }
                    }
                    if (blurrierEb)
                    {
                        cRaw = 0.0;
                        upperCap = 0.0;
                    }
                    float cClip = clamp(cRaw, 0.0, upperCap);
                    float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                    if (!td_is_bad(cRaw) && !td_is_bad(seSq))
                    {
                        vec4 recK = vec4(cClip, cRaw, seSq, float(cellAc + 1));
                        if (asymEbPrep)
                        {
                            int rs = (k == int(round(u_anchor_ref_idx))) ? 3 : min(td_ref_role(k), 3);
                            outRecPerRef[rs] = recK;
                        }
                        else
                        {
                            bool better = !(outRec.w > 0.5);
                            if (!better)
                            {
                                if (blurrierEb != bestBlurrier)
                                    better = !blurrierEb;
                                else if (abs(seSq - outRec.z) <= 1e-6 * outRec.z)
                                    better = (C[k][k] < bestCkk * (1.0 - 3.45266983e-4)); // sqrt(FLT_EPSILON): FP32 variance tie floor
                                else
                                    better = (seSq < outRec.z);
                            }
                            if (better)
                            {
                                outRec = recK;
                                bestBlurrier = blurrierEb;
                                bestCkk = C[k][k];
                            }
                        }
                    }
                }
            }
        }
    }
    if (asymEbPrep)
    {
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 0 * TD_CH + cell.y), outRecPerRef[0]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 1 * TD_CH + cell.y), outRecPerRef[1]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), outRecPerRef[2]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 3 * TD_CH + cell.y), outRecPerRef[3]);
    }
    else
    {
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, cell.y), outRec);
    }
}
)GLSL";

	const std::string& CachedPass2EbPriorPrepBody()
	{
		static const std::string cached =
			std::string(kPass2EbPriorPrepPart1) + kPass2EbPriorPrepPart1b + kPass2EbPriorPrepPart1Tail + kPass2EbPriorPrepPart2;
		return cached;
	}

	std::string BuildPass2EbPriorPrepBody()
	{
		return CachedPass2EbPriorPrepBody();
	}

	// ---- PASS 2-EB (TD-U4 / OPT): Parallel (3 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + Centered tau^2 ----
	// Dispatch: 3 x 2 x 1 workgroups of 16x16 threads (b = gl_WorkGroupID.x, ac = gl_WorkGroupID.y).
	// Replaces 24-iteration Torben bisection (25 global scans, 250 barriers) with 2-4 pass 256-bin radix select (~6x fewer scans!).
	// Output: eb_prior_out (3 x 2 RGBA32F: (b, actClass) -> vec4(U_prior, tauSq, validFlag, cellCount)).
	extern const char* const kPass2EbPriorReduceHeader = R"GLSL(
#define TD_EB_TILES ((TD_CW * TD_CH + 255) / 256)
shared uint td_eb_hist[256];
shared float td_eb_r0[256];
shared float td_eb_r1[256];
shared float td_eb_r2[256];
shared float td_eb_r3[256];
shared float td_eb_r4[256];
shared uint td_eb_u0[256];
shared uint td_eb_u1[256];
shared uint td_eb_cfg[8];
shared float td_eb_mean_raw;
shared float td_eb_tau_out;
shared float td_eb_p1cnt;
shared float td_eb_sum_se;
shared float td_eb_pos_sum;
shared float td_eb_pos_cnt;
)GLSL";

	extern const char* const kPass2EbPriorReduce = R"GLSL(
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int slotX = int(gl_WorkGroupID.x);
int b = slotX % 3;
int refSlot = slotX / 3;
int ac = int(gl_WorkGroupID.y);
int targetTag = ac + 1;
int totalCells = TD_CW * TD_CH;

// Pass 0: count, sum(cRaw), sum(seSq) + top-byte (bits 31:24) histogram of non-negative IEEE-754 cClip.
td_eb_hist[tid] = 0u;
memoryBarrierShared();
barrier();

float locRaw = 0.0;
float locSe = 0.0;
float locCnt = 0.0;
float locPosSum = 0.0;
float locPosCnt = 0.0;
for (int tile = 0; tile < TD_EB_TILES; ++tile)
{
    int idx = tile * 256 + tid;
    if (idx < totalCells)
    {
        int cx = idx % TD_CW;
        int cy = idx / TD_CW;
        vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, refSlot * TD_CH + cy), 0);
        if (int(round(ev.w)) == targetTag)
        {
            locRaw += ev.y;
            locSe += ev.z;
            locCnt += 1.0;
            float cv = max(0.0, ev.x);
            if (cv > 0.0)
            {
                locPosSum += cv;
                locPosCnt += 1.0;
            }
            uint bits = (cv == 0.0) ? 0u : floatBitsToUint(cv);
            atomicAdd(td_eb_hist[(bits >> 24u) & 255u], 1u);
        }
    }
}
td_eb_r0[tid] = locRaw;
td_eb_r1[tid] = locSe;
td_eb_r2[tid] = locCnt;
td_eb_r3[tid] = locPosSum;
td_eb_r4[tid] = locPosCnt;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_eb_r0[ro + i];
        s1 += td_eb_r1[ro + i];
        s2 += td_eb_r2[ro + i];
        s3 += td_eb_r3[ro + i];
        s4 += td_eb_r4[ro + i];
    }
    td_eb_r0[ro] = s0;
    td_eb_r1[ro] = s1;
    td_eb_r2[ro] = s2;
    td_eb_r3[ro] = s3;
    td_eb_r4[ro] = s4;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float totRaw = 0.0, totSe = 0.0, totCnt = 0.0, totPosSum = 0.0, totPosCnt = 0.0;
    for (int r = 0; r < 16; ++r)
    {
        totRaw += td_eb_r0[r * 16];
        totSe += td_eb_r1[r * 16];
        totCnt += td_eb_r2[r * 16];
        totPosSum += td_eb_r3[r * 16];
        totPosCnt += td_eb_r4[r * 16];
    }
    int nInt = int(round(totCnt));
    td_eb_p1cnt = totCnt;
    td_eb_sum_se = totSe;
    td_eb_pos_sum = totPosSum;
    td_eb_pos_cnt = totPosCnt;
    td_eb_mean_raw = (totCnt > 0.5) ? (totRaw / totCnt) : 0.0;
    td_eb_tau_out = 0.0;
    td_eb_cfg[5] = uint(max(0, nInt));
    td_eb_cfg[6] = 0u;
    td_eb_cfg[7] = 0u;
    if (nInt >= 1)
    {
        // Wave-A noct120 zero-prior fix: exact 50th-percentile median ONLY (zero Q3/posMean positive-tail fabrication; 1:1 CPU).
        uint nU = uint(nInt);
        uint kLo = (nU - 1u) / 2u;
        uint kHi = nU / 2u;
        uint acc = 0u;
        uint bLo = 0u, bHi = 0u;
        uint rLo = 0u, rHi = 0u;
        bool fLo = false, fHi = false;
        for (uint i = 0u; i < 256u; ++i)
        {
            uint h = td_eb_hist[i];
            if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
            if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
            acc += h;
        }
        td_eb_cfg[0] = bLo << 24u;
        td_eb_cfg[1] = bHi << 24u;
        td_eb_cfg[2] = rLo;
        td_eb_cfg[3] = rHi;
        td_eb_cfg[4] = (bLo != bHi) ? 1u : 0u;
    }
    else
    {
        td_eb_cfg[0] = 0u; td_eb_cfg[1] = 0u; td_eb_cfg[2] = 0u; td_eb_cfg[3] = 0u;
        td_eb_cfg[4] = 2u;
    }
}
memoryBarrierShared();
barrier();

// Passes 1..3: bits [23:16], [15:8], [7:0] (Pass 1 also computes centered varRaw for tau^2).
float meanRaw = td_eb_mean_raw;
for (int pass = 1; pass <= 3; ++pass)
{
    uint state = td_eb_cfg[4];
    bool needScan = (pass == 1) || (state != 2u);
    if (state == 0u)
        td_eb_hist[tid] = 0u;
    memoryBarrierShared();
    barrier();

    uint shift = uint((3 - pass) * 8);
    uint prevMask = (pass == 1) ? 0xFF000000u : ((pass == 2) ? 0xFFFF0000u : 0xFFFFFF00u);
    uint prefLo = td_eb_cfg[0];
    uint prefHi = td_eb_cfg[1];
    float locM2 = 0.0;
    uint locMaxLo = 0u;
    uint locMinHi = 0xFFFFFFFFu;

    if (needScan)
    {
        for (int tile = 0; tile < TD_EB_TILES; ++tile)
        {
            int idx = tile * 256 + tid;
            if (idx < totalCells)
            {
                int cx = idx % TD_CW;
                int cy = idx / TD_CW;
                vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, refSlot * TD_CH + cy), 0);
                if (int(round(ev.w)) == targetTag)
                {
                    if (pass == 1)
                    {
                        float dr = ev.y - meanRaw;
                        locM2 += dr * dr;
                    }
                    if (state != 2u)
                    {
                        float cv = max(0.0, ev.x);
                        uint bits = (cv == 0.0) ? 0u : floatBitsToUint(cv);
                        uint pm = bits & prevMask;
                        if (state == 0u)
                        {
                            if (pm == prefLo)
                                atomicAdd(td_eb_hist[(bits >> shift) & 255u], 1u);
                        }
                        else
                        {
                            if (pm == prefLo) locMaxLo = max(locMaxLo, bits);
                            if (pm == prefHi) locMinHi = min(locMinHi, bits);
                        }
                    }
                }
            }
        }
    }
    td_eb_r0[tid] = locM2;
    td_eb_u0[tid] = locMaxLo;
    td_eb_u1[tid] = locMinHi;
    memoryBarrierShared();
    barrier();

    if (lx == 0 && (pass == 1 || state == 1u))
    {
        int ro = ly * 16;
        float sm = 0.0;
        uint mx = 0u;
        uint mn = 0xFFFFFFFFu;
        for (int i = 0; i < 16; ++i)
        {
            sm += td_eb_r0[ro + i];
            mx = max(mx, td_eb_u0[ro + i]);
            mn = min(mn, td_eb_u1[ro + i]);
        }
        td_eb_r0[ro] = sm;
        td_eb_u0[ro] = mx;
        td_eb_u1[ro] = mn;
    }
    memoryBarrierShared();
    barrier();

    if (tid == 0)
    {
        if (pass == 1 && td_eb_cfg[5] >= 2u)
        {
            float totM2 = 0.0;
            for (int r = 0; r < 16; ++r)
                totM2 += td_eb_r0[r * 16];
            float p1Cnt = td_eb_p1cnt;
            float varRaw = max(0.0, totM2 / (p1Cnt - 1.0));
            float meanSe = td_eb_sum_se / p1Cnt;
            td_eb_tau_out = max(0.0, varRaw - meanSe);
        }
        if (state == 1u)
        {
            uint gMax = 0u;
            uint gMin = 0xFFFFFFFFu;
            for (int r = 0; r < 16; ++r)
            {
                gMax = max(gMax, td_eb_u0[r * 16]);
                gMin = min(gMin, td_eb_u1[r * 16]);
            }
            td_eb_cfg[6] = gMax;
            td_eb_cfg[7] = gMin;
            td_eb_cfg[4] = 2u;
        }
        else if (state == 0u)
        {
            uint kLo = td_eb_cfg[2];
            uint kHi = td_eb_cfg[3];
            uint acc = 0u;
            uint bLo = 0u, bHi = 0u;
            uint rLo = 0u, rHi = 0u;
            bool fLo = false, fHi = false;
            for (uint i = 0u; i < 256u; ++i)
            {
                uint h = td_eb_hist[i];
                if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
                if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
                acc += h;
            }
            uint newLo = prefLo | (bLo << shift);
            uint newHi = prefLo | (bHi << shift);
            td_eb_cfg[0] = newLo;
            td_eb_cfg[1] = newHi;
            td_eb_cfg[2] = rLo;
            td_eb_cfg[3] = rHi;
            if (pass == 3)
            {
                td_eb_cfg[6] = newLo;
                td_eb_cfg[7] = newHi;
                td_eb_cfg[4] = 2u;
            }
            else if (bLo != bHi)
            {
                td_eb_cfg[4] = 1u;
            }
        }
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float p1Cnt = td_eb_p1cnt;
    float outU = (td_eb_cfg[5] >= 1u)
        ? (0.5 * (uintBitsToFloat(td_eb_cfg[6]) + uintBitsToFloat(td_eb_cfg[7])))
        : 0.0;
    imageStore(eb_prior_out, ivec2(slotX, ac), vec4(max(0.0, outU), td_eb_tau_out, (p1Cnt > 0.5) ? 1.0 : 0.0, p1Cnt));
}
)GLSL";

	// Tiny cell-stats snapshot copy for optional default-OFF 2-frame same-role stats-only pooling (TD-U4 / D4(b)).
	extern const char* const kPass2CopyCellStats = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 3 * TD_CW || p.y >= 3 * TD_CH)
    return;
imageStore(dst_stats, p, texelFetch(src_stats, p, 0));
)GLSL";

	// Tiny 3*cw x ch cell-weights copy so Plan 6.6 chroma reuse_luma reads a lifetime-safe persistent texture (CHR-HIGH-3).
	extern const char* const kPass2CopyCellWeights = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 3 * TD_CW || p.y >= TD_CH)
    return;
imageStore(dst_weights, p, texelFetch(src_weights, p, 0));
)GLSL";

	// Tiny full-res R32F plane copy for single-resample anchored carry peak snapshots (UPG-BLKR-3).
	extern const char* const kPassCopyPlaneR32 = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_W || p.y >= TD_H)
    return;
imageStore(dst_plane, p, vec4(td_in_code(texelFetch(src_plane, p, 0).x), 0.0, 0.0, 0.0));
)GLSL";

	// Pass 3C: Initialize per-cell DPB bank precision map (cw x ch R32F: 1 / max(baseQuantVar, cellTotalU)).
	extern const char* const kPassDpbInitPrecision = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
float u0 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_weights, ivec2(TD_CW + cell.x, cell.y), 0).w) : 0.0;
float u1 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cell.x, cell.y), 0).w) : 0.0;
float u2 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), 0).w) : 0.0;
float totU = max(TD_BASE_QUANT_VAR, u0 + u1 + u2);
float pNew = (totU > TD_NUM_FLOOR) ? (1.0 / totU) : 1.0;
imageStore(anchor_prec_out, cell, vec4(pNew, 0.0, 0.0, 0.0));
)GLSL";

	// Pass 3C: Progressive multi-keyframe precision-weighted (1/sigma^2) grain-free Kalman bank update.
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16 (<= 10 SRVs, 2 UAVs, 0 LDS).
	// Reads warped previous bank from ref_bands[ancIdx] (exact L+M+H partition of unity -> ZERO extra warp & ZERO aliasing!)
	// and cur_clean (dstOutClean, strictly grain-free!), writing updated anchor_clean_out + anchor_prec_out.
	extern const char* const kPassDpbKalmanUpdate = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_W || p.y >= TD_H)
    return;
int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
ivec2 cell = ivec2(cx, cy);
int ancIdx = int(round(u_anchor_ref_idx));
float curVal = texelFetch(cur_clean, p, 0).x;

float u0 = max(0.0, texelFetch(cell_weights, ivec2(TD_CW + cx, cy), 0).w);
float u1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0).w);
float u2 = max(0.0, texelFetch(cell_diag_c, ivec2(2 * TD_CW + cx, cy), 0).w);
float totU = max(TD_BASE_QUANT_VAR, u0 + u1 + u2);
float pNew = (totU > TD_NUM_FLOOR) ? (1.0 / totU) : 1.0;
float pOld = max(0.0, texelFetch(anchor_prec_in, cell, 0).x);

vec2 driftInfo = texelFetch(cell_drift, cell, 0).xy;
vec4 df = texelFetch(cell_diag_flags, cell, 0);
float mGateL = texelFetch(motion_gate, ivec2(ancIdx * TD_CW + cx, cy), 0).x;
bool barred = (driftInfo.y > 0.5) || (driftInfo.x > TD_ANCHOR_DRIFT_BAR_PX);
bool voterVetoed = ((int(round(df.w)) & 2) != 0);
bool focusVeto = (df.x > 0.5);
bool nonFiniteVeto = (df.y > 0.5) || td_is_bad(curVal);
bool agreed = !barred && !voterVetoed && !focusVeto && !nonFiniteVeto && (mGateL > 0.5) && (pOld > 0.0);

float outVal = td_is_bad(curVal) ? 0.0 : curVal;
float outPrec = nonFiniteVeto ? 0.0 : pNew;
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
bool inActive = (p.x >= ax0 && p.x < ax1 && p.y >= ay0 && p.y < ay1);

if (agreed && inActive)
{
    uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
    if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
    {
        ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
#if defined(TD_KALMAN_DIRECT_WARP) && TD_KALMAN_DIRECT_WARP
        float ancVal = td_unpack_band_l(texelFetch(warped_anchor_clean, p, 0).x);
#elif TD_COMPACT_BANDS
        vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_anc, p, 0).xy);
        float ancVal = rMh.x + rMh.y;
#else
        vec4 rB = texelFetch(ref_bands_anc, p, 0);
        float ancVal = rB.x + rB.y + rB.z;
#endif
        if (!td_is_bad(ancVal))
        {
            float alpha = pNew / (pOld + pNew);
            outVal = (1.0 - alpha) * ancVal + alpha * curVal;
            outPrec = min(u_max_bank_prec, pOld + pNew);
        }
    }
}
imageStore(anchor_clean_out, p, vec4(outVal, 0.0, 0.0, 0.0));
if (p.x == cx * TD_CELL_PX && p.y == cy * TD_CELL_PX)
{
    imageStore(anchor_prec_out, cell, vec4(outPrec, agreed ? 1.0 : 0.0, 0.0, 0.0));
}
)GLSL";

	// ---- PASS 2-EB-HIST (Pillar-2 Speedup #2 + BLOCKER-2): 100% GPU-Resident 32-Slot Rolling-Median A2ePriorHistory ----
	// Dispatch: 1x1x1 workgroup of 6 threads (tid 0..5 -> b = tid % 3, ac = tid / 3).
	// Matches CPU A2ePriorHistory::ApplyCapAndRecord 1:1: role-isolated >=2 cap, post-cap history write,
	// monotonic (nowSec >= e.y && nowSec - e.y <= horizonSec) pruning, and frozen-history retention across long fades!
	extern const char* const kPass2EbHistoryUpdate = R"GLSL(
int tid = int(gl_LocalInvocationID.x);
int maxSlots = int(round(u_eb_hist_slots));
if (tid >= maxSlots)
    return;
int refSlot = tid / 6;
int sub = tid % 6;
int b = sub % 3;
int ac = sub / 3;
int row = tid;
int slotX = refSlot * 3 + b;
bool resetCut = (u_reset_cut > 0.5);
bool freezeHist = (u_freeze_hist > 0.5);
float nowSec = u_elapsed_sec;
float horizonSec = u_horizon_sec;
int curRole = int(round(u_frame_role));
int writeSlot = int(round(u_write_slot)) & 31;

vec4 raw0 = texelFetch(eb_prior_in, ivec2(slotX, 0), 0);
vec4 raw1 = texelFetch(eb_prior_in, ivec2(slotX, 1), 0);
vec4 rawSelf = (ac == 0) ? raw0 : raw1;
vec4 rawOther = (ac == 0) ? raw1 : raw0;
bool rawSelfValid = (rawSelf.z > 0.5) && !td_is_bad(rawSelf.x) && (rawSelf.x >= 0.0) && (rawSelf.w > 0.5);
bool rawOtherValid = (rawOther.z > 0.5) && !td_is_bad(rawOther.x) && (rawOther.x >= 0.0) && (rawOther.w > 0.5);
float candU = rawSelfValid ? rawSelf.x : (rawOtherValid ? rawOther.x : 0.0);
float candTau = (rawSelf.w >= 1.5 && !td_is_bad(rawSelf.y) && rawSelf.y > 0.0)
    ? rawSelf.y : ((rawOther.w >= 1.5 && !td_is_bad(rawOther.y) && rawOther.y > 0.0) ? rawOther.y : 0.0);
bool candValid = rawSelfValid || rawOtherValid;

uint curEpoch = uint(round(max(0.0, u_gop_epoch))) & 0xFFFFu;
vec4 ringEntries[32];
float capVals[32];
int nCap = 0;
float capEpochVals[32];
int nCapEpoch = 0;
float sameVals[32];
int nSame = 0;
float sameEpochVals[32];
int nSameEpoch = 0;
float anyVals[32];
int nAny = 0;
float anyEpochVals[32];
int nAnyEpoch = 0;
bool hasFrozen = false;
float bestFrozenT = -1e30;
float lastFrozenU = 0.0;
bool hasCurEpoch = false;
uint latestPopEpoch = curEpoch;

for (int i = 0; i < 32; ++i)
{
    vec4 e = resetCut ? vec4(0.0) : texelFetch(eb_hist_in, ivec2(i, row), 0);
    bool timeOk = freezeHist || ((nowSec >= e.y) && ((nowSec - e.y) <= horizonSec));
    bool ok = !resetCut && (e.w > 0.5) && !td_is_bad(e.x) && !td_is_bad(e.y) && timeOk;
    ringEntries[i] = ok ? e : vec4(0.0);
    if (ok)
    {
        uint packedZ = uint(round(max(0.0, e.z)));
        uint eEpoch = (packedZ >> 3u) & 0xFFFFu;
        if (eEpoch == curEpoch)
            hasCurEpoch = true;
        if (!hasFrozen || e.y >= bestFrozenT)
        {
            hasFrozen = true;
            bestFrozenT = e.y;
            lastFrozenU = e.x;
            latestPopEpoch = eEpoch;
        }
    }
}

uint targetHoldEpoch = (hasCurEpoch || !hasFrozen) ? curEpoch : latestPopEpoch;
for (int i = 0; i < 32; ++i)
{
    vec4 e = ringEntries[i];
    if (e.w > 0.5)
    {
        uint packedZ = uint(round(max(0.0, e.z)));
        int eRole = int(packedZ & 7u);
        uint eEpoch = (packedZ >> 3u) & 0xFFFFu;
        bool epochMatch = (eEpoch == curEpoch);
        bool holdEpochMatch = (eEpoch == targetHoldEpoch);
        anyVals[nAny] = e.x;
        nAny += 1;
        if (holdEpochMatch)
        {
            anyEpochVals[nAnyEpoch] = e.x;
            nAnyEpoch += 1;
        }
        if (curRole > 0 && eRole == curRole)
        {
            sameVals[nSame] = e.x;
            nSame += 1;
            if (holdEpochMatch)
            {
                sameEpochVals[nSameEpoch] = e.x;
                nSameEpoch += 1;
            }
        }
        if (curRole == 0 || eRole == 0 || eRole == curRole)
        {
            capVals[nCap] = e.x;
            nCap += 1;
            if (epochMatch)
            {
                capEpochVals[nCapEpoch] = e.x;
                nCapEpoch += 1;
            }
        }
    }
}

float outU = candU;
float outTau = candTau;
float outValid = candValid ? 1.0 : 0.0;

// HIGH-B: The loop above already cleared ringEntries[0..31] and zeroed nCap/nSame/nAny/hasFrozen when resetCut is true,
// so Frame 1 post-start/post-cut runs normally (nCap == 0 -> no stale cap) and records its valid outU into writeSlot!
if (freezeHist)
{
    if (!candValid && hasFrozen)
    {
        outU = lastFrozenU;
        outTau = 0.0;
        outValid = 1.0;
    }
    else if (candValid && hasFrozen && lastFrozenU > TD_NUM_FLOOR && outU > u_cap_factor * lastFrozenU)
    {
        outU = u_cap_factor * lastFrozenU;
    }
}
else if (!candValid)
{
    int holdSrc = (nSameEpoch > 0) ? 0 : ((nAnyEpoch > 0) ? 1 : ((nSame > 0) ? 2 : 3));
    int nHold = (holdSrc == 0) ? nSameEpoch : ((holdSrc == 1) ? nAnyEpoch : ((holdSrc == 2) ? nSame : nAny));
    if (nHold > 0)
    {
        float work[32];
        for (int i = 0; i < nHold; ++i)
            work[i] = (holdSrc == 0) ? sameEpochVals[i] : ((holdSrc == 1) ? anyEpochVals[i] : ((holdSrc == 2) ? sameVals[i] : anyVals[i]));
        for (int i = 1; i < nHold; ++i)
        {
            float key = work[i];
            int j = i - 1;
            while (j >= 0 && work[j] > key)
            {
                work[j + 1] = work[j];
                j -= 1;
            }
            work[j + 1] = key;
        }
        int mid = nHold / 2;
        outU = ((nHold & 1) != 0) ? work[mid] : (0.5 * (work[mid - 1] + work[mid]));
        outTau = 0.0;
        outValid = 1.0;
    }
}
else
{
    bool useEpochCap = (nCapEpoch > 0);
    int nCapEff = useEpochCap ? nCapEpoch : nCap;
    if (nCapEff >= 2)
    {
        float work[32];
        for (int i = 0; i < nCapEff; ++i)
            work[i] = useEpochCap ? capEpochVals[i] : capVals[i];
        int nCap = nCapEff;
        for (int i = 1; i < nCap; ++i)
        {
            float key = work[i];
            int j = i - 1;
            while (j >= 0 && work[j] > key)
            {
                work[j + 1] = work[j];
                j -= 1;
            }
            work[j + 1] = key;
        }
        int mid = nCap / 2;
        float medCap = ((nCap & 1) != 0) ? work[mid] : (0.5 * (work[mid - 1] + work[mid]));
        if (medCap > TD_NUM_FLOOR && outU > u_cap_factor * medCap)
            outU = u_cap_factor * medCap;
    }
    // Record POST-CAP outU (matches CPU A2ePriorHistory::ApplyCapAndRecord line 838!).
    ringEntries[writeSlot] = vec4(max(0.0, outU), nowSec, float((curEpoch << 3u) | (uint(curRole) & 7u)), 1.0);
}

for (int i = 0; i < 32; ++i)
    imageStore(eb_hist_out, ivec2(i, row), ringEntries[i]);

imageStore(eb_prior_out, ivec2(slotX, ac), vec4(max(0.0, outU), max(0.0, outTau), outValid, rawSelf.w));
)GLSL";


} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
