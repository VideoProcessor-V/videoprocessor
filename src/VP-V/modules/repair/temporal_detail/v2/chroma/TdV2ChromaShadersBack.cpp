// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 Chroma GPU Shaders (Back) — Pass C2EB-Reduce, C2B Merge/Solve, C3 Blend/Bound, C4 Guard/Smooth/LM-Only, LeanDiag, Summary, AnchorVeto, EB-Hist.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>

namespace TdV2
{
namespace Gpu
{
	namespace ChromaShaders
	{
		// ---- PASS C2EB-REDUCE (OPT-4): Parallel (6 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + tau^2 ----
		// Dispatch: 6 x 2 x 1 workgroups of 16x16 threads (slot = gl_WorkGroupID.x = b*2+ac, chIdx = gl_WorkGroupID.y).
		// Output: eb_prior (6 x 2 RGBA32F): x = b*2 + ac, y = chIdx (0=Cb, 1=Cr); .x = U_j, .y = tau^2, .z = validCnt, .w = 0.0.
		extern const char* const kPassChromaEbPriorHeader = R"GLSL(
#define TD_EB_TILES ((TD_CW * TD_CH + 255) / 256)
shared uint td_ceb_hist[256];
shared float td_ceb_r0[256];
shared float td_ceb_r1[256];
shared float td_ceb_r2[256];
shared float td_ceb_r3[256];
shared float td_ceb_r4[256];
shared uint td_ceb_u0[256];
shared uint td_ceb_u1[256];
shared uint td_ceb_cfg[8];
shared float td_ceb_mean_raw;
shared float td_ceb_tau_out;
shared float td_ceb_p1cnt;
shared float td_ceb_sum_se;
shared float td_ceb_pos_sum;
shared float td_ceb_pos_cnt;
)GLSL";

		extern const char* const kPassChromaEbPriorReduce = R"GLSL(
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int slot = int(gl_WorkGroupID.x);
int chIdx = int(gl_WorkGroupID.y);
int refSlot = slot / 6;
int subSlot = slot % 6;
int b = subSlot / 2;
int ac = subSlot & 1;
int scratchRowBase = (refSlot * 2 + chIdx) * TD_CH;
int targetTag = ac + 1;
int totalCells = TD_CW * TD_CH;

td_ceb_hist[tid] = 0u;
memoryBarrierShared();
barrier();

float locSumRaw = 0.0;
float locSumSe = 0.0;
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
        vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, scratchRowBase + cy), 0);
        if (int(round(ev.w)) == targetTag)
        {
            locSumRaw += ev.y;
            locSumSe += ev.z;
            locCnt += 1.0;
            float xv = max(0.0, ev.x);
            if (xv > 0.0) { locPosSum += xv; locPosCnt += 1.0; }
            uint bits = floatBitsToUint(xv) & 0x7FFFFFFFu;
            atomicAdd(td_ceb_hist[bits >> 24u], 1u);
        }
    }
}
td_ceb_r0[tid] = locSumRaw;
td_ceb_r1[tid] = locSumSe;
td_ceb_r2[tid] = locCnt;
td_ceb_r3[tid] = locPosSum;
td_ceb_r4[tid] = locPosCnt;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0;
    for (int i = 0; i < 16; ++i) { s0 += td_ceb_r0[ro + i]; s1 += td_ceb_r1[ro + i]; s2 += td_ceb_r2[ro + i]; s3 += td_ceb_r3[ro + i]; s4 += td_ceb_r4[ro + i]; }
    td_ceb_r0[ro] = s0; td_ceb_r1[ro] = s1; td_ceb_r2[ro] = s2; td_ceb_r3[ro] = s3; td_ceb_r4[ro] = s4;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float totRaw = 0.0, totSe = 0.0, p1Cnt = 0.0, totPosSum = 0.0, totPosCnt = 0.0;
    for (int r = 0; r < 16; ++r)
    {
        totRaw += td_ceb_r0[r * 16]; totSe += td_ceb_r1[r * 16]; p1Cnt += td_ceb_r2[r * 16];
        totPosSum += td_ceb_r3[r * 16]; totPosCnt += td_ceb_r4[r * 16];
    }
    uint nU = uint(max(0, int(round(p1Cnt))));
    td_ceb_p1cnt = p1Cnt;
    td_ceb_sum_se = totSe;
    td_ceb_pos_sum = totPosSum;
    td_ceb_pos_cnt = totPosCnt;
    td_ceb_mean_raw = (p1Cnt > 0.5) ? (totRaw / p1Cnt) : 0.0;
    td_ceb_tau_out = 0.0;
    td_ceb_cfg[5] = nU;
    td_ceb_cfg[6] = 0u;
    td_ceb_cfg[7] = 0u;
    if (nU == 0u)
    {
        td_ceb_cfg[0] = 0u; td_ceb_cfg[1] = 0u; td_ceb_cfg[2] = 0u; td_ceb_cfg[3] = 0u; td_ceb_cfg[4] = 2u;
    }
    else
    {
        // Wave-A noct120 zero-prior fix: exact 50th-percentile median ONLY (zero Q3/posMean positive-tail fabrication; 1:1 CPU).
        uint kLo = (nU - 1u) / 2u;
        uint kHi = nU / 2u;
        uint acc = 0u;
        uint bLo = 0u, bHi = 0u, rLo = 0u, rHi = 0u;
        bool fLo = false, fHi = false;
        for (uint i = 0u; i < 256u; ++i)
        {
            uint h = td_ceb_hist[i];
            if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
            if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
            acc += h;
        }
        td_ceb_cfg[0] = bLo << 24u;
        td_ceb_cfg[1] = bHi << 24u;
        td_ceb_cfg[2] = rLo;
        td_ceb_cfg[3] = rHi;
        td_ceb_cfg[4] = (bLo == bHi) ? 0u : 1u;
    }
}
memoryBarrierShared();
barrier();

// Carbon LOW-3: Keep ALL barriers strictly workgroup-uniform (zero `break` inside barrier loop; mirrors Luma p2eb!).
float meanRaw = td_ceb_mean_raw;
for (int pass = 1; pass <= 3; ++pass)
{
    uint state = td_ceb_cfg[4];
    bool needTau = (pass == 1) && (td_ceb_cfg[5] >= 2u);
    bool needScan = (state != 2u) || needTau;
    uint shift = uint((3 - pass) * 8);
    uint mask = 0xFFFFFFFFu << (shift + 8u);
    uint prefLo = td_ceb_cfg[0];
    uint prefHi = td_ceb_cfg[1];

    if (needScan && state == 0u)
        td_ceb_hist[tid] = 0u;
    memoryBarrierShared();
    barrier();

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
                vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, scratchRowBase + cy), 0);
                if (int(round(ev.w)) == targetTag)
                {
                    if (needTau) { float dr = ev.y - meanRaw; locM2 += dr * dr; }
                    if (state == 0u)
                    {
                        uint bits = floatBitsToUint(max(0.0, ev.x)) & 0x7FFFFFFFu;
                        if ((bits & mask) == prefLo)
                            atomicAdd(td_ceb_hist[(bits >> shift) & 255u], 1u);
                    }
                    else if (state == 1u)
                    {
                        uint bits = floatBitsToUint(max(0.0, ev.x)) & 0x7FFFFFFFu;
                        if ((bits & mask) == prefLo) locMaxLo = max(locMaxLo, bits);
                        if ((bits & mask) == prefHi) locMinHi = min(locMinHi, bits);
                    }
                }
            }
        }
        if (needTau) td_ceb_r0[tid] = locM2;
        if (state == 1u) { td_ceb_u0[tid] = locMaxLo; td_ceb_u1[tid] = locMinHi; }
    }
    memoryBarrierShared();
    barrier();

    if (needScan && (needTau || state == 1u) && lx == 0)
    {
        int ro = ly * 16;
        if (needTau)
        {
            float sm = 0.0;
            for (int i = 0; i < 16; ++i) sm += td_ceb_r0[ro + i];
            td_ceb_r0[ro] = sm;
        }
        if (state == 1u)
        {
            uint mx = 0u, mn = 0xFFFFFFFFu;
            for (int i = 0; i < 16; ++i) { mx = max(mx, td_ceb_u0[ro + i]); mn = min(mn, td_ceb_u1[ro + i]); }
            td_ceb_u0[ro] = mx; td_ceb_u1[ro] = mn;
        }
    }
    memoryBarrierShared();
    barrier();

    if (needScan && tid == 0)
    {
        if (needTau)
        {
            float totM2 = 0.0;
            for (int r = 0; r < 16; ++r) totM2 += td_ceb_r0[r * 16];
            float p1Cnt = td_ceb_p1cnt;
            float varRaw = max(0.0, totM2 / (p1Cnt - 1.0));
            float meanSe = td_ceb_sum_se / p1Cnt;
            td_ceb_tau_out = max(0.0, varRaw - meanSe);
        }
        if (state == 1u)
        {
            uint gMax = 0u, gMin = 0xFFFFFFFFu;
            for (int r = 0; r < 16; ++r) { gMax = max(gMax, td_ceb_u0[r * 16]); gMin = min(gMin, td_ceb_u1[r * 16]); }
            td_ceb_cfg[6] = gMax; td_ceb_cfg[7] = gMin; td_ceb_cfg[4] = 2u;
        }
        else if (state == 0u)
        {
            uint kLo = td_ceb_cfg[2]; uint kHi = td_ceb_cfg[3];
            uint acc = 0u, bLo = 0u, bHi = 0u, rLo = 0u, rHi = 0u;
            bool fLo = false, fHi = false;
            for (uint i = 0u; i < 256u; ++i)
            {
                uint h = td_ceb_hist[i];
                if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
                if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
                acc += h;
            }
            uint newLo = prefLo | (bLo << shift);
            uint newHi = prefLo | (bHi << shift);
            td_ceb_cfg[0] = newLo; td_ceb_cfg[1] = newHi;
            td_ceb_cfg[2] = rLo; td_ceb_cfg[3] = rHi;
            if (pass == 3) { td_ceb_cfg[6] = newLo; td_ceb_cfg[7] = newHi; td_ceb_cfg[4] = 2u; }
            else if (bLo != bHi) { td_ceb_cfg[4] = 1u; }
        }
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float outU = (td_ceb_cfg[5] >= 1u)
        ? (0.5 * (uintBitsToFloat(td_ceb_cfg[6]) + uintBitsToFloat(td_ceb_cfg[7])))
        : 0.0;
    imageStore(eb_prior, ivec2(slot, chIdx), vec4(max(0.0, outU), td_ceb_tau_out, td_ceb_p1cnt, 0.0));
}
)GLSL";

		// ---- PASS C2B: Chan-Pebay Merge + Blind A1/A2/A2e/A3 + EB Shrinkage + Active-Set Solve (Cb & Cr) ----
		// PROD-GPU-PERF-16: Parallelize chIdx across gl_GlobalInvocationID.y (2*TD_CH rows) so FXC cs_5_0
		// compiles 1 channel loop (3 bands) instead of 2x3 = 6 unrolled Cholesky solvers (~15x faster FXC compile!).
		extern const char* const kPassChromaMergeSolvePart1 = R"GLSL(
int chIdx = int(gl_GlobalInvocationID.y) / TD_CH;
ivec2 cell = ivec2(int(gl_GlobalInvocationID.x), int(gl_GlobalInvocationID.y) % TD_CH);
if (chIdx >= 2 || cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
int hPoolR = int(round(u_pool_r_h));
int estMode = int(round(u_estimator));
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool enableEb = (u_enable_eb > 0.5);
bool useA2ePrior = (u_use_a2e_prior > 0.5);
bool coarseOnly = (u_coarse_only > 0.5);
bool realTimeLmOnly = (u_realtime_lm_only > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
bool focusChange = ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0);
bool isDefocused = ((expFocusBits & 2) != 0);
float bokehFocusConf = isDefocused ? 0.0 : 1.0;
bool bokehSkipH = ((ogMeta & 8) != 0);
bool focusMapNonFin = false;
#if defined(TD_USE_CHROMA_FOCUS_MAP) && TD_USE_CHROMA_FOCUS_MAP
{
    vec4 fm = texelFetch(ch_focus_map, cell, 0);
    if (fm.x > 0.5) focusChange = true;
    if (fm.w > 0.5) focusMapNonFin = true;
    if (!isDefocused && !focusMapNonFin)
        bokehFocusConf = clamp(fm.y, 0.0, 1.0);
    else
        bokehFocusConf = 0.0;
    if (bokehFocusConf <= TD_NUM_FLOOR) bokehSkipH = true;
}
#endif
bool isFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);

int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFinite = ((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0) || focusMapNonFin;
bool cellStepScaleBad = false;
bool cellSingular = false;
bool cellSingleRefA2 = false;

for (int k = 0; k < K; ++k)
{
    if (texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z > 0.5)
        cellNonFinite = true;
}

float rawGvCb = priorTexel.x;
float rawGvCr = (u_cell_prior_has_cr_grain > 0.5) ? priorTexel.w : priorTexel.x;
float retGVar[2];
retGVar[0] = 0.0;
retGVar[1] = 0.0;
if (td_is_bad(rawGvCb) || rawGvCb < 0.0) cellNonFinite = true;
else retGVar[0] = rawGvCb;
if (td_is_bad(rawGvCr) || rawGvCr < 0.0) cellNonFinite = true;
else retGVar[1] = rawGvCr;

float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? priorTexel.z : 1.0;
float cellStepScale = 0.0;
if (td_is_bad(rawStepScale) || !(rawStepScale > 0.0)) { cellNonFinite = true; cellStepScaleBad = true; }
else cellStepScale = clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
float cellStepScaleSq = cellStepScale * cellStepScale;

// MED-1: 1x1 own-cell grain variance gated by u_has_clean_split > 0.5,
// matching CPU TdV2Chroma.cpp (MED-3) and GPU Pass 2A (TdV2ChromaShadersFront.cpp).
vec3 ogCell = texelFetch(cell_own_grain, cell, 0).xyz;
vec2 ownGrainVar = (u_has_clean_split > 0.5 && ogCell.z > 0.5)
    ? max(vec2(0.0), ogCell.xy / ogCell.z)
    : vec2(0.0);
)GLSL";

		extern const char* const kPassChromaMergeSolvePart2a = R"GLSL(
{
    vec4 bandW[3];
    bandW[0] = vec4(0.0); bandW[1] = vec4(0.0); bandW[2] = vec4(0.0);
    // PROD-GPU-BUG-18: Classify activity (flat vs textured) BEFORE unsplit Projection-IR grain estimation (TdV2Chroma.h:3637).
    float chRetGVar = retGVar[chIdx];
    float chOwnGVar = (chIdx == 0) ? ownGrainVar.x : ownGrainVar.y;
    float mVarCell = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                                  : max(0.0, texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float hVarCell = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                                  : max(0.0, texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float cleanTexMH = max(0.0, mVarCell - chRetGVar * TD_GAIN_MID * u_psd_mid) +
                       max(0.0, hVarCell - chRetGVar * TD_GAIN_FINE * u_psd_fine);
    int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
    if (!cellNonFinite && u_has_clean_split < 0.5 && chRetGVar <= TD_NUM_FLOOR && !coarseOnly && !isFace && !focusChange && !isDefocused)
    {
        float rawProjIr = td_chroma_unsplit_proj_ir(cell, chIdx, K, hPoolR);
        float projGate = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, rawProjIr);
        chRetGVar = rawProjIr * projGate;
    }

    bool refBlurrierM0 = false;
    bool refBlurrierM1 = false;
    bool refBlurrierM2 = false;
    bool refBlurrierPoolM0 = false;
    bool refBlurrierPoolM1 = false;
    bool refBlurrierPoolM2 = false;
    bool hAttM0 = false;
    bool hAttM1 = false;
    bool hAttM2 = false;
    float ownNmPoolRef = 0.0;
    float effBlurNoiseMPool = 2.0 * TD_BASE_QUANT_VAR;
    float ownCM[3][3];
    for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCM[oi][oj] = 0.0;
    bool hasOwnCM = false;
    if (!coarseOnly)
    {
        vec4 mT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, cell.y), 0)
                                : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, cell.y), 0);
        if (mT0.x > 0.5)
        {
            ownNmPoolRef = mT0.x;
            vec4 mT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
            vec4 mT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
            float invNm = 1.0 / mT0.x;
            vec3 ownDm = vec3(
                max(0.0, mT1.x * invNm + mT0.y * mT0.y),
                max(0.0, mT1.w * invNm + mT0.z * mT0.z),
                max(0.0, mT2.y * invNm + mT0.w * mT0.w));
            ownCM[0][0] = ownDm.x; ownCM[1][1] = ownDm.y; ownCM[2][2] = ownDm.z;
            ownCM[0][1] = mT1.y * invNm + mT0.y * mT0.z; ownCM[1][0] = ownCM[0][1];
            ownCM[0][2] = mT1.z * invNm + mT0.y * mT0.w; ownCM[2][0] = ownCM[0][2];
            ownCM[1][2] = mT2.x * invNm + mT0.z * mT0.w; ownCM[2][1] = ownCM[1][2];
            hasOwnCM = true;
            if (estMode != 1)
            {
                vec4 chRefEM0 = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
                vec4 chRefEH0 = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
                float effChRetGM = chRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, chOwnGVar + chRetGVar);
                float gTermM = effChRetGM * TD_GAIN_MID * u_psd_mid;
                float gTermHM = effChRetGM * TD_GAIN_FINE * u_psd_fine;
                float effBlurNoiseChM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
                effBlurNoiseMPool = effBlurNoiseChM;
                float qMarginM = effBlurNoiseChM * TD_GAIN_MID * cellStepScaleSq;
                float qMarginHM = effBlurNoiseChM * TD_GAIN_FINE * cellStepScaleSq;
                float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
                float curCleanHChM = max(0.0, chRefEH0.w - gTermHM);
                bool asym2bInit = (u_enable_asym_blind_c > 0.5);
                vec3 ownDh2b = vec3(0.0);
                if (asym2bInit)
                {
                    vec4 hT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, cell.y), 0)
                                            : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                    if (hT0.x > 0.5)
                    {
                        vec4 hT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                        vec4 hT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                        float invNh = 1.0 / hT0.x;
                        ownDh2b = vec3(
                            max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                            max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                            max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                    }
                }
                vec2 cSubVec2b = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM0 = td_band_warp_gain(1, mvC0), wgH0 = td_band_warp_gain(2, mvC0);
                    bool hAtt0 = (max(0.0, chRefEH0.x - gTermHM) < wgH0 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.x - wgH0 * chRefEH0.w) - ownDh2b.x) <= qMarginHM));
                    hAttM0 = hAtt0;
                    refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
                }
                if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM1 = td_band_warp_gain(1, mvC1), wgH1 = td_band_warp_gain(2, mvC1);
                    bool hAtt1 = (max(0.0, chRefEH0.y - gTermHM) < wgH1 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.y - wgH1 * chRefEH0.w) - ownDh2b.y) <= qMarginHM));
                    hAttM1 = hAtt1;
                    refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
                }
                if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM2 = td_band_warp_gain(1, mvC2), wgH2 = td_band_warp_gain(2, mvC2);
                    bool hAtt2 = (max(0.0, chRefEH0.z - gTermHM) < wgH2 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.z - wgH2 * chRefEH0.w) - ownDh2b.z) <= qMarginHM));
                    hAttM2 = hAtt2;
                    refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
                }
            }
        }
    }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2a2 = R"GLSL(
    // R2-P4: Loop {M, H, L} so b == 1 populates !hasOwnCM refBlurrierM and refBlurrierPoolM before b == 2 and b == 0 read them (1:1 CPU/C2-EB-PREP).
    for (int bOrd = 0; bOrd < 3; ++bOrd)
    {
        int b = (bOrd == 0) ? 1 : ((bOrd == 1) ? 2 : 0);
        if (realTimeLmOnly && b == 2)
        {
            bandW[2] = vec4(0.0);
            vec4 diagZero = vec4(0.0, 0.0, 0.0, cellNonFinite ? -2.0 : (focusChange ? -1.0 : 0.0));
            if (chIdx == 0) imageStore(cell_diag_cb, ivec2(2 * TD_CW + cell.x, cell.y), diagZero);
            else            imageStore(cell_diag_cr, ivec2(2 * TD_CW + cell.x, cell.y), diagZero);
            continue;
        }
        int centerMask = 0;
        for (int kk = 0; kk < K; ++kk)
        {
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
        int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
        float nPool = 0.0;
        vec3 muPool = vec3(0.0);
        float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
        float poolCurESum = 0.0;
        vec3 poolRefESum = vec3(0.0);
        float poolECnt = 0.0;
        float poolGrainSum = 0.0;
        float poolGrainCnt = 0.0;
        bool hasOwnStats = false;
        vec3 ownDiag = vec3(0.0);
        float ownN = 0.0;
        float centerTrace = 0.0;

        if (centerMask != 0)
        {
            {
                vec4 cT0 = (chIdx == 0)
                    ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, cell.y), 0)
                    : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, cell.y), 0);
                if (cT0.x > 0.5)
                {
                    vec4 cT1 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
                    vec4 cT2 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                    float invC0 = 1.0 / cT0.x;
                    ownDiag = vec3(
                        max(0.0, cT1.x * invC0 + cT0.y * cT0.y),
                        max(0.0, cT1.w * invC0 + cT0.z * cT0.z),
                        max(0.0, cT2.y * invC0 + cT0.w * cT0.w));
                    ownN = cT0.x;
                    hasOwnStats = true;
                    if ((centerMask & 1) != 0) centerTrace += ownDiag.x;
                    if ((centerMask & 2) != 0) centerTrace += ownDiag.y;
                    if ((centerMask & 4) != 0) centerTrace += ownDiag.z;
                }
            }
            float centerGateScale = max(centerTrace, TD_BASE_QUANT_VAR * td_band_gain(b));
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
                    vec4 t0 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, ncy), 0);
                    float nc = t0.x;
                    if (nc <= 0.5) continue;
                    vec4 t2full = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                    int nbrMask = int(round(t2full.w));
                    if ((nbrMask & centerMask) != centerMask) continue;
                    vec3 muc = t0.yzw;
                    vec4 t1 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                    vec2 t2 = t2full.xy;
                    if (!coarseOnly && b != 1 && (dx != 0 || dy != 0) && hasOwnStats)
                    {
                        float invNc = 1.0 / nc;
                        float nTr = 0.0;
                        if ((centerMask & 1) != 0) nTr += max(0.0, t1.x * invNc + muc.x * muc.x);
                        if ((centerMask & 2) != 0) nTr += max(0.0, t1.w * invNc + muc.y * muc.y);
                        if ((centerMask & 4) != 0) nTr += max(0.0, t2.y * invNc + muc.z * muc.z);
                        if (nTr > 9.0 * centerGateScale) continue;
                    }
                    {
                        vec4 nPtC2b = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
                        float nRawG2b = (chIdx == 0) ? nPtC2b.x : ((u_cell_prior_has_cr_grain > 0.5) ? nPtC2b.w : nPtC2b.x);
                        float nBaseRetG2b = (td_is_bad(nRawG2b) || nRawG2b < 0.0) ? 0.0 : nRawG2b;
                        float cBaseRetG2b = retGVar[chIdx];
                        float nBandGC2b = 0.0;
                        if (u_has_clean_split > 0.5 || cBaseRetG2b > TD_NUM_FLOOR || nBaseRetG2b > TD_NUM_FLOOR)
                        {
                            vec3 nOgC2b = texelFetch(cell_own_grain, ivec2(ncx, ncy), 0).xyz;
                            float nOwnGC2b = (u_has_clean_split > 0.5 && nOgC2b.z > 0.5) ? max(0.0, ((chIdx == 0) ? nOgC2b.x : nOgC2b.y) / nOgC2b.z) : 0.0;
                            float nGGC2b = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, nOwnGC2b + nBaseRetG2b);
                            nBandGC2b = (b == 0)
                                ? td_eff_low_band_base_grain_var(nBaseRetG2b, nOwnGC2b, TD_GAIN_LOW, nGGC2b, u_has_clean_split > 0.5)
                                : (nBaseRetG2b * nGGC2b);
                        }
                        else
                        {
                            float cGG2b = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, chOwnGVar + chRetGVar);
                            nBandGC2b = (b == 0)
                                ? td_eff_low_band_base_grain_var(chRetGVar, chOwnGVar, TD_GAIN_LOW, cGG2b, u_has_clean_split > 0.5)
                                : (chRetGVar * cGG2b);
                        }
                        poolGrainSum += nc * nBandGC2b;
                        poolGrainCnt += nc;
                    }
                    if (b >= 1)
                    {
                        vec4 nRefEC = texelFetch(ch_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, (2 + chIdx) * TD_CH + ncy), 0);
                        poolCurESum += nc * nRefEC.w;
                        poolRefESum += nc * nRefEC.xyz;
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
        }

        vec4 ebT = texelFetch(eb_prior, ivec2(b * 2 + cellAc, chIdx), 0);
        float ebPriorU = max(0.0, ebT.x);
        float ebTauSq = max(0.0, ebT.y);
        bool ebHasA2e = (ebT.z > 0.5) && (ebPriorU >= 0.0);
        bool ebValid = enableEb && !coarseOnly && (ebT.z > 0.5);
        float bGain = td_band_gain(b);
        float a2BandTransfer = (coarseOnly && b == 0) ? 1.0 : bGain;
        float psdScale = td_psd_scale(b);
        float blockOwnU = (useA2ePrior && !coarseOnly && ebHasA2e)
            ? (ebPriorU * cellStepScaleSq)
            : ((u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * a2BandTransfer) : 0.0);
)GLSL";

		extern const char* const kPassChromaMergeSolvePart2b = R"GLSL(
        vec4 wOut = vec4(0.0);
        vec4 diagOut = vec4(0.0, 0.0, 0.0, blockOwnU);
        if (!isFace && !cellNonFinite && !cellStepScaleBad && nPool > 0.5)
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
            for (int z = 0; z < K; ++z)
            {
                if ((centerMask & (1 << z)) == 0)
                {
                    for (int j = 0; j < K; ++j)
                    {
                        C[z][j] = 0.0;
                        C[j][z] = 0.0;
                    }
                }
            }

            diagOut.x = (K > 0) ? (hasOwnStats ? min(ownDiag.x, C[0][0]) : C[0][0]) : 0.0;
            diagOut.y = (K > 1) ? (hasOwnStats ? min(ownDiag.y, C[1][1]) : C[1][1]) : 0.0;
            diagOut.z = (K > 2) ? (hasOwnStats ? min(ownDiag.z, C[2][2]) : C[2][2]) : 0.0;

            // PROD-GPU-BUG-6A & 6B: Always compute cVec for per-cell blockOwnU = sumC / nC even when
            // u_a2_valid > 0.5 or u_reuse_luma_weights > 0.5, matching CPU TdV2Chroma.h:2652 & 3990 1:1!
            float nEff = td_effective_samples_for_band(b, nPool);
            vec4 chRefEM = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
            vec4 chRefEH = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
            float poolCurE = (b >= 1 && poolECnt > 0.5) ? (poolCurESum / poolECnt) : ((b == 1) ? chRefEM.w : chRefEH.w);
            vec3 poolRefE = (b >= 1 && poolECnt > 0.5) ? (poolRefESum / poolECnt) : ((b == 1) ? chRefEM.xyz : chRefEH.xyz);
            float effBlurNoiseCh = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginCh = effBlurNoiseCh * bGain * cellStepScaleSq;
            float grainGateCh2b = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, chOwnGVar + chRetGVar);
            float effChRetGVar = chRetGVar * grainGateCh2b;
            float effChBandRetGVar = (b == 0)
                ? td_eff_low_band_base_grain_var(chRetGVar, chOwnGVar, TD_GAIN_LOW, grainGateCh2b, u_has_clean_split > 0.5)
                : effChRetGVar;
            float poolChBandGVar = (poolGrainCnt > 0.5) ? (poolGrainSum / poolGrainCnt) : effChBandRetGVar;
            float cVec[3];
            cVec[0] = 0.0; cVec[1] = 0.0; cVec[2] = 0.0;
            bool asymBlindC = (u_enable_asym_blind_c > 0.5);
            if (b == 1 && !coarseOnly && estMode != 1)
            {
                if (hasOwnCM)
                {
                    if (asymBlindC && nPool > ownNmPoolRef + 0.5)
                    {
                        float gTermMP = max(0.0, effChRetGVar) * TD_GAIN_MID * max(0.0, u_psd_mid);
                        float qMarginMP = effBlurNoiseMPool * TD_GAIN_MID * cellStepScaleSq;
                        float nEffPoolM = td_effective_samples_for_band(1, nPool);
                        vec2 cSubVecP = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                        if (K > 0 && !refBlurrierM0 && hAttM0 && !td_is_exact_copy(0) && (centerMask & 1) != 0)
                        {
                            vec2 mvCP0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecP;
                            refBlurrierPoolM0 = td_ref_spatially_blurrier(poolCurE, poolRefE.x, C[0][0], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, mvCP0));
                        }
                        if (K > 1 && !refBlurrierM1 && hAttM1 && !td_is_exact_copy(1) && (centerMask & 2) != 0)
                        {
                            vec2 mvCP1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecP;
                            refBlurrierPoolM1 = td_ref_spatially_blurrier(poolCurE, poolRefE.y, C[1][1], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, mvCP1));
                        }
                        if (K > 2 && !refBlurrierM2 && hAttM2 && !td_is_exact_copy(2) && (centerMask & 4) != 0)
                        {
                            vec2 mvCP2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecP;
                            refBlurrierPoolM2 = td_ref_spatially_blurrier(poolCurE, poolRefE.z, C[2][2], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, mvCP2));
                        }
                    }
                }
            }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2bBlur = R"GLSL(
            if (b == 1 && !coarseOnly && estMode != 1 && !hasOwnCM)
            {
                // R2-P4: !hasOwnCM && nPool > 0.5 fallback matching CPU TdV2Chroma.cpp:3003-3030 (cmM.ownCkk[ai] = C[ai][ai], nEffOwnM = nEff(1, nPool)).
                float gTermM = max(0.0, effChRetGVar) * TD_GAIN_MID * max(0.0, u_psd_mid);
                float gTermHM = max(0.0, effChRetGVar) * TD_GAIN_FINE * max(0.0, u_psd_fine);
                float qMarginM = effBlurNoiseCh * TD_GAIN_MID * cellStepScaleSq;
                float qMarginHM = effBlurNoiseCh * TD_GAIN_FINE * cellStepScaleSq;
                float curCleanHChM = max(0.0, chRefEH.w - gTermHM);
                vec3 ownDh2b = vec3(0.0);
                if (asymBlindC)
                {
                    vec4 hT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, cell.y), 0)
                                            : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                    if (hT0.x > 0.5)
                    {
                        vec4 hT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                        vec4 hT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                        float invNh = 1.0 / hT0.x;
                        ownDh2b = vec3(
                            max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                            max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                            max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                    }
                }
                vec2 cSubVec2b = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                if (K > 0 && !td_is_exact_copy(0) && (centerMask & 1) != 0)
                {
                    vec2 mvC0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM0 = td_band_warp_gain(1, mvC0), wgH0 = td_band_warp_gain(2, mvC0);
                    bool hAtt0 = (max(0.0, chRefEH.x - gTermHM) < wgH0 * curCleanHChM) ||
                                 (asymBlindC && (((chRefEH.x - wgH0 * chRefEH.w) - ownDh2b.x) <= qMarginHM));
                    hAttM0 = hAtt0;
                    refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(chRefEM.w, chRefEM.x, C[0][0], gTermM, qMarginM, nEff, wgM0);
                }
                if (K > 1 && !td_is_exact_copy(1) && (centerMask & 2) != 0)
                {
                    vec2 mvC1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM1 = td_band_warp_gain(1, mvC1), wgH1 = td_band_warp_gain(2, mvC1);
                    bool hAtt1 = (max(0.0, chRefEH.y - gTermHM) < wgH1 * curCleanHChM) ||
                                 (asymBlindC && (((chRefEH.y - wgH1 * chRefEH.w) - ownDh2b.y) <= qMarginHM));
                    hAttM1 = hAtt1;
                    refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(chRefEM.w, chRefEM.y, C[1][1], gTermM, qMarginM, nEff, wgM1);
                }
                if (K > 2 && !td_is_exact_copy(2) && (centerMask & 4) != 0)
                {
                    vec2 mvC2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM2 = td_band_warp_gain(1, mvC2), wgH2 = td_band_warp_gain(2, mvC2);
                    bool hAtt2 = (max(0.0, chRefEH.z - gTermHM) < wgH2 * curCleanHChM) ||
                                 (asymBlindC && (((chRefEH.z - wgH2 * chRefEH.w) - ownDh2b.z) <= qMarginHM));
                    hAttM2 = hAtt2;
                    refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(chRefEM.w, chRefEM.z, C[2][2], gTermM, qMarginM, nEff, wgM2);
                }
            }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2bCont = R"GLSL(
            bool blurBand0 = refBlurrierM0 || (b >= 1 && refBlurrierPoolM0);
            bool blurBand1 = refBlurrierM1 || (b >= 1 && refBlurrierPoolM1);
            bool blurBand2 = refBlurrierM2 || (b >= 1 && refBlurrierPoolM2);
            bool anyEbHasA2e = ebHasA2e;
            float anyEbPriorU = ebPriorU;
            if (asymBlindC)
            {
                anyEbHasA2e = false;
                anyEbPriorU = 0.0;
            }
            for (int k = 0; k < K; ++k)
            {
                if ((centerMask & (1 << k)) == 0) continue;
                bool exactCopy = td_is_exact_copy(k);
                int rsK = min(td_ref_role(k), 3);
                vec4 ebTk = asymBlindC ? texelFetch(eb_prior, ivec2(rsK * 6 + b * 2 + cellAc, chIdx), 0) : ebT;
                float ebPriorUK = max(0.0, ebTk.x);
                float ebTauSqK = max(0.0, ebTk.y);
                bool ebHasA2eK = (ebTk.z > 0.5) && (ebPriorUK >= 0.0);
                bool ebValidK = enableEb && !coarseOnly && (ebTk.z > 0.5);
                if (asymBlindC && ebHasA2eK)
                {
                    anyEbHasA2e = true;
                    anyEbPriorU = max(anyEbPriorU, ebPriorUK);
                }
                float cA2Step = (u_a2_valid > 0.5)
                    ? ((u_a2_sigma_sent + (exactCopy ? 0.0 : u_a2_sigma_zero)) * cellStepScaleSq * a2BandTransfer)
                    : 0.0;
                int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                if (partner >= 0 && !coarseOnly && td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain))
                    partner = -1;
                float gTerm = max(0.0, effChBandRetGVar) * max(0.0, bGain) * max(0.0, psdScale);
                float poolGTerm = max(0.0, poolChBandGVar) * max(0.0, bGain) * max(0.0, psdScale);
                float cleanCurE = 0.0;
                float cleanRefE = 0.0;
                bool blurrierK = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
                if (b >= 1)
                {
                    float curBandE = (b == 1) ? chRefEM.w : chRefEH.w;
                    float refBandE = (b == 1)
                        ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                        : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                    float ownCkkCoh = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    cleanCurE = max(0.0, curBandE - gTerm);
                    cleanRefE = td_coherent_ref_band_energy(curBandE, refBandE, ownCkkCoh, gTerm);
                }
                if (b == 2 && !blurrierK && asymBlindC && !exactCopy && estMode != 1)
                {
                    vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                    float refBandEH = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                    float ownCkkH = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnH = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                    blurrierK = td_ref_spatially_blurrier(chRefEH.w, refBandEH, ownCkkH, gTerm, qMarginCh, nEffOwnH, td_band_warp_gain(2, mvCK));
                }
                if (!exactCopy && blurrierK)
                {
                    if (k == 0) blurBand0 = true;
                    else if (k == 1) blurBand1 = true;
                    else blurBand2 = true;
                }
                float cAsymK = 0.0;
                if (asymBlindC && !exactCopy && estMode != 1 && b >= 1 && !blurrierK)
                {
                    float curBandEA = (b == 1) ? chRefEM.w : chRefEH.w;
                    float refBandEA = (b == 1)
                        ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                        : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                    float ownCkkA = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnA = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                    cAsymK = td_asymmetric_parseval_deficit_c(curBandEA, refBandEA, ownCkkA, C[k][k], gTerm, qMarginCh, nEffOwnA);
                }
                float cA2 = cA2Step;
                if (useA2ePrior && !coarseOnly && ebHasA2eK)
                {
                    if (exactCopy)
                        cA2 = 0.0;
                    else
                        cA2 = ((partner >= 0) ? (ebPriorUK + 3.0 * sqrt(ebTauSqK)) : ebPriorUK) * cellStepScaleSq;
                }
                else if (!exactCopy && u_use_empirical_u > 0.5 && estMode != 1 &&
                         ((realTimeLmOnly && b == 1) || ((b == 1 || b == 2) && partner >= 0)))
                {
                    if (realTimeLmOnly && b == 1)
                    {
                        float deltaEA2 = max(0.0, cleanRefE - cleanCurE);
                        cA2 = max(cA2, deltaEA2);
                    }
                    else
                    {
                        float curBandEA2 = (b == 1) ? chRefEM.w : chRefEH.w;
                        float refBandEA2 = (b == 1)
                            ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                            : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                        float ownCkkA2 = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float nEffOwnA2 = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                        vec2 mvKA2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                        float bwA2 = td_band_warp_gain(b, mvKA2);
                        float deltaEA2 = td_warp_debiased_parseval_deficit(
                            curBandEA2, refBandEA2, ownCkkA2, gTerm, qMarginCh, nEffOwnA2, bwA2);
                        cA2 = max(cA2, deltaEA2);
                    }
                }
                cA2 = min(cA2, C[k][k]);
                if (partner < 0 && !exactCopy && useA2ePrior && !coarseOnly && ebHasA2eK)
                {
                    if (b == 0)
                    {
                        cA2 = min(cA2, max(0.0, C[k][k] - 2.0 * poolGTerm));
                    }
                    else
                    {
                        float poolRefEH = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                        vec2 mvKH = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                        float bwH = td_band_warp_gain(b, mvKH);
                        float qFloorH = TD_BASE_QUANT_VAR * bGain;
                        float cHilb = td_hilbert_inner_cap(poolCurE, poolRefEH, C[k][k], C[k][k], poolGTerm, bwH, nEff, qFloorH, 0.0);
                        cA2 = min(cA2, cHilb);
                    }
                }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2bMid = R"GLSL(
                float cA1 = cA2;
                float cOwnK = 0.0;
                float betaBiPred = 0.0;
                if (partner >= 0)
                {
                    float cRawBase = C[k][partner] - poolGTerm;
                    float cRaw = cRawBase;
                    float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                    betaBiPred = coarseOnly ? 0.0 : td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                    if (betaBiPred > 0.0 && hasOwnCM)
                    {
                        float rEmK = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                        float rEmP = (partner == 0) ? chRefEM.x : ((partner == 1) ? chRefEM.y : chRefEM.z);
                        betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCM[k][k], ownCM[partner][partner], ownCM[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    }
                    if (b == 2 && !blurrierK && betaBiPred > 0.0 && !exactCopy && estMode != 1)
                    {
                        vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                        float refBandE = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                        float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                        blurrierK = td_ref_spatially_blurrier(chRefEH.w, refBandE, ownCkkK, gTerm, qMarginCh, nEffOwnK, td_band_warp_gain(2, mvCK));
                    }
                    if (betaBiPred > 0.0)
                    {
                        float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], poolChBandGVar, bGain, psdScale, 0.0);
                        float vExKBi = 0.0;
                        if (b >= 1)
                        {
                            float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                            float poolRefEP = (partner == 0) ? poolRefE.x : ((partner == 1) ? poolRefE.y : poolRefE.z);
                            vec2 mvKBi = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                            vec2 mvPBi = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(partner), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                            float bwK = td_band_warp_gain(b, mvKBi);
                            float bwP = td_band_warp_gain(b, mvPBi);
                            float vExK = td_nonsharper_excess_ref_noise(poolCurE, poolRefEK, C[k][k], poolGTerm, bwK, nEff, 0.0);
                            float vExP = td_nonsharper_excess_ref_noise(poolCurE, poolRefEP, C[partner][partner], poolGTerm, bwP, nEff, 0.0);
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
                            float curBandEBi = (b == 1) ? chRefEM.w : chRefEH.w;
                            float refBandEBi = (b == 1)
                                ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                                : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                            float ownCkkBi = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                            float cohRefBiCh = td_coherent_ref_band_energy(curBandEBi, refBandEBi, ownCkkBi, gTerm + uPerpClean, gTerm);
                            if (cohRefBiCh >= cleanCurE)
                            {
                                float deltaE = max(0.0, (cohRefBiCh - cleanCurE) - vExKBi);
                                cBiPred = max(uPerpClean, deltaE);
                                cSelfCap = min(cSelfCap, uPerpClean + deltaE);
                            }
                            else if (blurrierK)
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
                    if (asymBlindC && !coarseOnly && cAsymK > 0.0 && !blurrierK)
                    {
                        cRaw = max(cRaw, cAsymK);
                        upperCap = max(upperCap, cAsymK);
                    }
                    if (blurrierK)
                    {
                        cRaw = 0.0;
                        upperCap = 0.0;
                    }
                    cOwnK = clamp(cRaw, 0.0, upperCap);
                    if (ebValidK && !exactCopy)
                    {
                        float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                        cA1 = td_eb_shrink_c(cRaw, seSq, ebPriorUK, ebTauSqK, upperCap);
                    }
                    else
                    {
                        cA1 = cOwnK;
                    }
                }
                else
                {
                    if (u_reuse_luma_weights < 0.5 && estMode != 1)
                        cellSingleRefA2 = true;
                    for (int j = 0; j < K; ++j)
                    {
                        if (j == k || (centerMask & (1 << j)) == 0 || td_is_exact_copy(j)) continue;
                        if (td_refs_collinear(C[k][k], C[j][j], C[k][j], bGain)) continue;
                        float cCap = td_est_c_a1(C[k][j], C[k][k], C[j][j], poolChBandGVar, bGain, psdScale, 0.0);
                        cA1 = min(cA1, cCap);
                    }
                    if (u_has_clean_split < 0.5 && poolChBandGVar > TD_NUM_FLOOR)
                    {
                        float excess = max(0.0, C[k][k] - 2.0 * poolChBandGVar * bGain * psdScale);
                        cA1 = min(cA1, excess);
                    }
                    cOwnK = cA1;
                }
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    cOwnK = 0.0;
                    betaBiPred = 0.0;
                }
                if (exactCopy)
                    cVec[k] = 0.0;
                else if (asymBlindC)
                {
                    cVec[k] = td_select_blind_c_own_bipred(estMode, cA1, cA2, cOwnK, betaBiPred);
                    if (!blurrierK && cAsymK > cVec[k])
                        cVec[k] = cAsymK;
                }
                else
                    cVec[k] = td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred);
            }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2bTail = R"GLSL(
            if (useA2ePrior && !coarseOnly && anyEbHasA2e)
                diagOut.w = anyEbPriorU * cellStepScaleSq;
            if (u_use_empirical_u > 0.5 && (coarseOnly || anyEbHasA2e))
            {
                float sumC = 0.0;
                float maxC = 0.0;
                int nC = 0;
                for (int k = 0; k < K; ++k)
                {
                    if ((centerMask & (1 << k)) != 0 && !td_is_exact_copy(k))
                    {
                        float ckPos = max(0.0, cVec[k]);
                        sumC += ckPos;
                        maxC = max(maxC, ckPos);
                        ++nC;
                    }
                }
                diagOut.w = (nC > 0) ? ((asymBlindC && !coarseOnly) ? maxC : (sumC / float(nC))) : 0.0;
            }

            if (u_reuse_luma_weights < 0.5)
            {
                float solvedW[3];
                solvedW[0] = 0.0; solvedW[1] = 0.0; solvedW[2] = 0.0;
                int status = 0;
                bool doCompactBlur = asymBlindC && estMode != 1 && b >= 1 && (blurBand0 || blurBand1 || blurBand2);
                int subMap[3];
                subMap[0] = 0; subMap[1] = 1; subMap[2] = 2;
                int solveK = K;
                if (doCompactBlur)
                {
                    solveK = 0;
                    for (int k = 0; k < K; ++k)
                    {
                        bool bK = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
                        if ((centerMask & (1 << k)) != 0 && !bK) subMap[solveK++] = k;
                    }
                    if (solveK > 0)
                    {
                        float tmpC[3][3];
                        float tmpCVec[3];
                        for (int r = 0; r < 3; ++r)
                        {
                            tmpCVec[r] = 0.0;
                            for (int c = 0; c < 3; ++c) tmpC[r][c] = 0.0;
                        }
                        for (int r = 0; r < solveK; ++r)
                        {
                            tmpCVec[r] = cVec[subMap[r]];
                            for (int c = 0; c < solveK; ++c) tmpC[r][c] = C[subMap[r]][subMap[c]];
                        }
                        for (int r = 0; r < 3; ++r)
                        {
                            cVec[r] = tmpCVec[r];
                            for (int c = 0; c < 3; ++c) C[r][c] = tmpC[r][c];
                        }
                    }
                }
                if (solveK > 0)
                {
                    float rawW[3];
                    status = td_solve_convex(solveK, C, cVec, int(round(u_solver_mode)), rawW);
                    if (status == 0)
                    {
                        if (doCompactBlur)
                        {
                            for (int r = 0; r < solveK; ++r)
                                solvedW[subMap[r]] = rawW[r];
                        }
                        else
                        {
                            solvedW[0] = rawW[0];
                            solvedW[1] = rawW[1];
                            solvedW[2] = rawW[2];
                        }
                    }
                }
                if (status == 2) cellNonFinite = true;
                else if (status == 1) cellSingular = true;
                else
                {
                    bool bandVeto = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                                    (coarseOnly && b >= 1) || (bokehSkipH && b == 2);
                    float focusGate = bandVeto ? 0.0 : 1.0;
                    float bokehFineGain = (b == 2) ? bokehFocusConf : 1.0;
                    float wFinal[3];
                    wFinal[0] = 0.0; wFinal[1] = 0.0; wFinal[2] = 0.0;
                    for (int k = 0; k < K; ++k)
                    {
                        vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
                        float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
                        wFinal[k] = solvedW[k] * mGate * focusGate * bokehFineGain;
                    }
                    wOut = vec4(wFinal[0], wFinal[1], wFinal[2], 0.0);
                }
            }
        }
        bandW[b] = wOut;
        // Carry non-finite (-2.0) and auto rack-focus (-1.0) veto sentinels in cell_diag_cb.w so Pass C3 stays within D3D11 CS 5.0 16-sampler limit!
        if (cellNonFinite)
            diagOut.w = -2.0;
        else if (focusChange)
            diagOut.w = -1.0;
        if (chIdx == 0) imageStore(cell_diag_cb, ivec2(b * TD_CW + cell.x, cell.y), diagOut);
        else            imageStore(cell_diag_cr, ivec2(b * TD_CW + cell.x, cell.y), diagOut);
    }
)GLSL";

		extern const char* const kPassChromaMergeSolvePart3 = R"GLSL(
    if (!cellNonFinite && !realTimeLmOnly && u_reuse_luma_weights < 0.5 && !isFace && estMode != 1 && chRetGVar > TD_NUM_FLOOR)
    {
        float alphaLeak = 0.0;
        if (u_has_clean_split < 0.5) alphaLeak = 1.0;
        else if (chOwnGVar > chRetGVar)
        {
            float sL = sqrt(chRetGVar);
            float sO = sqrt(chOwnGVar);
            float sT = sO + sL;
            alphaLeak = (sT > TD_NUM_FLOOR) ? (sL / sT) : 0.0;
        }
        if (alphaLeak > TD_NUM_FLOOR)
        {
            // Pass 4 exact 0-dB SNR quantization floor + C1 grain presence ramp (mirrors CPU TdV2Chroma.h).
            float totalGrainVar = (u_has_clean_split > 0.5) ? (chOwnGVar + chRetGVar) : chRetGVar;
            float grainPresence = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, totalGrainVar);
            alphaLeak *= grainPresence;
        }
        if (alphaLeak > TD_NUM_FLOOR)
        {
            float remBudget = (1.0 - sqrt(TD_MIN_VAR_RETENTION)) / sqrt(2.0);
            for (int b = 0; b < 3; ++b)
            {
                if (realTimeLmOnly && b == 2) continue;
                float bSum = bandW[b].x + bandW[b].y + bandW[b].z;
                float lossPerW = alphaLeak * td_band_origin(b);
                if (lossPerW > TD_NUM_FLOOR && bSum > TD_NUM_FLOOR)
                {
                    float maxW = remBudget / lossPerW;
                    if (bSum >= maxW)
                    {
                        float sc = (maxW > 0.0) ? (maxW / bSum) : 0.0;
                        bandW[b].xyz *= sc;
                        bSum = (maxW > 0.0) ? maxW : 0.0;
                        remBudget = 0.0;
                    }
                    else
                    {
                        remBudget = max(0.0, remBudget - lossPerW * bSum);
                    }
                }
            }
        }
    }

    if (u_reuse_luma_weights < 0.5)
    {
        // HIGH-1 (s3.5): When Pass 3C DPB v2 is active, taper strictly carried/anchor chroma weights (refRole >= 2)
        // post-normalizer BEFORE blend & Layer-4 guard (leaving local prevPeak/nextPeak and Layer-4 grain add-back untouched!).
        if (u_enable_dpb_bank_v2 > 0.5 && u_fade_keep < 1.0)
        {
            for (int b = 0; b < 3; ++b)
            {
                if (K > 0 && td_ref_role(0) >= 2) bandW[b].x *= u_fade_keep;
                if (K > 1 && td_ref_role(1) >= 2) bandW[b].y *= u_fade_keep;
                if (K > 2 && td_ref_role(2) >= 2) bandW[b].z *= u_fade_keep;
            }
        }
        for (int b = 0; b < 3; ++b)
        {
            if (cellNonFinite)
                bandW[b] = vec4(0.0);
            bool bandVeto = cellNonFinite || isFace || focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                            (coarseOnly && b >= 1) || ((realTimeLmOnly || bokehSkipH) && b == 2);
            float bSum = bandW[b].x + bandW[b].y + bandW[b].z;
            int activeMask = 0;
            if (!bandVeto && bSum > 0.0)
            {
                for (int k = 0; k < K; ++k)
                {
                    vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
                    float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
                    if (!td_is_exact_copy(k) && mGate > 0.0)
                        activeMask |= (1 << k);
                }
            }
            bandW[b].w = float(activeMask);
            if (chIdx == 0) imageStore(cell_weights_cb, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);
            else            imageStore(cell_weights_cr, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);
        }
    }
    if (cellNonFinite && chIdx == 0)
        imageStore(cell_diag_cb, ivec2(cell.x, cell.y), vec4(0.0, 0.0, 0.0, -2.0));
}

if (chIdx == 0)
{
    imageStore(cell_diag_flags, cell, vec4(
        (focusChange || isDefocused) ? 1.0 : 0.0,
        cellNonFinite ? 1.0 : 0.0,
        cellSingular ? 1.0 : 0.0,
        cellSingleRefA2 ? 1.0 : 0.0));
}
)GLSL";

		const std::string& CachedPassChromaMergeSolveBody()
		{
			static const std::string cached =
				std::string(kPassChromaMergeSolvePart1) + kPassChromaMergeSolvePart2a + kPassChromaMergeSolvePart2a2 + kPassChromaMergeSolvePart2b + kPassChromaMergeSolvePart2bBlur + kPassChromaMergeSolvePart2bCont + kPassChromaMergeSolvePart2bMid + kPassChromaMergeSolvePart2bTail + kPassChromaMergeSolvePart3;
			return cached;
		}

		std::string BuildPassChromaMergeSolveBody()
		{
			return CachedPassChromaMergeSolveBody();
		}

		// ---- PASS C3: Coded-Grid Chroma Blend + 3-Sigma Per-Corner Huber + Parseval Pixel Bound ----
		extern const char* const kPassChromaBlendHeader = R"GLSL(
#ifndef TD_REF_K
#define TD_REF_K 3
#endif
#ifndef TD_CH_REUSE_LUMA
#define TD_CH_REUSE_LUMA 0
#endif
#ifndef TD_CH_LEAN_REUSE
#define TD_CH_LEAN_REUSE 0
#endif
shared vec4 td_c3_cw_cb[48];
#if !TD_CH_REUSE_LUMA
shared vec4 td_c3_cw_cr[48];
#elif TD_CH_LEAN_REUSE
shared vec4 td_c3_grad_floor[16];
#endif
shared vec4 td_c3_cd_cb[48];
#if TD_CH_LEAN_REUSE
shared vec4 td_c3_cd_cr[16];
#else
shared vec4 td_c3_cd_cr[48];
#endif
#if TD_CH_REUSE_LUMA
shared vec4 td_c3_mg[TD_REF_K * 16];
#endif
shared vec4 td_c3_prior[16];
shared float td_c3_face[16];

float td_c3_accum_ref(bool refOk, int k, int wSlot, bool reuseLumaW, int ownActiveMask, float mGateOwn,
                      float curV, float refV, vec4 w00, vec4 w10, vec4 w01, vec4 w11,
                      vec4 d00, vec4 d10, vec4 d01, vec4 d11, vec4 gfCorners,
                      float a00, float a10, float a01, float a11, bool enableHuber,
                      float invActSum)
{
    if (!refOk || wSlot < 0)
        return 0.0;
    if (reuseLumaW)
    {
        if (mGateOwn <= 0.0) return 0.0;
    }
    else if ((ownActiveMask & (1 << k)) == 0)
    {
        return 0.0;
    }
    float diff = curV - refV;
    if (td_is_bad(diff))
        return 0.0;
    float t00 = td_vec_comp(w00, wSlot);
    float t10 = td_vec_comp(w10, wSlot);
    float t01 = td_vec_comp(w01, wSlot);
    float t11 = td_vec_comp(w11, wSlot);
    if (td_is_bad(t00) || td_is_bad(t10) || td_is_bad(t01) || td_is_bad(t11))
        return 0.0;
    if (enableHuber)
    {
        int dSlot = (TD_CH_LEAN_REUSE != 0) ? wSlot : k;
        float q00v = td_vec_comp(d00, dSlot);
        float q10v = td_vec_comp(d10, dSlot);
        float q01v = td_vec_comp(d01, dSlot);
        float q11v = td_vec_comp(d11, dSlot);
        if (td_is_bad(q00v) || td_is_bad(q10v) || td_is_bad(q01v) || td_is_bad(q11v))
            return 0.0;
        float diffSq = diff * diff;
        if (td_is_bad(diffSq))
            return 0.0;
        float minDiagFloor = TD_BASE_QUANT_VAR * TD_GAIN_LOW;
        float k00 = TD_HUBER_KNEE_SQ * max((q00v >= minDiagFloor) ? max(q00v, gfCorners.x) : q00v, TD_NUM_FLOOR);
        float k10 = TD_HUBER_KNEE_SQ * max((q10v >= minDiagFloor) ? max(q10v, gfCorners.y) : q10v, TD_NUM_FLOOR);
        float k01 = TD_HUBER_KNEE_SQ * max((q01v >= minDiagFloor) ? max(q01v, gfCorners.z) : q01v, TD_NUM_FLOOR);
        float k11 = TD_HUBER_KNEE_SQ * max((q11v >= minDiagFloor) ? max(q11v, gfCorners.w) : q11v, TD_NUM_FLOOR);
        if (diffSq > min(min(k00, k10), min(k01, k11)))
        {
            float invDiffSq = 1.0 / diffSq;
            if (diffSq > k00) t00 *= k00 * invDiffSq;
            if (diffSq > k10) t10 *= k10 * invDiffSq;
            if (diffSq > k01) t01 *= k01 * invDiffSq;
            if (diffSq > k11) t11 *= k11 * invDiffSq;
        }
    }
    float wEff = a00 * t00 + a10 * t10 + a01 * t01 + a11 * t11;
    if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0))
        wEff *= invActSum;
    return (wEff > 0.0) ? (-wEff * diff) : 0.0;
}

#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
vec2 td_c3_accum_lean_ref(bool refOk, float mGateOwn, vec2 curB, vec2 refB,
                          vec4 wC, vec4 dC, vec4 gfCb, vec4 gfCr,
                          vec4 aW, bool enableHuber, float invActSum)
{
    if (!refOk || mGateOwn <= 0.0)
        return vec2(0.0);
    if (td_is_bad(wC.x) || td_is_bad(wC.y) || td_is_bad(wC.z) || td_is_bad(wC.w))
        return vec2(0.0);
    vec2 diff = curB - refB;
    bool okCb = !td_is_bad(diff.x);
    bool okCr = !td_is_bad(diff.y);
    if (!okCb && !okCr)
        return vec2(0.0);
    vec4 wCb = wC;
    vec4 wCr = wC;
    if (enableHuber)
    {
        if (td_is_bad(dC.x) || td_is_bad(dC.y) || td_is_bad(dC.z) || td_is_bad(dC.w))
            return vec2(0.0);
        float minDiagFloor = TD_BASE_QUANT_VAR * TD_GAIN_LOW;
        if (okCb)
        {
            float d2 = diff.x * diff.x;
            if (td_is_bad(d2)) { okCb = false; }
            else
            {
                vec4 kCb = TD_HUBER_KNEE_SQ * max(vec4(
                    (dC.x >= minDiagFloor) ? max(dC.x, gfCb.x) : dC.x,
                    (dC.y >= minDiagFloor) ? max(dC.y, gfCb.y) : dC.y,
                    (dC.z >= minDiagFloor) ? max(dC.z, gfCb.z) : dC.z,
                    (dC.w >= minDiagFloor) ? max(dC.w, gfCb.w) : dC.w), vec4(TD_NUM_FLOOR));
                if (d2 > min(min(kCb.x, kCb.y), min(kCb.z, kCb.w)))
                {
                    float invD2 = 1.0 / d2;
                    if (d2 > kCb.x) wCb.x *= kCb.x * invD2;
                    if (d2 > kCb.y) wCb.y *= kCb.y * invD2;
                    if (d2 > kCb.z) wCb.z *= kCb.z * invD2;
                    if (d2 > kCb.w) wCb.w *= kCb.w * invD2;
                }
            }
        }
        if (okCr)
        {
            float d2 = diff.y * diff.y;
            if (td_is_bad(d2)) { okCr = false; }
            else
            {
                vec4 kCr = TD_HUBER_KNEE_SQ * max(vec4(
                    (dC.x >= minDiagFloor) ? max(dC.x, gfCr.x) : dC.x,
                    (dC.y >= minDiagFloor) ? max(dC.y, gfCr.y) : dC.y,
                    (dC.z >= minDiagFloor) ? max(dC.z, gfCr.z) : dC.z,
                    (dC.w >= minDiagFloor) ? max(dC.w, gfCr.w) : dC.w), vec4(TD_NUM_FLOOR));
                if (d2 > min(min(kCr.x, kCr.y), min(kCr.z, kCr.w)))
                {
                    float invD2 = 1.0 / d2;
                    if (d2 > kCr.x) wCr.x *= kCr.x * invD2;
                    if (d2 > kCr.y) wCr.y *= kCr.y * invD2;
                    if (d2 > kCr.z) wCr.z *= kCr.z * invD2;
                    if (d2 > kCr.w) wCr.w *= kCr.w * invD2;
                }
            }
        }
    }
    float weCb = okCb ? dot(aW, wCb) : 0.0;
    float weCr = okCr ? dot(aW, wCr) : 0.0;
    if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0))
    {
        weCb *= invActSum;
        weCr *= invActSum;
    }
    return vec2((weCb > 0.0) ? (-weCb * diff.x) : 0.0,
                (weCr > 0.0) ? (-weCr * diff.y) : 0.0);
}
#endif

bool td_c3_corner_band_vetoed(int b, bool leanLumaReuse, int K, vec4 cPrior, float cFaceVal, float cDiagCb0W, float cLeanWarpMask,
                              vec4 mg0, vec4 mg1, vec4 mg2)
{
    bool cFace = (u_has_face_mask > 0.5) && (cFaceVal > 0.5);
    float cRawScale = (u_cell_prior_has_step_scale > 0.5) ? cPrior.z : 1.0;
    int cExpBits = int(round(cPrior.y));
    bool cNonFin = (!leanLumaReuse && (cDiagCb0W < -1.5)) ||
                   (leanLumaReuse && ((int(round(cLeanWarpMask)) & (7 | 16 | 32)) != 0)) ||
                   td_is_bad(cPrior.x) || (cPrior.x < 0.0) ||
                   (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(cPrior.w) || (cPrior.w < 0.0))) ||
                   (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(cRawScale) || !(cRawScale > 0.0))) ||
                   (K > 0 && mg0.z > 0.5) || (K > 1 && mg1.z > 0.5) || (K > 2 && mg2.z > 0.5);
    bool cFocusVeto = ((cExpBits & 1) != 0) || (!leanLumaReuse && (cDiagCb0W < -0.5));
    bool cDefoc = ((cExpBits & 2) != 0);
    bool cBokehAllowL = (u_bokeh_mode > 0.5);
    return cFace || cNonFin || cFocusVeto ||
           (cDefoc && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !cBokehAllowL)) ||
           ((u_realtime_lm_only > 0.5) && (b == 2));
}

vec4 td_c3_sanitize_luma_w(vec4 w)
{
    return vec4(
        (!td_is_bad(w.x) && w.x > 0.0) ? w.x : 0.0,
        (!td_is_bad(w.y) && w.y > 0.0) ? w.y : 0.0,
        (!td_is_bad(w.z) && w.z > 0.0) ? w.z : 0.0,
        w.w);
}

vec4 td_c3_set_comp(vec4 v, int k, float x)
{
    if (k == 0) v.x = x;
    else if (k == 1) v.y = x;
    else if (k == 2) v.z = x;
    return v;
}

vec4 td_c3_renorm_luma_w(vec4 w, int b, int K, int lumaActiveK, vec4 mg0, vec4 mg1, vec4 mg2)
{
    w = td_c3_sanitize_luma_w(w);
    float wLuma = ((lumaActiveK > 0) ? w.x : 0.0) +
                  ((lumaActiveK > 1) ? w.y : 0.0) +
                  ((lumaActiveK > 2) ? w.z : 0.0);
    float wCur = max(0.0, 1.0 - wLuma);
    int exMask = int(round(u_exact_copy_mask));
    int s0 = td_luma_slot(0);
    int s1 = td_luma_slot(1);
    int s2 = td_luma_slot(2);
    float g0 = (b == 0) ? mg0.x : ((b == 1) ? mg0.y : mg0.w);
    float g1 = (b == 0) ? mg1.x : ((b == 1) ? mg1.y : mg1.w);
    float g2 = (b == 0) ? mg2.x : ((b == 1) ? mg2.y : mg2.w);
    bool ok0 = (K > 0 && s0 >= 0 && s0 < lumaActiveK && g0 > 0.0 && ((exMask & 1) == 0));
    bool ok1 = (K > 1 && s1 >= 0 && s1 < lumaActiveK && g1 > 0.0 && ((exMask & 2) == 0));
    bool ok2 = (K > 2 && s2 >= 0 && s2 < lumaActiveK && g2 > 0.0 && ((exMask & 4) == 0));
    float wc0 = ok0 ? td_vec_comp(w, s0) : 0.0;
    float wc1 = ok1 ? td_vec_comp(w, s1) : 0.0;
    float wc2 = ok2 ? td_vec_comp(w, s2) : 0.0;
    float wChroma = wc0 + wc1 + wc2;
    bool droppedOrZeroed = (K < lumaActiveK) || (K > 0 && !ok0) || (K > 1 && !ok1) || (K > 2 && !ok2);
    vec4 outW = vec4(0.0, 0.0, 0.0, w.w);
    if (wChroma > TD_NUM_FLOOR)
    {
        float scale = 1.0;
        if (droppedOrZeroed)
        {
            scale = 1.0 / max(TD_NUM_FLOOR, wCur + wChroma);
            if (wChroma * scale > 1.0)
                scale = 1.0 / wChroma;
        }
        if (ok0) outW = td_c3_set_comp(outW, s0, wc0 * scale);
        if (ok1) outW = td_c3_set_comp(outW, s1, wc1 * scale);
        if (ok2) outW = td_c3_set_comp(outW, s2, wc2 * scale);
    }
    return outW;
}

vec4 td_c3_fetch_masked_luma_w(int b, int ncx, int ncy, bool leanLumaReuse, int K, int lumaActiveK)
{
    vec4 cPrior = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
    float cFace = (u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(ncx, ncy), 0).x : 0.0;
    float cDiag0W = leanLumaReuse ? 0.0 : texelFetch(cell_diag_cb, ivec2(ncx, ncy), 0).w;
    float cLeanWMask = leanLumaReuse ? texelFetch(cell_diag_cr, ivec2(ncx, ncy), 0).y : 0.0;
    vec4 mg0 = (K > 0) ? texelFetch(motion_gate, ivec2(0 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    vec4 mg1 = (K > 1) ? texelFetch(motion_gate, ivec2(1 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    vec4 mg2 = (K > 2) ? texelFetch(motion_gate, ivec2(2 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    if (td_c3_corner_band_vetoed(b, leanLumaReuse, K, cPrior, cFace, cDiag0W, cLeanWMask, mg0, mg1, mg2))
        return vec4(0.0);
    return td_c3_renorm_luma_w(texelFetch(cell_weights_cb, ivec2(b * TD_CW + ncx, ncy), 0),
                               b, K, lumaActiveK, mg0, mg1, mg2);
}
)GLSL";

		extern const char* const kPassChromaBlendBoundPart1 = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int tid = loc.y * 16 + loc.x;
int baseX = wg.x * 16;
int baseY = wg.y * 16;
ivec2 p = ivec2(baseX + loc.x, baseY + loc.y);

int K = int(round(u_k));
int lumaActiveK = max(K, int(round(u_luma_active_k)));
bool reuseLumaW = (u_reuse_luma_weights > 0.5);
bool leanLumaReuse = (u_lean_luma_reuse > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    int cax0E = int(round(u_cax0));
    int cay0E = int(round(u_cay0));
    int cax1E = int(round(u_cax1));
    int cay1E = int(round(u_cay1));
    if (cax1E <= cax0E || cay1E <= cay0E || (baseX + 15 < cax0E) || (baseX >= cax1E) || (baseY + 15 < cay0E) || (baseY >= cay1E))
    {
        if (p.x < TD_CH_W && p.y < TD_CH_H)
            imageStore(coded_delta_raw, p, vec4(0.0));
        return;
    }
}
#endif

// Workgroup-uniform 4x4 luma cell grid LDS cache (replaces ~64 global cell fetches/px with 1 fetch/px!).
ivec2 c00 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX), min(TD_CH_H - 1, baseY)));
ivec2 c11 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX + 15), min(TD_CH_H - 1, baseY + 15)));
int minCx = max(0, c00.x - 1);
int maxCx = min(TD_CW - 1, c11.x + 1);
int minCy = max(0, c00.y - 1);
int maxCy = min(TD_CH - 1, c11.y + 1);
int spanX = maxCx - minCx + 1;
int spanY = maxCy - minCy + 1;
bool cellCacheOk = (spanX <= 4) && (spanY <= 4);
int cellCount = spanX * spanY;
if (cellCacheOk)
{
    if (tid < cellCount * 3)
    {
        int bIdx = tid / cellCount;
        int ci = tid - bIdx * cellCount;
        int dy = ci / spanX;
        int dx = ci - dy * spanX;
        int ncx = minCx + dx;
        int ncy = minCy + dy;
        int slot = bIdx * 16 + ci;
        td_c3_cw_cb[slot] = texelFetch(cell_weights_cb, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#if !TD_CH_REUSE_LUMA
        td_c3_cw_cr[slot] = texelFetch(cell_weights_cr, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#endif
        td_c3_cd_cb[slot] = texelFetch(cell_diag_cb, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#if !TD_CH_LEAN_REUSE
        td_c3_cd_cr[slot] = texelFetch(cell_diag_cr, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#endif
#if TD_CH_REUSE_LUMA
        if (bIdx < TD_REF_K && bIdx < K)
        {
            td_c3_mg[slot] = texelFetch(motion_gate, ivec2(bIdx * TD_CW + ncx, ncy), 0);
        }
#endif
    }
    if (tid < cellCount)
    {
        int dy = tid / spanX;
        int dx = tid - dy * spanX;
        int ncx = minCx + dx;
        int ncy = minCy + dy;
        td_c3_prior[tid] = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
        td_c3_face[tid] = (u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(ncx, ncy), 0).x : 0.0;
#if TD_CH_LEAN_REUSE
        td_c3_cd_cr[tid] = texelFetch(cell_diag_cr, ivec2(ncx, ncy), 0);
#endif
#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
        vec2 rawGf = texelFetch(cell_weights_cr, ivec2(ncx, ncy), 0).xy;
        td_c3_grad_floor[tid] = vec4(
            (!td_is_bad(rawGf.x) && rawGf.x > 0.0) ? rawGf.x : 0.0,
            (!td_is_bad(rawGf.y) && rawGf.y > 0.0) ? rawGf.y : 0.0,
            0.0, 0.0);
#endif
    }
}
memoryBarrierShared();
barrier();
// Mask, sanitize & renormalize reused luma weights per-cell per-band (mirrors CPU TdV2Chroma.cpp) so bilinear
// corners adjacent to bokeh/rack-focus/face/non-finite cells NEVER bleed unmasked weights across boundaries!
#if TD_CH_REUSE_LUMA
{
    if (cellCacheOk && tid < cellCount * 3)
    {
        int bIdx = tid / cellCount;
        int ci = tid - bIdx * cellCount;
        int slot = bIdx * 16 + ci;
        vec4 mg0 = (K > 0) ? td_c3_mg[ci] : vec4(0.0);
#if TD_REF_K > 1
        vec4 mg1 = (K > 1) ? td_c3_mg[16 + ci] : vec4(0.0);
#else
        vec4 mg1 = vec4(0.0);
#endif
#if TD_REF_K > 2
        vec4 mg2 = (K > 2) ? td_c3_mg[32 + ci] : vec4(0.0);
#else
        vec4 mg2 = vec4(0.0);
#endif
        float cLeanWMask = leanLumaReuse ? td_c3_cd_cr[ci].y : 0.0;
        float cDiag0W = leanLumaReuse ? 0.0 : td_c3_cd_cb[ci].w;
        vec4 rw;
        if (td_c3_corner_band_vetoed(bIdx, leanLumaReuse, K, td_c3_prior[ci], td_c3_face[ci], cDiag0W, cLeanWMask, mg0, mg1, mg2))
            rw = vec4(0.0);
        else
            rw = td_c3_renorm_luma_w(td_c3_cw_cb[slot], bIdx, K, lumaActiveK, mg0, mg1, mg2);
#if TD_CH_LEAN_REUSE
        int s0 = td_luma_slot(0);
        int s1 = td_luma_slot(1);
        int s2 = td_luma_slot(2);
        float w0 = (K > 0 && s0 >= 0) ? max(0.0, td_vec_comp(rw, s0)) : 0.0;
        float w1 = (K > 1 && s1 >= 0) ? max(0.0, td_vec_comp(rw, s1)) : 0.0;
        float w2 = (K > 2 && s2 >= 0) ? max(0.0, td_vec_comp(rw, s2)) : 0.0;
        td_c3_cw_cb[slot] = vec4(w0, w1, w2, ((w0 + w1 + w2) > 0.0) ? 1.0 : 0.0);
        vec4 dOrig = td_c3_cd_cb[slot];
        td_c3_cd_cb[slot] = vec4(
            (K > 0 && s0 >= 0) ? td_vec_comp(dOrig, s0) : 0.0,
            (K > 1 && s1 >= 0) ? td_vec_comp(dOrig, s1) : 0.0,
            (K > 2 && s2 >= 0) ? td_vec_comp(dOrig, s2) : 0.0,
            dOrig.w);
#else
        td_c3_cw_cb[slot] = rw;
#endif
    }
    memoryBarrierShared();
    barrier();
}
#endif

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
if (p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}

bool enableHuber = (u_enable_per_corner_huber > 0.5);
float lx = td_coded_to_luma_x(float(p.x));
float ly = td_coded_to_luma_y(float(p.y));
int cx = clamp(int(floor(lx)) / TD_CELL_PX, 0, TD_CW - 1);
int cy = clamp(int(floor(ly)) / TD_CELL_PX, 0, TD_CH - 1);

float gx = (lx + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (ly + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

bool useCache = cellCacheOk &&
                cx >= minCx && cx <= maxCx && cy >= minCy && cy <= maxCy &&
                x0 >= minCx && x1 <= maxCx && y0 >= minCy && y1 <= maxCy;
int ciOwn = useCache ? ((cy - minCy) * spanX + (cx - minCx)) : 0;
int ci00  = useCache ? ((y0 - minCy) * spanX + (x0 - minCx)) : 0;
int ci10  = useCache ? ((y0 - minCy) * spanX + (x1 - minCx)) : 0;
int ci01  = useCache ? ((y1 - minCy) * spanX + (x0 - minCx)) : 0;
int ci11  = useCache ? ((y1 - minCy) * spanX + (x1 - minCx)) : 0;

float faceVal = useCache ? td_c3_face[ciOwn] : ((u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(cx, cy), 0).x : 0.0);
if (u_has_face_mask > 0.5 && faceVal > 0.5)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}

vec4 priorT = useCache ? td_c3_prior[ciOwn] : texelFetch(cell_prior, ivec2(cx, cy), 0);
float rawScale = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
float cellStepScale = (td_is_bad(rawScale) || !(rawScale > 0.0)) ? 0.0 : clamp(rawScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
float cellStepScaleSq = cellStepScale * cellStepScale;
int expFocusBits = int(round(priorT.y));
float diagCb0W = useCache ? td_c3_cd_cb[ciOwn].w : texelFetch(cell_diag_cb, ivec2(cx, cy), 0).w;
float leanWMaskOwn = leanLumaReuse ? (useCache ? td_c3_cd_cr[ciOwn].y : texelFetch(cell_diag_cr, ivec2(cx, cy), 0).y) : 0.0;
bool cellNonFin = (!leanLumaReuse && (diagCb0W < -1.5)) ||
                  (leanLumaReuse && ((int(round(leanWMaskOwn)) & (7 | 16 | 32)) != 0)) ||
                  td_is_bad(priorT.x) || (priorT.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || (priorT.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(rawScale) || !(rawScale > 0.0)));
bool cellFocusVeto = ((expFocusBits & 1) != 0) || (!leanLumaReuse && (diagCb0W < -0.5));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool bokehAllowL = (u_bokeh_mode > 0.5);

// Fetch cur and valid ref bands ONCE per pixel into pure VGPRs (eliminates 2x cur_mh/ref_mh fetches & local arrays!).
uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
int fl0 = (K > 0) ? td_unpack_ref_flags(packedFl, 0) : 0;
int fl1 = (K > 1) ? td_unpack_ref_flags(packedFl, 1) : 0;
int fl2 = (K > 2) ? td_unpack_ref_flags(packedFl, 2) : 0;
bool pxNonFin = ((packedFl & 512u) != 0u) || ((fl0 & 4) != 0) || ((fl1 & 4) != 0) || ((fl2 & 4) != 0);
#if TD_CH_REUSE_LUMA
vec4 mgOwn0 = useCache ? td_c3_mg[0 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(0 * TD_CW + cx, cy), 0);
#if TD_REF_K > 1
vec4 mgOwn1 = (K > 1) ? (useCache ? td_c3_mg[1 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(1 * TD_CW + cx, cy), 0)) : vec4(1.0, 1.0, 0.0, 1.0);
#else
vec4 mgOwn1 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
#if TD_REF_K > 2
vec4 mgOwn2 = (K > 2) ? (useCache ? td_c3_mg[2 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(2 * TD_CW + cx, cy), 0)) : vec4(1.0, 1.0, 0.0, 1.0);
#else
vec4 mgOwn2 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
if ((K > 0 && mgOwn0.z > 0.5) || (K > 1 && mgOwn1.z > 0.5) || (K > 2 && mgOwn2.z > 0.5))
    cellNonFin = true;
#else
vec4 mgOwn0 = vec4(1.0, 1.0, 0.0, 1.0);
vec4 mgOwn1 = vec4(1.0, 1.0, 0.0, 1.0);
vec4 mgOwn2 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
if (cellNonFin || pxNonFin)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}
bool refOk0 = (K > 0) && ((fl0 & 1) != 0);
bool refOk1 = (K > 1) && ((fl1 & 1) != 0);
bool refOk2 = (K > 2) && ((fl2 & 1) != 0);

ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));
vec2 curL  = td_ch_fetch_l(cur_l, p, cHalfActive);
vec4 curMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
vec2 refL0 = refOk0 ? td_ch_fetch_l(ref_l_0, p, cHalfActive) : vec2(0.0);
vec4 refMH0 = refOk0 ? td_ch_unpack_mh(texelFetch(ref_mh_0, p, 0)) : vec4(0.0);
#if TD_REF_K > 1
vec2 refL1 = refOk1 ? td_ch_fetch_l(ref_l_1, p, cHalfActive) : vec2(0.0);
vec4 refMH1 = refOk1 ? td_ch_unpack_mh(texelFetch(ref_mh_1, p, 0)) : vec4(0.0);
#else
vec2 refL1 = vec2(0.0);
vec4 refMH1 = vec4(0.0);
#endif
#if TD_REF_K > 2
vec2 refL2 = refOk2 ? td_ch_fetch_l(ref_l_2, p, cHalfActive) : vec2(0.0);
vec4 refMH2 = refOk2 ? td_ch_unpack_mh(texelFetch(ref_mh_2, p, 0)) : vec4(0.0);
#else
vec2 refL2 = vec2(0.0);
vec4 refMH2 = vec4(0.0);
#endif
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
curMH.xy = curMH.xy - curL;
if (refOk0) refMH0.xy = refMH0.xy - refL0;
#if TD_REF_K > 1
if (refOk1) refMH1.xy = refMH1.xy - refL1;
#endif
#if TD_REF_K > 2
if (refOk2) refMH2.xy = refMH2.xy - refL2;
#endif
#endif

float a00 = (1.0 - tx) * (1.0 - ty);
float a10 = tx * (1.0 - ty);
float a01 = (1.0 - tx) * ty;
float a11 = tx * ty;

int wSlot0 = reuseLumaW ? td_luma_slot(0) : 0;
int wSlot1 = reuseLumaW ? td_luma_slot(1) : 1;
int wSlot2 = reuseLumaW ? td_luma_slot(2) : 2;
)GLSL";

		extern const char* const kPassChromaBlendBoundPart2 = R"GLSL(
bool realTimeLmOnly = (u_realtime_lm_only > 0.5);
#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
vec2 gf00, gf10, gf01, gf11;
if (useCache)
{
    gf00 = td_c3_grad_floor[ci00].xy;
    gf10 = td_c3_grad_floor[ci10].xy;
    gf01 = td_c3_grad_floor[ci01].xy;
    gf11 = td_c3_grad_floor[ci11].xy;
}
else
{
    vec2 r00 = texelFetch(cell_weights_cr, ivec2(x0, y0), 0).xy;
    vec2 r10 = texelFetch(cell_weights_cr, ivec2(x1, y0), 0).xy;
    vec2 r01 = texelFetch(cell_weights_cr, ivec2(x0, y1), 0).xy;
    vec2 r11 = texelFetch(cell_weights_cr, ivec2(x1, y1), 0).xy;
    gf00 = vec2((!td_is_bad(r00.x) && r00.x > 0.0) ? r00.x : 0.0, (!td_is_bad(r00.y) && r00.y > 0.0) ? r00.y : 0.0);
    gf10 = vec2((!td_is_bad(r10.x) && r10.x > 0.0) ? r10.x : 0.0, (!td_is_bad(r10.y) && r10.y > 0.0) ? r10.y : 0.0);
    gf01 = vec2((!td_is_bad(r01.x) && r01.x > 0.0) ? r01.x : 0.0, (!td_is_bad(r01.y) && r01.y > 0.0) ? r01.y : 0.0);
    gf11 = vec2((!td_is_bad(r11.x) && r11.x > 0.0) ? r11.x : 0.0, (!td_is_bad(r11.y) && r11.y > 0.0) ? r11.y : 0.0);
}
vec4 gfCornersCb = vec4(gf00.x, gf10.x, gf01.x, gf11.x);
vec4 gfCornersCr = vec4(gf00.y, gf10.y, gf01.y, gf11.y);
#endif
vec2 totalDelta = vec2(0.0);
vec2 sumBandVar = vec2(0.0);
for (int b = 0; b < 3; ++b)
{
    if (realTimeLmOnly && b == 2)
        continue;
    bool bandFocusVeto = cellFocusVeto || (cellDefoc && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL));
    vec2 curB = (b == 0) ? curL : ((b == 1) ? curMH.xy : curMH.zw);
    vec2 r0B  = (b == 0) ? refL0 : ((b == 1) ? refMH0.xy : refMH0.zw);
    vec2 r1B  = (b == 0) ? refL1 : ((b == 1) ? refMH1.xy : refMH1.zw);
    vec2 r2B  = (b == 0) ? refL2 : ((b == 1) ? refMH2.xy : refMH2.zw);
    float mg0 = (b == 0) ? mgOwn0.x : ((b == 1) ? mgOwn0.y : mgOwn0.w);
    float mg1 = (b == 0) ? mgOwn1.x : ((b == 1) ? mgOwn1.y : mgOwn1.w);
    float mg2 = (b == 0) ? mgOwn2.x : ((b == 1) ? mgOwn2.y : mgOwn2.w);
    float fallbackBandVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * td_band_gain(b)) : 0.0;
    int bOff = b * 16;

#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
    // Lean luma-weight reuse: Cb & Cr share IDENTICAL canonical-repacked LDS weights & diags (zero dynamic td_vec_comp!).
    float bandVar = fallbackBandVar;
    sumBandVar += vec2(bandVar);
    float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));
#if (TD_CELL_PX == 16) || (TD_CELL_PX >= 32)
    vec4 w00 = td_c3_cw_cb[bOff + ci00];
    vec4 w10 = td_c3_cw_cb[bOff + ci10];
    vec4 w01 = td_c3_cw_cb[bOff + ci01];
    vec4 w11 = td_c3_cw_cb[bOff + ci11];
    bool allowBlend = !bandFocusVeto && (td_c3_cw_cb[bOff + ciOwn].w > 0.5);
    if (allowBlend)
    {
        vec4 d00 = td_c3_cd_cb[bOff + ci00];
        vec4 d10 = td_c3_cd_cb[bOff + ci10];
        vec4 d01 = td_c3_cd_cb[bOff + ci01];
        vec4 d11 = td_c3_cd_cb[bOff + ci11];
        vec4 aW = vec4(a00, a10, a01, a11);
        float invActSum = 1.0;
        if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0) && (w00.w + w10.w + w01.w + w11.w <= 3.5))
        {
            float actSum = dot(aW, vec4(w00.w, w10.w, w01.w, w11.w));
            invActSum = (actSum > TD_NUM_FLOOR) ? (1.0 / actSum) : 0.0;
        }
        vec2 bandDelta = vec2(0.0);
        if (K > 0)
            bandDelta += td_c3_accum_lean_ref(refOk0, mg0, curB, r0B, vec4(w00.x, w10.x, w01.x, w11.x), vec4(d00.x, d10.x, d01.x, d11.x), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#if TD_REF_K > 1
        if (K > 1)
            bandDelta += td_c3_accum_lean_ref(refOk1, mg1, curB, r1B, vec4(w00.y, w10.y, w01.y, w11.y), vec4(d00.y, d10.y, d01.y, d11.y), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#endif
#if TD_REF_K > 2
        if (K > 2)
            bandDelta += td_c3_accum_lean_ref(refOk2, mg2, curB, r2B, vec4(w00.z, w10.z, w01.z, w11.z), vec4(d00.z, d10.z, d01.z, d11.z), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#endif
        if (abs(bandDelta.x) > 0.0) bandDelta.x = clamp(bandDelta.x, -bound, bound);
        if (abs(bandDelta.y) > 0.0) bandDelta.y = clamp(bandDelta.y, -bound, bound);
        totalDelta += bandDelta;
    }
#else
    vec4 ownW, w00, w10, w01, w11, d00, d10, d01, d11;
    if (useCache)
    {
        ownW = td_c3_cw_cb[bOff + ciOwn];
        w00  = td_c3_cw_cb[bOff + ci00];
        w10  = td_c3_cw_cb[bOff + ci10];
        w01  = td_c3_cw_cb[bOff + ci01];
        w11  = td_c3_cw_cb[bOff + ci11];
        d00  = td_c3_cd_cb[bOff + ci00];
        d10  = td_c3_cd_cb[bOff + ci10];
        d01  = td_c3_cd_cb[bOff + ci01];
        d11  = td_c3_cd_cb[bOff + ci11];
    }
    else
    {
        vec4 rOwn = td_c3_fetch_masked_luma_w(b, cx, cy, true, K, lumaActiveK);
        vec4 r00  = td_c3_fetch_masked_luma_w(b, x0, y0, true, K, lumaActiveK);
        vec4 r10  = td_c3_fetch_masked_luma_w(b, x1, y0, true, K, lumaActiveK);
        vec4 r01  = td_c3_fetch_masked_luma_w(b, x0, y1, true, K, lumaActiveK);
        vec4 r11  = td_c3_fetch_masked_luma_w(b, x1, y1, true, K, lumaActiveK);
        float ow0 = (K > 0 && wSlot0 >= 0) ? max(0.0, td_vec_comp(rOwn, wSlot0)) : 0.0;
        float ow1 = (K > 1 && wSlot1 >= 0) ? max(0.0, td_vec_comp(rOwn, wSlot1)) : 0.0;
        float ow2 = (K > 2 && wSlot2 >= 0) ? max(0.0, td_vec_comp(rOwn, wSlot2)) : 0.0;
        ownW = vec4(ow0, ow1, ow2, ((ow0 + ow1 + ow2) > 0.0) ? 1.0 : 0.0);
        float w00x = (K > 0 && wSlot0 >= 0) ? max(0.0, td_vec_comp(r00, wSlot0)) : 0.0;
        float w00y = (K > 1 && wSlot1 >= 0) ? max(0.0, td_vec_comp(r00, wSlot1)) : 0.0;
        float w00z = (K > 2 && wSlot2 >= 0) ? max(0.0, td_vec_comp(r00, wSlot2)) : 0.0;
        w00 = vec4(w00x, w00y, w00z, ((w00x + w00y + w00z) > 0.0) ? 1.0 : 0.0);
        float w10x = (K > 0 && wSlot0 >= 0) ? max(0.0, td_vec_comp(r10, wSlot0)) : 0.0;
        float w10y = (K > 1 && wSlot1 >= 0) ? max(0.0, td_vec_comp(r10, wSlot1)) : 0.0;
        float w10z = (K > 2 && wSlot2 >= 0) ? max(0.0, td_vec_comp(r10, wSlot2)) : 0.0;
        w10 = vec4(w10x, w10y, w10z, ((w10x + w10y + w10z) > 0.0) ? 1.0 : 0.0);
        float w01x = (K > 0 && wSlot0 >= 0) ? max(0.0, td_vec_comp(r01, wSlot0)) : 0.0;
        float w01y = (K > 1 && wSlot1 >= 0) ? max(0.0, td_vec_comp(r01, wSlot1)) : 0.0;
        float w01z = (K > 2 && wSlot2 >= 0) ? max(0.0, td_vec_comp(r01, wSlot2)) : 0.0;
        w01 = vec4(w01x, w01y, w01z, ((w01x + w01y + w01z) > 0.0) ? 1.0 : 0.0);
        float w11x = (K > 0 && wSlot0 >= 0) ? max(0.0, td_vec_comp(r11, wSlot0)) : 0.0;
        float w11y = (K > 1 && wSlot1 >= 0) ? max(0.0, td_vec_comp(r11, wSlot1)) : 0.0;
        float w11z = (K > 2 && wSlot2 >= 0) ? max(0.0, td_vec_comp(r11, wSlot2)) : 0.0;
        w11 = vec4(w11x, w11y, w11z, ((w11x + w11y + w11z) > 0.0) ? 1.0 : 0.0);
        vec4 rd00 = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y0), 0);
        vec4 rd10 = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y0), 0);
        vec4 rd01 = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y1), 0);
        vec4 rd11 = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y1), 0);
        d00 = vec4((K > 0 && wSlot0 >= 0) ? td_vec_comp(rd00, wSlot0) : 0.0, (K > 1 && wSlot1 >= 0) ? td_vec_comp(rd00, wSlot1) : 0.0, (K > 2 && wSlot2 >= 0) ? td_vec_comp(rd00, wSlot2) : 0.0, rd00.w);
        d10 = vec4((K > 0 && wSlot0 >= 0) ? td_vec_comp(rd10, wSlot0) : 0.0, (K > 1 && wSlot1 >= 0) ? td_vec_comp(rd10, wSlot1) : 0.0, (K > 2 && wSlot2 >= 0) ? td_vec_comp(rd10, wSlot2) : 0.0, rd10.w);
        d01 = vec4((K > 0 && wSlot0 >= 0) ? td_vec_comp(rd01, wSlot0) : 0.0, (K > 1 && wSlot1 >= 0) ? td_vec_comp(rd01, wSlot1) : 0.0, (K > 2 && wSlot2 >= 0) ? td_vec_comp(rd01, wSlot2) : 0.0, rd01.w);
        d11 = vec4((K > 0 && wSlot0 >= 0) ? td_vec_comp(rd11, wSlot0) : 0.0, (K > 1 && wSlot1 >= 0) ? td_vec_comp(rd11, wSlot1) : 0.0, (K > 2 && wSlot2 >= 0) ? td_vec_comp(rd11, wSlot2) : 0.0, rd11.w);
    }
    bool allowBlend = !bandFocusVeto && (ownW.w > 0.5);
    if (allowBlend)
    {
        vec4 aW = vec4(a00, a10, a01, a11);
        float invActSum = 1.0;
        if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0) && (w00.w + w10.w + w01.w + w11.w <= 3.5))
        {
            float actSum = dot(aW, vec4(w00.w, w10.w, w01.w, w11.w));
            invActSum = (actSum > TD_NUM_FLOOR) ? (1.0 / actSum) : 0.0;
        }
        vec2 bandDelta = vec2(0.0);
        if (K > 0)
            bandDelta += td_c3_accum_lean_ref(refOk0, mg0, curB, r0B, vec4(w00.x, w10.x, w01.x, w11.x), vec4(d00.x, d10.x, d01.x, d11.x), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#if TD_REF_K > 1
        if (K > 1)
            bandDelta += td_c3_accum_lean_ref(refOk1, mg1, curB, r1B, vec4(w00.y, w10.y, w01.y, w11.y), vec4(d00.y, d10.y, d01.y, d11.y), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#endif
#if TD_REF_K > 2
        if (K > 2)
            bandDelta += td_c3_accum_lean_ref(refOk2, mg2, curB, r2B, vec4(w00.z, w10.z, w01.z, w11.z), vec4(d00.z, d10.z, d01.z, d11.z), gfCornersCb, gfCornersCr, aW, enableHuber, invActSum);
#endif
        if (abs(bandDelta.x) > 0.0) bandDelta.x = clamp(bandDelta.x, -bound, bound);
        if (abs(bandDelta.y) > 0.0) bandDelta.y = clamp(bandDelta.y, -bound, bound);
        totalDelta += bandDelta;
    }
#endif
#else
)GLSL";

		static const char* const kPassChromaBlendBoundPart2Tail = R"GLSL(
    for (int chIdx = 0; chIdx < 2; ++chIdx)
    {
        bool useCbWeights = (chIdx == 0) || reuseLumaW;
        bool useCbDiag = (chIdx == 0) || leanLumaReuse;
        vec4 ownW, ownD, w00, w10, w01, w11, d00, d10, d01, d11;
        if (useCache)
        {
#if TD_CH_REUSE_LUMA
            ownW = td_c3_cw_cb[bOff + ciOwn];
            w00  = td_c3_cw_cb[bOff + ci00];
            w10  = td_c3_cw_cb[bOff + ci10];
            w01  = td_c3_cw_cb[bOff + ci01];
            w11  = td_c3_cw_cb[bOff + ci11];
#else
            ownW = useCbWeights ? td_c3_cw_cb[bOff + ciOwn] : td_c3_cw_cr[bOff + ciOwn];
            w00  = useCbWeights ? td_c3_cw_cb[bOff + ci00]  : td_c3_cw_cr[bOff + ci00];
            w10  = useCbWeights ? td_c3_cw_cb[bOff + ci10]  : td_c3_cw_cr[bOff + ci10];
            w01  = useCbWeights ? td_c3_cw_cb[bOff + ci01]  : td_c3_cw_cr[bOff + ci01];
            w11  = useCbWeights ? td_c3_cw_cb[bOff + ci11]  : td_c3_cw_cr[bOff + ci11];
#endif
            ownD = useCbDiag ? td_c3_cd_cb[bOff + ciOwn] : td_c3_cd_cr[bOff + ciOwn];
            d00  = useCbDiag ? td_c3_cd_cb[bOff + ci00]  : td_c3_cd_cr[bOff + ci00];
            d10  = useCbDiag ? td_c3_cd_cb[bOff + ci10]  : td_c3_cd_cr[bOff + ci10];
            d01  = useCbDiag ? td_c3_cd_cb[bOff + ci01]  : td_c3_cd_cr[bOff + ci01];
            d11  = useCbDiag ? td_c3_cd_cb[bOff + ci11]  : td_c3_cd_cr[bOff + ci11];
        }
        else
        {
            ownW = reuseLumaW ? td_c3_fetch_masked_luma_w(b, cx, cy, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + cx, cy), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + cx, cy), 0));
            ownD = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + cx, cy), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + cx, cy), 0);
            w00  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x0, y0, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x0, y0), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x0, y0), 0));
            w10  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x1, y0, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x1, y0), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x1, y0), 0));
            w01  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x0, y1, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x0, y1), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x0, y1), 0));
            w11  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x1, y1, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x1, y1), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x1, y1), 0));
            d00 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y0), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x0, y0), 0);
            d10 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y0), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x1, y0), 0);
            d01 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y1), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x0, y1), 0);
            d11 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y1), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x1, y1), 0);
        }

        float ownU = leanLumaReuse ? 0.0 : max(0.0, ownD.w);
        float bandVar = leanLumaReuse ? fallbackBandVar : ownU;
        if (chIdx == 0) sumBandVar.x += bandVar;
        else            sumBandVar.y += bandVar;
        float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));

        float curV = (chIdx == 0) ? curB.x : curB.y;
        int ownActiveMask = int(round(ownW.w));
        bool allowBlend = !bandFocusVeto;
        if (allowBlend && reuseLumaW)
        {
            float ownBandSum = 0.0;
            if (K > 0 && wSlot0 >= 0) { float w = td_vec_comp(ownW, wSlot0); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#if TD_REF_K > 1
            if (K > 1 && wSlot1 >= 0) { float w = td_vec_comp(ownW, wSlot1); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
#if TD_REF_K > 2
            if (K > 2 && wSlot2 >= 0) { float w = td_vec_comp(ownW, wSlot2); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
            allowBlend = (ownBandSum > 0.0);
        }
        float bandDelta = 0.0;
        if (allowBlend)
        {
            float sum00 = 0.0, sum10 = 0.0, sum01 = 0.0, sum11 = 0.0;
            if (K > 0 && wSlot0 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot0)); sum10 += max(0.0, td_vec_comp(w10, wSlot0)); sum01 += max(0.0, td_vec_comp(w01, wSlot0)); sum11 += max(0.0, td_vec_comp(w11, wSlot0)); }
#if TD_REF_K > 1
            if (K > 1 && wSlot1 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot1)); sum10 += max(0.0, td_vec_comp(w10, wSlot1)); sum01 += max(0.0, td_vec_comp(w01, wSlot1)); sum11 += max(0.0, td_vec_comp(w11, wSlot1)); }
#endif
#if TD_REF_K > 2
            if (K > 2 && wSlot2 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot2)); sum10 += max(0.0, td_vec_comp(w10, wSlot2)); sum01 += max(0.0, td_vec_comp(w01, wSlot2)); sum11 += max(0.0, td_vec_comp(w11, wSlot2)); }
#endif
            float act00 = (sum00 > 0.0) ? 1.0 : 0.0;
            float act10 = (sum10 > 0.0) ? 1.0 : 0.0;
            float act01 = (sum01 > 0.0) ? 1.0 : 0.0;
            float act11 = (sum11 > 0.0) ? 1.0 : 0.0;
            float invActSum = 1.0;
            if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0) && (act00 + act10 + act01 + act11 <= 3.5))
            {
                float actSum = a00 * act00 + a10 * act10 + a01 * act01 + a11 * act11;
                invActSum = (actSum > TD_NUM_FLOOR) ? (1.0 / actSum) : 0.0;
            }
            bandDelta += td_c3_accum_ref(refOk0, 0, wSlot0, reuseLumaW, ownActiveMask, mg0, curV, (chIdx == 0) ? r0B.x : r0B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, invActSum);
#if TD_REF_K > 1
            bandDelta += td_c3_accum_ref(refOk1, 1, wSlot1, reuseLumaW, ownActiveMask, mg1, curV, (chIdx == 0) ? r1B.x : r1B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, invActSum);
#endif
#if TD_REF_K > 2
            bandDelta += td_c3_accum_ref(refOk2, 2, wSlot2, reuseLumaW, ownActiveMask, mg2, curV, (chIdx == 0) ? r2B.x : r2B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, invActSum);
#endif
        }
        if (abs(bandDelta) > 0.0)
            bandDelta = clamp(bandDelta, -bound, bound);
        if (chIdx == 0) totalDelta.x += bandDelta;
        else            totalDelta.y += bandDelta;
    }
#endif
}

if (u_enable_joint_bound > 0.5)
{
    float jointBoundCb = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar.x));
    float jointBoundCr = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar.y));
    if (abs(totalDelta.x) > 0.0) totalDelta.x = clamp(totalDelta.x, -jointBoundCb, jointBoundCb);
    if (abs(totalDelta.y) > 0.0) totalDelta.y = clamp(totalDelta.y, -jointBoundCr, jointBoundCr);
}

vec2 safeD = vec2(td_is_bad(totalDelta.x) ? 0.0 : totalDelta.x,
                  td_is_bad(totalDelta.y) ? 0.0 : totalDelta.y);
imageStore(coded_delta_raw, p, vec4(safeD, 0.0, 0.0));
)GLSL";

		const std::string& CachedPassChromaBlendBoundBody()
		{
			static const std::string cached = std::string(kPassChromaBlendBoundPart1) + kPassChromaBlendBoundPart2 + kPassChromaBlendBoundPart2Tail;
			return cached;
		}

		std::string BuildPassChromaBlendBoundBody()
		{
			return CachedPassChromaBlendBoundBody();
		}

		// ---- PASS C4: Fused Layer-4 TdGuardPort Grain-Preserving Signed-Delta Output (Cb & Cr in ONE pass!) ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (64 threads/cell, 14x14 halo, 8.2 KB LDS -> 3x higher occupancy!).
		extern const char* const kPassChromaGuardHeader = R"GLSL(
#ifndef TD_CH_STORE_FINE_DIFF
#define TD_CH_STORE_FINE_DIFF 0
#endif
shared vec2 td_cg_r[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_d[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_rh[(8 + 2 * TD_RAD_FINE) * 9];
shared vec2 td_cg_dh[(8 + 2 * TD_RAD_FINE) * 9];
#if !TD_CH_STORE_FINE_DIFF
shared vec2 td_cg_raw_d[64];
#endif
shared vec4 td_cg_out;
#if !TD_SAME_CLEAN_REC
shared vec2 td_cg_g[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_gh[(8 + 2 * TD_RAD_FINE) * 9];
shared vec2 td_cg_cov2[64];
shared vec2 td_cg_inout[64]; // P-TD C6: in x out cross term (!TD_SAME_CLEAN_REC; SAME reuses td_cg_dh)
#endif
)GLSL";

		extern const char* const kPassChromaGuardPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool storeFineDiff = (u_store_fine_diff > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorTexel.x) || (priorTexel.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTexel.w) || (priorTexel.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTexel.z) || !(priorTexel.z > 0.0)));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool allBandVeto = cellNonFin || ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0) || (cellDefoc && !bokehAllowL);
bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
bool cellAllVeto = cellIsFace || allBandVeto;
bool cellSkipFineGuard = cellAllVeto || (cellDefoc && (u_skip_fine_in_bokeh > 0.5)) || ((ogMeta & 8) != 0);

// Exact siting cell bounding box (8x8 on 4:2:0 -> subX=1, subY=1; 8x16 on 4:2:2; 16x16 on 4:4:4).
int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);
bool canCacheSingle = (subX == 1 && subY == 1);

int tileDim = 8 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int hN = tileDim * 8;

vec2 sumOgE = vec2(0.0);
vec2 sumOgFineE = vec2(0.0);
vec2 sumInFineE = vec2(0.0);
vec2 sumOutFineE = vec2(0.0);
vec2 sumInOutFineE = vec2(0.0);
vec2 sumInCovOwn = vec2(0.0);
vec2 sumOutCovOwn = vec2(0.0);
float sumCnt = 0.0;

vec2 regRawDelta = vec2(0.0);
vec2 regFineDiff = vec2(0.0);
bool regWrite = false;
ivec2 regP = ivec2(0);

for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int baseX = cellStartX + sx * 8;
        int baseY = cellStartY + sy * 8;
        ivec2 p = ivec2(baseX + lx, baseY + ly);

        int pedX = validRect ? clamp(baseX, xMin, xMax) : clamp(baseX, 0, TD_CH_W - 1);
        int pedY = validRect ? clamp(baseY, yMin, yMax) : clamp(baseY, 0, TD_CH_H - 1);
        vec2 cR = td_rec_code2(texelFetch(rec_uv, ivec2(pedX, pedY), 0).xy);
        if (td_is_bad(cR.x)) cR.x = 0.0;
        if (td_is_bad(cR.y)) cR.y = 0.0;

        for (int idx = tid; idx < tileN; idx += 64)
        {
            int ty = idx / tileDim;
            int tx = idx - ty * tileDim;
            int gx = baseX - TD_RAD_FINE + tx;
            int gy = baseY - TD_RAD_FINE + ty;
            int clx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
            int cly = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
            ivec2 sp = ivec2(clx, cly);
            vec2 rv = td_rec_code2(texelFetch(rec_uv, sp, 0).xy);
            vec2 cv = sameCleanRec ? rv : td_in_code2(texelFetch(cur_uv, sp, 0).xy);
            vec2 dv = texelFetch(coded_delta_raw, sp, 0).xy;
            if (td_is_bad(rv.x)) rv.x = 0.0;
            if (td_is_bad(rv.y)) rv.y = 0.0;
            if (td_is_bad(cv.x)) cv.x = 0.0;
            if (td_is_bad(cv.y)) cv.y = 0.0;
            if (td_is_bad(dv.x)) dv.x = 0.0;
            if (td_is_bad(dv.y)) dv.y = 0.0;
            vec2 og = rv - cv;
            td_cg_r[idx] = rv - cR;
            td_cg_d[idx] = dv;
#if !TD_SAME_CLEAN_REC
            td_cg_g[idx] = og;
#endif
#if !TD_CH_STORE_FINE_DIFF
            if (tx >= TD_RAD_FINE && tx < TD_RAD_FINE + 8 && ty >= TD_RAD_FINE && ty < TD_RAD_FINE + 8)
                td_cg_raw_d[(ty - TD_RAD_FINE) * 8 + (tx - TD_RAD_FINE)] = dv;
#endif
        }
        memoryBarrierShared();
        barrier();

        for (int idx = tid; idx < hN; idx += 64)
        {
            int ty = idx / 8;
            int tx = idx - ty * 8;
            int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
            float w0 = TD_TAP_FINE[TD_RAD_FINE];
            vec2 r0 = td_cg_r[rowBase];
            vec2 dar = vec2(0.0);
            vec2 ad = w0 * td_cg_d[rowBase];
#if !TD_SAME_CLEAN_REC
            vec2 ag = w0 * td_cg_g[rowBase];
#endif
            for (int k = 1; k <= TD_RAD_FINE; ++k)
            {
                float w = TD_TAP_FINE[TD_RAD_FINE + k];
                dar += w * ((td_cg_r[rowBase - k] - r0) + (td_cg_r[rowBase + k] - r0));
                ad += w * (td_cg_d[rowBase - k] + td_cg_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                ag += w * (td_cg_g[rowBase - k] + td_cg_g[rowBase + k]);
#endif
            }
            int hOut = ty * 9 + tx;
            td_cg_rh[hOut] = r0 + dar;
            td_cg_dh[hOut] = ad;
#if !TD_SAME_CLEAN_REC
            td_cg_gh[hOut] = ag;
#endif
        }
        memoryBarrierShared();
        barrier();

        int ox = sx * 8 + lx;
        int oy = sy * 8 + ly;
        bool inCell = (ox < cellW) && (oy < cellH) && (p.x < TD_CH_W) && (p.y < TD_CH_H) &&
                      (td_coded_to_luma_cell(p) == cell);
        bool inAct = inCell && validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);

        if (inCell)
        {
            if (!inAct || cellAllVeto)
            {
                if (storeFineDiff)
                    imageStore(out_coded_delta, p, vec4(0.0));
                else if (canCacheSingle) { regRawDelta = vec2(0.0); regFineDiff = vec2(0.0); regWrite = true; regP = p; }
                else imageStore(out_coded_delta, p, vec4(0.0));
            }
            else
            {
                int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                vec2 rvRel = td_cg_r[centerIdx];
                vec2 dvCenter = td_cg_d[centerIdx];
#if TD_SAME_CLEAN_REC
                vec2 og = vec2(0.0);
#else
                vec2 og = td_cg_g[centerIdx];
#endif
#if TD_CH_STORE_FINE_DIFF
                vec2 dRaw = vec2(0.0);
#else
                vec2 dRaw = td_cg_raw_d[tid];
#endif

                int cyBase = ly + TD_RAD_FINE;
                int hCenter = cyBase * 9 + lx;
                float w0 = TD_TAP_FINE[TD_RAD_FINE];
                vec2 rh0 = td_cg_rh[hCenter];
                vec2 dgr = vec2(0.0);
                vec2 gd = w0 * td_cg_dh[hCenter];
                vec2 gg = vec2(0.0);
#if !TD_SAME_CLEAN_REC
                gg = w0 * td_cg_gh[hCenter];
#endif
                for (int k = 1; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[TD_RAD_FINE + k];
                    int hM = (cyBase - k) * 9 + lx;
                    int hP = (cyBase + k) * 9 + lx;
                    dgr += w * ((td_cg_rh[hM] - rh0) + (td_cg_rh[hP] - rh0));
                    gd += w * (td_cg_dh[hM] + td_cg_dh[hP]);
#if !TD_SAME_CLEAN_REC
                    gg += w * (td_cg_gh[hM] + td_cg_gh[hP]);
#endif
                }
                vec2 inFullH = (rvRel - rh0) - dgr;
                vec2 fineDelta = dvCenter - gd;
                vec2 outFullH = inFullH + fineDelta;
                vec2 ogFineH = sameCleanRec ? vec2(0.0) : (og - gg);

                sumOgE += og * og;
                if (hasCleanSplit)
                {
                    sumOgFineE += ogFineH * ogFineH;
                    sumInCovOwn += inFullH * ogFineH;
                    sumOutCovOwn += outFullH * ogFineH;
                }
                sumInFineE += inFullH * inFullH;
                sumOutFineE += outFullH * outFullH;
                sumInOutFineE += inFullH * outFullH;
                sumCnt += 1.0;

                vec2 fineDiffVal = -fineDelta;
                if (storeFineDiff)
                {
                    imageStore(out_coded_delta, p, vec4(fineDiffVal, 0.0, 0.0));
                }
                else if (canCacheSingle)
                {
                    regRawDelta = dRaw;
                    regFineDiff = fineDiffVal;
                    regWrite = true;
                    regP = p;
                }
            }
        }
        memoryBarrierShared();
        barrier();
    }
}
)GLSL";

		extern const char* const kPassChromaGuardPart2 = R"GLSL(
// 2-stage 8-way LDS reduction (2 barriers instead of 8!; half LDS/ALU when TD_SAME_CLEAN_REC == 1).
#if TD_SAME_CLEAN_REC
td_cg_r[tid]    = sumInFineE;
td_cg_d[tid]    = sumOutFineE;
td_cg_rh[tid]   = vec2(sumCnt, 0.0);
td_cg_dh[tid]   = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), s2 = vec2(0.0);
    vec2 sIO = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        s0 += td_cg_r[ro + i]; s1 += td_cg_d[ro + i]; s2 += td_cg_rh[ro + i];
        sIO += td_cg_dh[ro + i];
    }
    td_cg_r[ro] = s0; td_cg_d[ro] = s1; td_cg_rh[ro] = s2;
    td_cg_dh[ro] = sIO;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    vec2 totOgE = vec2(0.0), totOgF = vec2(0.0), totInF = vec2(0.0), totOutF = vec2(0.0);
    vec2 totInC = vec2(0.0), totOutC = vec2(0.0);
    vec2 totInOut = vec2(0.0);
    float totCnt = 0.0;
    for (int r = 0; r < 8; ++r)
    {
        int ro = r * 8;
        totInF += td_cg_r[ro]; totOutF += td_cg_d[ro]; totCnt += td_cg_rh[ro].x;
        totInOut += td_cg_dh[ro];
    }
#else
td_cg_r[tid]    = sumOgE;
td_cg_d[tid]    = sumOgFineE;
td_cg_g[tid]    = sumInFineE;
td_cg_rh[tid]   = sumOutFineE;
td_cg_dh[tid]   = vec2(sumCnt, 0.0);
td_cg_gh[tid]   = sumInCovOwn;
td_cg_cov2[tid] = sumOutCovOwn;
td_cg_inout[tid] = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), s2 = vec2(0.0), s3 = vec2(0.0), s4 = vec2(0.0), s5 = vec2(0.0), s6 = vec2(0.0);
    vec2 sIO = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        sIO += td_cg_inout[ro + i];
        s0 += td_cg_r[ro + i]; s1 += td_cg_d[ro + i]; s2 += td_cg_g[ro + i];
        s3 += td_cg_rh[ro + i]; s4 += td_cg_dh[ro + i]; s5 += td_cg_gh[ro + i]; s6 += td_cg_cov2[ro + i];
    }
    td_cg_r[ro] = s0; td_cg_d[ro] = s1; td_cg_g[ro] = s2;
    td_cg_rh[ro] = s3; td_cg_dh[ro] = s4; td_cg_gh[ro] = s5; td_cg_cov2[ro] = s6;
    td_cg_inout[ro] = sIO;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    vec2 totOgE = vec2(0.0), totOgF = vec2(0.0), totInF = vec2(0.0), totOutF = vec2(0.0);
    vec2 totInC = vec2(0.0), totOutC = vec2(0.0);
    vec2 totInOut = vec2(0.0);
    float totCnt = 0.0;
    for (int r = 0; r < 8; ++r)
    {
        int ro = r * 8;
        totInOut += td_cg_inout[ro];
        totOgE += td_cg_r[ro]; totOgF += td_cg_d[ro]; totInF += td_cg_g[ro];
        totOutF += td_cg_rh[ro]; totCnt += td_cg_dh[ro].x; totInC += td_cg_gh[ro]; totOutC += td_cg_cov2[ro];
    }
#endif
    vec2 addBack = vec2(0.0);
    ivec2 gFlags = ivec2(0);

    if (!cellSkipFineGuard && totCnt > 0.5)
    {
        float invC = 1.0 / totCnt;
        vec2 retG = vec2(
            (!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0,
            (u_cell_prior_has_cr_grain > 0.5)
                ? ((!td_is_bad(priorTexel.w) && priorTexel.w > 0.0) ? priorTexel.w : 0.0)
                : ((!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0));

        for (int c = 0; c < 2; ++c)
        {
            float ogMean = (c == 0 ? totOgE.x : totOgE.y) * invC;
            float ogFineMean = (c == 0 ? totOgF.x : totOgF.y) * invC;
            float inFineMean = (c == 0 ? totInF.x : totInF.y) * invC;
            float outFineMean = (c == 0 ? totOutF.x : totOutF.y) * invC;
            float inOutMean = (c == 0 ? totInOut.x : totInOut.y) * invC;
            float inCov = (c == 0 ? totInC.x : totInC.y);
            float outCov = (c == 0 ? totOutC.x : totOutC.y);
            float rGv = (c == 0) ? retG.x : retG.y;

            if (!hasCleanSplit || ogMean > TD_NUM_FLOOR || rGv > TD_NUM_FLOOR)
            {
                float leakedFineE = rGv * TD_GAIN_FINE;
                float targetFineE = inFineMean;
                if (hasCleanSplit)
                {
                    float tStd = sqrt(max(0.0, ogFineMean)) + sqrt(max(0.0, leakedFineE));
                    targetFineE = min(inFineMean, tStd * tStd);
                }
                float effOut = outFineMean;
                if (hasCleanSplit && ogFineMean > TD_NUM_FLOOR && rGv > TD_NUM_FLOOR && inCov > TD_NUM_FLOOR)
                {
                    float covRatio = (outCov > 0.0) ? (outCov / inCov) : 0.0;
                    float covImplied = targetFineE * covRatio * covRatio;
                    if (covImplied < ogFineMean)
                        covImplied = ogFineMean;
                    if (covImplied < effOut) effOut = covImplied;
                }
                int fl = 2;
                float ab = 0.0;
                if (td_is_bad(targetFineE) || td_is_bad(effOut) || td_is_bad(inFineMean) || td_is_bad(outFineMean) || td_is_bad(inOutMean))
                {
                    fl |= 1;
                    fl |= 32; // P-TD C6/C7: fraction from non-finite statistics (not a dilation source)
                    ab = 1.0;
                }
                else if (targetFineE > TD_NUM_FLOOR)
                {
                    bool unreach = false;
                    ab = td_guard_addback_quadrature(inFineMean, outFineMean, inOutMean, targetFineE, effOut, unreach);
                    if (ab > 0.0)
                        fl |= 1;
                    if (unreach)
                        fl |= 16; // P-TD C6: target unreachable, counted into guardUnreachableCells
                }
                if (c == 0) { addBack.x = ab; gFlags.x = fl; }
                else        { addBack.y = ab; gFlags.y = fl; }
            }
        }
    }

    vec4 packed = vec4(addBack.x, float(gFlags.x), addBack.y, float(gFlags.y));
    imageStore(guard_cell, cell, packed);
    td_cg_out = packed;
}
memoryBarrierShared();
barrier();

// When storeFineDiff is enabled (default!), fineDiff was already written directly in Part 1!
#if TD_CH_STORE_FINE_DIFF
return;
#else
if (storeFineDiff)
    return;

vec2 cellAddBack = vec2(td_cg_out.x, td_cg_out.z);
ivec2 cellGFlags = ivec2(int(round(td_cg_out.y)), int(round(td_cg_out.w)));

if (canCacheSingle)
{
    if (regWrite)
    {
        vec2 outD = regRawDelta;
        if (!cellAllVeto)
        {
            if (!cellSkipFineGuard)
            {
                if ((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) outD.x += cellAddBack.x * regFineDiff.x;
                if ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0) outD.y += cellAddBack.y * regFineDiff.y;
            }
            if (u_fade_keep < 1.0) outD *= u_fade_keep;
        }
        else
        {
            outD = vec2(0.0);
        }
        imageStore(out_coded_delta, regP, vec4(outD, 0.0, 0.0));
    }
}
else
{
    for (int sy = 0; sy < subY; ++sy)
    {
        for (int sx = 0; sx < subX; ++sx)
        {
            int baseX = cellStartX + sx * 8;
            int baseY = cellStartY + sy * 8;
            ivec2 p = ivec2(baseX + lx, baseY + ly);
            bool needAddBack = !cellSkipFineGuard &&
                               (((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) ||
                                ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0));
            for (int idx = tid; idx < tileN; idx += 64)
            {
                vec2 dVal = vec2(0.0);
                if (needAddBack)
                {
                    int ty = idx / tileDim;
                    int tx = idx - ty * tileDim;
                    int clx = validRect ? clamp(baseX - TD_RAD_FINE + tx, xMin, xMax) : clamp(baseX - TD_RAD_FINE + tx, 0, TD_CH_W - 1);
                    int cly = validRect ? clamp(baseY - TD_RAD_FINE + ty, yMin, yMax) : clamp(baseY - TD_RAD_FINE + ty, 0, TD_CH_H - 1);
                    ivec2 sp = ivec2(clx, cly);
                    vec2 dv = texelFetch(coded_delta_raw, sp, 0).xy;
                    if (td_is_bad(dv.x)) dv.x = 0.0;
                    if (td_is_bad(dv.y)) dv.y = 0.0;
                    dVal = dv;
                }
                td_cg_d[idx] = dVal;
            }
            memoryBarrierShared();
            barrier();

            for (int idx = tid; idx < hN; idx += 64)
            {
                int ty = idx / 8;
                int tx = idx - ty * 8;
                vec2 ad = vec2(0.0);
                if (needAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        ad += w * td_cg_d[rowBase + k];
                    }
                }
                int hOut2 = ty * 9 + tx;
                td_cg_dh[hOut2] = ad;
            }
            memoryBarrierShared();
            barrier();

            int ox = sx * 8 + lx;
            int oy = sy * 8 + ly;
            bool inCell = (ox < cellW) && (oy < cellH) && (p.x < TD_CH_W) && (p.y < TD_CH_H) &&
                          (td_coded_to_luma_cell(p) == cell);
            bool inAct = inCell && validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);
            if (inAct && !cellAllVeto)
            {
                vec2 outD = texelFetch(coded_delta_raw, p, 0).xy;
                if (td_is_bad(outD.x)) outD.x = 0.0;
                if (td_is_bad(outD.y)) outD.y = 0.0;
                if (needAddBack)
                {
                    int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                    vec2 dvCenter = td_cg_d[centerIdx];
                    vec2 gd = vec2(0.0);
                    int cyBase = ly + TD_RAD_FINE;
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        int hIdx = (cyBase + k) * 9 + lx;
                        gd += w * td_cg_dh[hIdx];
                    }
                    vec2 fineDiff = gd - dvCenter;
                    if ((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) outD.x += cellAddBack.x * fineDiff.x;
                    if ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0) outD.y += cellAddBack.y * fineDiff.y;
                }
                if (u_fade_keep < 1.0) outD *= u_fade_keep;
                imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
            }
            else if (inCell)
            {
                imageStore(out_coded_delta, p, vec4(0.0));
            }
            memoryBarrierShared();
            barrier();
        }
    }
}
#endif
)GLSL";

		const std::string& CachedPassChromaGuardBody()
		{
			static const std::string cached = std::string(kPassChromaGuardPart1) + kPassChromaGuardPart2;
			return cached;
		}

		std::string BuildPassChromaGuardBody()
		{
			return CachedPassChromaGuardBody();
		}

		// ---- F3 Lean Chroma: 4-Quadrant 16x16 C4 (4 8x8 cells/WG, 22x22 shared halo, single reused H-strip -> 14,676 B LDS = 3 WGs/SM!) ----
		// Active for 4:2:0 8x8 cells (cSubX==2, cSubY==2, cellPx==16, |shiftX/Y|<=0.5).
		extern const char* const kPassChromaGuard4QuadHeader = R"GLSL(
#ifndef TD_CH_STORE_FINE_DIFF
#define TD_CH_STORE_FINE_DIFF 0
#endif
shared vec2 td_cg4_r[(16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)];
shared vec2 td_cg4_d[(16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)];
shared vec2 td_cg4_h[(16 + 2 * TD_RAD_FINE) * 17];
shared vec4 td_cg4_out[4];
shared uint td_cg4_any_nz;
#if !TD_SAME_CLEAN_REC
shared vec2 td_cg4_g[(16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)];
#endif
)GLSL";

		extern const char* const kPassChromaGuard4QuadPart1 = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int qX = lx >> 3;
int qY = ly >> 3;
int qIdx = qY * 2 + qX;
int qx = lx & 7;
int qy = ly & 7;
int qTid = qIdx * 64 + qy * 8 + qx;

ivec2 cell = ivec2(wgX * 2 + qX, wgY * 2 + qY);
bool cellValid = (cell.x < TD_CW && cell.y < TD_CH);
int wgBaseX = wgX * 16;
int wgBaseY = wgY * 16;
ivec2 p = ivec2(wgBaseX + lx, wgBaseY + ly);

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool storeFineDiff = (u_store_fine_diff > 0.5);

vec4 priorTexel = vec4(0.0);
bool cellAllVeto = true;
bool cellSkipFineGuard = true;
if (cellValid)
{
    priorTexel = texelFetch(cell_prior, cell, 0);
    int expFocusBits = int(round(priorTexel.y));
    int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
    int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
    bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                      td_is_bad(priorTexel.x) || (priorTexel.x < 0.0) ||
                      (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTexel.w) || (priorTexel.w < 0.0))) ||
                      (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTexel.z) || !(priorTexel.z > 0.0)));
    bool cellDefoc = ((expFocusBits & 2) != 0);
    bool allBandVeto = cellNonFin || ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0) || (cellDefoc && !bokehAllowL);
    bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
    cellAllVeto = cellIsFace || allBandVeto;
    cellSkipFineGuard = cellAllVeto || (cellDefoc && (u_skip_fine_in_bokeh > 0.5)) || ((ogMeta & 8) != 0);
}

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int hN = tileDim * 16;

int pedX = validRect ? clamp(wgBaseX, xMin, xMax) : clamp(wgBaseX, 0, TD_CH_W - 1);
int pedY = validRect ? clamp(wgBaseY, yMin, yMax) : clamp(wgBaseY, 0, TD_CH_H - 1);
vec2 cR = td_rec_code2(texelFetch(rec_uv, ivec2(pedX, pedY), 0).xy);
if (td_is_bad(cR.x)) cR.x = 0.0;
if (td_is_bad(cR.y)) cR.y = 0.0;

if (tid == 0)
    td_cg4_any_nz = 0u;
memoryBarrierShared();
barrier();

for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx - ty * tileDim;
    int gx = wgBaseX - TD_RAD_FINE + tx;
    int gy = wgBaseY - TD_RAD_FINE + ty;
    int clx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
    int cly = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
    ivec2 sp = ivec2(clx, cly);
    vec2 rv = td_rec_code2(texelFetch(rec_uv, sp, 0).xy);
    vec2 cv = sameCleanRec ? rv : td_in_code2(texelFetch(cur_uv, sp, 0).xy);
    vec2 dv = texelFetch(coded_delta_raw, sp, 0).xy;
    if (td_is_bad(rv.x)) rv.x = 0.0;
    if (td_is_bad(rv.y)) rv.y = 0.0;
    if (td_is_bad(cv.x)) cv.x = 0.0;
    if (td_is_bad(cv.y)) cv.y = 0.0;
    if (td_is_bad(dv.x)) dv.x = 0.0;
    if (td_is_bad(dv.y)) dv.y = 0.0;
    td_cg4_r[idx] = rv - cR;
    td_cg4_d[idx] = dv;
    if (abs(dv.x) > 0.0 || abs(dv.y) > 0.0)
        atomicOr(td_cg4_any_nz, 1u);
#if !TD_SAME_CLEAN_REC
    td_cg4_g[idx] = rv - cv;
#endif
}
memoryBarrierShared();
barrier();

bool skipDeltaBlur = (td_cg4_any_nz == 0u);
int cyBase = ly + TD_RAD_FINE;
int hCenter = cyBase * 17 + lx;

// Stage A: H+V G_fine on rec_uv (td_cg4_r) using single shared H-strip td_cg4_h (-5,984 B LDS -> 3 WGs/SM!).
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
    vec2 r0 = td_cg4_r[rowBase];
    vec2 dar = vec2(0.0);
    for (int k = 1; k <= TD_RAD_FINE; ++k)
    {
        float w = TD_TAP_FINE[TD_RAD_FINE + k];
        dar += w * ((td_cg4_r[rowBase - k] - r0) + (td_cg4_r[rowBase + k] - r0));
    }
    td_cg4_h[ty * 17 + tx] = r0 + dar;
}
memoryBarrierShared();
barrier();
vec2 regInFullH = vec2(0.0);
{
    int centerIdx = cyBase * tileDim + (lx + TD_RAD_FINE);
    vec2 rvRel = td_cg4_r[centerIdx];
    vec2 rh0 = td_cg4_h[hCenter];
    vec2 dgr = vec2(0.0);
    for (int k = 1; k <= TD_RAD_FINE; ++k)
    {
        float w = TD_TAP_FINE[TD_RAD_FINE + k];
        dgr += w * ((td_cg4_h[(cyBase - k) * 17 + lx] - rh0) + (td_cg4_h[(cyBase + k) * 17 + lx] - rh0));
    }
    regInFullH = (rvRel - rh0) - dgr;
}
memoryBarrierShared();
barrier();

// Stage B: H+V G_fine on coded_delta_raw (td_cg4_d), skipped algebraically when tile delta == 0.
vec2 regGd = vec2(0.0);
if (!skipDeltaBlur)
{
    for (int idx = tid; idx < hN; idx += 256)
    {
        int ty = idx / 16;
        int tx = idx - ty * 16;
        int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
        vec2 ad = TD_TAP_FINE[TD_RAD_FINE] * td_cg4_d[rowBase];
        for (int k = 1; k <= TD_RAD_FINE; ++k)
            ad += TD_TAP_FINE[TD_RAD_FINE + k] * (td_cg4_d[rowBase - k] + td_cg4_d[rowBase + k]);
        td_cg4_h[ty * 17 + tx] = ad;
    }
}
memoryBarrierShared();
barrier();
if (!skipDeltaBlur)
{
    regGd = TD_TAP_FINE[TD_RAD_FINE] * td_cg4_h[hCenter];
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        regGd += TD_TAP_FINE[TD_RAD_FINE + k] * (td_cg4_h[(cyBase - k) * 17 + lx] + td_cg4_h[(cyBase + k) * 17 + lx]);
}
#if !TD_SAME_CLEAN_REC
memoryBarrierShared();
barrier();
// Stage C: H+V G_fine on ownGrain (td_cg4_g).
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
    vec2 ag = TD_TAP_FINE[TD_RAD_FINE] * td_cg4_g[rowBase];
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        ag += TD_TAP_FINE[TD_RAD_FINE + k] * (td_cg4_g[rowBase - k] + td_cg4_g[rowBase + k]);
    td_cg4_h[ty * 17 + tx] = ag;
}
memoryBarrierShared();
barrier();
vec2 regGg = TD_TAP_FINE[TD_RAD_FINE] * td_cg4_h[hCenter];
for (int k = 1; k <= TD_RAD_FINE; ++k)
    regGg += TD_TAP_FINE[TD_RAD_FINE + k] * (td_cg4_h[(cyBase - k) * 17 + lx] + td_cg4_h[(cyBase + k) * 17 + lx]);
#else
vec2 regGg = vec2(0.0);
#endif

vec2 sumOgE = vec2(0.0);
vec2 sumOgFineE = vec2(0.0);
vec2 sumInFineE = vec2(0.0);
vec2 sumOutFineE = vec2(0.0);
vec2 sumInOutFineE = vec2(0.0);
vec2 sumInCovOwn = vec2(0.0);
vec2 sumOutCovOwn = vec2(0.0);
float sumCnt = 0.0;

vec2 regRawDelta = vec2(0.0);
vec2 regFineDiff = vec2(0.0);
bool inCell = cellValid && (p.x < TD_CH_W) && (p.y < TD_CH_H) && (td_coded_to_luma_cell(p) == cell);
bool inAct = inCell && validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);

if (inCell)
{
    if (!inAct || cellAllVeto)
    {
        if (storeFineDiff)
            imageStore(out_coded_delta, p, vec4(0.0));
    }
    else
    {
        int centerIdx = cyBase * tileDim + (lx + TD_RAD_FINE);
        vec2 dvCenter = td_cg4_d[centerIdx];
#if TD_SAME_CLEAN_REC
        vec2 og = vec2(0.0);
#else
        vec2 og = td_cg4_g[centerIdx];
#endif
        vec2 inFullH = regInFullH;
        vec2 fineDelta = dvCenter - regGd;
        vec2 outFullH = inFullH + fineDelta;
        vec2 ogFineH = sameCleanRec ? vec2(0.0) : (og - regGg);

        sumOgE = og * og;
        if (hasCleanSplit)
        {
            sumOgFineE = ogFineH * ogFineH;
            sumInCovOwn = inFullH * ogFineH;
            sumOutCovOwn = outFullH * ogFineH;
        }
        sumInFineE = inFullH * inFullH;
        sumOutFineE = outFullH * outFullH;
        sumInOutFineE = inFullH * outFullH;
        sumCnt = 1.0;

        vec2 fineDiffVal = -fineDelta;
        if (storeFineDiff)
        {
            imageStore(out_coded_delta, p, vec4(fineDiffVal, 0.0, 0.0));
        }
        else
        {
            regRawDelta = dvCenter;
            regFineDiff = fineDiffVal;
        }
    }
}
memoryBarrierShared();
barrier();
)GLSL";

		extern const char* const kPassChromaGuard4QuadPart2 = R"GLSL(
vec2 totOgE = vec2(0.0), totOgF = vec2(0.0), totInF = vec2(0.0), totOutF = vec2(0.0);
vec2 totInC = vec2(0.0), totOutC = vec2(0.0), totInOut = vec2(0.0);
float totCnt = 0.0;
int qBase = qIdx * 64;
#if TD_SAME_CLEAN_REC
td_cg4_r[qTid] = sumInFineE;
td_cg4_d[qTid] = sumOutFineE;
td_cg4_h[qTid] = sumInOutFineE;
memoryBarrierShared();
barrier();
if (qx == 0)
{
    int ro = qBase + qy * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), sIO = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        s0 += td_cg4_r[ro + i]; s1 += td_cg4_d[ro + i]; sIO += td_cg4_h[ro + i];
    }
    td_cg4_r[ro] = s0; td_cg4_d[ro] = s1; td_cg4_h[ro] = sIO;
}
memoryBarrierShared();
barrier();
if (qx == 0 && qy == 0)
{
    for (int r = 0; r < 8; ++r)
    {
        int ro = qBase + r * 8;
        totInF += td_cg4_r[ro]; totOutF += td_cg4_d[ro]; totInOut += td_cg4_h[ro];
    }
}
memoryBarrierShared();
barrier();
td_cg4_r[qTid] = vec2(sumCnt, 0.0);
memoryBarrierShared();
barrier();
if (qx == 0)
{
    int ro = qBase + qy * 8;
    float sc = 0.0;
    for (int i = 0; i < 8; ++i) sc += td_cg4_r[ro + i].x;
    td_cg4_r[ro].x = sc;
}
memoryBarrierShared();
barrier();
if (qx == 0 && qy == 0)
{
    for (int r = 0; r < 8; ++r) totCnt += td_cg4_r[qBase + r * 8].x;
}
#else
td_cg4_r[qTid] = sumOgE;
td_cg4_d[qTid] = sumOgFineE;
td_cg4_g[qTid] = sumInFineE;
td_cg4_h[qTid] = sumOutFineE;
memoryBarrierShared();
barrier();
if (qx == 0)
{
    int ro = qBase + qy * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), s2 = vec2(0.0), s3 = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        s0 += td_cg4_r[ro + i]; s1 += td_cg4_d[ro + i]; s2 += td_cg4_g[ro + i]; s3 += td_cg4_h[ro + i];
    }
    td_cg4_r[ro] = s0; td_cg4_d[ro] = s1; td_cg4_g[ro] = s2; td_cg4_h[ro] = s3;
}
memoryBarrierShared();
barrier();
if (qx == 0 && qy == 0)
{
    for (int r = 0; r < 8; ++r)
    {
        int ro = qBase + r * 8;
        totOgE += td_cg4_r[ro]; totOgF += td_cg4_d[ro]; totInF += td_cg4_g[ro]; totOutF += td_cg4_h[ro];
    }
}
memoryBarrierShared();
barrier();
td_cg4_r[qTid] = vec2(sumCnt, 0.0);
td_cg4_d[qTid] = sumInOutFineE;
td_cg4_g[qTid] = sumInCovOwn;
td_cg4_h[qTid] = sumOutCovOwn;
memoryBarrierShared();
barrier();
if (qx == 0)
{
    int ro = qBase + qy * 8;
    vec2 s4 = vec2(0.0), sIO = vec2(0.0), s5 = vec2(0.0), s6 = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        s4 += td_cg4_r[ro + i]; sIO += td_cg4_d[ro + i]; s5 += td_cg4_g[ro + i]; s6 += td_cg4_h[ro + i];
    }
    td_cg4_r[ro] = s4; td_cg4_d[ro] = sIO; td_cg4_g[ro] = s5; td_cg4_h[ro] = s6;
}
memoryBarrierShared();
barrier();
if (qx == 0 && qy == 0)
{
    for (int r = 0; r < 8; ++r)
    {
        int ro = qBase + r * 8;
        totCnt += td_cg4_r[ro].x; totInOut += td_cg4_d[ro]; totInC += td_cg4_g[ro]; totOutC += td_cg4_h[ro];
    }
}
#endif

if (qx == 0 && qy == 0)
{
    vec2 addBack = vec2(0.0);
    ivec2 gFlags = ivec2(0);
    if (cellValid && !cellSkipFineGuard && totCnt > 0.5)
    {
        float invC = 1.0 / totCnt;
        vec2 retG = vec2(
            (!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0,
            (u_cell_prior_has_cr_grain > 0.5)
                ? ((!td_is_bad(priorTexel.w) && priorTexel.w > 0.0) ? priorTexel.w : 0.0)
                : ((!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0));
        for (int c = 0; c < 2; ++c)
        {
            float ogMean = (c == 0 ? totOgE.x : totOgE.y) * invC;
            float ogFineMean = (c == 0 ? totOgF.x : totOgF.y) * invC;
            float inFineMean = (c == 0 ? totInF.x : totInF.y) * invC;
            float outFineMean = (c == 0 ? totOutF.x : totOutF.y) * invC;
            float inOutMean = (c == 0 ? totInOut.x : totInOut.y) * invC;
            float inCov = (c == 0 ? totInC.x : totInC.y);
            float outCov = (c == 0 ? totOutC.x : totOutC.y);
            float rGv = (c == 0) ? retG.x : retG.y;
            if (!hasCleanSplit || ogMean > TD_NUM_FLOOR || rGv > TD_NUM_FLOOR)
            {
                float leakedFineE = rGv * TD_GAIN_FINE;
                float targetFineE = inFineMean;
                if (hasCleanSplit)
                {
                    float tStd = sqrt(max(0.0, ogFineMean)) + sqrt(max(0.0, leakedFineE));
                    targetFineE = min(inFineMean, tStd * tStd);
                }
                float effOut = outFineMean;
                if (hasCleanSplit && ogFineMean > TD_NUM_FLOOR && rGv > TD_NUM_FLOOR && inCov > TD_NUM_FLOOR)
                {
                    float covRatio = (outCov > 0.0) ? (outCov / inCov) : 0.0;
                    float covImplied = targetFineE * covRatio * covRatio;
                    if (covImplied < ogFineMean) covImplied = ogFineMean;
                    if (covImplied < effOut) effOut = covImplied;
                }
                int fl = 2;
                float ab = 0.0;
                if (td_is_bad(targetFineE) || td_is_bad(effOut) || td_is_bad(inFineMean) || td_is_bad(outFineMean) || td_is_bad(inOutMean))
                {
                    fl |= 1;
                    fl |= 32;
                    ab = 1.0;
                }
                else if (targetFineE > TD_NUM_FLOOR)
                {
                    bool unreach = false;
                    ab = td_guard_addback_quadrature(inFineMean, outFineMean, inOutMean, targetFineE, effOut, unreach);
                    if (ab > 0.0) fl |= 1;
                    if (unreach) fl |= 16;
                }
                if (c == 0) { addBack.x = ab; gFlags.x = fl; }
                else        { addBack.y = ab; gFlags.y = fl; }
            }
        }
    }
    vec4 packed = vec4(addBack.x, float(gFlags.x), addBack.y, float(gFlags.y));
    if (cellValid)
        imageStore(guard_cell, cell, packed);
    td_cg4_out[qIdx] = packed;
}
#if TD_CH_STORE_FINE_DIFF
return;
#else
memoryBarrierShared();
barrier();
if (storeFineDiff || !inCell)
    return;
vec4 qOut = td_cg4_out[qIdx];
vec2 cellAddBack = vec2(qOut.x, qOut.z);
ivec2 cellGFlags = ivec2(int(round(qOut.y)), int(round(qOut.w)));
vec2 outD = vec2(0.0);
if (inAct && !cellAllVeto)
{
    outD = regRawDelta;
    if (!cellSkipFineGuard)
    {
        if ((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) outD.x += cellAddBack.x * regFineDiff.x;
        if ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0) outD.y += cellAddBack.y * regFineDiff.y;
    }
    if (u_fade_keep < 1.0) outD *= u_fade_keep;
}
imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
#endif
)GLSL";

		const std::string& CachedPassChromaGuard4QuadBody()
		{
			static const std::string cached = std::string(kPassChromaGuard4QuadPart1) + kPassChromaGuard4QuadPart2;
			return cached;
		}

		// ---- PASS C4B (L-3 / CHR-MEDIUM-1): Bilinear Smooth Layer-4 Add-Back Apply on Coded Chroma Grid ----
		extern const char* const kPassChromaSmoothGuard = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
if (p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(out_coded_delta, p, vec4(0.0));
    return;
}

float lx = td_coded_to_luma_x(float(p.x));
float ly = td_coded_to_luma_y(float(p.y));
int cx = clamp(int(floor(lx)) / TD_CELL_PX, 0, TD_CW - 1);
int cy = clamp(int(floor(ly)) / TD_CELL_PX, 0, TD_CH - 1);
vec4 priorT = texelFetch(cell_prior, ivec2(cx, cy), 0);
int expFocusBits = int(round(priorT.y));
bool bokehAllowL = (u_bokeh_mode > 0.5);
int ogMeta = int(round(texelFetch(cell_own_grain, ivec2(cx, cy), 0).w));
int wMask = int(round(texelFetch(warp_diag, ivec2(cx, cy), 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorT.x) || (priorT.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || (priorT.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorT.z) || !(priorT.z > 0.0)));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool cellAllVeto = cellNonFin || ((u_has_face_mask > 0.5) && (texelFetch(face_mask, ivec2(cx, cy), 0).x > 0.5)) ||
                   ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0) ||
                   (cellDefoc && !bokehAllowL);
if (cellAllVeto)
{
    imageStore(out_coded_delta, p, vec4(0.0));
    return;
}
bool cellSkipFineGuard = (cellDefoc && (u_skip_fine_in_bokeh > 0.5)) || ((ogMeta & 4) != 0) || ((ogMeta & 8) != 0);

vec2 outD = texelFetch(coded_delta_raw, p, 0).xy;
if (td_is_bad(outD.x)) outD.x = 0.0;
if (td_is_bad(outD.y)) outD.y = 0.0;
if (!cellSkipFineGuard)
{
    float gx = (lx + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (ly + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);

    vec2 ab00 = texelFetch(guard_dil_uv, ivec2(x0, y0), 0).xy;
    vec2 ab10 = texelFetch(guard_dil_uv, ivec2(x1, y0), 0).xy;
    vec2 ab01 = texelFetch(guard_dil_uv, ivec2(x0, y1), 0).xy;
    vec2 ab11 = texelFetch(guard_dil_uv, ivec2(x1, y1), 0).xy;
    vec2 topAb = ab00 + (ab10 - ab00) * tx;
    vec2 botAb = ab01 + (ab11 - ab01) * tx;
    vec2 addBack = topAb + (botAb - topAb) * ty;

    vec2 fineDiff = texelFetch(fine_diff, p, 0).xy;
    if (td_is_bad(fineDiff.x)) fineDiff.x = 0.0;
    if (td_is_bad(fineDiff.y)) fineDiff.y = 0.0;
    outD += addBack * fineDiff;
}
if (u_fade_keep < 1.0) outD *= u_fade_keep;
imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
)GLSL";

		// ---- PASS C4C (P-TD C7): 3x3 max-dilation of per-channel add-back fractions (smooth guard only) ----
		// Sources: violated (bit 1), finite, not from non-finite statistics (bit 32). One thread per cell, 8x8 groups.
		extern const char* const kPassChromaDilateGuard = R"GLSL(
ivec2 c = ivec2(gl_WorkGroupID.xy) * 8 + ivec2(gl_LocalInvocationID.xy);
if (c.x >= TD_CW || c.y >= TD_CH)
    return;
vec2 m = vec2(0.0);
for (int dy = -1; dy <= 1; ++dy)
{
    for (int dx = -1; dx <= 1; ++dx)
    {
        ivec2 q = clamp(c + ivec2(dx, dy), ivec2(0), ivec2(TD_CW - 1, TD_CH - 1));
        vec4 g = texelFetch(guard_cell, q, 0);
        int fb = int(round(g.y));
        int fr = int(round(g.w));
        if ((fb & 1) != 0 && (fb & 32) == 0 && !td_is_bad(g.x))
            m.x = max(m.x, max(0.0, g.x));
        if ((fr & 1) != 0 && (fr & 32) == 0 && !td_is_bad(g.z))
            m.y = max(m.y, max(0.0, g.z));
    }
}
imageStore(guard_dil_uv, c, vec4(m, 0.0, 0.0));
)GLSL";

		// ---- PASS C4-LM-ONLY (Pass 4 SC-11 realTimeLmOnly): Ultra-light 0-LDS L+M apply skipping Layer-4 blur & smooth guard ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (0 LDS, 0 barriers; writes out_coded_delta and zeroes guard_cell).
		extern const char* const kPassChromaApplyLmOnly = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
if (lx == 0 && ly == 0)
    imageStore(guard_cell, cell, vec4(0.0));

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
bool bokehAllowL = (u_bokeh_mode > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorTexel.x) || (priorTexel.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTexel.w) || (priorTexel.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTexel.z) || !(priorTexel.z > 0.0)));
bool cellVetoed = cellNonFin || ((u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5)) ||
                  ((expFocusBits & 1) != 0) ||
                  ((ogMeta & 1) != 0) ||
                  (((expFocusBits & 2) != 0) && !bokehAllowL);

int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);
for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int ox = sx * 8 + lx;
        int oy = sy * 8 + ly;
        ivec2 p = ivec2(cellStartX + ox, cellStartY + oy);
        if (ox < cellW && oy < cellH && p.x < TD_CH_W && p.y < TD_CH_H && td_coded_to_luma_cell(p) == cell)
        {
            bool inAct = validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);
            vec2 outD = vec2(0.0);
            if (inAct && !cellVetoed)
            {
                outD = texelFetch(coded_delta_raw, p, 0).xy;
                if (td_is_bad(outD.x)) outD.x = 0.0;
                if (td_is_bad(outD.y)) outD.y = 0.0;
                if (u_fade_keep < 1.0) outD *= u_fade_keep;
            }
            imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
        }
    }
}
)GLSL";

		// ---- HIGH-NEW-01 (SC-12): Ultra-light cell non-finite & diagnostic reduction when leanLumaReuseGpu skips C2A/C2EB/C2B ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (checks EVERY active coded pixel in cell, zero checkerboard skip!).
		extern const char* const kPassChromaLeanDiagHeader = R"GLSL(
shared uint td_ld_m[64];
shared float td_ld_b[64];
shared vec4 td_ld_g[64];
float td_vec_comp(vec4 v, int k) { if (k == 0) return v.x; if (k == 1) return v.y; return v.z; }
int td_luma_slot(int k) { if (k == 0) return int(round(u_luma_slot_0)); if (k == 1) return int(round(u_luma_slot_1)); return int(round(u_luma_slot_2)); }
)GLSL";

		extern const char* const kPassChromaLeanDiag = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;

int K = int(round(u_k));
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool sameCleanRec = (u_same_clean_rec > 0.5);

int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cx0 = max(cax0, cellStartX);
int cy0 = max(cay0, cellStartY);
int cx1 = min(cax1, cellEndX);
int cy1 = min(cay1, cellEndY);
int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);

uint badMask = 0u;
float borderCnt = 0.0;
vec2 gradSum = vec2(0.0);
float validCnt = 0.0;
int xClampHi = max(cax0, cax1 - 1);
int yClampHi = max(cay0, cay1 - 1);
float invTwoSubX = 0.5 / float(max(1, TD_CSUB_X));
float invTwoSubY = 0.5 / float(max(1, TD_CSUB_Y));
for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int oy = sy * 8 + ly;
        int ox = sx * 8 + lx;
        int py = cellStartY + oy;
        int px = cellStartX + ox;
        if (oy < cellH && ox < cellW && py >= cy0 && py < cy1 && px >= cx0 && px < cx1)
        {
            ivec2 p = ivec2(px, py);
            if (td_coded_to_luma_cell(p) == cell)
            {
                vec2 rv = td_rec_code2(texelFetch(rec_uv, p, 0).xy);
                vec2 cv = sameCleanRec ? rv : td_in_code2(texelFetch(cur_uv, p, 0).xy);
                if (td_is_bad(rv.x) || td_is_bad(rv.y) || td_is_bad(cv.x) || td_is_bad(cv.y))
                    badMask |= 32u;
                int xm = max(cax0, px - 1);
                int xp = min(xClampHi, px + 1);
                int ym = max(cay0, py - 1);
                int yp = min(yClampHi, py + 1);
                vec2 cXm = sameCleanRec ? td_rec_code2(texelFetch(rec_uv, ivec2(xm, py), 0).xy) : td_in_code2(texelFetch(cur_uv, ivec2(xm, py), 0).xy);
                vec2 cXp = sameCleanRec ? td_rec_code2(texelFetch(rec_uv, ivec2(xp, py), 0).xy) : td_in_code2(texelFetch(cur_uv, ivec2(xp, py), 0).xy);
                vec2 cYm = sameCleanRec ? td_rec_code2(texelFetch(rec_uv, ivec2(px, ym), 0).xy) : td_in_code2(texelFetch(cur_uv, ivec2(px, ym), 0).xy);
                vec2 cYp = sameCleanRec ? td_rec_code2(texelFetch(rec_uv, ivec2(px, yp), 0).xy) : td_in_code2(texelFetch(cur_uv, ivec2(px, yp), 0).xy);
                if (!td_is_bad(cv.x) && !td_is_bad(cv.y) &&
                    !td_is_bad(cXm.x) && !td_is_bad(cXm.y) &&
                    !td_is_bad(cXp.x) && !td_is_bad(cXp.y) &&
                    !td_is_bad(cYm.x) && !td_is_bad(cYm.y) &&
                    !td_is_bad(cYp.x) && !td_is_bad(cYp.y))
                {
                    vec2 gx = (cXp - cXm) * invTwoSubX;
                    vec2 gy = (cYp - cYm) * invTwoSubY;
                    gradSum += (gx * gx + gy * gy) / 4.0;
                }
                validCnt += 1.0;
                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                if ((packedFl & 512u) != 0u)
                    badMask |= 16u;
                if (K > 0)
                {
                    int fl = td_unpack_ref_flags(packedFl, 0);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 1u;
                }
                if (K > 1)
                {
                    int fl = td_unpack_ref_flags(packedFl, 1);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 2u;
                }
                if (K > 2)
                {
                    int fl = td_unpack_ref_flags(packedFl, 2);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 4u;
                }
            }
        }
    }
}

td_ld_m[tid] = badMask;
td_ld_b[tid] = borderCnt;
td_ld_g[tid] = vec4(gradSum, validCnt, 0.0);
memoryBarrierShared();
barrier();
if (tid < 32)
{
    td_ld_m[tid] |= td_ld_m[tid + 32];
    td_ld_b[tid] += td_ld_b[tid + 32];
    td_ld_g[tid] += td_ld_g[tid + 32];
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint totBadMask = 0u;
    float totBdr = 0.0;
    vec2 totGrad = vec2(0.0);
    float totValid = 0.0;
    for (int i = 0; i < 32; ++i)
    {
        totBadMask |= td_ld_m[i];
        totBdr += td_ld_b[i];
        totGrad += td_ld_g[i].xy;
        totValid += td_ld_g[i].z;
    }
    vec4 priorT = texelFetch(cell_prior, cell, 0);
    int expFocusBits = int(round(priorT.y));
    bool cellFocus = ((expFocusBits & 1) != 0);
    bool cellDefoc = ((expFocusBits & 2) != 0);
    bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
    bool cellNonFin = (totBadMask != 0u);
    if (td_is_bad(priorT.x) || priorT.x < 0.0)
        cellNonFin = true;
    if (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || priorT.w < 0.0))
        cellNonFin = true;
    if (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorT.z) || !(priorT.z > 0.0)))
        cellNonFin = true;
    bool cellOverlay = (K > 0);
    for (int kk = 0; kk < K; ++kk)
    {
        float mgZ = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).z;
        if (mgZ > 0.5)
        {
            cellNonFin = true;
            cellOverlay = false;
        }
        else if (!(mgZ < -0.5))
        {
            cellOverlay = false;
        }
    }
    for (int b = 0; b < 3; ++b)
    {
        vec4 lw = texelFetch(luma_weights, ivec2(b * TD_CW + cell.x, cell.y), 0);
        vec4 ld = texelFetch(luma_diag_c, ivec2(b * TD_CW + cell.x, cell.y), 0);
        if (b == 0 && (td_is_bad(ld.w) || ld.w < -1.5))
            cellNonFin = true;
        for (int kk = 0; kk < K; ++kk)
        {
            int wSlot = td_luma_slot(kk);
            if (wSlot >= 0)
            {
                if (td_is_bad(td_vec_comp(lw, wSlot)) || td_is_bad(td_vec_comp(ld, wSlot)))
                    cellNonFin = true;
            }
        }
    }
    bool cellBokehSkipH = false;
#if defined(TD_USE_CHROMA_FOCUS_MAP) && TD_USE_CHROMA_FOCUS_MAP
    {
        vec4 fm = texelFetch(ch_focus_map, cell, 0);
        if (fm.x > 0.5) cellFocus = true;
        if (fm.w > 0.5) cellNonFin = true;
        if (fm.y <= TD_NUM_FLOOR) cellBokehSkipH = true;
    }
#endif
    float ogMeta = (cellFocus ? 1.0 : 0.0) + (cellNonFin ? 2.0 : 0.0) + (cellOverlay ? 4.0 : 0.0) + (cellBokehSkipH ? 8.0 : 0.0);
    vec2 meanGradE = (totValid > 0.5 && !cellNonFin) ? max(vec2(0.0), totGrad / totValid) : vec2(0.0);
    if (td_is_bad(meanGradE.x)) meanGradE.x = 0.0;
    if (td_is_bad(meanGradE.y)) meanGradE.y = 0.0;
    imageStore(cell_own_grain, cell, vec4(meanGradE.x, meanGradE.y, totValid, ogMeta));
    uint dMask = (totBadMask & 7u) | (cellIsFace ? 8u : 0u) | (totBadMask & 16u) | (cellNonFin ? 32u : 0u);
    imageStore(warp_diag, cell, vec4(totBdr, float(dMask), 0.0, 0.0));
    imageStore(cell_diag_flags, cell, vec4((cellFocus || cellDefoc) ? 1.0 : 0.0, cellNonFin ? 1.0 : 0.0, 0.0, 0.0));
}
)GLSL";

		// ---- HIGH-NEW-01: Compact 2-Texel (8-Float / 32-Byte) Live Zero-Copy Chroma GPU Counter Summary Reduction ----
		// Matches luma td_v2_p5_counter_summary so readbackCellDiagnostics == false still reports exact nonFiniteCells,
		// guardViolationCells, focusVetoCells, singularCells, singleRefA2Cells, faceMaskedCells, & borderBilinearPixels!
		extern const char* const kPassChromaCounterSummaryHeader = R"GLSL(
shared vec4 td_ch_csum0[256];
shared vec4 td_ch_csum1[256];
)GLSL";

		extern const char* const kPassChromaCounterSummary = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;

vec4 a0 = vec4(0.0);
vec4 a1 = vec4(0.0);
for (int idx = tid; idx < totalCells; idx += 256)
{
    int cx = idx % TD_CW;
    int cy = idx / TD_CW;
    ivec2 cell = ivec2(cx, cy);
    vec4 df = texelFetch(cell_diag_flags, cell, 0);
    vec4 gc = texelFetch(guard_cell, cell, 0);
    vec2 wd = texelFetch(warp_diag, cell, 0).xy;

    int gFlCb = int(round(gc.y));
    int gFlCr = int(round(gc.w));
    bool guardHit = (((gFlCb & 1) != 0 && gc.x > 0.0) || ((gFlCr & 1) != 0 && gc.z > 0.0));
    int wMask = int(round(wd.y));
    bool nonFin = (df.y > 0.5) || ((wMask & (7 | 16 | 32)) != 0);

    a0.x += (df.x > 0.5) ? 1.0 : 0.0;
    a0.y += nonFin ? 1.0 : 0.0;
    a0.z += guardHit ? 1.0 : 0.0;
    a0.w += (df.z > 0.5) ? 1.0 : 0.0;

    a1.x += (df.w > 0.5) ? 1.0 : 0.0;
    a1.y += ((wMask & 8) != 0) ? 1.0 : 0.0;
    a1.z += max(0.0, wd.x);
    a1.w += (((gFlCb | gFlCr) & 16) != 0) ? 1.0 : 0.0; // P-TD C6: add-back target unreachable
}

td_ch_csum0[tid] = a0;
td_ch_csum1[tid] = a1;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_ch_csum0[tid] += td_ch_csum0[tid + s];
        td_ch_csum1[tid] += td_ch_csum1[tid + s];
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    imageStore(counter_summary, ivec2(0, 0), td_ch_csum0[0]);
    imageStore(counter_summary, ivec2(1, 0), td_ch_csum1[0]);
}
)GLSL";

		// ---- P-TD2 D1: GPU mirror of the CPU CHR-HIGH-4 anchor held-out veto (TdV2Chroma.cpp; Cb only, like the CPU) ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (64 threads stride the cell's coded pixels; two LDS reductions, mean-centred like CPU).
		// Per cell on the anchor ref's slot: mid-band NCC(cur M, anchor M) below nccMin, or |mean(anchor L) - mean(cur L)| above cLim,
		// or no valid anchor pixel -> gateL = gateMH = gateH = 0 (nonfinite .z kept). veto_flag.x = 1 marks the cell for the counter pass.
		extern const char* const kPassChromaAnchorVetoHeader = R"GLSL(
shared vec4 td_av_s0[64];
shared float td_av_n[64];

bool td_av_fetch(ivec2 p, out float cM, out float aM, out float cL, out float aL)
{
    cM = 0.0;
    aM = 0.0;
    cL = 0.0;
    aL = 0.0;
    uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
    if ((td_unpack_ref_flags(packedFl, int(round(u_anchor_k))) & 1) == 0)
        return false;
    ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));
    vec2 cLv = td_ch_fetch_l(cur_l, p, cHalfActive);
    vec2 aLv = td_ch_fetch_l(ref_l, p, cHalfActive);
    vec4 cMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
    vec4 aMH = td_ch_unpack_mh(texelFetch(ref_mh, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
    cMH.xy = cMH.xy - cLv;
    aMH.xy = aMH.xy - aLv;
#endif
    cM = (u_coarse_only > 0.5) ? 0.0 : cMH.x;
    aM = (u_coarse_only > 0.5) ? 0.0 : aMH.x;
    cL = cLv.x;
    aL = aLv.x;
    return true;
}

void td_av_reduce(int tid)
{
    memoryBarrierShared();
    barrier();
    for (int s = 32; s > 0; s >>= 1)
    {
        if (tid < s)
        {
            td_av_s0[tid] += td_av_s0[tid + s];
            td_av_n[tid] += td_av_n[tid + s];
        }
        memoryBarrierShared();
        barrier();
    }
}
)GLSL";

		extern const char* const kPassChromaAnchorVeto = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
int tid = int(gl_LocalInvocationID.y) * 8 + int(gl_LocalInvocationID.x);
int anchorChK = int(round(u_anchor_k));
int mgAnchorK = int(round(u_mg_anchor_k));
ivec2 gp = ivec2(mgAnchorK * TD_CW + cell.x, cell.y);
vec4 mg = texelFetch(motion_gate_src, gp, 0);
bool gateOpen = (mg.x > 0.0) || (mg.y > 0.0);
ivec4 cAct = ivec4(int(round(u_cax0)), int(round(u_cay0)), int(round(u_cax1)), int(round(u_cay1)));
// Same pixel range as the CPU veto in TdV2Chroma.cpp (not the exact-siting set C2A uses).
int x0 = max(cAct.x, (cell.x * TD_CELL_PX) / TD_CSUB_X);
int x1 = min(cAct.z, ((cell.x + 1) * TD_CELL_PX + TD_CSUB_X - 1) / TD_CSUB_X);
int y0 = max(cAct.y, (cell.y * TD_CELL_PX) / TD_CSUB_Y);
int y1 = min(cAct.w, ((cell.y + 1) * TD_CELL_PX + TD_CSUB_Y - 1) / TD_CSUB_Y);
int rowW = max(1, x1 - x0);
int nPx = gateOpen ? (max(0, x1 - x0) * max(0, y1 - y0)) : 0;
float cM, aM, cL, aL;

vec4 acc = vec4(0.0);
float cnt = 0.0;
for (int i = tid; i < nPx; i += 64)
{
    if (td_av_fetch(ivec2(x0 + (i % rowW), y0 + (i / rowW)), cM, aM, cL, aL))
    {
        acc += vec4(cM, aM, cL, aL);
        cnt += 1.0;
    }
}
td_av_s0[tid] = acc;
td_av_n[tid] = cnt;
td_av_reduce(tid);
float n = td_av_n[0];
vec4 sums = td_av_s0[0];
memoryBarrierShared();
barrier();
float invN = 1.0 / max(n, 1.0);
float muCM = sums.x * invN;
float muAM = sums.y * invN;
vec4 acc2 = vec4(0.0);
for (int i = tid; i < nPx; i += 64)
{
    if (td_av_fetch(ivec2(x0 + (i % rowW), y0 + (i / rowW)), cM, aM, cL, aL))
    {
        float dc = cM - muCM;
        float da = aM - muAM;
        acc2 += vec4(dc * dc, da * da, dc * da, 0.0);
    }
}
td_av_s0[tid] = acc2;
td_av_n[tid] = 0.0;
td_av_reduce(tid);
if (tid != 0)
    return;
bool ok = false;
if (gateOpen)
{
    ok = (n > 0.5);
    if (ok)
    {
        vec4 r = td_av_s0[0] * invN;
        if (r.x > u_mid_floor && r.y > u_mid_floor)
        {
            float ncc = r.z / sqrt(r.x * r.y);
            float nEff = max(1.0, n / u_corr_area);
            float nccMin = min(u_ncc_cap, u_ncc_gamma / sqrt(nEff));
            if (td_is_bad(ncc) || ncc < nccMin)
                ok = false;
        }
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, cell, 0).z : 1.0;
        float stepSc = (td_is_bad(rawSc) || !(rawSc > 0.0)) ? 1.0 : clamp(rawSc, u_step_scale_min, u_step_scale_max);
        float nEffL = max(1.0, n / TD_CORR_AREA_L);
        float cLim = (u_enable_asym_blind_c > 0.5)
            ? (u_limit_kappa * sqrt(max(u_step_noise_var * stepSc * stepSc, u_quant_var) / nEffL))
            : (u_limit_kappa * sqrt(max(u_step_noise_var * stepSc * stepSc, u_quant_var) * u_gain_low));
        if (abs((sums.w - sums.z) * invN) > cLim)
            ok = false;
    }
}
// Write all 3 motion-gate slots to write-only motion_gate_dst (zero READWRITE UAV on RGBA32F for D3D11/WARP),
// remapping each slot s through u_mg_slot{0,1,2} when copying from luma's motion_gate texture.
int mgSlots[3] = int[3](int(round(u_mg_slot0)), int(round(u_mg_slot1)), int(round(u_mg_slot2)));
for (int s = 0; s < 3; ++s)
{
    ivec2 dstP = ivec2(s * TD_CW + cell.x, cell.y);
    int srcS = clamp(mgSlots[s], 0, 2);
    ivec2 srcP = ivec2(srcS * TD_CW + cell.x, cell.y);
    vec4 v = (s == anchorChK)
        ? ((gateOpen && !ok) ? vec4(0.0, 0.0, mg.z, 0.0) : mg)
        : texelFetch(motion_gate_src, srcP, 0);
    imageStore(motion_gate_dst, dstP, v);
}
imageStore(veto_flag, cell, vec4((gateOpen && !ok) ? 1.0 : 0.0, 0.0, 0.0, 0.0));
)GLSL";

		// P-TD2 D1: single-workgroup reduction of veto_flag.x into counter_summary texel (2,0).x (texels 0,1 belong to the C5 summary).
		extern const char* const kPassChromaAnchorVetoCountHeader = R"GLSL(
shared float td_avc[256];
)GLSL";

		extern const char* const kPassChromaAnchorVetoCount = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;
float a = 0.0;
for (int idx = tid; idx < totalCells; idx += 256)
    a += (texelFetch(veto_flag, ivec2(idx % TD_CW, idx / TD_CW), 0).x > 0.5) ? 1.0 : 0.0;
td_avc[tid] = a;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
        td_avc[tid] += td_avc[tid + s];
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
    imageStore(counter_summary, ivec2(2, 0), vec4(td_avc[0], 0.0, 0.0, 0.0));
)GLSL";

		// ---- Pillar-2 Speedup #2 + BLOCKER-2: 100% GPU-Resident 32-Slot Chroma Rolling-Median A2ePriorHistory ----
		// Dispatch: 1x1x1 WG of 12 threads (tid 0..11 -> chIdx = tid / 6, sub = tid % 6, b = sub / 2, ac = sub & 1).
		// Mirrors CPU A2ePriorHistory::ApplyCapAndRecord 1:1 (role-isolated >=2 cap, post-cap write, monotonic time pruning,
		// frozen-history retention across long fades) while preserving savedUnsplitG in (0, chIdx).w!
		extern const char* const kPassChromaEbHistoryUpdate = R"GLSL(
int tid = int(gl_LocalInvocationID.x);
int histSlots = int(round(u_eb_hist_slots));
if (tid >= histSlots)
    return;
int refSlot = tid / 12;
int rem12 = tid % 12;
int chIdx = rem12 / 6;
int sub = rem12 % 6;
int b = sub / 2;
int ac = sub & 1;
int ebBaseX = refSlot * 6;
int row = tid;
bool resetCut = (u_reset_cut > 0.5);
bool freezeHist = (u_freeze_hist > 0.5);
float nowSec = u_elapsed_sec;
float horizonSec = u_horizon_sec;
int curRole = int(round(u_frame_role));
int writeSlot = int(round(u_write_slot)) & 31;

vec4 rawSelf = texelFetch(eb_prior_in, ivec2(ebBaseX + b * 2 + ac, chIdx), 0);
vec4 rawOther = texelFetch(eb_prior_in, ivec2(ebBaseX + b * 2 + (1 - ac), chIdx), 0);
float savedUnsplitG = (refSlot == 0 && b == 0 && ac == 0) ? rawSelf.w : 0.0;
bool rawSelfValid = (rawSelf.z > 0.5) && !td_is_bad(rawSelf.x) && (rawSelf.x >= 0.0);
bool rawOtherValid = (rawOther.z > 0.5) && !td_is_bad(rawOther.x) && (rawOther.x >= 0.0);
float candU = rawSelfValid ? rawSelf.x : (rawOtherValid ? rawOther.x : 0.0);
float candTau = (rawSelf.z >= 1.5 && !td_is_bad(rawSelf.y) && rawSelf.y > 0.0)
    ? rawSelf.y : ((rawOther.z >= 1.5 && !td_is_bad(rawOther.y) && rawOther.y > 0.0) ? rawOther.y : 0.0);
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
bool outOk = candValid;

// HIGH-B: The loop above already cleared ringEntries[0..31] and zeroed nCap/nSame/nAny/hasFrozen when resetCut is true,
// so Frame 1 post-start/post-cut runs normally (nCap == 0 -> no stale cap) and records its valid outU into writeSlot!
if (freezeHist)
{
    if (!candValid && hasFrozen)
    {
        outU = lastFrozenU;
        outTau = 0.0;
        outOk = true;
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
        outOk = true;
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

float outCnt = outOk ? max(1.0, rawSelf.z) : 0.0;
imageStore(eb_prior_out, ivec2(ebBaseX + b * 2 + ac, chIdx), vec4(outOk ? max(0.0, outU) : 0.0, outOk ? max(0.0, outTau) : 0.0, outCnt, savedUnsplitG));
)GLSL";

	} // namespace ChromaShaders
} // namespace Gpu
} // namespace TdV2
