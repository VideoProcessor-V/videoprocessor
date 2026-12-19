// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Shaders — Pass 3A Blend/Bound, Pass 3B DCT POCS, Pass 4 Fused Guard/Apply, Pass 5 Summary, Chroma Apply, Quality Evidence.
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
	// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Pixel-Domain Bound ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Inputs: curBands, refBands[0..2], packed ref_flags (R16), cell_weights, cell_diag_c.
	// Output: delta_out (w x h RG32F: .x = delta, .y = 1.0 when pixel-domain bound engaged).
	extern const char* const kPass3BlendHeader = R"GLSL(
#ifndef TD_REF_K
#define TD_REF_K 3
#endif
#if TD_NEED_NBR_CLAMP
shared vec2 td_sh_mh[18][18];
#endif
#if TD_NEED_DERIVED_PX_EDGE
shared float td_p3_clean_y[18][18];
#endif
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
shared float td_p3_l[(1 + TD_REF_K) * 100];
#endif
#if TD_CELL_PX == 16
shared vec4 td_p3_cw[27];
shared vec4 td_p3_cd[27];
shared float td_p3_step_scale;
shared float td_p3_inv2s2[9];
shared float td_p3_bound[4];
#endif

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

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
float td_p3_sample_l_eval(int baseOff, int i00, int i10, int i01, int i11, vec2 f)
{
    float v00 = td_p3_l[baseOff + i00];
    float v10 = td_p3_l[baseOff + i10];
    float v01 = td_p3_l[baseOff + i01];
    float v11 = td_p3_l[baseOff + i11];
    float top = v00 + (v10 - v00) * f.x;
    float bot = v01 + (v11 - v01) * f.x;
    return top + (bot - top) * f.y;
}
#endif

float td_band_comp(vec4 v, int b)
{
    if (b == 0) return v.x;
    if (b == 1) return v.y;
    return v.z;
}

float td_band_gain(int b)
{
    if (b == 0) return TD_GAIN_LOW;
    if (b == 1) return TD_GAIN_MID;
    return TD_GAIN_FINE;
}

float td_a2_band_peak_sq(int b)
{
    return (b == 1) ? TD_A2_PEAK_MID_SQ : 1.0;
}

float td_vec_comp(vec4 v, int k)
{
    if (k == 0) return v.x;
    if (k == 1) return v.y;
    return v.z;
}

// SOTA #5: Grain-free 3x3 neighborhood 3-sigma C^1 soft clamp (matches CPU SoftClampToNeighborhood3Sigma 1:1).
float td_soft_clamp_nbr_3sigma(float refVal, float mu, float sig)
{
    if (td_is_bad(refVal) || td_is_bad(mu) || td_is_bad(sig))
        return td_is_bad(mu) ? 0.0 : mu;
    if (!(sig > TD_NUM_FLOOR))
        return mu;
    float gamma = sqrt(TD_HUBER_KNEE_SQ);
    float r0 = sqrt(8.0) * sig;
    float d = refVal - mu;
    float absD = abs(d);
    if (absD <= r0)
        return refVal;
    float shoulder = (gamma - sqrt(8.0)) * sig;
    float excess = absD - r0;
    float clampedMag = r0 + shoulder * (excess / (excess + shoulder));
    return mu + ((d >= 0.0) ? clampedMag : -clampedMag);
}

// Pass 3C Layer 3: Salvi TAA 3x3 min/max + 3-sigma variance envelope strictly inside quantization-cell slack qFloor.
// Exact 1:1 mirror of CPU ClampToSalvi3x3Envelope in TdV2BlendMath.h.
float td_dpb_salvi_3x3_clamp(float refVal, float minV, float maxV, float mu, float sig, float qFloor)
{
    if (td_is_bad(refVal) || td_is_bad(minV) || td_is_bad(maxV) || td_is_bad(mu) || td_is_bad(sig) || td_is_bad(qFloor))
        return td_is_bad(mu) ? 0.0 : mu;
    float q = max(0.0, qFloor);
    float gamma = sqrt(TD_HUBER_KNEE_SQ);
    float boxLo = minV - q;
    float boxHi = maxV + q;
    float varLo = mu - gamma * max(0.0, sig) - q;
    float varHi = mu + gamma * max(0.0, sig) + q;
    float lo = max(boxLo, varLo);
    float hi = min(boxHi, varHi);
    if (lo > hi) { lo = boxLo; hi = boxHi; }
    return clamp(refVal, lo, hi);
}

float td_p3_accum_ref(bool activeRef, float ownWk, float curV, float refV,
                      bool applyNbrClamp, bool applyDpbEnv, float nbrMean, float nbrSigma, float nbrMin, float nbrMax, float qFloor,
                      float c00, float c10, float c01, float c11, float q00v, float q10v, float q01v, float q11v,
                      float a00, float a10, float a01, float a11, bool enableHuber,
                      bool renormActive, float invActSum)
{
    if (!activeRef || ownWk <= 0.0)
        return 0.0;
#if TD_NEED_NBR_CLAMP
    float rv = applyDpbEnv
        ? td_dpb_salvi_3x3_clamp(refV, nbrMin, nbrMax, nbrMean, nbrSigma, qFloor)
        : (applyNbrClamp ? td_soft_clamp_nbr_3sigma(refV, nbrMean, nbrSigma) : refV);
#else
    float rv = refV;
#endif
    float diff = curV - rv;
    if (td_is_bad(diff))
        return 0.0;
    if (td_is_bad(c00) || td_is_bad(c10) || td_is_bad(c01) || td_is_bad(c11))
        return 0.0;
    float wEff = 0.0;
    if (enableHuber)
    {
        float diffSq = diff * diff;
        if (td_is_bad(diffSq))
            return 0.0;
#if TD_CELL_PX == 16
        float k00 = q00v, k10 = q10v, k01 = q01v, k11 = q11v;
        float kMin = min(min(k00, k10), min(k01, k11));
        if (kMin < 0.0)
            return 0.0;
#else
        if (td_is_bad(q00v) || td_is_bad(q10v) || td_is_bad(q01v) || td_is_bad(q11v))
            return 0.0;
        float k00 = TD_HUBER_KNEE_SQ * max(q00v, TD_NUM_FLOOR);
        float k10 = TD_HUBER_KNEE_SQ * max(q10v, TD_NUM_FLOOR);
        float k01 = TD_HUBER_KNEE_SQ * max(q01v, TD_NUM_FLOOR);
        float k11 = TD_HUBER_KNEE_SQ * max(q11v, TD_NUM_FLOOR);
        float kMin = min(min(k00, k10), min(k01, k11));
#endif
        if (diffSq > kMin)
        {
            float invDiffSq = 1.0 / diffSq;
            float p00 = (diffSq > k00) ? (k00 * invDiffSq) : 1.0;
            float p10 = (diffSq > k10) ? (k10 * invDiffSq) : 1.0;
            float p01 = (diffSq > k01) ? (k01 * invDiffSq) : 1.0;
            float p11 = (diffSq > k11) ? (k11 * invDiffSq) : 1.0;
            wEff = a00 * c00 * p00 + a10 * c10 * p10 + a01 * c01 * p01 + a11 * c11 * p11;
        }
        else
        {
            wEff = a00 * c00 + a10 * c10 + a01 * c01 + a11 * c11;
        }
#if TD_ACTIVE_CORNER_HUBER_RENORM
        if (renormActive)
            wEff *= invActSum;
#endif
    }
    else
    {
        wEff = a00 * c00 + a10 * c10 + a01 * c01 + a11 * c11;
    }
    return (wEff > 0.0) ? (-wEff * diff) : 0.0;
}

void td_store_delta(ivec2 p, float outX, float outY)
{
#if defined(TD_DELTA_PACKED_R32F) && TD_DELTA_PACKED_R32F
    uint fl = (outY > 1.5) ? 2u : ((outY > 0.5) ? 1u : 0u);
    imageStore(delta_out, p, vec4(td_pack_delta_r32f(outX, fl), 0.0, 0.0, 0.0));
#else
    imageStore(delta_out, p, vec4(outX, outY, 0.0, 0.0));
#endif
}
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	extern const char* const kPass3BlendAndBoundPart1 = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int K = int(round(u_k));
int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool enableNbrClamp = (u_enable_nbr_soft_clamp > 0.5);
bool enableRegionTailoring = (u_enable_region_tailoring > 0.5);

// Pass 3A Phase A zero-loss outside-active tile early-out BEFORE any LDS load or barrier!
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
        td_store_delta(p, 0.0, 0.0);
    return;
}
#endif

// Workgroup-uniform cooperative LDS loads BEFORE any early return (FXC cs_5_0 barrier safe!).
// M1/H3/OPT: Both td_sh_mh and td_p3_clean_y are compiled out when OFF (drops default-OFF LDS 6,356 B -> 2,468 B = 100% occupancy!).
#if TD_NEED_NBR_CLAMP || TD_NEED_DERIVED_PX_EDGE
{
    int xMin = ax0;
    int xMax = max(ax0, ax1 - 1);
    int yMin = ay0;
    int yMax = max(ay0, ay1 - 1);
    for (int idx = tid; idx < 324; idx += 256)
    {
        int ty = idx / 18;
        int tx = idx % 18;
        int gx = baseX - 1 + tx;
        int gy = baseY - 1 + ty;
        int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
        int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
#if TD_COMPACT_BANDS
        vec2 mhS = td_unpack_band_mh(texelFetch(cur_bands_mh, ivec2(sx, sy), 0).xy);
#if TD_NEED_NBR_CLAMP
        {
            float lS = td_sample_half_ld3(cur_bands_ld3, ivec2(sx, sy), halfActive).x;
            td_sh_mh[ty][tx] = vec2(mhS.x - lS, mhS.y);
        }
#endif
#if TD_NEED_DERIVED_PX_EDGE
        td_p3_clean_y[ty][tx] = mhS.x + mhS.y;
#endif
#else
        vec4 cbS = texelFetch(cur_bands, ivec2(sx, sy), 0);
#if TD_NEED_NBR_CLAMP
        td_sh_mh[ty][tx] = cbS.yz;
#endif
#if TD_NEED_DERIVED_PX_EDGE
        td_p3_clean_y[ty][tx] = cbS.x + cbS.y + cbS.z;
#endif
#endif
    }
}
#endif
#if TD_CELL_PX == 16
int wgCx = min(TD_CW - 1, wgX);
int wgCy = min(TD_CH - 1, wgY);
if (tid < 27)
{
    int bIdx = tid / 9;
    int q = tid % 9;
    int dx = (q % 3) - 1;
    int dy = (q / 3) - 1;
    int ncx = clamp(wgCx + dx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + dy, 0, TD_CH - 1);
    td_p3_cw[tid] = texelFetch(cell_weights, ivec2(bIdx * TD_CW + ncx, ncy), 0);
    vec4 cdRaw = texelFetch(cell_diag_c, ivec2(bIdx * TD_CW + ncx, ncy), 0);
    td_p3_cd[tid] = vec4(
        td_is_bad(cdRaw.x) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.x, TD_NUM_FLOOR)),
        td_is_bad(cdRaw.y) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.y, TD_NUM_FLOOR)),
        td_is_bad(cdRaw.z) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.z, TD_NUM_FLOOR)),
        cdRaw.w);
    if (tid < 9)
    {
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(wgCx, wgCy), 0).z : 1.0;
        float cSc = (td_is_bad(rawSc) || !(rawSc > 0.0)) ? 0.0 : clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
        if (tid == 0)
        {
            td_p3_step_scale = cSc;
            float u0 = max(0.0, texelFetch(cell_weights, ivec2(1 * TD_CW + wgCx, wgCy), 0).w);
            float u1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + wgCx, wgCy), 0).w);
            float u2 = max(0.0, texelFetch(cell_diag_c,  ivec2(2 * TD_CW + wgCx, wgCy), 0).w);
            float debL = max(0.0, texelFetch(cell_diag_c, ivec2(1 * TD_CW + wgCx, wgCy), 0).w);
            if (u_enable_region_deband > 0.5 && debL > 0.0 && u_pixel_bound_kappa > TD_NUM_FLOOR)
            {
                float dr = debL / u_pixel_bound_kappa;
                u0 = max(u0, dr * dr);
            }
            td_p3_bound[0] = u_pixel_bound_kappa * sqrt(u0);
            td_p3_bound[1] = u_pixel_bound_kappa * sqrt(u1);
            td_p3_bound[2] = u_pixel_bound_kappa * sqrt(u2);
            td_p3_bound[3] = u_pixel_bound_kappa * sqrt(u0 + u1 + u2);
        }
        float a2V = (u_a2_valid > 0.5) ? (u_a2_total_var * cSc * cSc) : 0.0;
        float effNf = sqrt(max(TD_BASE_QUANT_VAR, a2V));
        float sQ = max(cdRaw.w, effNf);
        td_p3_inv2s2[tid] = -0.5 / (sQ * sQ);
    }
}
#endif
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
ivec2 hLo = halfActive.xy;
ivec2 hHi = max(halfActive.xy, halfActive.zw - ivec2(1));
ivec2 hBase = ivec2(wgX * 8 - 1, wgY * 8 - 1);
bool ldsHalfOk = (hBase.x <= hHi.x && hBase.x + 9 >= hLo.x && hBase.y <= hHi.y && hBase.y + 9 >= hLo.y);
if (ldsHalfOk && tid < 100)
{
    int hy = tid / 10;
    int hx = tid % 10;
    ivec2 hq = clamp(ivec2(hBase.x + hx, hBase.y + hy), hLo, hHi);
    td_p3_l[tid] = td_unpack_band_l(texelFetch(cur_bands_ld3, hq, 0).x);
    if (K > 0) td_p3_l[100 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_0, hq, 0).x);
#if TD_REF_K > 1
    if (K > 1) td_p3_l[200 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_1, hq, 0).x);
#endif
#if TD_REF_K > 2
    if (K > 2) td_p3_l[300 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_2, hq, 0).x);
#endif
}
#endif
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    td_store_delta(p, 0.0, 0.0);
    return;
}

#if (TD_CELL_PX == 16) && defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    vec3 wMax = max(td_p3_cw[4].xyz, max(td_p3_cw[13].xyz, td_p3_cw[22].xyz));
    bool hasExtEdge = enableRegionTailoring && ((u_has_edge_map_plane > 0.5) || (u_has_edge_map_cells > 0.5));
    if (!hasExtEdge && !(wMax.x > 0.0) && !(wMax.y > 0.0) && !(wMax.z > 0.0))
    {
        td_store_delta(p, 0.0, 0.0);
        return;
    }
}
#endif

bool enableHuber = (u_enable_per_corner_huber > 0.5);
int bx0 = int(round(u_bx0));
int by0 = int(round(u_by0));
int bx1 = int(round(u_bx1));
int by1 = int(round(u_by1));

int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
#if TD_CELL_PX == 16
float cellStepScale = td_p3_step_scale;
#else
float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(cx, cy), 0).z : 1.0;
float cellStepScale = (td_is_bad(rawStepScale) || !(rawStepScale > 0.0)) ? 0.0 : clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
#endif
float cellStepScaleSq = cellStepScale * cellStepScale;

bool inFull8x8 = (u_xform_8x8 > 0.5) && (bx0 < bx1) && (by0 < by1) &&
                 (p.x >= bx0) && (p.x < bx1) && (p.y >= by0) && (p.y < by1);

float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

#if TD_CELL_PX == 16
int q00 = (y0 - wgCy + 1) * 3 + (x0 - wgCx + 1);
int q10 = (y0 - wgCy + 1) * 3 + (x1 - wgCx + 1);
int q01 = (y1 - wgCy + 1) * 3 + (x0 - wgCx + 1);
int q11 = (y1 - wgCy + 1) * 3 + (x1 - wgCx + 1);
vec4 ownW0 = td_p3_cw[4];
vec4 ownW1 = td_p3_cw[13];
vec4 ownW2 = td_p3_cw[22];
vec4 anyOwnW = max(ownW0, max(ownW1, ownW2));
#endif

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
int p3I00 = 0, p3I10 = 0, p3I01 = 0, p3I11 = 0;
vec2 p3F = vec2(0.0);
if (ldsHalfOk)
{
    vec2 hc = clamp((vec2(p) - vec2(0.5)) * 0.5, vec2(hLo), vec2(hHi));
    ivec2 hi0 = ivec2(floor(hc));
    ivec2 hi1 = min(hHi, hi0 + ivec2(1));
    int rx0 = clamp(hi0.x - hBase.x, 0, 9); int rx1 = clamp(hi1.x - hBase.x, 0, 9);
    int ry0 = clamp(hi0.y - hBase.y, 0, 9); int ry1 = clamp(hi1.y - hBase.y, 0, 9);
    p3F = hc - vec2(hi0);
    p3I00 = ry0 * 10 + rx0; p3I10 = ry0 * 10 + rx1;
    p3I01 = ry1 * 10 + rx0; p3I11 = ry1 * 10 + rx1;
}
float curL = ldsHalfOk ? td_p3_sample_l_eval(0, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(cur_bands_ld3, p, halfActive).x;
#if TD_NEED_NBR_CLAMP
vec2 curMh = td_sh_mh[ly + 1][lx + 1];
vec4 curB = vec4(curL, curMh.x, curMh.y, 0.0);
#else
vec2 curMh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
vec4 curB = vec4(curL, curMh.x - curL, curMh.y, 0.0);
#endif
#else
vec4 curB = td_fetch_cur_band(p, halfActive);
#endif

uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
bool refOk0 = (K > 0) && ((td_unpack_ref_flags(packedFl, 0) & 1) != 0);
bool refOk1 = (K > 1) && ((td_unpack_ref_flags(packedFl, 1) & 1) != 0);
bool refOk2 = (K > 2) && ((td_unpack_ref_flags(packedFl, 2) & 1) != 0);
vec4 refB0 = vec4(0.0), refB1 = vec4(0.0), refB2 = vec4(0.0);
#if TD_CELL_PX == 16
if (refOk0 && anyOwnW.x > 0.0)
#else
if (refOk0)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(100, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_0, p, halfActive).x;
    refB0 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB0 = td_fetch_ref_band(0, p, halfActive);
#endif
}
#if TD_REF_K > 1
#if TD_CELL_PX == 16
if (refOk1 && anyOwnW.y > 0.0)
#else
if (refOk1)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(200, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_1, p, halfActive).x;
    refB1 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB1 = td_fetch_ref_band(1, p, halfActive);
#endif
}
#endif
#if TD_REF_K > 2
#if TD_CELL_PX == 16
if (refOk2 && anyOwnW.z > 0.0)
#else
if (refOk2)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(300, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_2, p, halfActive).x;
    refB2 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB2 = td_fetch_ref_band(2, p, halfActive);
#endif
}
#endif

// Compute spatial (or Stage A4-1 edge-aware / SOTA #4 clean-luma-guided) 2x2 corner interpolation weights once per pixel.
float a00 = (1.0 - tx) * (1.0 - ty);
float a10 = tx * (1.0 - ty);
float a01 = (1.0 - tx) * ty;
float a11 = tx * ty;
)GLSL";

	extern const char* const kPass3BlendAndBoundPart2 = R"GLSL(
#if !defined(TD_P3_REGION_TAILORING) || TD_P3_REGION_TAILORING
if (enableRegionTailoring)
{
    float curCleanY = curB.x + curB.y + curB.z;
    float baseQVar = TD_BASE_QUANT_VAR;
    float a2PxVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq) : 0.0;
    float effNoiseFloor = sqrt(max(baseQVar, a2PxVar));
    float pxEdge = 0.0;
    bool derivePxEdge = false;
    if (u_has_edge_map_plane > 0.5)
    {
        float ev = texelFetch(edge_map, p, 0).x;
        if (td_is_bad(ev))
        {
            td_store_delta(p, 0.0, 2.0);
            return;
        }
        pxEdge = clamp(ev, 0.0, 1.0);
    }
    else if (u_has_edge_map_cells > 0.5)
    {
        float ev = texelFetch(region_priors, ivec2(cx, cy), 0).y;
        if (td_is_bad(ev))
        {
            td_store_delta(p, 0.0, 2.0);
            return;
        }
        if (ev >= 0.0)
            pxEdge = clamp(ev, 0.0, 1.0);
        else
            derivePxEdge = true;
    }
    else
    {
        derivePxEdge = true;
    }
#if TD_NEED_DERIVED_PX_EDGE
    if (derivePxEdge)
    {
        float gxY = 0.5 * (td_p3_clean_y[ly + 1][lx + 2] - td_p3_clean_y[ly + 1][lx]);
        float gyY = 0.5 * (td_p3_clean_y[ly + 2][lx + 1] - td_p3_clean_y[ly][lx + 1]);
        pxEdge = td_smoothstep_c1(effNoiseFloor, 3.0 * effNoiseFloor, length(vec2(gxY, gyY)));
    }
#endif
#if TD_CELL_PX == 16
    float mOwn = td_p3_cw[4].w;
    float sdOwn = td_p3_cd[4].w;
    float m00 = td_p3_cw[q00].w, m10 = td_p3_cw[q10].w, m01 = td_p3_cw[q01].w, m11 = td_p3_cw[q11].w;
    float sd00 = td_p3_cd[q00].w, sd10 = td_p3_cd[q10].w, sd01 = td_p3_cd[q01].w, sd11 = td_p3_cd[q11].w;
#else
    float mOwn = texelFetch(cell_weights, ivec2(cx, cy), 0).w;
    float sdOwn = texelFetch(cell_diag_c, ivec2(cx, cy), 0).w;
    float m00 = texelFetch(cell_weights, ivec2(x0, y0), 0).w;
    float m10 = texelFetch(cell_weights, ivec2(x1, y0), 0).w;
    float m01 = texelFetch(cell_weights, ivec2(x0, y1), 0).w;
    float m11 = texelFetch(cell_weights, ivec2(x1, y1), 0).w;
    float sd00 = texelFetch(cell_diag_c, ivec2(x0, y0), 0).w;
    float sd10 = texelFetch(cell_diag_c, ivec2(x1, y0), 0).w;
    float sd01 = texelFetch(cell_diag_c, ivec2(x0, y1), 0).w;
    float sd11 = texelFetch(cell_diag_c, ivec2(x1, y1), 0).w;
#endif
    float s00 = max(sd00, effNoiseFloor), s10 = max(sd10, effNoiseFloor), s01 = max(sd01, effNoiseFloor), s11 = max(sd11, effNoiseFloor);
    float dL00 = curCleanY - m00, dL10 = curCleanY - m10, dL01 = curCleanY - m01, dL11 = curCleanY - m11;
    bool own00 = (x0 == cx && y0 == cy);
    bool own10 = (x1 == cx && y0 == cy);
    bool own01 = (x0 == cx && y1 == cy);
    bool own11 = (x1 == cx && y1 == cy);
    float es00 = own00 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m00 - mOwn) / max(max(sdOwn, sd00), effNoiseFloor))));
    float es10 = own10 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m10 - mOwn) / max(max(sdOwn, sd10), effNoiseFloor))));
    float es01 = own01 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m01 - mOwn) / max(max(sdOwn, sd01), effNoiseFloor))));
    float es11 = own11 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m11 - mOwn) / max(max(sdOwn, sd11), effNoiseFloor))));
    float sw00 = a00 * exp(-(dL00 * dL00) / (2.0 * s00 * s00)) * es00;
    float sw10 = a10 * exp(-(dL10 * dL10) / (2.0 * s10 * s10)) * es10;
    float sw01 = a01 * exp(-(dL01 * dL01) / (2.0 * s01 * s01)) * es01;
    float sw11 = a11 * exp(-(dL11 * dL11) / (2.0 * s11 * s11)) * es11;
    float swSum = sw00 + sw10 + sw01 + sw11;
    if (swSum > TD_NUM_FLOOR)
    {
        float invSw = 1.0 / swSum;
        a00 = sw00 * invSw; a10 = sw10 * invSw; a01 = sw01 * invSw; a11 = sw11 * invSw;
    }
    else
    {
        a00 = own00 ? 1.0 : 0.0;
        a10 = (!own00 && own10) ? 1.0 : 0.0;
        a01 = (!own00 && !own10 && own01) ? 1.0 : 0.0;
        a11 = (!own00 && !own10 && !own01) ? 1.0 : 0.0;
    }
}
#endif
#if !defined(TD_P3_EDGE_AWARE) || TD_P3_EDGE_AWARE
if (!enableRegionTailoring && u_enable_edge_aware_upsample > 0.5)
{
    float curCleanY = curB.x + curB.y + curB.z;
#if TD_CELL_PX == 16
    float dL00 = curCleanY - td_p3_cw[q00].w;
    float dL10 = curCleanY - td_p3_cw[q10].w;
    float dL01 = curCleanY - td_p3_cw[q01].w;
    float dL11 = curCleanY - td_p3_cw[q11].w;
    float sw00 = a00 * exp((dL00 * dL00) * td_p3_inv2s2[q00]);
    float sw10 = a10 * exp((dL10 * dL10) * td_p3_inv2s2[q10]);
    float sw01 = a01 * exp((dL01 * dL01) * td_p3_inv2s2[q01]);
    float sw11 = a11 * exp((dL11 * dL11) * td_p3_inv2s2[q11]);
#else
    float baseQVar = TD_BASE_QUANT_VAR;
    float a2PxVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq) : 0.0;
    float effNoiseFloor = sqrt(max(baseQVar, a2PxVar));
    float m00 = texelFetch(cell_weights, ivec2(x0, y0), 0).w;
    float m10 = texelFetch(cell_weights, ivec2(x1, y0), 0).w;
    float m01 = texelFetch(cell_weights, ivec2(x0, y1), 0).w;
    float m11 = texelFetch(cell_weights, ivec2(x1, y1), 0).w;
    float s00 = max(texelFetch(cell_diag_c, ivec2(x0, y0), 0).w, effNoiseFloor);
    float s10 = max(texelFetch(cell_diag_c, ivec2(x1, y0), 0).w, effNoiseFloor);
    float s01 = max(texelFetch(cell_diag_c, ivec2(x0, y1), 0).w, effNoiseFloor);
    float s11 = max(texelFetch(cell_diag_c, ivec2(x1, y1), 0).w, effNoiseFloor);
    float dL00 = curCleanY - m00;
    float dL10 = curCleanY - m10;
    float dL01 = curCleanY - m01;
    float dL11 = curCleanY - m11;
    float sw00 = a00 * exp(-(dL00 * dL00) / (2.0 * s00 * s00));
    float sw10 = a10 * exp(-(dL10 * dL10) / (2.0 * s10 * s10));
    float sw01 = a01 * exp(-(dL01 * dL01) / (2.0 * s01 * s01));
    float sw11 = a11 * exp(-(dL11 * dL11) / (2.0 * s11 * s11));
#endif
    float swSum = sw00 + sw10 + sw01 + sw11;
    if (swSum > TD_NUM_FLOOR)
    {
        float invSw = 1.0 / swSum;
        a00 = sw00 * invSw;
        a10 = sw10 * invSw;
        a01 = sw01 * invSw;
        a11 = sw11 * invSw;
    }
}
#endif

// H5 + Speedup #5: Compute M and H 3x3 neighborhood stats ONLY when legacy SOTA #5 is ON OR carried ref has active M/H weight!
int p3AncIdx = int(round(u_anchor_ref_idx));
bool enableDpbEnvClamp = (u_enable_dpb_env_clamp > 0.5);
#if TD_CELL_PX == 16
float ancOwnM = (p3AncIdx == 0) ? td_p3_cw[13].x : ((p3AncIdx == 1) ? td_p3_cw[13].y : ((p3AncIdx == 2) ? td_p3_cw[13].z : 0.0));
float ancOwnH = (p3AncIdx == 0) ? td_p3_cw[22].x : ((p3AncIdx == 1) ? td_p3_cw[22].y : ((p3AncIdx == 2) ? td_p3_cw[22].z : 0.0));
#else
vec4 ancOwnW1 = (p3AncIdx >= 0) ? texelFetch(cell_weights, ivec2(1 * TD_CW + cx, cy), 0) : vec4(0.0);
vec4 ancOwnW2 = (p3AncIdx >= 0) ? texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0) : vec4(0.0);
float ancOwnM = (p3AncIdx == 0) ? ancOwnW1.x : ((p3AncIdx == 1) ? ancOwnW1.y : ((p3AncIdx == 2) ? ancOwnW1.z : 0.0));
float ancOwnH = (p3AncIdx == 0) ? ancOwnW2.x : ((p3AncIdx == 1) ? ancOwnW2.y : ((p3AncIdx == 2) ? ancOwnW2.z : 0.0));
#endif
bool ancActiveMH = enableDpbEnvClamp && (p3AncIdx >= 0) && ((ancOwnM > 0.0) || (ancOwnH > 0.0));
vec2 nbrMeanMH = curB.yz;
vec2 nbrSigMH = vec2(0.0);
vec2 nbrMinMH = curB.yz;
vec2 nbrMaxMH = curB.yz;
#if TD_NEED_NBR_CLAMP
if (enableNbrClamp || ancActiveMH)
{
    vec2 sumS = vec2(0.0);
    vec2 sumSq = vec2(0.0);
    nbrMinMH = curB.yz;
    nbrMaxMH = curB.yz;
    for (int dy = 0; dy <= 2; ++dy)
    {
        for (int dx = 0; dx <= 2; ++dx)
        {
            vec2 vS = td_sh_mh[ly + dy][lx + dx];
            nbrMinMH = min(nbrMinMH, vS);
            nbrMaxMH = max(nbrMaxMH, vS);
            vec2 s = vS - curB.yz;
            sumS += s;
            sumSq += s * s;
        }
    }
    vec2 meanS = sumS / 9.0;
    nbrMeanMH = curB.yz + meanS;
    nbrSigMH = sqrt(max(vec2(0.0), (sumSq / 9.0) - meanS * meanS));
}
#endif

#if TD_CELL_PX == 16
float cellU0 = max(0.0, td_p3_cw[13].w);
float cellU1 = max(0.0, td_p3_cw[22].w);
float cellU2 = max(0.0, td_p3_cd[22].w);
float cellDebandBoundL = max(0.0, td_p3_cd[13].w);
#else
float cellU0 = max(0.0, texelFetch(cell_weights, ivec2(1 * TD_CW + cx, cy), 0).w);
float cellU1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0).w);
float cellU2 = max(0.0, texelFetch(cell_diag_c,  ivec2(2 * TD_CW + cx, cy), 0).w);
float cellDebandBoundL = max(0.0, texelFetch(cell_diag_c, ivec2(1 * TD_CW + cx, cy), 0).w);
#endif
if (u_enable_region_deband > 0.5 && cellDebandBoundL > 0.0 && u_pixel_bound_kappa > TD_NUM_FLOOR)
{
    float debRatio = cellDebandBoundL / u_pixel_bound_kappa;
    cellU0 = max(cellU0, debRatio * debRatio);
}

float totalDelta = 0.0;
float boundedDelta = 0.0;
float sumBandVar = cellU0 + cellU1 + cellU2;
float boundEngaged = 0.0;

bool rtLmOnlyP3 = (u_realtime_lm_only > 0.5);
for (int b = 0; b < 3; ++b)
{
    if (rtLmOnlyP3 && b == 2)
        continue;
    float curV = (b == 0) ? curB.x : ((b == 1) ? curB.y : curB.z);
    float r0v  = (b == 0) ? refB0.x : ((b == 1) ? refB0.y : refB0.z);
    float r1v  = (b == 0) ? refB1.x : ((b == 1) ? refB1.y : refB1.z);
    float r2v  = (b == 0) ? refB2.x : ((b == 1) ? refB2.y : refB2.z);
    bool applyLegacyNbr = enableNbrClamp && (b >= 1);
    float ancOwnB = (b == 1) ? ancOwnM : ((b == 2) ? ancOwnH : 0.0);
    bool applyDpbEnv = enableDpbEnvClamp && (b >= 1) && (p3AncIdx >= 0) && (ancOwnB > 0.0);
    float nbrMean = (b == 1) ? nbrMeanMH.x : nbrMeanMH.y;
    float nbrSigma = (b == 1) ? nbrSigMH.x : nbrSigMH.y;
    float nbrMin = (b == 1) ? nbrMinMH.x : nbrMinMH.y;
    float nbrMax = (b == 1) ? nbrMaxMH.x : nbrMaxMH.y;
    float bandVar = (b == 0) ? cellU0 : ((b == 1) ? cellU1 : cellU2);
    float qFloorB = applyDpbEnv ? (u_pixel_bound_kappa * sqrt(max(TD_BASE_QUANT_VAR * td_band_gain(b), max(0.0, bandVar)))) : 0.0;
#if TD_CELL_PX == 16
    int bOff = b * 9;
    vec4 ownW = td_p3_cw[bOff + 4];
    vec4 w00 = td_p3_cw[bOff + q00];
    vec4 w10 = td_p3_cw[bOff + q10];
    vec4 w01 = td_p3_cw[bOff + q01];
    vec4 w11 = td_p3_cw[bOff + q11];
    vec4 d00 = td_p3_cd[bOff + q00];
    vec4 d10 = td_p3_cd[bOff + q10];
    vec4 d01 = td_p3_cd[bOff + q01];
    vec4 d11 = td_p3_cd[bOff + q11];
#else
    vec4 ownW = texelFetch(cell_weights, ivec2(b * TD_CW + cx, cy), 0);
    vec4 w00 = texelFetch(cell_weights, ivec2(b * TD_CW + x0, y0), 0);
    vec4 w10 = texelFetch(cell_weights, ivec2(b * TD_CW + x1, y0), 0);
    vec4 w01 = texelFetch(cell_weights, ivec2(b * TD_CW + x0, y1), 0);
    vec4 w11 = texelFetch(cell_weights, ivec2(b * TD_CW + x1, y1), 0);
    vec4 d00 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x0, y0), 0);
    vec4 d10 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x1, y0), 0);
    vec4 d01 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x0, y1), 0);
    vec4 d11 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x1, y1), 0);
#endif

    // Pass 5 (Lever 2) + Rank 0 hoist: Compute invActSum ONCE per band outside the k loop (0 SFU divs on >98% interior px!).
    bool renormActive = (TD_ACTIVE_CORNER_HUBER_RENORM != 0) && enableHuber && !enableRegionTailoring && !(u_enable_edge_aware_upsample > 0.5);
    float invActSum = 1.0;
#if TD_ACTIVE_CORNER_HUBER_RENORM
    if (renormActive)
    {
        float act00 = ((w00.x + w00.y + w00.z) > 0.0) ? 1.0 : 0.0;
        float act10 = ((w10.x + w10.y + w10.z) > 0.0) ? 1.0 : 0.0;
        float act01 = ((w01.x + w01.y + w01.z) > 0.0) ? 1.0 : 0.0;
        float act11 = ((w11.x + w11.y + w11.z) > 0.0) ? 1.0 : 0.0;
        if (act00 + act10 + act01 + act11 <= 3.5)
        {
            float actSum = a00 * act00 + a10 * act10 + a01 * act01 + a11 * act11;
            invActSum = (actSum > TD_NUM_FLOOR) ? (1.0 / actSum) : 0.0;
        }
    }
#endif

    // H5: Apply Layer-3 Salvi 3x3 envelope clamp STRICTLY to carried ref slot (k == p3AncIdx), NEVER local prevPeak/nextPeak!
    float bandDelta = 0.0;
    bandDelta += td_p3_accum_ref(refOk0, ownW.x, curV, r0v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 0), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.x, w10.x, w01.x, w11.x, d00.x, d10.x, d01.x, d11.x, a00, a10, a01, a11, enableHuber,
                                 renormActive, invActSum);
#if TD_REF_K > 1
    bandDelta += td_p3_accum_ref(refOk1, ownW.y, curV, r1v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 1), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.y, w10.y, w01.y, w11.y, d00.y, d10.y, d01.y, d11.y, a00, a10, a01, a11, enableHuber,
                                 renormActive, invActSum);
#endif
#if TD_REF_K > 2
    bandDelta += td_p3_accum_ref(refOk2, ownW.z, curV, r2v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 2), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.z, w10.z, w01.z, w11.z, d00.z, d10.z, d01.z, d11.z, a00, a10, a01, a11, enableHuber,
                                 renormActive, invActSum);
#endif

    float clampedBand = bandDelta;
    if (abs(bandDelta) > 0.0)
    {
#if TD_CELL_PX == 16
        float bound = td_p3_bound[b];
#else
        float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));
#endif
        clampedBand = clamp(bandDelta, -bound, bound);
        if (!inFull8x8)
        {
            boundEngaged = 1.0;
            bandDelta = clampedBand;
        }
    }
    totalDelta += bandDelta;
    boundedDelta += clampedBand;
}

// TD-U3 (H-1 / Owner D3): Joint cross-band limit |sum_j Delta_j(p)| <= kappa * sqrt(sum_j U_j(block)).
if (u_enable_joint_bound > 0.5)
{
#if TD_CELL_PX == 16
    float jointBound = td_p3_bound[3];
#else
    float jointBound = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar));
#endif
    if (abs(boundedDelta) > 0.0)
        boundedDelta = clamp(boundedDelta, -jointBound, jointBound);
    if (!inFull8x8 && abs(totalDelta) > 0.0)
    {
        boundEngaged = 1.0;
        totalDelta = clamp(totalDelta, -jointBound, jointBound);
    }
}

float outX = td_is_bad(totalDelta) ? 0.0 : totalDelta;
float outY = inFull8x8 ? (td_is_bad(boundedDelta) ? 0.0 : boundedDelta) : boundEngaged;
td_store_delta(p, outX, outY);
)GLSL";

	const std::string& CachedPass3BlendAndBoundBody()
	{
		static const std::string cached = std::string(kPass3BlendAndBoundPart1) + kPass3BlendAndBoundPart2;
		return cached;
	}

	std::string BuildPass3BlendAndBoundBody()
	{
		return CachedPass3BlendAndBoundBody();
	}

	// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (Speedup 7: Empty-Block Fetch Skip) ----
	// Dispatch: ceil(TD_W / 8) x ceil(TD_H / 8), group 8x8 (1 workgroup per codec-aligned 8x8 block).
	// Inputs: delta_in (w x h RG32F), cur_clean (w x h R32F), pred_clean (w x h R32F, bit-exact refs[0].clean).
	// Output: delta_out (w x h RG32F: .x = delta, .y = 1.0 when pixel-domain bound engaged).
	extern const char* const kPass3bDctHeader = R"GLSL(
shared float td_s_sent[64];
shared float td_s_blend[64];
shared float td_s_tmp[64];
shared float td_s_sent_dct[64];
shared uint td_s_nz[64];

float td_project_coeff(float sentCoeff, float blendCoeff, float stepDelta, bool strictMode)
{
    if (td_is_bad(sentCoeff) || td_is_bad(blendCoeff) || td_is_bad(stepDelta) || td_is_bad(u_deadzone_phi) ||
        stepDelta <= 0.0 || u_deadzone_phi < 0.0 || u_deadzone_phi >= 1.0)
        return td_is_bad(sentCoeff) ? 0.0 : sentCoeff;

    float theta = (1.0 - u_deadzone_phi) * stepDelta;
    float absSent = abs(sentCoeff);
    // Keep quantization level in float (avoids 32-bit int overflow on very small stepDelta).
    float level = 0.0;
    if (absSent >= theta)
    {
        float mag = floor(absSent / stepDelta + u_deadzone_phi);
        level = (sentCoeff >= 0.0) ? mag : -mag;
    }
    if (level == 0.0)
        return clamp(blendCoeff, -theta, theta);
    if (strictMode)
        return sentCoeff;

    float lo = 0.0;
    float hi = 0.0;
    if (level > 0.0)
    {
        lo = (level - u_deadzone_phi) * stepDelta;
        hi = (level + 1.0 - u_deadzone_phi) * stepDelta;
    }
    else
    {
        lo = (level - 1.0 + u_deadzone_phi) * stepDelta;
        hi = (level + u_deadzone_phi) * stepDelta;
    }
    return clamp(blendCoeff, lo, hi);
}
)GLSL";

	extern const char* const kPass3bDctPocs = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int bx = wg.x * 8;
int by = wg.y * 8;
ivec2 p = ivec2(bx + loc.x, by + loc.y);
int tid = loc.y * 8 + loc.x;

int bx0 = int(round(u_bx0));
int by0 = int(round(u_by0));
int bx1 = int(round(u_bx1));
int by1 = int(round(u_by1));
int pocsIters = int(round(u_pocs_iters));
bool strictMode = (u_residual_mode > 0.5);

bool blockInInterior = (bx0 < bx1) && (by0 < by1) &&
                       (bx >= bx0) && (bx + 8 <= bx1) &&
                       (by >= by0) && (by + 8 <= by1);

int pCx = min(TD_CW - 1, max(0, p.x) / TD_CELL_PX);
int pCy = min(TD_CH - 1, max(0, p.y) / TD_CELL_PX);
bool isFacePx = (p.x < TD_W && p.y < TD_H) && (texelFetch(cell_focus, ivec2(pCx, pCy), 0).w > 0.5);

if (!blockInInterior)
{
    if (p.x < TD_W && p.y < TD_H)
    {
        vec2 d = texelFetch(delta_in, p, 0).xy;
        if (td_is_bad(d.x))
            d = vec2(0.0, 2.0);
        else if (isFacePx)
            d = vec2(0.0);
        imageStore(delta_out, p, vec4(d, 0.0, 0.0));
    }
    return;
}

vec2 dIn = texelFetch(delta_in, p, 0).xy;
float rawDIn = dIn.x;
float boundedDIn = (isFacePx || td_is_bad(dIn.y)) ? 0.0 : dIn.y;
bool badDIn = td_is_bad(rawDIn);
float dVal = (isFacePx || badDIn) ? 0.0 : rawDIn;
td_s_nz[tid] = ((dVal != 0.0) ? 1u : 0u) | (badDIn ? 2u : 0u) | ((boundedDIn != 0.0) ? 4u : 0u);
memoryBarrierShared();
barrier();
for (int stride = 32; stride > 0; stride >>= 1)
{
    if (tid < stride)
        td_s_nz[tid] = td_s_nz[tid] | td_s_nz[tid + stride];
    memoryBarrierShared();
    barrier();
}

// Keep all barriers in workgroup-uniform flow control (FXC cs_5_0 X3663 safe: zero early returns after groupshared reads!).
// Barrier after reading td_s_nz[0] prevents WAR data race before threads overwrite td_s_nz[tid] with cpBits below!
uint nzFlags = td_s_nz[0];
memoryBarrierShared();
barrier();
bool blkBadIn = ((nzFlags & 2u) != 0u);
bool blkHasDelta = ((nzFlags & 1u) != 0u);
bool blkActive = (blkHasDelta || ((nzFlags & 4u) != 0u)) && !blkBadIn;

// Speedup 7 empty-block fetch skip: defer cur_clean & pred_clean fetches unless block has active non-zero delta.
bool hasExplicitPb = (u_has_explicit_pb > 0.5);
float rawC = 0.0;
float rawP = 0.0;
uint cpBits = 0u; // bit 0 (1u) = non-finite cur/pred, bit 1 (2u) = invalid ref0 validity when using stand-in P_B
if (blkActive)
{
    rawC = td_in_code(texelFetch(cur_clean, p, 0).x);
    rawP = texelFetch(pred_clean, p, 0).x;
    if (td_is_bad(rawC) || td_is_bad(rawP))
        cpBits |= 1u;
    if (!hasExplicitPb)
    {
        uint fl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
        if ((fl & 1u) == 0u)
            cpBits |= 2u;
    }
}
// MEDIUM-6 + M2: NEVER substitute 0.0 for non-finite pred_clean/cur_clean; skip POCS if stand-in ref0 pixel invalid.
td_s_nz[tid] = cpBits;
memoryBarrierShared();
barrier();
for (int stride = 32; stride > 0; stride >>= 1)
{
    if (tid < stride)
        td_s_nz[tid] = td_s_nz[tid] | td_s_nz[tid + stride];
    memoryBarrierShared();
    barrier();
}

uint cpFlags = td_s_nz[0];
#if defined(TD_POCS_HAS_STEP_SCALE) && TD_POCS_HAS_STEP_SCALE
int bCx = min(TD_CW - 1, max(0, bx) / TD_CELL_PX);
int bCy = min(TD_CH - 1, max(0, by) / TD_CELL_PX);
float rawBlockScale = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(bCx, bCy), 0).z : 1.0;
bool blkBadScale = td_is_bad(rawBlockScale) || !(rawBlockScale > 0.0);
float blockStepDelta = blkBadScale ? 0.0 : (u_step_delta * clamp(rawBlockScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX));
bool blkBad = blkBadIn || ((cpFlags & 1u) != 0u) || blkBadScale;
#else
float blockStepDelta = u_step_delta;
bool blkBad = blkBadIn || ((cpFlags & 1u) != 0u);
#endif
bool blkInvalidRef0 = ((cpFlags & 2u) != 0u);
bool runPocs = blkHasDelta && !blkBad && !blkInvalidRef0;
float cVal = runPocs ? rawC : 0.0;
float pVal = runPocs ? rawP : 0.0;
td_s_sent[tid] = runPocs ? (cVal - pVal) : 0.0;
td_s_blend[tid] = runPocs ? ((cVal + dVal) - pVal) : 0.0;
memoryBarrierShared();
barrier();

// Forward DCT-II of sent residual once (invariant across POCS iterations; barriers unconditional for cs_5_0).
{
    float rowSum = 0.0;
    if (runPocs)
    {
        for (int x = 0; x < 8; ++x)
            rowSum += td_s_sent[loc.y * 8 + x] * TD_DCT8_BASIS[loc.x * 8 + x];
    }
    td_s_tmp[tid] = rowSum;
    memoryBarrierShared();
    barrier();

    float colSum = 0.0;
    if (runPocs)
    {
        for (int y = 0; y < 8; ++y)
            colSum += td_s_tmp[y * 8 + loc.x] * TD_DCT8_BASIS[loc.y * 8 + y];
    }
    td_s_sent_dct[tid] = colSum;
    memoryBarrierShared();
    barrier();
}

for (int it = 0; it < pocsIters; ++it)
{
    float rowSum = 0.0;
    if (runPocs)
    {
        for (int x = 0; x < 8; ++x)
            rowSum += td_s_blend[loc.y * 8 + x] * TD_DCT8_BASIS[loc.x * 8 + x];
    }
    td_s_tmp[tid] = rowSum;
    memoryBarrierShared();
    barrier();

    float projCoeff = 0.0;
    if (runPocs)
    {
        float blendCoeff = 0.0;
        for (int y = 0; y < 8; ++y)
            blendCoeff += td_s_tmp[y * 8 + loc.x] * TD_DCT8_BASIS[loc.y * 8 + y];
        // Set 1: Quantization-cell coefficient projection (STRICT / CELL) with per-cell AQ/PQ step scale.
        projCoeff = td_project_coeff(td_s_sent_dct[tid], blendCoeff, blockStepDelta, strictMode);
    }
    td_s_blend[tid] = projCoeff;
    memoryBarrierShared();
    barrier();

    // Inverse DCT-II of projected residual (transpose of orthonormal basis).
    float invRow = 0.0;
    if (runPocs)
    {
        for (int u = 0; u < 8; ++u)
            invRow += td_s_blend[loc.y * 8 + u] * TD_DCT8_BASIS[u * 8 + loc.x];
    }
    td_s_tmp[tid] = invRow;
    memoryBarrierShared();
    barrier();

    if (runPocs)
    {
        float projRes = 0.0;
        for (int v = 0; v < 8; ++v)
            projRes += td_s_tmp[v * 8 + loc.x] * TD_DCT8_BASIS[v * 8 + loc.y];

        dVal = (pVal + projRes) - cVal;

        // Set 2: Pixel-domain valid code-range projection [0, u_peak_code].
        if (u_peak_code > 0.0 && dVal != 0.0)
        {
            float cl = clamp(cVal + dVal, 0.0, u_peak_code);
            dVal = cl - cVal;
        }
    }

    td_s_blend[tid] = runPocs ? ((cVal + dVal) - pVal) : 0.0;
    memoryBarrierShared();
    barrier();
}

if (blkBad || td_is_bad(dVal))
    imageStore(delta_out, p, vec4(0.0, 2.0, 0.0, 0.0));
else if (blkInvalidRef0)
{
    float bOut = isFacePx ? 0.0 : boundedDIn;
    imageStore(delta_out, p, vec4(bOut, (abs(bOut) > 0.0) ? 1.0 : 0.0, 0.0, 0.0));
}
else if (!runPocs || isFacePx)
    imageStore(delta_out, p, vec4(0.0));
else
    imageStore(delta_out, p, vec4(dVal, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4 (Speedup 4): Fused Recompose + Layer-4 TdGuardPort + Apply in ONE Dispatch! ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per cell).
	// Direct candOut fine-band blur (zero (cv + dv + og) - rv cancellation, exact twin of CPU outFullBands.H):
	//   ownGrain = recY - curClean;  newClean = curClean + delta;  candOut = newClean + ownGrain;
	//   inFullH = recY - G_fine(recY);  outFullH = candOut - G_fine(candOut);  ownGrainH = ownGrain - G_fine(ownGrain);
	//   addBack = cellAddBack * (inFullH - outFullH).
	// Uses 22x22 LDS halo (TD_RAD_FINE = 3, 12,088 B shmem — reuses halo buffers for tree reduction!).
	// Eliminates inOwnGrainTex_, candOutScratch, guardFineH/V textures and 4 dispatches completely!
	// Mode::Shadow skips imageStore(out_y, ...) completely (caller retains bit-exact receivedY).
	extern const char* const kPass4FusedApplyGuardHeader = R"GLSL(
shared float td_sh_d[((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE) > 512) ? ((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)) : 512];
shared float td_sh_dh[(16 + 2 * TD_RAD_FINE) * 17];
shared uint td_sh_gbits[256];
shared float td_sh_gout[3];
shared uint td_p4_any_nonzero_d;
#if !TD_SAME_CLEAN_REC
shared float td_sh_g[((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE) > 512) ? ((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)) : 512];
shared float td_sh_gh[(16 + 2 * TD_RAD_FINE) * 17];
#endif
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	extern const char* const kPass4FusedApplyGuardPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool shadowMode = (u_shadow_mode > 0.5);
bool deferSmoothGuard = (u_smooth_guard > 0.5);
// Workgroup-uniform Pass-1 face/non-rigid mask flag from cell_focus.w, Pass-4 full-bokeh Layer-4 skip bit 64,
// and PROD-9.1 non-finite cell isolation bits (32 | 128).
vec4 p4Focus = texelFetch(cell_focus, cell, 0);
int p4FocusBits = int(round(p4Focus.x));
bool cellIsFace = (p4Focus.w > 0.5);
bool cellNonFinGuard = ((p4FocusBits & (32 | 128)) != 0) || (texelFetch(cell_diag_flags, cell, 0).y > 0.5);
bool cellBokehSkipGuard = (u_skip_fine_in_bokeh > 0.5) && ((p4FocusBits & 64) != 0);

// Pass 3A Phase A + Speedup #4 (BLOCKER-C FXC cs_5_0 X3663 safe!):
// ONLY pure-uniform `cellOutside` (gl_WorkGroupID + cbuffer only, ZERO barriers!) returns early.
// Texel-dependent `cellFastSkip = cellIsFace || cellZeroWeight` skips the 22x22 halo load + H/V G_fine blur
// while keeping every GroupMemoryBarrierWithGroupSync() strictly unconditional!
bool cellFastSkip = false;
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    int cBaseX = cell.x * TD_CELL_PX;
    int cBaseY = cell.y * TD_CELL_PX;
    bool cellOutside = !validRect || (cBaseX + TD_CELL_PX <= ax0) || (cBaseX >= ax1) ||
                       (cBaseY + TD_CELL_PX <= ay0) || (cBaseY >= ay1);
    if (cellOutside)
    {
        int subT = (TD_CELL_PX + 15) / 16;
        for (int sy = 0; sy < subT; ++sy)
        {
            for (int sx = 0; sx < subT; ++sx)
            {
                int lcx = sx * 16 + lx;
                int lcy = sy * 16 + ly;
                ivec2 ep = ivec2(cBaseX + lcx, cBaseY + lcy);
                if (lcx < TD_CELL_PX && lcy < TD_CELL_PX && ep.x < TD_W && ep.y < TD_H)
                {
                    float rRaw = td_rec_code(texelFetch(rec_y, ep, 0).x);
#if TD_SAME_CLEAN_REC
                    float cRaw = rRaw;
#else
                    float cRaw = td_in_code(texelFetch(cur_clean, ep, 0).x);
#endif
                    float rV = td_is_bad(rRaw) ? 0.0 : rRaw;
                    float cV = td_is_bad(cRaw) ? 0.0 : cRaw;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                    imageStore(out_clean, ep, vec4(cV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                    imageStore(carry_clean, ep, vec4(cV, 0.0, 0.0, 0.0));
#endif
                    if (!shadowMode)
                    {
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
                        imageStore(out_y, ep, vec4(deferSmoothGuard ? 0.0 : td_out_code(rV), 0.0, 0.0, 0.0));
#else
                        imageStore(out_y, ep, vec4(deferSmoothGuard ? rV : td_out_code(rV), 0.0, 0.0, 0.0));
#endif
                    }
                }
            }
        }
        if (tid == 0)
        {
            imageStore(guard_cell, cell, vec4(0.0));
#if (defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F) || (defined(TD_SMOOTH_GUARD_WRITE_PROJ) && TD_SMOOTH_GUARD_WRITE_PROJ)
            if (deferSmoothGuard)
                imageStore(proj_scale_out, cell, vec4(0.0));
#endif
        }
        return;
    }
#if defined(TD_P4_HAS_TD_MAPS) && TD_P4_HAS_TD_MAPS
    bool cellZeroWeight = (texelFetch(td_maps_in, cell, 0).x < 0.5);
#else
    bool cellZeroWeight = false;
#endif
    cellFastSkip = cellIsFace || cellNonFinGuard || cellZeroWeight;
}
#endif

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int hN = tileDim * 16;
int subTiles = (TD_CELL_PX + 15) / 16;

float sumOgE = 0.0;
float sumOgFineE = 0.0;
float sumInFineE = 0.0;
float sumOutFineE = 0.0;
float sumInOutFineE = 0.0;
float sumInCovOwn = 0.0;
float sumOutCovOwn = 0.0;
float sumCovGd = 0.0;
float sumVarD = 0.0;
float sumCnt = 0.0;
uint pxBits = 0u; // bit 2 (4u) = non-finite input pixel closed; bit 3 (8u) = TransformUnknownBound engaged

// Cached per-pixel values for canonical TD_CELL_PX <= 16 (subTiles == 1, single iteration!).
float regRecY = 0.0;
float regCandOut = 0.0;
float regFineDiff = 0.0;
float regDelta = 0.0;
bool regInCellPx = false;
bool regInActive = false;
ivec2 regP = ivec2(0);

for (int subY = 0; subY < subTiles; ++subY)
{
    for (int subX = 0; subX < subTiles; ++subX)
    {
        int baseX = cell.x * TD_CELL_PX + subX * 16;
        int baseY = cell.y * TD_CELL_PX + subY * 16;
        ivec2 p = ivec2(baseX + lx, baseY + ly);

        // Step 1: Coalesced core load into registers + 228-pixel border halo load into LDS.
        // Algebraic linearity: inFullH = curH (from Pass 1 cur_bands) + (og - G_fine(og)), outFullH = inFullH + (effDv - G_fine(effDv)).
        // Eliminates td_sh_r / td_sh_rh (-3.5 KB LDS -> 100% Ampere occupancy) and cuts G_fine blurs 3->2 (!sameCleanRec) / 2->1 (sameCleanRec)!
        if (tid == 0)
            td_p4_any_nonzero_d = 0u;
        memoryBarrierShared();
        barrier();
        float myRawRv = 0.0;
        float myRawCv = 0.0;
        vec2 myRawDTex = vec2(0.0);
        bool locNz = false;
        if (!cellFastSkip)
        {
            // Core 16x16 pixel owned by thread (lx, ly): keep raw values in VGPRs, write effDv (& og) to LDS.
            {
                int sx = validRect ? clamp(p.x, xMin, xMax) : clamp(p.x, 0, TD_W - 1);
                int sy = validRect ? clamp(p.y, yMin, yMax) : clamp(p.y, 0, TD_H - 1);
                ivec2 sp = ivec2(sx, sy);
                myRawRv = td_rec_code(texelFetch(rec_y, sp, 0).x);
                myRawCv = sameCleanRec ? myRawRv : td_in_code(texelFetch(cur_clean, sp, 0).x);
                myRawDTex = TD_FETCH_DELTA(delta_tex, sp);
                bool badAny = td_is_bad(myRawRv) || td_is_bad(myRawCv) || td_is_bad(myRawDTex.x);
                float rv = td_is_bad(myRawRv) ? 0.0 : myRawRv;
                float cv = td_is_bad(myRawCv) ? 0.0 : myRawCv;
                float effDv = badAny ? 0.0 : myRawDTex.x;
                int cIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                td_sh_d[cIdx] = effDv;
                locNz = (abs(effDv) > 0.0);
#if !TD_SAME_CLEAN_REC
                td_sh_g[cIdx] = rv - cv;
#endif
            }

            // Border halo pixels (228 pixels for TD_RAD_FINE=3 -> at most 1 fetch per thread!).
            int rF = TD_RAD_FINE;
            int topN = rF * tileDim;
            int botN = 2 * topN;
            int sideN = 16 * rF;
            int haloN = botN + 2 * sideN;
            for (int idx = tid; idx < haloN; idx += 256)
            {
                int tx, ty;
                if (idx < topN)
                {
                    ty = idx / tileDim;
                    tx = idx - ty * tileDim;
                }
                else if (idx < botN)
                {
                    int q = idx - topN;
                    int ry = q / tileDim;
                    ty = rF + 16 + ry;
                    tx = q - ry * tileDim;
                }
                else if (idx < botN + sideN)
                {
                    int q = idx - botN;
                    int ry = q / rF;
                    ty = rF + ry;
                    tx = q - ry * rF;
                }
                else
                {
                    int q = idx - botN - sideN;
                    int ry = q / rF;
                    ty = rF + ry;
                    tx = rF + 16 + (q - ry * rF);
                }
                int gx = baseX - rF + tx;
                int gy = baseY - rF + ty;
                int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
                int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
                ivec2 sp = ivec2(sx, sy);
                float rawRv = td_rec_code(texelFetch(rec_y, sp, 0).x);
                float rawCv = sameCleanRec ? rawRv : td_in_code(texelFetch(cur_clean, sp, 0).x);
                float rawDv = TD_FETCH_DELTA(delta_tex, sp).x;
                bool badAny = td_is_bad(rawRv) || td_is_bad(rawCv) || td_is_bad(rawDv);
                float rv = td_is_bad(rawRv) ? 0.0 : rawRv;
                float cv = td_is_bad(rawCv) ? 0.0 : rawCv;
                float effDv = badAny ? 0.0 : rawDv;
                int sIdx = ty * tileDim + tx;
                td_sh_d[sIdx] = effDv;
                if (abs(effDv) > 0.0)
                    locNz = true;
#if !TD_SAME_CLEAN_REC
                td_sh_g[sIdx] = rv - cv;
#endif
            }
            if (locNz && td_p4_any_nonzero_d == 0u)
                atomicOr(td_p4_any_nonzero_d, 1u);
        }
        memoryBarrierShared();
        barrier();

        // Step 2: Symmetric separable horizontal G_fine across 22x16 strip in LDS (stride 17 -> zero bank conflicts!).
        // F4-Safe: When td_p4_any_nonzero_d == 0u (all core & halo effDv == 0), G_fine(effDv) == 0 algebraically -> skip delta blur!
        bool skipDeltaBlur = (td_p4_any_nonzero_d == 0u);
        if (!cellFastSkip)
        {
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                float w0 = TD_TAP_FINE[TD_RAD_FINE];
                float ad = skipDeltaBlur ? 0.0 : (w0 * td_sh_d[rowBase]);
#if !TD_SAME_CLEAN_REC
                float ag = w0 * td_sh_g[rowBase];
#endif
                for (int k = 1; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[TD_RAD_FINE + k];
                    if (!skipDeltaBlur)
                        ad += w * (td_sh_d[rowBase - k] + td_sh_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                    ag += w * (td_sh_g[rowBase - k] + td_sh_g[rowBase + k]);
#endif
                }
                int hOut = ty * 17 + tx;
                td_sh_dh[hOut] = ad;
#if !TD_SAME_CLEAN_REC
                td_sh_gh[hOut] = ag;
#endif
            }
        }
        memoryBarrierShared();
        barrier();

        float regGdFine = 0.0;
        float regGgFine = 0.0;
        float regGdTop = 0.0;
        float regGgTop = 0.0;
        if (!cellFastSkip)
        {
            int cyBase = ly + TD_RAD_FINE;
            int hCenter = cyBase * 17 + lx;
            float w0 = TD_TAP_FINE[TD_RAD_FINE];
            if (!skipDeltaBlur)
                regGdFine = w0 * td_sh_dh[hCenter];
#if !TD_SAME_CLEAN_REC
            regGgFine = w0 * td_sh_gh[hCenter];
#endif
            for (int k = 1; k <= TD_RAD_FINE; ++k)
            {
                float w = TD_TAP_FINE[TD_RAD_FINE + k];
                int hM = (cyBase - k) * 17 + lx;
                int hP = (cyBase + k) * 17 + lx;
                if (!skipDeltaBlur)
                    regGdFine += w * (td_sh_dh[hM] + td_sh_dh[hP]);
#if !TD_SAME_CLEAN_REC
                regGgFine += w * (td_sh_gh[hM] + td_sh_gh[hP]);
#endif
            }
        }
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
        barrier();
        if (!cellFastSkip)
        {
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                float wt0 = TD_TAP_TOP[TD_RAD_TOP];
                float adT = wt0 * td_sh_d[rowBase];
#if !TD_SAME_CLEAN_REC
                float agT = wt0 * td_sh_g[rowBase];
#endif
                for (int k = 1; k <= TD_RAD_TOP; ++k)
                {
                    float wt = TD_TAP_TOP[TD_RAD_TOP + k];
                    adT += wt * (td_sh_d[rowBase - k] + td_sh_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                    agT += wt * (td_sh_g[rowBase - k] + td_sh_g[rowBase + k]);
#endif
                }
                int hOutT = ty * 17 + tx;
                td_sh_dh[hOutT] = adT;
#if !TD_SAME_CLEAN_REC
                td_sh_gh[hOutT] = agT;
#endif
            }
        }
        memoryBarrierShared();
        barrier();
        if (!cellFastSkip)
        {
            int cyBase = ly + TD_RAD_FINE;
            int hCenter = cyBase * 17 + lx;
            float wt0 = TD_TAP_TOP[TD_RAD_TOP];
            regGdTop = wt0 * td_sh_dh[hCenter];
#if !TD_SAME_CLEAN_REC
            regGgTop = wt0 * td_sh_gh[hCenter];
#endif
            for (int k = 1; k <= TD_RAD_TOP; ++k)
            {
                float wt = TD_TAP_TOP[TD_RAD_TOP + k];
                int hM = (cyBase - k) * 17 + lx;
                int hP = (cyBase + k) * 17 + lx;
                regGdTop += wt * (td_sh_dh[hM] + td_sh_dh[hP]);
#if !TD_SAME_CLEAN_REC
                regGgTop += wt * (td_sh_gh[hM] + td_sh_gh[hP]);
#endif
            }
        }
#endif

        int localCellX = subX * 16 + lx;
        int localCellY = subY * 16 + ly;
        bool inCell = (localCellX < TD_CELL_PX) && (localCellY < TD_CELL_PX) && (p.x < TD_W) && (p.y < TD_H);
        bool inAct = inCell && validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);

)GLSL";

	extern const char* const kPass4FusedApplyGuardPart2 = R"GLSL(
        if (inCell && cellFastSkip)
        {
            float rawRec = td_rec_code(texelFetch(rec_y, p, 0).x);
#if TD_SAME_CLEAN_REC
            float rawClean = rawRec;
#else
            float rawClean = td_in_code(texelFetch(cur_clean, p, 0).x);
#endif
            bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
            float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
            float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
            if (inAct)
            {
                if (badRecOrClean)
                    pxBits |= 4u;
                float og = recV - cleanV;
                sumOgE += og * og;
                sumCnt += 1.0;
            }
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if TD_SAME_CLEAN_REC
            if (deferSmoothGuard && !shadowMode)
#else
            if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
            {
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
                imageStore(out_y, p, vec4(0.0));
#else
                imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
#endif
            }
            else if (subTiles == 1)
            {
                regRecY = recV;
                regCandOut = recV;
                regFineDiff = 0.0;
                regDelta = 0.0;
                regInCellPx = true;
                regInActive = false;
                regP = p;
            }
            else if (!shadowMode)
            {
                imageStore(out_y, p, vec4(td_out_code(recV), 0.0, 0.0, 0.0));
            }
        }
        else if (inCell)
        {
            float rawRec = inAct ? myRawRv : td_rec_code(texelFetch(rec_y, p, 0).x);
#if TD_SAME_CLEAN_REC
            float rawClean = rawRec;
#else
            float rawClean = inAct ? myRawCv : td_in_code(texelFetch(cur_clean, p, 0).x);
#endif
            bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
            if (badRecOrClean)
                pxBits |= 4u;
            float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
            float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
            if (!inAct || cellIsFace || cellNonFinGuard)
            {
                // Bars, Pass-1 face-masked, and PROD-9.1 non-finite cells: bit-exact copy (delta == 0).
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if TD_SAME_CLEAN_REC
                if (deferSmoothGuard && !shadowMode)
#else
                if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
                {
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
                    imageStore(out_y, p, vec4(0.0));
#else
                    imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
#endif
                }
                else if (subTiles == 1)
                {
                    regRecY = recV;
                    regCandOut = recV;
                    regFineDiff = 0.0;
                    regDelta = 0.0;
                    regInCellPx = true;
                    regInActive = false;
                    regP = p;
                }
                else if (!shadowMode)
                {
                    imageStore(out_y, p, vec4(td_out_code(recV), 0.0, 0.0, 0.0));
                }
            }
            else
            {
                // Step 3: Separable vertical G_fine from LDS + immediate grain-free out_clean & carry_clean store.
                int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                float effDvCenter = td_sh_d[centerIdx];
#if TD_SAME_CLEAN_REC
                float og = 0.0;
#else
                float og = td_sh_g[centerIdx];
#endif
                vec2 dTex = myRawDTex;
                int dFlags = int(round(dTex.y));
                bool badD = td_is_bad(dTex.x) || ((dFlags & 2) != 0);
                if (badD)
                    pxBits |= 4u;
                if ((dFlags & 1) != 0)
                    pxBits |= 8u;
                float dRaw = (badRecOrClean || badD) ? 0.0 : dTex.x;
                float newClean = cleanV + dRaw;
                float carryCleanVal = (u_fade_keep < 1.0)
                    ? (u_fade_keep * newClean + (1.0 - u_fade_keep) * cleanV)
                    : newClean;

                // Write strictly grain-free out_clean & carry_clean NOW (BLOCKER-2: NEVER receives Layer-4 add-back!).
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                imageStore(out_clean, p, vec4(newClean, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                imageStore(carry_clean, p, vec4(carryCleanVal, 0.0, 0.0, 0.0));
#endif
                float gd = regGdFine;
                float gg = regGgFine;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
                float gdTopVal = regGdTop;
                float ggTopVal = regGgTop;
#else
                float gdTopVal = effDvCenter;
                float ggTopVal = og;
#endif

#if TD_COMPACT_BANDS
                float curH = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy).y;
#else
                float curH = texelFetch(cur_bands, p, 0).z;
#endif
                float ogFineH = sameCleanRec ? 0.0 : (ggTopVal - gg);
                float inFullH = curH + ogFineH;
                float fineDelta = gdTopVal - gd;
                float outFullH = inFullH + fineDelta;

                sumOgE += og * og;
                if (hasCleanSplit)
                {
                    sumOgFineE += ogFineH * ogFineH;
                    sumInCovOwn += inFullH * ogFineH;
                    sumOutCovOwn += outFullH * ogFineH;
                    sumCovGd += og * dRaw;
                    sumVarD += dRaw * dRaw;
                }
                sumInFineE += inFullH * inFullH;
                sumOutFineE += outFullH * outFullH;
                sumInOutFineE += inFullH * outFullH;
                sumCnt += 1.0;

                float candOutVal = (badRecOrClean || badD || dRaw == 0.0) ? recV : (newClean + (recV - cleanV));
                float fineDiffVal = -fineDelta;
#if TD_SAME_CLEAN_REC
                if (deferSmoothGuard && !shadowMode)
#else
                if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
                {
                    // Store (candOut, fineDiff) or single-channel R32F fineDiff so Pass 4B needs ZERO G_fine re-blur!
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
                    imageStore(out_y, p, vec4(fineDiffVal, 0.0, 0.0, 0.0));
#else
                    imageStore(out_y, p, vec4(candOutVal, fineDiffVal, 0.0, 0.0));
#endif
                }
                else if (subTiles == 1)
                {
                    regRecY = recV;
                    regCandOut = candOutVal;
                    regFineDiff = fineDiffVal;
                    regDelta = dRaw;
                    regInCellPx = true;
                    regInActive = true;
                    regP = p;
                }
            }
        }
        memoryBarrierShared();
        barrier();
    }
}
// Step 4: 2-stage 16-way LDS reduction (zero td_sh_r/td_sh_rh needed!).
#if TD_SAME_CLEAN_REC
td_sh_d[tid]        = sumInFineE;
td_sh_d[256 + tid]  = sumOutFineE;
td_sh_dh[tid]       = sumCnt;
td_sh_gbits[tid]    = pxBits;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_sh_d[ro + i];
        s1 += td_sh_d[256 + ro + i];
        s2 += td_sh_dh[ro + i];
        mb |= td_sh_gbits[ro + i];
    }
    td_sh_d[ro] = s0;
    td_sh_d[256 + ro] = s1;
    td_sh_dh[ro] = s2;
    td_sh_gbits[ro] = mb;
}
memoryBarrierShared();
barrier();

// P-TD C6 phase 2: collect the phase-1 row sums, then reduce the in x out cross term (td_sh_g does not exist here).
float tot0In = 0.0;
float tot0Out = 0.0;
float tot0Cnt = 0.0;
uint tot0Bits = 0u;
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        tot0In += td_sh_d[ro];
        tot0Out += td_sh_d[256 + ro];
        tot0Cnt += td_sh_dh[ro];
        tot0Bits |= td_sh_gbits[ro];
    }
}
memoryBarrierShared();
barrier();

td_sh_d[tid] = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float sIO = 0.0;
    for (int i = 0; i < 16; ++i)
        sIO += td_sh_d[ro + i];
    td_sh_d[ro] = sIO;
}
memoryBarrierShared();
barrier();

// Step 5: Thread 0 evaluates Layer-4 TdGuardPort and writes guard_cell.
if (tid == 0)
{
    float totOgE = 0.0, totOgFineE = 0.0, totInFineE = tot0In, totOutFineE = tot0Out;
    float totCnt = tot0Cnt, totInCovOwn = 0.0, totOutCovOwn = 0.0;
    float totCovGd = 0.0, totVarD = 0.0;
    float totInOutFineE = 0.0;
    uint totBits = tot0Bits;
    for (int r = 0; r < 16; ++r)
        totInOutFineE += td_sh_d[r * 16];
#else
td_sh_d[tid]        = sumOgE;
td_sh_d[256 + tid]  = sumOgFineE;
td_sh_g[tid]        = sumInFineE;
td_sh_g[256 + tid]  = sumOutFineE;
td_sh_dh[tid]       = sumCnt;
td_sh_gh[tid]       = sumInCovOwn;
td_sh_gbits[tid]    = pxBits;
memoryBarrierShared();
barrier();
)GLSL";

	static const char* const kPass4FusedApplyGuardPart2Tail = R"GLSL(
if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0, s5 = 0.0;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_sh_d[ro + i];
        s1 += td_sh_d[256 + ro + i];
        s2 += td_sh_g[ro + i];
        s3 += td_sh_g[256 + ro + i];
        s4 += td_sh_dh[ro + i];
        s5 += td_sh_gh[ro + i];
        mb |= td_sh_gbits[ro + i];
    }
    td_sh_d[ro] = s0;
    td_sh_d[256 + ro] = s1;
    td_sh_g[ro] = s2;
    td_sh_g[256 + ro] = s3;
    td_sh_dh[ro] = s4;
    td_sh_gh[ro] = s5;
    td_sh_gbits[ro] = mb;
}
memoryBarrierShared();
barrier();

float totOgE = 0.0, totOgFineE = 0.0, totInFineE = 0.0, totOutFineE = 0.0;
float totCnt = 0.0, totInCovOwn = 0.0, totOutCovOwn = 0.0;
float totCovGd = 0.0, totVarD = 0.0;
float totInOutFineE = 0.0;
uint totBits = 0u;
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        totOgE += td_sh_d[ro];
        totOgFineE += td_sh_d[256 + ro];
        totInFineE += td_sh_g[ro];
        totOutFineE += td_sh_g[256 + ro];
        totCnt += td_sh_dh[ro];
        totInCovOwn += td_sh_gh[ro];
        totBits |= td_sh_gbits[ro];
    }
}
memoryBarrierShared();
barrier();

td_sh_d[tid]  = sumOutCovOwn;
td_sh_d[256 + tid] = sumInOutFineE;
td_sh_g[tid]  = sumCovGd;
td_sh_dh[tid] = sumVarD;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s6 = 0.0, s7 = 0.0, s8 = 0.0;
    float s9 = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        s6 += td_sh_d[ro + i];
        s7 += td_sh_g[ro + i];
        s8 += td_sh_dh[ro + i];
        s9 += td_sh_d[256 + ro + i];
    }
    td_sh_d[ro] = s6;
    td_sh_d[256 + ro] = s9;
    td_sh_g[ro] = s7;
    td_sh_dh[ro] = s8;
}
memoryBarrierShared();
barrier();

)GLSL";

	static const char* const kPass4FusedApplyGuardPart3 = R"GLSL(
// Step 5: Thread 0 evaluates Layer-4 TdGuardPort and writes guard_cell.
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        totInOutFineE += td_sh_d[256 + ro];
        totOutCovOwn += td_sh_d[ro];
        totCovGd += td_sh_g[ro];
        totVarD += td_sh_dh[ro];
    }
#endif

    float addBack = 0.0;
    float projScale = 0.0;
    int gFlags = int(totBits & 12u); // Preserve bit 2 (4 = non-finite) and bit 3 (8 = pixel bound engaged)

    if (!cellIsFace && !cellNonFinGuard && !cellBokehSkipGuard && totCnt > 0.5)
    {
        float rawGv = texelFetch(cell_prior, cell, 0).x;
        float cellRetGVar = (!td_is_bad(rawGv) && rawGv > 0.0) ? rawGv : 0.0;
        float invC = 1.0 / totCnt;

        // Pass 5 (Lever 3): Temporal-coherent ownGrain overshoot de-duplication (1:1 CPU parity).
        if (hasCleanSplit && totCovGd > 0.0 && totVarD > TD_NUM_FLOOR)
        {
            float meanVarG = totOgE * invC;
            float meanVarD = totVarD * invC;
            float meanCovGd = totCovGd * invC;
            if (meanVarG > 2.0 * TD_BASE_QUANT_VAR && meanVarD > TD_NUM_FLOOR)
            {
                float nEffH = max(1.0, totCnt / (6.283185307179586 * TD_SIGMA_H * TD_SIGMA_H));
                float rMin = min(0.5, sqrt(TD_HUBER_KNEE_SQ) / sqrt(nEffH));
                float corr = meanCovGd / sqrt(meanVarG * meanVarD);
                float tCoh = clamp((corr - rMin) / max(rMin, TD_NUM_FLOOR), 0.0, 1.0);
                float cohGate = tCoh * tCoh * (3.0 - 2.0 * tCoh);
                if (cohGate > 0.0)
                    projScale = clamp(meanCovGd / meanVarD, 0.0, 1.0) * cohGate;
            }
        }

        if (!hasCleanSplit || totOgE * invC > TD_NUM_FLOOR || cellRetGVar > TD_NUM_FLOOR)
        {
            float leakedFineE = cellRetGVar * TD_GAIN_FINE;
            float inFineMean = totInFineE * invC;
            float ogFineMean = totOgFineE * invC;
            float targetFineE = inFineMean;
            if (hasCleanSplit)
            {
                float targetStd = sqrt(max(0.0, ogFineMean)) + sqrt(max(0.0, leakedFineE));
                targetFineE = min(inFineMean, targetStd * targetStd);
            }

            float curOutFineE = totOutFineE * invC;
            if (hasCleanSplit && ogFineMean > TD_NUM_FLOOR && cellRetGVar > TD_NUM_FLOOR &&
                totInCovOwn > TD_NUM_FLOOR)
            {
                float covRatio = (totOutCovOwn > 0.0) ? (totOutCovOwn / totInCovOwn) : 0.0;
                float covImpliedOutE = targetFineE * covRatio * covRatio;
                if (projScale <= TD_NUM_FLOOR && covImpliedOutE < ogFineMean)
                    covImpliedOutE = ogFineMean;
                if (covImpliedOutE < curOutFineE)
                    curOutFineE = covImpliedOutE;
            }

            gFlags |= 2; // evaluated
            float vIn = totInFineE * invC;
            float vOut = totOutFineE * invC;
            float cIO = totInOutFineE * invC;
            if (td_is_bad(targetFineE) || td_is_bad(curOutFineE) || td_is_bad(vIn) || td_is_bad(vOut) || td_is_bad(cIO))
            {
                gFlags |= 1;
                gFlags |= 32; // P-TD C6/C7: fraction from non-finite statistics (not a dilation source)
                addBack = 1.0;
            }
            else if (targetFineE > TD_NUM_FLOOR)
            {
                bool unreach = false;
                addBack = td_guard_addback_quadrature(vIn, vOut, cIO, targetFineE, curOutFineE, unreach);
                if (addBack > 0.0)
                    gFlags |= 1;
                if (unreach)
                    gFlags |= 16; // P-TD C6: target unreachable, counted into guardUnreachableCells
            }
        }
    }

    imageStore(guard_cell, cell, vec4(addBack, float(gFlags), 0.0, 0.0));
#if (defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F) || (defined(TD_SMOOTH_GUARD_WRITE_PROJ) && TD_SMOOTH_GUARD_WRITE_PROJ)
    if (deferSmoothGuard)
        imageStore(proj_scale_out, cell, vec4(projScale, 0.0, 0.0, 0.0));
#endif
    td_sh_gout[0] = addBack;
    td_sh_gout[1] = float(gFlags);
    td_sh_gout[2] = projScale;
}
memoryBarrierShared();
barrier();

// Step 6: Write final out_y (Mode::Shadow skips completely; TD_SAME_CLEAN_REC deferSmoothGuard already wrote in Part 1!).
#if TD_SAME_CLEAN_REC
if (shadowMode || deferSmoothGuard)
    return;
#else
if (shadowMode)
    return;
#endif

float cellAddBack = td_sh_gout[0];
int cellGFlags = int(round(td_sh_gout[1]));
float cellProjScale = td_sh_gout[2];
bool applyAddBack = (!cellIsFace) && ((cellGFlags & 1) != 0) && (cellAddBack > 0.0);

#if !TD_SAME_CLEAN_REC
if (deferSmoothGuard)
{
    if (subTiles == 1)
    {
        if (regInCellPx)
        {
            float outF = (regInActive && !cellIsFace) ? (regFineDiff * (1.0 - cellProjScale)) : 0.0;
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
            imageStore(out_y, regP, vec4(outF, 0.0, 0.0, 0.0));
#else
            float outC = (regInActive && !cellIsFace) ? (regCandOut - cellProjScale * regDelta) : regRecY;
            imageStore(out_y, regP, vec4(outC, outF, 0.0, 0.0));
#endif
        }
    }
    return;
}
#endif

if (subTiles == 1)
{
    if (regInCellPx)
    {
        float outVal = regRecY;
        if (regInActive && !cellIsFace)
        {
            outVal = regCandOut - cellProjScale * regDelta;
            if (applyAddBack)
                outVal += cellAddBack * (regFineDiff * (1.0 - cellProjScale));
        }
        imageStore(out_y, regP, vec4(td_out_code(outVal), 0.0, 0.0, 0.0));
    }
}
#if TD_CELL_PX > 16
else
{
    // General TD_CELL_PX > 16 path (unconditional barriers inside workgroup-uniform loop for FXC cs_5_0 safety).
    for (int subY = 0; subY < subTiles; ++subY)
    {
        for (int subX = 0; subX < subTiles; ++subX)
        {
            int baseX = cell.x * TD_CELL_PX + subX * 16;
            int baseY = cell.y * TD_CELL_PX + subY * 16;
            ivec2 p = ivec2(baseX + lx, baseY + ly);

            for (int idx = tid; idx < tileN; idx += 256)
            {
                float dVal = 0.0;
                if (applyAddBack)
                {
                    int ty = idx / tileDim;
                    int tx = idx % tileDim;
                    int gx = baseX - TD_RAD_FINE + tx;
                    int gy = baseY - TD_RAD_FINE + ty;
                    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
                    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
                    ivec2 sp = ivec2(sx, sy);
                    float rawR = td_rec_code(texelFetch(rec_y, sp, 0).x);
                    float rawC = sameCleanRec ? rawR : td_in_code(texelFetch(cur_clean, sp, 0).x);
                    float rawD = TD_FETCH_DELTA(delta_tex, sp).x;
                    bool badAny = td_is_bad(rawR) || td_is_bad(rawC) || td_is_bad(rawD);
                    dVal = badAny ? 0.0 : rawD;
                }
                td_sh_d[idx] = dVal;
            }
            memoryBarrierShared();
            barrier();

            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                float ad = 0.0;
                if (applyAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        ad += w * td_sh_d[rowBase + k];
                    }
                }
                int hOut2 = ty * 17 + tx;
                td_sh_dh[hOut2] = ad;
            }
            memoryBarrierShared();
            barrier();

            float subGdFine = 0.0;
            if (applyAddBack)
            {
                int cyBase = ly + TD_RAD_FINE;
                for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[k + TD_RAD_FINE];
                    int hIdx = (cyBase + k) * 17 + lx;
                    subGdFine += w * td_sh_dh[hIdx];
                }
            }
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
            barrier();
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                float adT = 0.0;
                if (applyAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
                    {
                        float wt = TD_TAP_TOP[k + TD_RAD_TOP];
                        adT += wt * td_sh_d[rowBase + k];
                    }
                }
                int hOutT = ty * 17 + tx;
                td_sh_dh[hOutT] = adT;
            }
            memoryBarrierShared();
            barrier();
            float subGdTop = 0.0;
            if (applyAddBack)
            {
                int cyBase = ly + TD_RAD_FINE;
                for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
                {
                    float wt = TD_TAP_TOP[k + TD_RAD_TOP];
                    int hIdx = (cyBase + k) * 17 + lx;
                    subGdTop += wt * td_sh_dh[hIdx];
                }
            }
#endif
            int localCellX = subX * 16 + lx;
            int localCellY = subY * 16 + ly;
            bool inCell = (localCellX < TD_CELL_PX) && (localCellY < TD_CELL_PX) && (p.x < TD_W) && (p.y < TD_H);
            bool inAct = inCell && validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);
            if (inAct && !cellIsFace && !cellNonFinGuard && !cellFastSkip)
            {
                float rawR = td_rec_code(texelFetch(rec_y, p, 0).x);
                float rawC = sameCleanRec ? rawR : td_in_code(texelFetch(cur_clean, p, 0).x);
                float rawD = TD_FETCH_DELTA(delta_tex, p).x;
                bool badPx = td_is_bad(rawR) || td_is_bad(rawC) || td_is_bad(rawD);
                float rv = td_is_bad(rawR) ? 0.0 : rawR;
                float cv = td_is_bad(rawC) ? 0.0 : rawC;
                float dv = badPx ? 0.0 : rawD;
                float outVal = (badPx || dv == 0.0) ? rv : (((cv + dv) + (rv - cv)) - cellProjScale * dv);
                if (applyAddBack)
                {
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
                    outVal += cellAddBack * ((subGdFine - subGdTop) * (1.0 - cellProjScale));
#else
                    int cIdx2 = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                    outVal += cellAddBack * ((subGdFine - td_sh_d[cIdx2]) * (1.0 - cellProjScale));
#endif
                }
                imageStore(out_y, p, vec4(td_out_code(outVal), 0.0, 0.0, 0.0));
            }
            memoryBarrierShared();
            barrier();
        }
    }
}
#endif
)GLSL";

	const std::string& CachedPass4FusedApplyGuardBody()
	{
		static const std::string cached =
			std::string(kPass4FusedApplyGuardPart1) + kPass4FusedApplyGuardPart2 + kPass4FusedApplyGuardPart2Tail + kPass4FusedApplyGuardPart3;
		return cached;
	}

	std::string BuildPass4FusedApplyGuardBody()
	{
		return CachedPass4FusedApplyGuardBody();
	}

	// ---- PASS 4B (Fable L-3 / OPT-2): Zero-Blur Spatially Bilinear Layer-4 Grain-Guard Apply ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Consumes precomputed (candOut, fineDiff = inFullH - outFullH) from RG32F cand_fdiff (zero halo, zero G_fine re-blur!).
	extern const char* const kPass4SmoothGuardHeader = R"GLSL(
#if TD_CELL_PX == 16
shared float td_sg_gc[9];
shared float td_sg_face;
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
shared float td_sg_proj;
shared float td_sg_hard_veto;
#endif
#endif
)GLSL";

	extern const char* const kPass4SmoothGuardApply = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(wgX * 16 + lx, wgY * 16 + ly);

#if TD_CELL_PX == 16
int wgCx = min(TD_CW - 1, wgX);
int wgCy = min(TD_CH - 1, wgY);
if (tid < 9)
{
    int dx = (tid % 3) - 1;
    int dy = (tid / 3) - 1;
    int ncx = clamp(wgCx + dx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + dy, 0, TD_CH - 1);
    td_sg_gc[tid] = max(0.0, texelFetch(guard_dil, ivec2(ncx, ncy), 0).x);
}
if (tid == 0)
{
    vec4 sgF = texelFetch(cell_focus, ivec2(wgCx, wgCy), 0);
    vec4 sgDf = texelFetch(cell_diag_flags, ivec2(wgCx, wgCy), 0);
    bool sgNf = (sgDf.y > 0.5) || ((int(round(sgDf.w)) & 4) != 0);
#if TD_FOCUS_MAP_BOKEH_GATE
    bool sgBokehSkip = ((int(round(sgF.x)) & 64) != 0);
#else
    bool sgBokehSkip = false;
#endif
    td_sg_face = ((sgF.w > 0.5) || ((int(round(sgF.x)) & (32 | 128)) != 0) || sgNf || sgBokehSkip) ? 1.0 : 0.0;
#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
    td_sg_hard_veto = ((sgF.w > 0.5) || ((int(round(sgF.x)) & (32 | 128)) != 0) || (sgDf.y > 0.5)) ? 1.0 : 0.0;
    float psc = texelFetch(proj_scale_in, ivec2(wgCx, wgCy), 0).x;
    td_sg_proj = td_is_bad(psc) ? 0.0 : clamp(psc, 0.0, 1.0);
#endif
}
memoryBarrierShared();
barrier();
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool inActPx = validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);

#if defined(TD_SMOOTH_GUARD_R32F) && TD_SMOOTH_GUARD_R32F
float rawRecSg = td_rec_code(texelFetch(rec_y, p, 0).x);
float recVSg = td_is_bad(rawRecSg) ? 0.0 : rawRecSg;
float curOut = recVSg;
float fineDiffSg = texelFetch(cand_fdiff, p, 0).x;
if (inActPx)
{
#if TD_CELL_PX == 16
    bool sgHardVeto = (td_sg_hard_veto > 0.5);
    float sgProj = td_sg_proj;
#else
    int cxV = min(TD_CW - 1, p.x / TD_CELL_PX);
    int cyV = min(TD_CH - 1, p.y / TD_CELL_PX);
    vec4 sgFV = texelFetch(cell_focus, ivec2(cxV, cyV), 0);
    vec4 sgDfV = texelFetch(cell_diag_flags, ivec2(cxV, cyV), 0);
    bool sgHardVeto = (sgFV.w > 0.5) || ((int(round(sgFV.x)) & (32 | 128)) != 0) || (sgDfV.y > 0.5);
    float pscV = texelFetch(proj_scale_in, ivec2(cxV, cyV), 0).x;
    float sgProj = td_is_bad(pscV) ? 0.0 : clamp(pscV, 0.0, 1.0);
#endif
    if (!sgHardVeto && !td_is_bad(rawRecSg))
    {
        vec2 dTexSg = TD_FETCH_DELTA(delta_tex, p);
        int dFlSg = int(round(dTexSg.y));
        bool badDSg = td_is_bad(dTexSg.x) || ((dFlSg & 2) != 0);
        if (!badDSg && dTexSg.x != 0.0)
        {
            curOut = recVSg + (1.0 - sgProj) * dTexSg.x;
#if TD_CELL_PX > 16
            // TD_CELL_PX == 16 already scaled outF in Pass 4A (avoid double-scaling).
            fineDiffSg *= (1.0 - sgProj);
#endif
        }
    }
}
#else
vec2 cf = texelFetch(cand_fdiff, p, 0).xy;
float curOut = cf.x;
float fineDiffSg = cf.y;
#if (TD_CELL_PX > 16) && defined(TD_SMOOTH_GUARD_WRITE_PROJ) && TD_SMOOTH_GUARD_WRITE_PROJ
if (inActPx)
{
    int cxV = min(TD_CW - 1, p.x / TD_CELL_PX);
    int cyV = min(TD_CH - 1, p.y / TD_CELL_PX);
    float rawRecSg = td_rec_code(texelFetch(rec_y, p, 0).x);
    float pscV = texelFetch(proj_scale_in, ivec2(cxV, cyV), 0).x;
    float sgProj = td_is_bad(pscV) ? 0.0 : clamp(pscV, 0.0, 1.0);
    if (!td_is_bad(rawRecSg) && sgProj > 0.0)
    {
        curOut -= sgProj * (curOut - rawRecSg);
        fineDiffSg *= (1.0 - sgProj);
    }
}
#endif
#endif

if (!inActPx)
{
    imageStore(out_y, p, vec4(td_out_code(curOut), 0.0, 0.0, 0.0));
    return;
}

#if TD_CELL_PX == 16
if (td_sg_face > 0.5)
{
    imageStore(out_y, p, vec4(td_out_code(curOut), 0.0, 0.0, 0.0));
    return;
}
#else
int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
vec4 sgF = texelFetch(cell_focus, ivec2(cx, cy), 0);
vec4 sgDf = texelFetch(cell_diag_flags, ivec2(cx, cy), 0);
bool sgNf = (sgDf.y > 0.5) || ((int(round(sgDf.w)) & 4) != 0);
#if TD_FOCUS_MAP_BOKEH_GATE
bool sgBokehSkip = ((int(round(sgF.x)) & 64) != 0);
#else
bool sgBokehSkip = false;
#endif
if (sgF.w > 0.5 || ((int(round(sgF.x)) & (32 | 128)) != 0) || sgNf || sgBokehSkip)
{
    imageStore(out_y, p, vec4(td_out_code(curOut), 0.0, 0.0, 0.0));
    return;
}
#endif

float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

#if TD_CELL_PX == 16
float f00 = td_sg_gc[(y0 - wgCy + 1) * 3 + (x0 - wgCx + 1)];
float f10 = td_sg_gc[(y0 - wgCy + 1) * 3 + (x1 - wgCx + 1)];
float f01 = td_sg_gc[(y1 - wgCy + 1) * 3 + (x0 - wgCx + 1)];
float f11 = td_sg_gc[(y1 - wgCy + 1) * 3 + (x1 - wgCx + 1)];
#else
float f00 = max(0.0, texelFetch(guard_dil, ivec2(x0, y0), 0).x);
float f10 = max(0.0, texelFetch(guard_dil, ivec2(x1, y0), 0).x);
float f01 = max(0.0, texelFetch(guard_dil, ivec2(x0, y1), 0).x);
float f11 = max(0.0, texelFetch(guard_dil, ivec2(x1, y1), 0).x);
#endif
float top = f00 + (f10 - f00) * tx;
float bot = f01 + (f11 - f01) * tx;
float frac = top + (bot - top) * ty;

if (frac > 0.0)
    curOut += frac * fineDiffSg;
imageStore(out_y, p, vec4(td_out_code(curOut), 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4C (P-TD C7; owner 12-05): 3x3 max-dilation of the guard add-back fractions, one thread per cell ----
	// Dispatch: GroupsFor(TD_CW, 8) x GroupsFor(TD_CH, 8), group 8x8, no LDS. Mirrors DilateCellFractions3x3: sources are
	// violated cells (flag 1) whose fraction is finite and did not come from non-finite statistics (flag 32).
	extern const char* const kPass4DilateGuard = R"GLSL(
ivec2 c = ivec2(gl_WorkGroupID.xy) * 8 + ivec2(gl_LocalInvocationID.xy);
if (c.x >= TD_CW || c.y >= TD_CH)
    return;
float m = 0.0;
for (int dy = -1; dy <= 1; ++dy)
{
    for (int dx = -1; dx <= 1; ++dx)
    {
        ivec2 n = clamp(c + ivec2(dx, dy), ivec2(0), ivec2(TD_CW - 1, TD_CH - 1));
        vec4 g = texelFetch(guard_cell, n, 0);
        int fl = int(round(g.y));
        if ((fl & 1) != 0 && (fl & 32) == 0 && !td_is_bad(g.x))
            m = max(m, max(0.0, g.x));
    }
}
imageStore(guard_dil, c, vec4(m, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4-LM (Pass 4 / Owner Option 4 realTimeLmOnly): Ultra-Light Apply Without Layer-4 G_fine Blur ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 threads (1 KB LDS, zero 22x22 halo, zero G_fine blur!).
	// Because realTimeLmOnly leaves H-band untouched, Layer-4 TdGuardPort is skipped completely while preserving
	// exact non-finite / pixel-bound telemetry bits in guard_cell and exact out_clean / carry_clean / out_y parity!
	extern const char* const kPass4ApplyLmOnlyHeader = R"GLSL(
shared uint td_lm_bits[256];
)GLSL";

	extern const char* const kPass4ApplyLmOnly = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool shadowMode = (u_shadow_mode > 0.5);
vec4 lmF = texelFetch(cell_focus, cell, 0);
bool cellIsFace = (lmF.w > 0.5);
bool cellNonFinGuard = ((int(round(lmF.x)) & (32 | 128)) != 0) || (texelFetch(cell_diag_flags, cell, 0).y > 0.5);

uint pxBits = 0u;
int subTiles = (TD_CELL_PX + 15) / 16;
for (int subY = 0; subY < subTiles; ++subY)
{
    for (int subX = 0; subX < subTiles; ++subX)
    {
        int localX = subX * 16 + lx;
        int localY = subY * 16 + ly;
        ivec2 p = ivec2(cell.x * TD_CELL_PX + localX, cell.y * TD_CELL_PX + localY);
        if (localX >= TD_CELL_PX || localY >= TD_CELL_PX || p.x >= TD_W || p.y >= TD_H)
            continue;
        bool inAct = validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);
        float rawRec = td_rec_code(texelFetch(rec_y, p, 0).x);
#if TD_SAME_CLEAN_REC
        float rawClean = rawRec;
#else
        float rawClean = td_in_code(texelFetch(cur_clean, p, 0).x);
#endif
        bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
        float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
        float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
        if (!inAct || cellIsFace || cellNonFinGuard)
        {
            if (inAct && badRecOrClean)
                pxBits |= 4u;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
            if (!shadowMode)
                imageStore(out_y, p, vec4(td_out_code(recV), 0.0, 0.0, 0.0));
        }
        else
        {
            if (badRecOrClean)
                pxBits |= 4u;
            vec2 dTex = TD_FETCH_DELTA(delta_in, p);
            int dFlags = int(round(dTex.y));
            bool badD = td_is_bad(dTex.x) || ((dFlags & 2) != 0);
            if (badD)
                pxBits |= 4u;
            if ((dFlags & 1) != 0)
                pxBits |= 8u;
            float dRaw = (badRecOrClean || badD) ? 0.0 : dTex.x;
            float newClean = cleanV + dRaw;
            float carryCleanVal = (u_fade_keep < 1.0)
                ? (u_fade_keep * newClean + (1.0 - u_fade_keep) * cleanV)
                : newClean;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(newClean, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(carryCleanVal, 0.0, 0.0, 0.0));
#endif
            if (!shadowMode)
            {
                float outVal = (badRecOrClean || badD || dRaw == 0.0) ? recV : (newClean + (recV - cleanV));
                imageStore(out_y, p, vec4(td_out_code(outVal), 0.0, 0.0, 0.0));
            }
        }
    }
}

td_lm_bits[tid] = pxBits;
memoryBarrierShared();
barrier();
if (lx == 0)
{
    int ro = ly * 16;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
        mb |= td_lm_bits[ro + i];
    td_lm_bits[ro] = mb;
}
memoryBarrierShared();
barrier();
if (tid == 0)
{
    uint totBits = 0u;
    for (int r = 0; r < 16; ++r)
        totBits |= td_lm_bits[r * 16];
    imageStore(guard_cell, cell, vec4(0.0, float(totBits & 12u), 0.0, 0.0));
}
)GLSL";

	// ---- PASS 5 (Fable M-9 + HIGH-3): Compact 3-Texel (12-Float / 48-Byte) Live GPU Counter Summary Reduction ----
	// Dispatch: 1x1x1 workgroup of 16x16 threads (256 threads striding over cw*ch cells).
	// Output: counter_summary (3 x 1 RGBA32F):
	//   texel (0,0): [focusVetoes, nonFiniteCells, guardAddBacks, cellsLimited]
	//   texel (1,0): [singularCells, singleRefA2Cells, faceMaskedCells, borderBilinearPx]
	//   texel (2,0): [activeValidCells, 0, 0, residualSaturatedCells (td_maps F3 >= 65504, C21)]
	extern const char* const kPassCounterSummaryReduceHeader = R"GLSL(
shared vec4 td_csum0[256];
shared vec4 td_csum1[256];
shared vec4 td_csum2[256];
)GLSL";

	extern const char* const kPassCounterSummaryReduce = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;

vec4 a0 = vec4(0.0);
vec4 a1 = vec4(0.0);
vec4 a2 = vec4(0.0);
for (int idx = tid; idx < totalCells; idx += 256)
{
    int cx = idx % TD_CW;
    int cy = idx / TD_CW;
    ivec2 cell = ivec2(cx, cy);
    vec4 df = texelFetch(cell_diag_flags, cell, 0);
    vec2 gc = texelFetch(guard_cell, cell, 0).xy;
    vec2 wd = texelFetch(warp_diag, cell, 0).xy;
    float isFace = (texelFetch(cell_focus, cell, 0).w > 0.5) ? 1.0 : 0.0;
    vec4 tdMaps0 = texelFetch(td_maps, cell, 0);
    float isValid = (tdMaps0.x > 0.5) ? 1.0 : 0.0;
    float isResSat = (tdMaps0.w >= 65504.0 && tdMaps0.w < 1.0e30) ? 1.0 : 0.0;

    int gFlags = int(round(gc.y));
    int wMask = int(round(wd.y));
    bool nonFin = (df.y > 0.5) || ((wMask & (7 | 48)) != 0) || ((gFlags & 4) != 0);
    bool guardHit = ((gFlags & 1) != 0);
    bool limited = ((gFlags & 8) != 0);

    a0.x += (df.x > 0.5) ? 1.0 : 0.0;
    a0.y += nonFin ? 1.0 : 0.0;
    a0.z += guardHit ? 1.0 : 0.0;
    a0.w += limited ? 1.0 : 0.0;

    a1.x += (df.z > 0.5) ? 1.0 : 0.0;
    a1.y += ((int(round(df.w)) & 1) != 0) ? 1.0 : 0.0;
    a1.z += isFace;
    a1.w += max(0.0, wd.x);
    a2 += vec4(isValid, ((gFlags & 16) != 0) ? 1.0 : 0.0, (((int(round(df.w)) & 2) != 0) ? 1.0 : 0.0), isResSat);
}

td_csum0[tid] = a0;
td_csum1[tid] = a1;
td_csum2[tid] = a2;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_csum0[tid] += td_csum0[tid + s];
        td_csum1[tid] += td_csum1[tid + s];
        td_csum2[tid] += td_csum2[tid + s];
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    imageStore(counter_summary, ivec2(0, 0), td_csum0[0]);
    imageStore(counter_summary, ivec2(1, 0), td_csum1[0]);
    imageStore(counter_summary, ivec2(2, 0), td_csum2[0]);
}
)GLSL";

	// ---- CHROMA GPU APPLY PASSES (TD-S4 GPU Twins: YUV sited upsample & unclipped RGB matrix) ----
	// diagFlags bitmask: bit 0 (1) = non-finite/overflow closed, bit 1 (2) = border-bilinear fallback.
	// Active rects & identity-grid switch passed via VpvGpu::Var float UBOs (zero recompiles on aspect changes).
	extern const char* const kPassChromaDeltaHeader = R"GLSL(
vec2 td_sample_coded_delta_sited(ivec2 dp, out int diagFlags)
{
    diagFlags = 0;
    int dax0 = int(round(u_dax0));
    int day0 = int(round(u_day0));
    int dax1 = int(round(u_dax1));
    int day1 = int(round(u_day1));
    if (dp.x < dax0 || dp.x >= dax1 || dp.y < day0 || dp.y >= day1)
        return vec2(0.0);

    if (u_all_zero_delta > 0.5)
        return vec2(0.0);

#if defined(TD_CHROMA_APPLY_HAS_VETO) && TD_CHROMA_APPLY_HAS_VETO
    bool vDefocLowOnly = false;
    if (u_has_face_mask > 0.5 || u_has_cell_prior > 0.5 || u_has_warp_diag > 0.5)
    {
        float vlx = (float(dp.x) + 0.5) * float(TD_DSUB_X) - 0.5 + u_dshift_x;
        float vly = (float(dp.y) + 0.5) * float(TD_DSUB_Y) - 0.5 + u_dshift_y;
        int vcx = clamp(max(0, int(floor(vlx))) / TD_CELL_PX, 0, TD_CW - 1);
        int vcy = clamp(max(0, int(floor(vly))) / TD_CELL_PX, 0, TD_CH - 1);
        ivec2 vcell = ivec2(vcx, vcy);
        if (u_has_face_mask > 0.5 && texelFetch(face_mask, vcell, 0).x > 0.5)
            return vec2(0.0);
        if (u_has_warp_diag > 0.5 && ((int(round(texelFetch(warp_diag, vcell, 0).y)) & (7 | 16 | 32)) != 0))
            return vec2(0.0);
        if (u_has_cell_prior > 0.5)
        {
            vec4 vPrior = texelFetch(cell_prior, vcell, 0);
            if (td_is_bad(vPrior.x) || (vPrior.x < 0.0) ||
                (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(vPrior.w) || (vPrior.w < 0.0))) ||
                (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(vPrior.z) || !(vPrior.z > 0.0))))
                return vec2(0.0);
            int vBits = int(round(vPrior.y));
            bool vFocus = ((vBits & 1) != 0);
            bool vDefoc = ((vBits & 2) != 0);
            if (vFocus || (vDefoc && u_bokeh_mode < 0.5))
                return vec2(0.0);
            if (vDefoc && u_bokeh_mode >= 0.5)
                vDefocLowOnly = true;
        }
    }
#endif

    if (u_identity_grid > 0.5)
    {
        vec2 d = texelFetch(coded_delta, dp, 0).xy;
        if (td_is_bad(d.x)) { d.x = 0.0; diagFlags |= 1; }
        if (td_is_bad(d.y)) { d.y = 0.0; diagFlags |= 1; }
        return d;
    }

    int cax0 = int(round(u_cax0));
    int cay0 = int(round(u_cay0));
    int cax1 = int(round(u_cax1));
    int cay1 = int(round(u_cay1));
    int cAw = cax1 - cax0;
    int cAh = cay1 - cay0;
    if (cAw <= 0 || cAh <= 0)
        return vec2(0.0);

    float lx = (float(dp.x) + 0.5) * float(TD_DSUB_X) - 0.5 + u_dshift_x;
    float ly = (float(dp.y) + 0.5) * float(TD_DSUB_Y) - 0.5 + u_dshift_y;
    float cxLocal = (lx + 0.5 - u_cshift_x) / float(TD_CSUB_X) - 0.5 - float(cax0);
    float cyLocal = (ly + 0.5 - u_cshift_y) / float(TD_CSUB_Y) - 0.5 - float(cay0);

    vec2 outD = vec2(0.0);
    bool useCatmull = (cxLocal >= 1.0 && cyLocal >= 1.0 && cxLocal < float(cAw) - 2.0 && cyLocal < float(cAh) - 2.0);
#if defined(TD_CHROMA_APPLY_HAS_VETO) && TD_CHROMA_APPLY_HAS_VETO
    // CHR-MEDIUM-2 / MEDIUM-NEW-01: Under BokehMode::LowBandCellOnly & LowMidCellOnly, never let Catmull-Rom/bilinear
    // upsample taps pull M/H coded deltas from adjacent sharp cells 1-2 px across a bokeh boundary (1:1 CPU parity).
    if (vDefocLowOnly)
    {
        bool allDefoc = false;
        if (useCatmull)
        {
            allDefoc = true;
            ivec2 bi0 = ivec2(floor(vec2(cxLocal, cyLocal)));
            for (int j = 0; j < 4 && allDefoc; ++j)
            {
                for (int i = 0; i < 4; ++i)
                {
                    ivec2 gq = ivec2(cax0 + bi0.x - 1 + i, cay0 + bi0.y - 1 + j);
                    float tlx = (float(gq.x) + 0.5) * float(TD_CSUB_X) - 0.5 + u_cshift_x;
                    float tly = (float(gq.y) + 0.5) * float(TD_CSUB_Y) - 0.5 + u_cshift_y;
                    int tcx = clamp(max(0, int(floor(tlx))) / TD_CELL_PX, 0, TD_CW - 1);
                    int tcy = clamp(max(0, int(floor(tly))) / TD_CELL_PX, 0, TD_CH - 1);
                    int tBits = int(round(texelFetch(cell_prior, ivec2(tcx, tcy), 0).y));
                    if ((tBits & 2) == 0 || (tBits & 1) != 0)
                    {
                        allDefoc = false;
                        break;
                    }
                }
            }
        }
        if (!allDefoc)
        {
            vec2 cl = clamp(vec2(cxLocal, cyLocal), vec2(0.0), vec2(float(cAw - 1), float(cAh - 1)));
            ivec2 i0 = ivec2(floor(cl));
            ivec2 i1 = min(ivec2(cAw - 1, cAh - 1), i0 + ivec2(1));
            vec2 f = cl - vec2(i0);
            ivec2 pts[4];
            pts[0] = ivec2(cax0 + i0.x, cay0 + i0.y);
            pts[1] = ivec2(cax0 + i1.x, cay0 + i0.y);
            pts[2] = ivec2(cax0 + i0.x, cay0 + i1.y);
            pts[3] = ivec2(cax0 + i1.x, cay0 + i1.y);
            float bw[4];
            bw[0] = (1.0 - f.x) * (1.0 - f.y);
            bw[1] = f.x * (1.0 - f.y);
            bw[2] = (1.0 - f.x) * f.y;
            bw[3] = f.x * f.y;
            vec2 sumD = vec2(0.0);
            float sumW = 0.0;
            for (int t = 0; t < 4; ++t)
            {
                float tlx = (float(pts[t].x) + 0.5) * float(TD_CSUB_X) - 0.5 + u_cshift_x;
                float tly = (float(pts[t].y) + 0.5) * float(TD_CSUB_Y) - 0.5 + u_cshift_y;
                int tcx = clamp(max(0, int(floor(tlx))) / TD_CELL_PX, 0, TD_CW - 1);
                int tcy = clamp(max(0, int(floor(tly))) / TD_CELL_PX, 0, TD_CH - 1);
                int tBits = int(round(texelFetch(cell_prior, ivec2(tcx, tcy), 0).y));
                if ((tBits & 2) != 0 && (tBits & 1) == 0)
                {
                    sumD += bw[t] * texelFetch(coded_delta, pts[t], 0).xy;
                    sumW += bw[t];
                }
            }
            outD = (sumW > TD_NUM_FLOOR) ? (sumD / sumW) : vec2(0.0);
            if (td_is_bad(outD.x)) { outD.x = 0.0; diagFlags |= 1; }
            if (td_is_bad(outD.y)) { outD.y = 0.0; diagFlags |= 1; }
            return outD;
        }
    }
#endif
    if (useCatmull)
    {
        ivec2 i0 = ivec2(floor(vec2(cxLocal, cyLocal)));
        vec4 wx = td_cubic_weights(cxLocal - float(i0.x));
        vec4 wy = td_cubic_weights(cyLocal - float(i0.y));
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 gq = ivec2(cax0 + i0.x - 1 + i, cay0 + i0.y - 1 + j);
                row += wx[i] * texelFetch(coded_delta, gq, 0).xy;
            }
            acc += wy[j] * row;
        }
        outD = acc;
    }
    else
    {
        diagFlags |= 2;
        vec2 cl = clamp(vec2(cxLocal, cyLocal), vec2(0.0), vec2(float(cAw - 1), float(cAh - 1)));
        ivec2 i0 = ivec2(floor(cl));
        ivec2 i1 = min(ivec2(cAw - 1, cAh - 1), i0 + ivec2(1));
        vec2 f = cl - vec2(i0);
        vec2 v00 = texelFetch(coded_delta, ivec2(cax0 + i0.x, cay0 + i0.y), 0).xy;
        vec2 v10 = texelFetch(coded_delta, ivec2(cax0 + i1.x, cay0 + i0.y), 0).xy;
        vec2 v01 = texelFetch(coded_delta, ivec2(cax0 + i0.x, cay0 + i1.y), 0).xy;
        vec2 v11 = texelFetch(coded_delta, ivec2(cax0 + i1.x, cay0 + i1.y), 0).xy;
        vec2 top = v00 + (v10 - v00) * f.x;
        vec2 bot = v01 + (v11 - v01) * f.x;
        outD = top * (1.0 - f.y) + bot * f.y;
    }

    if (td_is_bad(outD.x)) { outD.x = 0.0; diagFlags |= 1; }
    if (td_is_bad(outD.y)) { outD.y = 0.0; diagFlags |= 1; }
    return outD;
}
)GLSL";

	// Inputs: deliv_uv (dW x dH RG32F), coded_delta (cW x cH RG32F).
	// Outputs: out_uv (dW x dH RGBA32F: .xy = outCb/outCr, .z = diagFlags, .w = 0),
	//          out_delta (dW x dH RG32F: .xy = delivDeltaCb/delivDeltaCr).
	extern const char* const kPassChromaApplyYuv = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_DW || p.y >= TD_DH)
    return;

vec2 deliv = td_rec_code2(texelFetch(deliv_uv, p, 0).xy);
int diagFlags = 0;
vec2 delta = td_sample_coded_delta_sited(p, diagFlags);

float outCb = 0.0;
if (td_is_bad(deliv.x))
{
    outCb = 0.0;
    delta.x = 0.0;
    diagFlags |= 1;
}
else if (delta.x != 0.0)
{
    float cand = deliv.x + delta.x;
    if (td_is_bad(cand))
    {
        outCb = deliv.x;
        delta.x = 0.0;
        diagFlags |= 1;
    }
    else
    {
        outCb = cand;
    }
}
else
{
    outCb = deliv.x;
}

float outCr = 0.0;
if (td_is_bad(deliv.y))
{
    outCr = 0.0;
    delta.y = 0.0;
    diagFlags |= 1;
}
else if (delta.y != 0.0)
{
    float cand = deliv.y + delta.y;
    if (td_is_bad(cand))
    {
        outCr = deliv.y;
        delta.y = 0.0;
        diagFlags |= 1;
    }
    else
    {
        outCr = cand;
    }
}
else
{
    outCr = deliv.y;
}

imageStore(out_uv, p, vec4(td_out_code(outCb), td_out_code(outCr), float(diagFlags), 0.0));
#ifndef TD_CH_SKIP_DELIV_DELTA
imageStore(out_delta, p, vec4(delta, 0.0, 0.0));
#endif
)GLSL";

	// Inputs: deliv_rgb (dW x dH RGBA32F), coded_delta (cW x cH RG32F).
	// Outputs: out_rgb (dW x dH RGBA32F: .xyz = unclipped RGB preserving BTB/WTW, .w = diagFlags),
	//          out_delta (dW x dH RG32F).
	extern const char* const kPassChromaApplyRgb = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_DW || p.y >= TD_DH)
    return;

vec3 rgb = texelFetch(deliv_rgb, p, 0).xyz;
int diagFlags = 0;
if (td_is_bad(rgb.x) || td_is_bad(rgb.y) || td_is_bad(rgb.z))
{
    vec3 safeRgb = vec3(
        td_is_bad(rgb.x) ? 0.0 : rgb.x,
        td_is_bad(rgb.y) ? 0.0 : rgb.y,
        td_is_bad(rgb.z) ? 0.0 : rgb.z);
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(safeRgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}
vec2 delta = td_sample_coded_delta_sited(p, diagFlags);

if (delta.x == 0.0 && delta.y == 0.0)
{
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

if (td_is_bad(delta.x) || td_is_bad(delta.y) || td_is_bad(u_kr) || td_is_bad(u_kb) || td_is_bad(u_kg) || !(u_kg > TD_NUM_FLOOR))
{
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

float kR = 2.0 * (1.0 - u_kr);
float kB = 2.0 * (1.0 - u_kb);
float dR = kR * delta.y;
float dB = kB * delta.x;
float dG = -(u_kr * kR / u_kg) * delta.y - (u_kb * kB / u_kg) * delta.x;
vec3 nrgb = rgb + vec3(dR, dG, dB);

if (td_is_bad(nrgb.x) || td_is_bad(nrgb.y) || td_is_bad(nrgb.z))
{
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

imageStore(out_rgb, p, vec4(nrgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
imageStore(out_delta, p, vec4(delta, 0.0, 0.0));
#endif
)GLSL";

	// ---- TD-U1: GPU Cell-Grid Quality & Own-Error Evidence Reduction (AlignedSharpness + NonBlockPictureStep) ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per 16x16 cell).
	// Output quality_cells (TD_CW x TD_CH RGBA32F):
	//   .x = E_cur (grain-corrected M+H energy of current cell)
	//   .y = E_prev_debiased (grain-corrected M+H/beta_HP energy of warped previous cell)
	//   .z = grid-free NonBlockPictureStep (plateau staircase jump + scale-invariant dead-zone deficit)
	//   .w = cell flags (bit0 = trusted & textured & !focusFlagged, bit1 = textured activity class, bit2 = nonFinite)
	extern const char* const kPassQualityEvidenceHeader = R"GLSL(
shared float td_qe_cur_m[256];
shared float td_qe_cur_h[256];
shared float td_qe_prv_m[256];
shared float td_qe_prv_h[256];
shared float td_qe_dot_m[256];
shared float td_qe_dot_h[256];
shared float td_qe_stair_sum[256];
shared float td_qe_stair_cnt[256];
shared float td_qe_px_cnt[256];
shared uint td_qe_bad[256];

float td_qe_white_warp_gain(int b, vec2 mv)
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

float td_qe_spectral_warp_gain(int b, vec2 mv, float curCleanM, float curCleanH)
{
    if (b <= 0 || td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    float betaWhite = td_qe_white_warp_gain(b, mv);
    if (!(TD_GAIN_MID > TD_SOLVE_FLOOR) || !(TD_GAIN_FINE > TD_SOLVE_FLOOR))
        return max(0.05, betaWhite);
    float rWhite = TD_GAIN_FINE / TD_GAIN_MID;
    float r0 = sqrt(rWhite);
    float denM = max(max(TD_SOLVE_FLOOR, TD_MID_TEX_FLOOR), (!td_is_bad(curCleanM) && curCleanM > 0.0) ? curCleanM : 0.0);
    float numH = (!td_is_bad(curCleanH) && curCleanH > 0.0) ? curCleanH : 0.0;
    float rHm = clamp(numH / denM, 0.0, rWhite);
    float phiCub = (rWhite * (rHm + r0) > TD_SOLVE_FLOOR)
        ? ((rHm * (rWhite + r0)) / (rWhite * (rHm + r0)))
        : 1.0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    float phi = sqrt(clamp(phiCub, 0.0, 1.0));
#else
    float phi = clamp(phiCub, 0.0, 1.0);
#endif
    float betaSpec = 1.0 - phi * (1.0 - betaWhite);
    return td_is_bad(betaSpec) ? 1.0 : clamp(betaSpec, 0.05, 1.0);
}

// Exact 1:1 GPU mirror of TdV2::kGrainSplitShrinkageKappa & TdV2::MatchCommonGrainSplitShrinkage (Rule 1).
const float TD_GS_SHRINK_KAPPA = 2.0;

float td_qe_match_common_grain_shrinkage(float cleanBandE, float deltaRetGrainBand)
{
    if (td_is_bad(cleanBandE) || !(cleanBandE > 0.0))
        return 0.0;
    if (td_is_bad(deltaRetGrainBand) || !(deltaRetGrainBand > 0.0))
        return cleanBandE;
    float halfPowerScale = TD_GS_SHRINK_KAPPA * TD_GS_SHRINK_KAPPA;
    float den = cleanBandE + halfPowerScale * deltaRetGrainBand;
    if (!(den > TD_SOLVE_FLOOR))
        return cleanBandE;
    float w = cleanBandE / den;
    return cleanBandE * w * w;
}
)GLSL";

	extern const char* const kPassQualityEvidenceReduce = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool hasPrev = (u_has_prev_bands > 0.5);
float halfLsb = u_half_lsb;
float minBandJump = u_min_band_jump;
float maxBandJump = u_max_band_jump;

bool isOverlayCell = hasPrev && (int(round(texelFetch(motion_meta, cell, 0).x)) == 3);

float sCurM = 0.0, sCurH = 0.0, sPrvM = 0.0, sPrvH = 0.0, sDotM = 0.0, sDotH = 0.0;
float sStair = 0.0, sStairCnt = 0.0, sCnt = 0.0;
uint badFlag = 0u;

// UPG-HIGH-4: Stride across full TD_CELL_PX (never hardcoded 16x16!) for energy accumulation.
int cellX0 = cell.x * TD_CELL_PX;
int cellY0 = cell.y * TD_CELL_PX;
int cellX1 = min(ax1, cellX0 + TD_CELL_PX);
int cellY1 = min(ay1, cellY0 + TD_CELL_PX);
for (int dy = ly; dy < TD_CELL_PX; dy += 16)
{
    int py = cellY0 + dy;
    if (py < ay0 || py >= cellY1) continue;
    for (int dx = lx; dx < TD_CELL_PX; dx += 16)
    {
        int px = cellX0 + dx;
        if (px < ax0 || px >= cellX1) continue;
        ivec2 p = ivec2(px, py);
        vec4 cb = texelFetch(cur_bands, p, 0);
        float cv = td_in_code(texelFetch(cur_clean, p, 0).x);
        if (td_is_bad(cb.y) || td_is_bad(cb.z) || td_is_bad(cv))
        {
            badFlag = 1u;
            continue;
        }
        sCurM += cb.y * cb.y;
        sCurH += cb.z * cb.z;
        sCnt += 1.0;
        if (hasPrev)
        {
            vec4 pb = texelFetch(prev_bands, p, 0);
            if (!td_is_bad(pb.y) && !td_is_bad(pb.z))
            {
                sPrvM += pb.y * pb.y;
                sPrvH += pb.z * pb.z;
                sDotM += cb.y * pb.y;
                sDotH += cb.z * pb.z;
            }
            else
            {
                badFlag = 1u;
            }
        }
    }
}

// UPG-HIGH-4: Exact 1:1 mirror of CPU TdV2NonBlockStepEstimator monotonic 3-px-plateau per-row & per-column
// staircase check (excludes Overlay cells, 1-LSB native ramps, smooth gradients, upscaled frames, & single crisp edges!).
if (!isOverlayCell && lx == 0)
{
    for (int dy = ly; dy < TD_CELL_PX; dy += 16)
    {
        int py = cellY0 + dy;
        if (py < ay0 || py >= cellY1) continue;
        int posCnt = 0, negCnt = 0;
        float posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
        float negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
        for (int px = max(ax0, cellX0); px < cellX1; ++px)
        {
            if (px < ax0 + 3 || px + 2 >= ax1) continue;
            float vm3 = td_in_code(texelFetch(cur_clean, ivec2(px - 3, py), 0).x);
            float vm2 = td_in_code(texelFetch(cur_clean, ivec2(px - 2, py), 0).x);
            float vm1 = td_in_code(texelFetch(cur_clean, ivec2(px - 1, py), 0).x);
            float v0  = td_in_code(texelFetch(cur_clean, ivec2(px, py), 0).x);
            float vp1 = td_in_code(texelFetch(cur_clean, ivec2(px + 1, py), 0).x);
            float vp2 = td_in_code(texelFetch(cur_clean, ivec2(px + 2, py), 0).x);
            if (td_is_bad(vm3) || td_is_bad(vm2) || td_is_bad(vm1) || td_is_bad(v0) || td_is_bad(vp1) || td_is_bad(vp2))
                continue;
            if (!(abs(vm1 - vm2) <= halfLsb && abs(vm2 - vm3) <= halfLsb)) continue;
            float sj = 0.0;
            bool ok = false;
            if (abs(vp1 - v0) <= halfLsb && abs(vp2 - vp1) <= halfLsb) { sj = v0 - vm1; ok = true; }
            else if (px + 3 < ax1)
            {
                float vp3 = td_in_code(texelFetch(cur_clean, ivec2(px + 3, py), 0).x);
                if (!td_is_bad(vp3) && ((v0 - vm1) * (vp1 - v0) >= 0.0) &&
                    abs(vp2 - vp1) <= halfLsb && abs(vp3 - vp2) <= halfLsb)
                {
                    sj = vp1 - vm1; ok = true;
                }
            }
            if (!ok) continue;
            float aj = abs(sj);
            if (aj > minBandJump && aj <= maxBandJump)
            {
                if (sj > 0.0) { posCnt += 1; posSum += aj; posMin = min(posMin, aj); posMax = max(posMax, aj); }
                else          { negCnt += 1; negSum += aj; negMin = min(negMin, aj); negMax = max(negMax, aj); }
            }
        }
        if (posCnt >= 2 && posMax <= 2.0 * posMin) { sStair += posSum; sStairCnt += float(posCnt); }
        if (negCnt >= 2 && negMax <= 2.0 * negMin) { sStair += negSum; sStairCnt += float(negCnt); }
    }
}
if (!isOverlayCell && ly == 0)
{
    for (int dx = lx; dx < TD_CELL_PX; dx += 16)
    {
        int px = cellX0 + dx;
        if (px < ax0 || px >= cellX1) continue;
        int posCnt = 0, negCnt = 0;
        float posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
        float negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
        for (int py = max(ay0, cellY0); py < cellY1; ++py)
        {
            if (py < ay0 + 3 || py + 2 >= ay1) continue;
            float vm3 = td_in_code(texelFetch(cur_clean, ivec2(px, py - 3), 0).x);
            float vm2 = td_in_code(texelFetch(cur_clean, ivec2(px, py - 2), 0).x);
            float vm1 = td_in_code(texelFetch(cur_clean, ivec2(px, py - 1), 0).x);
            float v0  = td_in_code(texelFetch(cur_clean, ivec2(px, py), 0).x);
            float vp1 = td_in_code(texelFetch(cur_clean, ivec2(px, py + 1), 0).x);
            float vp2 = td_in_code(texelFetch(cur_clean, ivec2(px, py + 2), 0).x);
            if (td_is_bad(vm3) || td_is_bad(vm2) || td_is_bad(vm1) || td_is_bad(v0) || td_is_bad(vp1) || td_is_bad(vp2))
                continue;
            if (!(abs(vm1 - vm2) <= halfLsb && abs(vm2 - vm3) <= halfLsb)) continue;
            float sj = 0.0;
            bool ok = false;
            if (abs(vp1 - v0) <= halfLsb && abs(vp2 - vp1) <= halfLsb) { sj = v0 - vm1; ok = true; }
            else if (py + 3 < ay1)
            {
                float vp3 = td_in_code(texelFetch(cur_clean, ivec2(px, py + 3), 0).x);
                if (!td_is_bad(vp3) && ((v0 - vm1) * (vp1 - v0) >= 0.0) &&
                    abs(vp2 - vp1) <= halfLsb && abs(vp3 - vp2) <= halfLsb)
                {
                    sj = vp1 - vm1; ok = true;
                }
            }
            if (!ok) continue;
            float aj = abs(sj);
            if (aj > minBandJump && aj <= maxBandJump)
            {
                if (sj > 0.0) { posCnt += 1; posSum += aj; posMin = min(posMin, aj); posMax = max(posMax, aj); }
                else          { negCnt += 1; negSum += aj; negMin = min(negMin, aj); negMax = max(negMax, aj); }
            }
        }
        if (posCnt >= 2 && posMax <= 2.0 * posMin) { sStair += posSum; sStairCnt += float(posCnt); }
        if (negCnt >= 2 && negMax <= 2.0 * negMin) { sStair += negSum; sStairCnt += float(negCnt); }
    }
}

td_qe_cur_m[tid] = sCurM;
td_qe_cur_h[tid] = sCurH;
td_qe_prv_m[tid] = sPrvM;
td_qe_prv_h[tid] = sPrvH;
td_qe_dot_m[tid] = sDotM;
td_qe_dot_h[tid] = sDotH;
td_qe_stair_sum[tid] = sStair;
td_qe_stair_cnt[tid] = sStairCnt;
td_qe_px_cnt[tid] = sCnt;
td_qe_bad[tid] = badFlag;
memoryBarrierShared();
barrier();

for (int stride = 128; stride > 0; stride >>= 1)
{
    if (tid < stride)
    {
        td_qe_cur_m[tid] += td_qe_cur_m[tid + stride];
        td_qe_cur_h[tid] += td_qe_cur_h[tid + stride];
        td_qe_prv_m[tid] += td_qe_prv_m[tid + stride];
        td_qe_prv_h[tid] += td_qe_prv_h[tid + stride];
        td_qe_dot_m[tid] += td_qe_dot_m[tid + stride];
        td_qe_dot_h[tid] += td_qe_dot_h[tid + stride];
        td_qe_stair_sum[tid] += td_qe_stair_sum[tid + stride];
        td_qe_stair_cnt[tid] += td_qe_stair_cnt[tid + stride];
        td_qe_px_cnt[tid] += td_qe_px_cnt[tid + stride];
        td_qe_bad[tid] |= td_qe_bad[tid + stride];
    }
    memoryBarrierShared();
    barrier();
}

float rawSumCurM = td_qe_cur_m[0];
float rawSumCurH = td_qe_cur_h[0];
memoryBarrierShared();
barrier();

// Parallel 256-thread reduction of frameMaxCurG and frameMaxPrvG across eligible cells (zero extra shmem bytes).
float localMaxCurG = 0.0;
float localMaxPrvG = 0.0;
if (hasPrev)
{
    int totalCells = TD_CW * TD_CH;
    for (int ci = tid; ci < totalCells; ci += 256)
    {
        int ccy = ci / TD_CW;
        int ccx = ci - ccy * TD_CW;
        int cx0 = max(ax0, ccx * TD_CELL_PX);
        int cx1 = min(ax1, (ccx + 1) * TD_CELL_PX);
        int cy0 = max(ay0, ccy * TD_CELL_PX);
        int cy1 = min(ay1, (ccy + 1) * TD_CELL_PX);
        if (cx1 <= cx0 || cy1 <= cy0)
            continue;
        ivec2 oc = ivec2(ccx, ccy);
        vec2 omm = texelFetch(motion_meta, oc, 0).xy;
        vec2 omv = texelFetch(motion_vec, oc, 0).xy;
        if (!(omm.y >= 0.5) || td_is_bad(omv.x) || td_is_bad(omv.y))
            continue;
        vec4 op = texelFetch(cell_prior, oc, 0);
        if ((int(round(op.y)) & 3) != 0)
            continue;
        float ogv = (!td_is_bad(op.x) && op.x > 0.0) ? op.x : 0.0;
        float opgv = ogv;
#if defined(TD_HAS_PREV_CELL_PRIOR) && TD_HAS_PREV_CELL_PRIOR
        float opp = texelFetch(prev_cell_prior, oc, 0).x;
        opgv = (!td_is_bad(opp) && opp > 0.0) ? opp : 0.0;
#endif
        localMaxCurG = max(localMaxCurG, ogv);
        localMaxPrvG = max(localMaxPrvG, opgv);
    }
}
td_qe_cur_m[tid] = localMaxCurG;
td_qe_cur_h[tid] = localMaxPrvG;
memoryBarrierShared();
barrier();

for (int stride = 128; stride > 0; stride >>= 1)
{
    if (tid < stride)
    {
        td_qe_cur_m[tid] = max(td_qe_cur_m[tid], td_qe_cur_m[tid + stride]);
        td_qe_cur_h[tid] = max(td_qe_cur_h[tid], td_qe_cur_h[tid + stride]);
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float frameMaxCurG = td_qe_cur_m[0];
    float frameMaxPrvG = td_qe_cur_h[0];
    float cnt = td_qe_px_cnt[0];
    if (cnt <= 0.5 || td_qe_bad[0] != 0u)
    {
        imageStore(quality_cells, cell, vec4(0.0, 0.0, 0.0, (td_qe_bad[0] != 0u) ? 4.0 : 0.0));
        return;
    }
    float invC = 1.0 / cnt;
    float eCurM = rawSumCurM * invC;
    float eCurH = rawSumCurH * invC;
    float ePrvM = td_qe_prv_m[0] * invC;
    float ePrvH = td_qe_prv_h[0] * invC;

    vec4 priorT = texelFetch(cell_prior, cell, 0);
    float retGVar = (!td_is_bad(priorT.x) && priorT.x > 0.0) ? priorT.x : 0.0;
    int focusBits = int(round(priorT.y));
    bool focusFlagged = ((focusBits & 3) != 0);

    float gM = retGVar * TD_GAIN_MID;
    float gH = retGVar * TD_GAIN_FINE;
    float prevRetGVar = retGVar;
#if defined(TD_HAS_PREV_CELL_PRIOR) && TD_HAS_PREV_CELL_PRIOR
    if (hasPrev)
    {
        float pPriorX = texelFetch(prev_cell_prior, cell, 0).x;
        prevRetGVar = (!td_is_bad(pPriorX) && pPriorX > 0.0) ? pPriorX : 0.0;
    }
#endif
    float prevGM = prevRetGVar * TD_GAIN_MID;
    float prevGH = prevRetGVar * TD_GAIN_FINE;
    float cleanCurPostM = max(0.0, eCurM - gM);
    float cleanCurPostH = max(0.0, eCurH - gH);
    float cleanCurAll = cleanCurPostM + cleanCurPostH;

    float betaWhiteM = 1.0;
    float betaWhiteH = 1.0;
    float betaMp = 1.0;
    float betaHp = 1.0;
    bool mvTrusted = false;
    if (hasPrev)
    {
        vec2 mm = texelFetch(motion_meta, cell, 0).xy;
        vec2 mv = texelFetch(motion_vec, cell, 0).xy;
        mvTrusted = (mm.y >= 0.5) && !td_is_bad(mv.x) && !td_is_bad(mv.y);
        if (mvTrusted)
        {
            betaWhiteM = max(0.05, td_qe_white_warp_gain(1, mv));
            betaWhiteH = max(0.05, td_qe_white_warp_gain(2, mv));
            betaMp = td_qe_spectral_warp_gain(1, mv, cleanCurPostM, cleanCurPostH);
            betaHp = td_qe_spectral_warp_gain(2, mv, cleanCurPostM, cleanCurPostH);
        }
    }
    float prevWarpGM = betaWhiteM * prevGM;
    float prevWarpGH = betaWhiteH * prevGH;
    float cleanPrvM = hasPrev ? (max(0.0, ePrvM - prevWarpGM) / betaMp) : 0.0;
    float cleanPrvH = hasPrev ? (max(0.0, ePrvH - prevWarpGH) / betaHp) : 0.0;

    float shrunkCurG = max(0.0, frameMaxCurG - retGVar);
    float shrunkPrvG = max(0.0, frameMaxPrvG - prevRetGVar);
    float curFloorM = max(TD_MID_TEX_FLOOR, TD_GS_SHRINK_KAPPA * shrunkCurG * TD_GAIN_MID);
    float prvFloorM = max(TD_MID_TEX_FLOOR, TD_GS_SHRINK_KAPPA * shrunkPrvG * TD_GAIN_MID);
    float curFloorH = max(TD_FINE_TEX_FLOOR, TD_GS_SHRINK_KAPPA * shrunkCurG * TD_GAIN_FINE);
    float prvFloorH = max(TD_FINE_TEX_FLOOR, TD_GS_SHRINK_KAPPA * shrunkPrvG * TD_GAIN_FINE);

    float nEffM = max(1.0, cnt / TD_QE_CORR_AREA_M);
    float nEffH = max(1.0, cnt / TD_QE_CORR_AREA_H);
    float dotM = hasPrev ? (td_qe_dot_m[0] * invC) : 0.0;
    float dotH = hasPrev ? (td_qe_dot_h[0] * invC) : 0.0;
    float seM = hasPrev ? sqrt(max(0.0, eCurM * ePrvM) / nEffM) : 0.0;
    float seH = hasPrev ? sqrt(max(0.0, eCurH * ePrvH) / nEffH) : 0.0;
    bool useM = hasPrev && (cleanCurPostM > curFloorM) && (cleanPrvM > prvFloorM) && (dotM > max(TD_MID_TEX_FLOOR, 2.0 * seM));
    bool useH = hasPrev && (cleanCurPostH > curFloorH) && (cleanPrvH > prvFloorH) && (dotH > max(TD_FINE_TEX_FLOOR, 2.0 * seH));
    bool isCoherent = useM || useH;

    float cleanCurMatchedM = td_qe_match_common_grain_shrinkage(cleanCurPostM, max(0.0, prevGM - gM));
    float cleanPrvMatchedM = td_qe_match_common_grain_shrinkage(cleanPrvM, max(0.0, gM - prevGM));
    float cleanCurMatchedH = td_qe_match_common_grain_shrinkage(cleanCurPostH, max(0.0, prevGH - gH));
    float cleanPrvMatchedH = td_qe_match_common_grain_shrinkage(cleanPrvH, max(0.0, gH - prevGH));

    float selCur = isCoherent ? ((useM ? cleanCurMatchedM : 0.0) + (useH ? cleanCurMatchedH : 0.0)) : cleanCurAll;
    float selPrv = isCoherent ? ((useM ? cleanPrvMatchedM : 0.0) + (useH ? cleanPrvMatchedH : 0.0)) : 0.0;
    float selFloor = (useM ? TD_MID_TEX_FLOOR : 0.0) + (useH ? TD_FINE_TEX_FLOOR : 0.0);

    // Strictly monotonic staircase step estimate (zero bogus E_H/E_M band-ratio dzStep).
    float stepEst = (td_qe_stair_cnt[0] > 0.5) ? (td_qe_stair_sum[0] / td_qe_stair_cnt[0]) : 0.0;

    int flags = 0;
    if (cleanCurAll > TD_ACT_TEX_FLOOR)
        flags |= 2;
    if (hasPrev && mvTrusted && !focusFlagged && isCoherent && selCur > selFloor && selPrv > selFloor)
        flags |= 1;
    imageStore(quality_cells, cell, vec4(selCur, selPrv, stepEst, float(flags)));
}
)GLSL";


} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
