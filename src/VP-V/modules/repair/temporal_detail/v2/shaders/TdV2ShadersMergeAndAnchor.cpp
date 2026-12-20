// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Shaders — Pass 2B Merge & Active-Set Solve, Pass 1-ANC/1-DRIFT/1-ANC-FUSED Anchor Audit.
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
	// Split kPass2MergeAndSolve into Part1 + Part2 (UPG-MED-1: stay well below MSVC C2026 16,380 B limit!).
	extern const char* const kPass2MergeAndSolvePart1a = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
int estMode = int(round(u_estimator));
bool enableEbShrink = (u_enable_eb_shrink > 0.5);
bool mergePrevStats = (u_merge_prev_stats > 0.5);

vec4 fInfo = texelFetch(cell_focus, cell, 0);
int fFlags = int(round(fInfo.x));
bool focusChange = ((fFlags & 1) != 0);
bool isDefocused = ((fFlags & 2) != 0);
bool expFocusChange = ((fFlags & 4) != 0);
bool opticalDefoc = ((fFlags & 8) != 0);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool enableRegionTailoring = (u_enable_region_tailoring > 0.5);
bool enableRegionDeband = (u_enable_region_deband > 0.5);
float bokehMatchDelta = max(0.0, u_bokeh_match_delta);
bool anyRegionFeature = enableRegionTailoring || (bokehMatchDelta > 0.0) || enableRegionDeband;
float cellOwnGrainVar = max(0.0, fInfo.y);
float spatialDetailRms = fInfo.z;
bool isFace = (fInfo.w > 0.5);

bool cellNonFinite = ((fFlags & (32 | 128)) != 0);
bool cellOverlay = (K > 0);
bool cellStepScaleBad = false;
bool cellSingular = false;
bool cellSingleRefA2 = false;

for (int k = 0; k < K; ++k)
{
    float mgZ = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z;
    if (mgZ > 0.5)
    {
        cellNonFinite = true;
        cellOverlay = false;
    }
    else if (!(mgZ < -0.5))
    {
        cellOverlay = false;
    }
}

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
float rawGv = priorTexel.x;
float cellRetGVar = 0.0;
if (td_is_bad(rawGv) || rawGv < 0.0)
{
    cellNonFinite = true;
}
else
{
    cellRetGVar = rawGv;
}

float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? priorTexel.z : 1.0;
float cellStepScale = 0.0;
if (td_is_bad(rawStepScale) || !(rawStepScale > 0.0))
{
    cellNonFinite = true;
    cellStepScaleBad = true;
}
else
{
    cellStepScale = clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
}
float cellStepScaleSq = cellStepScale * cellStepScale;

vec2 cellLumaStat = texelFetch(cell_stats, ivec2(cell.x, 2 * TD_CH + cell.y), 0).zw;
float cellMeanCleanY = cellLumaStat.x;
float cellStdCleanY = cellLumaStat.y;

// Stage A4-1: Continuous per-cell region descriptors (P11 pre-evaluated in Pass 2A, plus P12/kEdgeMap/P10g).
bool cellRegNonFinite = ((fFlags & 32) != 0);
if (cellRegNonFinite)
    cellNonFinite = true;
float regFocusConf = 1.0;
float regTexDensity = 0.0;
float regEdgeStrength = 0.0;
float regP10gShare = 0.0;
bool regCurOutOfFocus = isDefocused || opticalDefoc;
float regFocusDelta0 = 0.0, regFocusDelta1 = 0.0, regFocusDelta2 = 0.0;
#if TD_NEED_REGION_AUX
int regEffMaskL = 0;
int regEffMaskMH = 0;
int regEffMaskH = 0;
if (anyRegionFeature)
{
    if ((fFlags & 32) != 0)
        cellRegNonFinite = true;
    regCurOutOfFocus = ((fFlags & 16) != 0);
    vec4 fAux = texelFetch(cell_region_aux, ivec2(cell.x, cell.y), 0);
    vec4 eAux = texelFetch(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), 0);
    regFocusConf = fAux.x;
    regFocusDelta0 = fAux.y;
    regFocusDelta1 = fAux.z;
    regFocusDelta2 = fAux.w;
    int regPackedMasks = int(round(eAux.x));
    regEffMaskL = regPackedMasks & 7;
    regEffMaskMH = (regPackedMasks >> 3) & 7;
    regEffMaskH = (regPackedMasks >> 12) & 7;
    float curEnergyAux = eAux.y;

    vec4 extP = (u_has_region_priors > 0.5) ? texelFetch(region_priors_in, cell, 0) : vec4(-1.0);
    if (u_has_region_priors > 0.5 && (td_is_bad(extP.x) || td_is_bad(extP.y)))
        cellRegNonFinite = true;
    if (cellRegNonFinite)
        cellNonFinite = true;

    float stepSqEff = (cellStepScaleSq > 0.0) ? cellStepScaleSq : 1.0;
    float effNoiseV = max(TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
    float gainMD3 = TD_GAIN_MID + TD_GAIN_D3;

    if (!td_is_bad(extP.x) && extP.x >= 0.0)
    {
        regTexDensity = clamp(extP.x, 0.0, 1.0);
    }
    else
    {
        float curMVarR = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
        float curHVarR = spatialDetailRms * spatialDetailRms;
        float cleanMR = max(0.0, curMVarR - cellRetGVar * TD_GAIN_MID * u_psd_mid);
        float cleanHR = max(0.0, curHVarR - cellRetGVar * TD_GAIN_FINE * u_psd_fine);
        float texFloor = 2.0 * (TD_GAIN_MID + TD_GAIN_FINE) * effNoiseV * stepSqEff;
        regTexDensity = td_smoothstep_c1(0.5 * texFloor, 2.0 * texFloor, cleanMR + cleanHR);
    }

    if (!td_is_bad(extP.y) && extP.y >= 0.0)
    {
        regEdgeStrength = clamp(extP.y, 0.0, 1.0);
    }
    else
    {
        float md3NV = gainMD3 * effNoiseV * stepSqEff;
        float edgeFloor = sqrt(max(TD_NUM_FLOOR, md3NV));
        float edgeProxy = sqrt(max(0.0, curEnergyAux - md3NV));
        regEdgeStrength = td_smoothstep_c1(edgeFloor, 3.0 * edgeFloor, edgeProxy);
    }

    regP10gShare = td_smoothstep_c1(0.5 * TD_BASE_QUANT_VAR, 9.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
}
#endif
float regBandGain0 = 1.0;
float regBandGain1 = enableRegionTailoring ? regFocusConf : 1.0;
float regBandGain2 = enableRegionTailoring ? (regFocusConf * (1.0 - regP10gShare * (1.0 - regTexDensity))) : 1.0;

float cellWeightSumAll = 0.0;
float midWeightSum = 0.0;
float cellResEnergy = 0.0;
int activeBandBits = 0;
float cellDebandAddedShare = 0.0;
float cellDebandQuantStep = 0.0;
vec4 diagB1Out = vec4(0.0);
vec4 bandW[3];
bandW[0] = vec4(0.0);
bandW[1] = vec4(0.0);
bandW[2] = vec4(0.0);
float bandU[3];
bandU[0] = 0.0;
bandU[1] = 0.0;
bandU[2] = 0.0;

int p2bAncIdx = int(round(u_anchor_ref_idx));
bool p2bAncBarred = (u_has_cell_drift > 0.5) && (p2bAncIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);
float cellDpbVoterGate = 1.0;
bool cellDpbVoterVetoed = false;
vec4 refE_M = texelFetch(cell_ref_energy, ivec2(cell.x, cell.y), 0);
vec4 refE_H = texelFetch(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), 0);
float bokehFocusConf = refE_H.w;
bool rtLmOnly = (u_realtime_lm_only > 0.5);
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
float effBlurNoiseMPool = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
float ownCM[3][3];
for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCM[oi][oj] = 0.0;
bool hasOwnCM = false;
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
        ownCM[0][0] = ownDm.x; ownCM[1][1] = ownDm.y; ownCM[2][2] = ownDm.z;
        ownCM[0][1] = mT1.y * invNm + mT0.y * mT0.z; ownCM[1][0] = ownCM[0][1];
        ownCM[0][2] = mT1.z * invNm + mT0.y * mT0.w; ownCM[2][0] = ownCM[0][2];
        ownCM[1][2] = mT2.x * invNm + mT0.z * mT0.w; ownCM[2][1] = ownCM[1][2];
        hasOwnCM = true;
        ownNmPoolRef = mT0.x;
        if (estMode != 1)
        {
            float curMVm = max(0.0, mT2.z);
            float effRetGM = cellRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
            float gTermM = effRetGM * TD_GAIN_MID * u_psd_mid;
            float gTermHM = effRetGM * TD_GAIN_FINE * u_psd_fine;
            float effBlurNoiseM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginM = effBlurNoiseM * TD_GAIN_MID * cellStepScaleSq;
            float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
            float curCleanHM = max(0.0, spatialDetailRms * spatialDetailRms - gTermHM);
            bool asym2bInit = (u_enable_asym_blind_c > 0.5);
            vec3 ownDh2b = vec3(0.0);
            float qMarginHM = effBlurNoiseM * TD_GAIN_FINE * cellStepScaleSq;
            if (asym2bInit)
            {
                vec4 hT0 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                if (hT0.x > 0.5)
                {
                    vec4 hT1 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                    vec4 hT2 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                    float invNh = 1.0 / hT0.x;
                    ownDh2b = vec3(
                        max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                        max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                        max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                }
            }
            if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM0 = td_band_warp_gain(1, mv0), wgH0 = td_band_warp_gain(2, mv0);
                bool hAtt0 = (max(0.0, refE_H.x - gTermHM) < wgH0 * curCleanHM) ||
                             (asym2bInit && (((refE_H.x - wgH0 * spatialDetailRms * spatialDetailRms) - ownDh2b.x) <= qMarginHM));
                hAttM0 = hAtt0;
                refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(curMVm, refE_M.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
            }
            if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM1 = td_band_warp_gain(1, mv1), wgH1 = td_band_warp_gain(2, mv1);
                bool hAtt1 = (max(0.0, refE_H.y - gTermHM) < wgH1 * curCleanHM) ||
                             (asym2bInit && (((refE_H.y - wgH1 * spatialDetailRms * spatialDetailRms) - ownDh2b.y) <= qMarginHM));
                hAttM1 = hAtt1;
                refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(curMVm, refE_M.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
            }
            if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM2 = td_band_warp_gain(1, mv2), wgH2 = td_band_warp_gain(2, mv2);
                bool hAtt2 = (max(0.0, refE_H.z - gTermHM) < wgH2 * curCleanHM) ||
                             (asym2bInit && (((refE_H.z - wgH2 * spatialDetailRms * spatialDetailRms) - ownDh2b.z) <= qMarginHM));
                hAttM2 = hAtt2;
                refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(curMVm, refE_M.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
            }
        }
    }
}
)GLSL";

	// R2-P4: Match CPU TdV2ReferenceEngine.cpp:3057-3092 when ownSampleCount == 0 (!hasOwnCM) and pooled M-band nPool > 0.5,
	// BEFORE b == 0 runs (keeping {0, 1, 2} loop order intact so cellDpbVoterGate from b == 0 still gates b == 1 and b == 2!).
	static const char* const kPass2MergeAndSolvePart1aTail = R"GLSL(
if (!hasOwnCM && estMode != 1 && !isFace && !cellNonFinite && !cellRegNonFinite && !cellStepScaleBad)
{
#if TD_NEED_REGION_AUX
    int centerMaskM = regEffMaskMH;
#else
    bool focusVetoM = focusChange || (isDefocused && (!(u_bokeh_mode > 1.5) || !bokehAllowL));
    int centerMaskM = 0;
    if (!focusVetoM)
    {
        for (int kk = 0; kk < K; ++kk)
        {
            if (kk == p2bAncIdx && p2bAncBarred) continue;
            if (texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).y > 0.0)
                centerMaskM |= (1 << kk);
        }
    }
#endif
    if (centerMaskM != 0)
    {
        int bandPoolRM = int(round(u_pool_r_m));
        float nPoolM = 0.0;
        vec3 muPoolM = vec3(0.0);
        float s00M = 0.0, s11M = 0.0, s22M = 0.0;
        for (int dy = -2; dy <= 2; ++dy)
        {
            if (abs(dy) > bandPoolRM) continue;
            int ncy = cell.y + dy;
            if (ncy < 0 || ncy >= TD_CH) continue;
            for (int dx = -2; dx <= 2; ++dx)
            {
                if (abs(dx) > bandPoolRM) continue;
                int ncx = cell.x + dx;
                if (ncx < 0 || ncx >= TD_CW) continue;
#if TD_NEED_REGION_AUX
                if (u_has_region_priors > 0.5)
                {
                    vec4 nExtPM = texelFetch(region_priors_in, ivec2(ncx, ncy), 0);
                    if (td_is_bad(nExtPM.x) || td_is_bad(nExtPM.y)) continue;
                }
#endif
                vec4 t0M = texelFetch(cell_stats, ivec2(TD_CW + ncx, ncy), 0);
                float ncM = t0M.x;
                if (ncM <= 0.5) continue;
                vec4 t2M = texelFetch(cell_stats, ivec2(TD_CW + ncx, 2 * TD_CH + ncy), 0);
                if ((int(round(t2M.w)) & centerMaskM) != centerMaskM) continue;
                vec3 mucM = t0M.yzw;
                vec4 t1M = texelFetch(cell_stats, ivec2(TD_CW + ncx, TD_CH + ncy), 0);
                if (nPoolM <= 0.5)
                {
                    nPoolM = ncM; muPoolM = mucM;
                    s00M = t1M.x; s11M = t1M.w; s22M = t2M.y;
                }
                else
                {
                    float nNewM = nPoolM + ncM;
                    vec3 dM = mucM - muPoolM;
                    float wM = (nPoolM * ncM) / nNewM;
                    muPoolM += dM * (ncM / nNewM);
                    s00M += t1M.x + dM.x * dM.x * wM;
                    s11M += t1M.w + dM.y * dM.y * wM;
                    s22M += t2M.y + dM.z * dM.z * wM;
                    nPoolM = nNewM;
                }
            }
        }
        bool lowMotionM = mergePrevStats;
        if (lowMotionM)
        {
            float maxSpdM = 0.5 * float(TD_CELL_PX);
            for (int kk = 0; kk < K; ++kk)
            {
                int slotM = clamp(td_p2b_motion_slot(kk), 0, 2);
                vec2 mvLM = texelFetch(motion_vec, ivec2(slotM * TD_CW + cell.x, cell.y), 0).xy;
                if (td_is_bad(mvLM.x) || td_is_bad(mvLM.y) || length(mvLM) >= maxSpdM)
                {
                    lowMotionM = false;
                    break;
                }
            }
        }
        if (lowMotionM && nPoolM > 0.5)
        {
            for (int dy = -2; dy <= 2; ++dy)
            {
                if (abs(dy) > bandPoolRM) continue;
                int ncy = cell.y + dy;
                if (ncy < 0 || ncy >= TD_CH) continue;
                for (int dx = -2; dx <= 2; ++dx)
                {
                    if (abs(dx) > bandPoolRM) continue;
                    int ncx = cell.x + dx;
                    if (ncx < 0 || ncx >= TD_CW) continue;
                    vec4 pt0M = texelFetch(prev_cell_stats, ivec2(TD_CW + ncx, ncy), 0);
                    float pncM = pt0M.x;
                    if (pncM <= 0.5) continue;
                    vec4 pt2M = texelFetch(prev_cell_stats, ivec2(TD_CW + ncx, 2 * TD_CH + ncy), 0);
                    if ((int(round(pt2M.w)) & centerMaskM) != centerMaskM) continue;
                    vec3 pmucM = pt0M.yzw;
                    vec4 pt1M = texelFetch(prev_cell_stats, ivec2(TD_CW + ncx, TD_CH + ncy), 0);
                    float nNewM = nPoolM + pncM;
                    vec3 dM = pmucM - muPoolM;
                    float wM = (nPoolM * pncM) / nNewM;
                    muPoolM += dM * (pncM / nNewM);
                    s00M += pt1M.x + dM.x * dM.x * wM;
                    s11M += pt1M.w + dM.y * dM.y * wM;
                    s22M += pt2M.y + dM.z * dM.z * wM;
                    nPoolM = nNewM;
                }
            }
        }
        if (nPoolM > 0.5)
        {
            float invNmP = 1.0 / nPoolM;
            vec3 poolDm = vec3(
                max(0.0, s00M * invNmP + muPoolM.x * muPoolM.x),
                max(0.0, s11M * invNmP + muPoolM.y * muPoolM.y),
                max(0.0, s22M * invNmP + muPoolM.z * muPoolM.z));
            float curMVm = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
            float effRetGM = cellRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
            float gTermM = effRetGM * TD_GAIN_MID * u_psd_mid;
            float gTermHM = effRetGM * TD_GAIN_FINE * u_psd_fine;
            float effBlurNoiseM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginM = effBlurNoiseM * TD_GAIN_MID * cellStepScaleSq;
            float qMarginHM = effBlurNoiseM * TD_GAIN_FINE * cellStepScaleSq;
            float nEffPoolM = td_effective_samples_for_band(1, nPoolM);
            float curCleanHM = max(0.0, spatialDetailRms * spatialDetailRms - gTermHM);
            bool asym2bInit = (u_enable_asym_blind_c > 0.5);
            vec3 ownDh2b = vec3(0.0);
            if (asym2bInit)
            {
                vec4 hT0 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                if (hT0.x > 0.5)
                {
                    vec4 hT1 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                    vec4 hT2 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                    float invNh = 1.0 / hT0.x;
                    ownDh2b = vec3(
                        max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                        max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                        max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                }
            }
            if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM0 = td_band_warp_gain(1, mv0), wgH0 = td_band_warp_gain(2, mv0);
                bool hAtt0 = (max(0.0, refE_H.x - gTermHM) < wgH0 * curCleanHM) ||
                             (asym2bInit && (((refE_H.x - wgH0 * spatialDetailRms * spatialDetailRms) - ownDh2b.x) <= qMarginHM));
                hAttM0 = hAtt0;
                refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(curMVm, refE_M.x, poolDm.x, gTermM, qMarginM, nEffPoolM, wgM0);
            }
            if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM1 = td_band_warp_gain(1, mv1), wgH1 = td_band_warp_gain(2, mv1);
                bool hAtt1 = (max(0.0, refE_H.y - gTermHM) < wgH1 * curCleanHM) ||
                             (asym2bInit && (((refE_H.y - wgH1 * spatialDetailRms * spatialDetailRms) - ownDh2b.y) <= qMarginHM));
                hAttM1 = hAtt1;
                refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(curMVm, refE_M.y, poolDm.y, gTermM, qMarginM, nEffPoolM, wgM1);
            }
            if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM2 = td_band_warp_gain(1, mv2), wgH2 = td_band_warp_gain(2, mv2);
                bool hAtt2 = (max(0.0, refE_H.z - gTermHM) < wgH2 * curCleanHM) ||
                             (asym2bInit && (((refE_H.z - wgH2 * spatialDetailRms * spatialDetailRms) - ownDh2b.z) <= qMarginHM));
                hAttM2 = hAtt2;
                refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(curMVm, refE_M.z, poolDm.z, gTermM, qMarginM, nEffPoolM, wgM2);
            }
        }
    }
}
)GLSL";

	extern const char* const kPass2MergeAndSolvePart1b = R"GLSL(
for (int b = 0; b < 3; ++b)
{
    if (rtLmOnly && b == 2)
    {
        bandW[2] = vec4(0.0);
        bandU[2] = 0.0;
        imageStore(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), vec4(0.0));
        continue;
    }
#if TD_NEED_REGION_AUX
    int centerMask = (b == 0) ? regEffMaskL : ((b == 1) ? regEffMaskMH : regEffMaskH);
#else
    bool focusVetoB = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                      (b == 2 && u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
    int centerMask = 0;
    if (!focusVetoB)
    {
        for (int kk = 0; kk < K; ++kk)
        {
            if (kk == p2bAncIdx && p2bAncBarred) continue;
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
    }
#endif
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
    float centerGateScale = TD_BASE_QUANT_VAR * td_band_gain(b);

    if (centerMask != 0)
    {
        vec4 cT0 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), 0);
        if (cT0.x > 0.5)
        {
            vec4 cT1 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
            vec4 cT2 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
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
        centerGateScale = max(centerTrace, TD_BASE_QUANT_VAR * td_band_gain(b));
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
                    vec4 nExtP = texelFetch(region_priors_in, ivec2(ncx, ncy), 0);
                    if (td_is_bad(nExtP.x) || td_is_bad(nExtP.y)) continue;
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
                if (b != 1 && (dx != 0 || dy != 0) && hasOwnStats)
                {
                    float invNc = 1.0 / nc;
                    float nTr = 0.0;
                    if ((centerMask & 1) != 0) nTr += max(0.0, t1.x * invNc + muc.x * muc.x);
                    if ((centerMask & 2) != 0) nTr += max(0.0, t1.w * invNc + muc.y * muc.y);
                    if ((centerMask & 4) != 0) nTr += max(0.0, t2.y * invNc + muc.z * muc.z);
                    if (nTr > 9.0 * centerGateScale) continue;
                }

                {
                    vec4 nPrior2b = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
                    float nRawRetG = (td_is_bad(nPrior2b.x) || nPrior2b.x < 0.0) ? 0.0 : nPrior2b.x;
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
                    vec4 nRefE2b = texelFetch(cell_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, TD_CH + ncy), 0);
                    poolCurESum += nc * nRefE2b.w;
                    poolRefESum += nc * nRefE2b.xyz;
                    poolECnt += nc;
                }

                // Exact Chan-Pebay parallel second-moment merge (zero catastrophic cancellation).
                if (nPool <= 0.5)
                {
                    nPool = nc;
                    muPool = muc;
                    s00 = t1.x; s01 = t1.y; s02 = t1.z; s11 = t1.w;
                    s12 = t2.x; s22 = t2.y;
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

    // Optional default-OFF 2-frame same-role statistics-only pooling (TD-U4 / Owner D4(b) / UPG-MED-2):
    // merges ONLY cell statistics from the previous same-role frame on low-motion cells (|v| < 0.5 * TD_CELL_PX).
    bool lowMotionForMerge = mergePrevStats && (centerMask != 0);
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
                if (b != 1 && (dx != 0 || dy != 0) && hasOwnStats)
                {
                    float invPnc = 1.0 / pnc;
                    float pTr = 0.0;
                    if ((centerMask & 1) != 0) pTr += max(0.0, pt1.x * invPnc + pmuc.x * pmuc.x);
                    if ((centerMask & 2) != 0) pTr += max(0.0, pt1.w * invPnc + pmuc.y * pmuc.y);
                    if ((centerMask & 4) != 0) pTr += max(0.0, pt2.y * invPnc + pmuc.z * pmuc.z);
                    if (pTr > 9.0 * centerGateScale) continue;
                }
                {
                    // MED-2: Read previous same-role frame's saved (effLowGrain, effRetainedGrain) snapshot.
                    vec2 prevG2b = texelFetch(prev_cell_ref_energy, ivec2(2 * TD_CW + ncx, ncy), 0).xy;
                    float pBandG = (b == 0) ? prevG2b.x : prevG2b.y;
                    poolGrainSum += pnc * pBandG;
                    poolGrainCnt += pnc;
                }
                if (b >= 1)
                {
                    vec4 pRefE2b = texelFetch(prev_cell_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, ncy), 0);
                    poolCurESum += pnc * pRefE2b.w;
                    poolRefESum += pnc * pRefE2b.xyz;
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

	extern const char* const kPass2MergeAndSolvePart2a = R"GLSL(
    vec4 wOut = vec4(0.0);
    vec4 diagOut = vec4(0.0);

    // Pass-1 Face / Non-Rigid Mask (H13, plan Q2 / s1.3 L127) + PROD-9.1 non-finite cell isolation:
    if (!isFace && !cellNonFinite && !cellRegNonFinite && !cellStepScaleBad && nPool > 0.5)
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

        diagOut.x = (K > 0) ? (hasOwnStats ? min(ownDiag.x, C[0][0]) : C[0][0]) : 0.0;
        diagOut.y = (K > 1) ? (hasOwnStats ? min(ownDiag.y, C[1][1]) : C[1][1]) : 0.0;
        diagOut.z = (K > 2) ? (hasOwnStats ? min(ownDiag.z, C[2][2]) : C[2][2]) : 0.0;

        float bGain = td_band_gain(b);
        float psdScale = td_psd_scale(b);
        float curHVar = spatialDetailRms * spatialDetailRms;
        bool useSubpixelH = (u_enable_subpixel_h_debias > 0.5) && (b >= 1);
        vec2 refMv[3];
        refMv[0] = vec2(0.0); refMv[1] = vec2(0.0); refMv[2] = vec2(0.0);
        if (b >= 1)
        {
            for (int kk = 0; kk < K; ++kk)
            {
                int slot = clamp(td_p2b_motion_slot(kk), 0, 2);
                refMv[kk] = texelFetch(motion_vec, ivec2(slot * TD_CW + cell.x, cell.y), 0).xy;
            }
        }
        float curMVar = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
        float poolCurE = (b >= 1 && poolECnt > 0.5) ? (poolCurESum / poolECnt) : ((b == 1) ? curMVar : curHVar);
        vec3 poolRefE = (b >= 1 && poolECnt > 0.5) ? (poolRefESum / poolECnt) : ((b == 1) ? refE_M.xyz : refE_H.xyz);
        float grainGate2b = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
        float effRetGVar = cellRetGVar * grainGate2b;
        float effBandRetGVar = (b == 0)
            ? td_eff_low_band_base_grain_var(cellRetGVar, cellOwnGrainVar, TD_GAIN_LOW, grainGate2b, u_has_clean_split > 0.5)
            : effRetGVar;
        float poolBandGVar = (poolGrainCnt > 0.5) ? (poolGrainSum / poolGrainCnt) : effBandRetGVar;
        float cleanTexMH = max(0.0, curMVar - effRetGVar * TD_GAIN_MID * u_psd_mid) +
                           max(0.0, curHVar - effRetGVar * TD_GAIN_FINE * u_psd_fine);
        int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
        vec4 ebInfo0 = texelFetch(eb_prior, ivec2(b, 0), 0);
        vec4 ebInfo1 = texelFetch(eb_prior, ivec2(b, 1), 0);
        vec4 ebInfo = (cellAc == 1) ? ebInfo1 : ebInfo0;
        float ebPriorU = enableRegionTailoring
            ? mix(max(0.0, ebInfo0.x), max(0.0, ebInfo1.x), regTexDensity)
            : max(0.0, ebInfo.x);
        float ebTauSq = enableRegionTailoring
            ? mix(max(0.0, ebInfo0.y), max(0.0, ebInfo1.y), regTexDensity)
            : max(0.0, ebInfo.y);
        bool ebValid = (ebInfo.z > 0.5);
        bool asymBlindC = (u_enable_asym_blind_c > 0.5);
        if (b == 1 && asymBlindC && hasOwnCM && estMode != 1 && nPool > ownNmPoolRef + 0.5)
        {
            float gTermMP = effRetGVar * TD_GAIN_MID * u_psd_mid;
            float qMarginMP = effBlurNoiseMPool * TD_GAIN_MID * cellStepScaleSq;
            float nEffPoolM = td_effective_samples_for_band(1, nPool);
            if (K > 0 && !refBlurrierM0 && hAttM0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
                refBlurrierPoolM0 = td_ref_spatially_blurrier(poolCurE, poolRefE.x, C[0][0], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, refMv[0]));
            if (K > 1 && !refBlurrierM1 && hAttM1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
                refBlurrierPoolM1 = td_ref_spatially_blurrier(poolCurE, poolRefE.y, C[1][1], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, refMv[1]));
            if (K > 2 && !refBlurrierM2 && hAttM2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
                refBlurrierPoolM2 = td_ref_spatially_blurrier(poolCurE, poolRefE.z, C[2][2], gTermMP, qMarginMP, nEffPoolM, td_band_warp_gain(1, refMv[2]));
        }
        bool anyEbValid = ebValid;
        float voterEbPriorU = ebValid ? max(0.0, ebInfo.x) : 0.0;
        if (asymBlindC)
        {
            anyEbValid = false;
            voterEbPriorU = 0.0;
            int ancIdxEbV = int(round(u_anchor_ref_idx));
            for (int rk = 0; rk < K; ++rk)
            {
                int rs = (rk == ancIdxEbV) ? 3 : min(td_ref_role(rk), 3);
                vec4 ebR = texelFetch(eb_prior, ivec2(rs * 3 + b, cellAc), 0);
                if (ebR.z > 0.5)
                {
                    anyEbValid = true;
                    voterEbPriorU = max(voterEbPriorU, max(0.0, ebR.x));
                }
            }
        }
        bool useA2ePrior = (u_use_a2e_prior > 0.5) && ebValid;
        float nEff = td_effective_samples_for_band(b, nPool);

        // Pass 3C Layer 1: Coarse-band (L) 2-vs-1 Agreement Voter BEFORE solving QP (1:1 CPU/GPU parity).
        int ancRefIdx = int(round(u_anchor_ref_idx));
        vec2 driftCell = (u_has_cell_drift > 0.5) ? texelFetch(cell_drift, cell, 0).xy : vec2(0.0);
        bool ancBarred = (ancRefIdx >= 0) && (driftCell.y > 0.5);
        if (b == 0 && u_enable_dpb_bank_v2 > 0.5 && u_enable_dpb_voter > 0.5 && ancRefIdx >= 0)
        {
            float ancGateL = ancBarred ? 0.0 : texelFetch(motion_gate, ivec2(ancRefIdx * TD_CW + cell.x, cell.y), 0).x;
            if (ancGateL > 0.0)
            {
                if (focusChange || expFocusChange || driftCell.x > TD_ANCHOR_DRIFT_BAR_PX)
                {
                    cellDpbVoterGate = 0.0;
                }
                else
                {
                    float rmsLocalL = 0.0;
                    int localPeakCnt = 0;
                    for (int lk = 0; lk < K; ++lk)
                    {
                        if (lk == ancRefIdx || td_ref_role(lk) == 3)
                            continue;
                        if (texelFetch(motion_gate, ivec2(lk * TD_CW + cell.x, cell.y), 0).x > 0.0)
                        {
                            float dLoc = sqrt(max(0.0, C[lk][lk]));
                            // Phase 3 (P2-Core): min across local peaks so one matching disoccluded local peak witnesses disocclusion.
                            if (localPeakCnt == 0 || dLoc < rmsLocalL)
                                rmsLocalL = dLoc;
                            localPeakCnt += 1;
                        }
                    }
                    if (localPeakCnt > 0)
                    {
                        float priorL = anyEbValid ? voterEbPriorU
                            : ((u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * TD_GAIN_LOW) : 0.0);
                        float sigmaL = sqrt(max(TD_BASE_QUANT_VAR * TD_GAIN_LOW, priorL));
                        float rmsCarryL = sqrt(max(0.0, C[ancRefIdx][ancRefIdx]));
                        float excess = rmsCarryL - 2.0 * rmsLocalL;
                        cellDpbVoterGate = 1.0 - td_smoothstep_c1(2.0 * sigmaL, 3.0 * sigmaL, excess);
                    }
                }
                if (cellDpbVoterGate < 1.0 - 1e-6)
                    cellDpbVoterVetoed = true;
            }
        }

        // RED-BUG-7b + Stage A4-1 + Pass 3C voter: Compute per-ref effective gate BEFORE A1/QP
        // so barred, occluded, voter-vetoed, or rack-focus-mismatched refs NEVER distort C^-1 or steal simplex weight!
        float cellMGate[3];
        cellMGate[0] = 0.0; cellMGate[1] = 0.0; cellMGate[2] = 0.0;
        int cellActMask = 0;
        for (int k = 0; k < K; ++k)
        {
            vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
            float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
            if (k == ancRefIdx && ancBarred)
                mGate = 0.0;
            if (u_enable_dpb_bank_v2 > 0.5 && k == ancRefIdx)
            {
                mGate *= cellDpbVoterGate;
            }
            if (bokehMatchDelta > 0.0)
            {
                int oofMinBand = (u_bokeh_mode > 1.5) ? 2 : 1;
                if (expFocusChange || (regCurOutOfFocus && b >= oofMinBand))
                {
                    mGate = 0.0;
                }
                else
                {
                    float fDeltaK = (k == 0) ? regFocusDelta0 : ((k == 1) ? regFocusDelta1 : regFocusDelta2);
                    float matchGate = 1.0 - td_smoothstep_c1(0.5 * bokehMatchDelta, bokehMatchDelta, fDeltaK);
                    mGate *= matchGate;
                }
            }
            cellMGate[k] = mGate;
            if (mGate > 0.0)
                cellActMask |= (1 << k);
        }

        float cVec[3];
        cVec[0] = 0.0; cVec[1] = 0.0; cVec[2] = 0.0;
        bool blurBand0 = refBlurrierM0 || (b >= 1 && refBlurrierPoolM0);
        bool blurBand1 = refBlurrierM1 || (b >= 1 && refBlurrierPoolM1);
        bool blurBand2 = refBlurrierM2 || (b >= 1 && refBlurrierPoolM2);
        for (int k = 0; k < K; ++k)
        {
            if ((cellActMask & (1 << k)) == 0)
            {
                cVec[k] = 0.0;
                continue;
            }
            bool exactCopy = td_is_exact_copy(k);
            int partner = td_find_independent_a1_partner_masked(K, k, cellActMask);
            if (partner >= 0 && td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain))
                partner = -1;
            // UPG-BLKR-4 & UPG-HIGH-5 + Pass 4: Keep pure A2 rounding-cell prior when hasStepPrior == true,
            // while lifting b >= 1 2-ref cells by local Parseval energy deficit Delta E_{k,b}^+ whenever spatial
            // blur/dead-zone detail wipe exceeds white quantization noise (strictly per-cell local, zero cross-cell coupling).
            float a2Step = (u_a2_valid > 0.5)
                ? ((u_a2_sigma_sent + (exactCopy ? 0.0 : u_a2_sigma_zero)) * cellStepScaleSq * bGain)
                : 0.0;
            float rawA2 = a2Step;
            float gTermK = max(0.0, effBandRetGVar) * max(0.0, bGain) * max(0.0, psdScale);
            float poolGTermK = max(0.0, poolBandGVar) * max(0.0, bGain) * max(0.0, psdScale);
            float effBlurNoiseK = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginK = effBlurNoiseK * bGain * cellStepScaleSq;
            float cleanCurEK = 0.0;
            float cleanRefEK = 0.0;
            bool blurrierK = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
            if (b >= 1)
            {
                float curBandEK = (b == 1) ? curMVar : curHVar;
                float refBandEK = (b == 1)
                    ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                    : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                float ownCkkCoh = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                cleanCurEK = max(0.0, curBandEK - gTermK);
                cleanRefEK = td_coherent_ref_band_energy(curBandEK, refBandEK, ownCkkCoh, gTermK);
            }
            // Per-reference EB prior when u_enable_asym_blind_c > 0.5 (9x2 layout: x = k*3 + b, y = ac).
            float ebPriorUK = ebPriorU;
            float ebTauSqK = ebTauSq;
            bool ebValidK = ebValid;
            if (asymBlindC)
            {
                int rsK = (k == ancRefIdx) ? 3 : min(td_ref_role(k), 3);
                vec4 ebK0 = texelFetch(eb_prior, ivec2(rsK * 3 + b, 0), 0);
                vec4 ebK1 = texelFetch(eb_prior, ivec2(rsK * 3 + b, 1), 0);
                vec4 ebK = (cellAc == 1) ? ebK1 : ebK0;
                ebPriorUK = enableRegionTailoring
                    ? mix(max(0.0, ebK0.x), max(0.0, ebK1.x), regTexDensity)
                    : max(0.0, ebK.x);
                ebTauSqK = enableRegionTailoring
                    ? mix(max(0.0, ebK0.y), max(0.0, ebK1.y), regTexDensity)
                    : max(0.0, ebK.y);
                ebValidK = (ebK.z > 0.5);
            }
            bool useA2ePriorK = (u_use_a2e_prior > 0.5) && ebValidK;
)GLSL";

	static const char* const kPass2MergeAndSolvePart2aTail = R"GLSL(
            if (useA2ePriorK)
            {
                if (exactCopy)
                {
                    rawA2 = 0.0;
                }
                else
                {
                    float upperEnv = (partner >= 0) ? (ebPriorUK + 3.0 * sqrt(ebTauSqK)) : ebPriorUK;
                    rawA2 = upperEnv * cellStepScaleSq;
                }
            }
            else if (!exactCopy && u_use_empirical_u > 0.5 && estMode != 1 &&
                     ((rtLmOnly && b == 1) || ((b == 1 || b == 2) && partner >= 0)))
            {
                if (rtLmOnly && b == 1)
                {
                    float deltaEA2 = max(0.0, cleanRefEK - cleanCurEK);
                    rawA2 = max(rawA2, deltaEA2);
                }
                else
                {
                    float curBandEA2 = (b == 1) ? curMVar : curHVar;
                    float refBandEA2 = (b == 1)
                        ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                        : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                    float ownCkkA2 = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnA2 = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                    float bwA2 = td_band_warp_gain(b, refMv[k]);
                    float deltaEA2 = td_warp_debiased_parseval_deficit(
                        curBandEA2, refBandEA2, ownCkkA2, gTermK, qMarginK, nEffOwnA2, bwA2);
                    rawA2 = max(rawA2, deltaEA2);
                }
            }
            // Plan L81 physical upper bound: c_k in [0, C_{k,k}].
            float cA2 = min(rawA2, C[k][k]);
            if (partner < 0 && !exactCopy && useA2ePriorK)
            {
                if (b == 0)
                {
                    cA2 = min(cA2, max(0.0, C[k][k] - 2.0 * poolGTermK));
                }
                else
                {
                    float poolRefEH = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                    float bwH = td_band_warp_gain(b, refMv[k]);
                    float qFloorH = TD_BASE_QUANT_VAR * bGain;
                    float cHilb = td_hilbert_inner_cap(poolCurE, poolRefEH, C[k][k], C[k][k], poolGTermK, bwH, nEff, qFloorH, 0.0);
                    cA2 = min(cA2, cHilb);
                }
            }
            float cA1 = cA2;
            float betaBiPred = 0.0;
            if (b == 2 && !blurrierK && asymBlindC && !exactCopy && estMode != 1)
            {
                float refBandEK = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                blurrierK = td_ref_spatially_blurrier(curHVar, refBandEK, ownCkkK, gTermK, qMarginK, nEffOwnK, td_band_warp_gain(2, refMv[k]));
            }
            if (!exactCopy && blurrierK)
            {
                if (k == 0) blurBand0 = true;
                else if (k == 1) blurBand1 = true;
                else blurBand2 = true;
            }
            if (partner >= 0)
            {
                float subBias = useSubpixelH
                    ? td_subpixel_band_atten_bias(b, refMv[k], refMv[partner], (b == 1) ? curMVar : curHVar, effRetGVar * bGain * psdScale)
                    : 0.0;
                float cRawBase = C[k][partner] - poolGTermK - max(0.0, subBias);
                float cRaw = cRawBase;
                float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                if (betaBiPred > 0.0 && hasOwnCM)
                {
                    float rEmK = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                    float rEmP = (partner == 0) ? refE_M.x : ((partner == 1) ? refE_M.y : refE_M.z);
                    betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCM[k][k], ownCM[partner][partner], ownCM[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                }
                if (b == 2 && !blurrierK && betaBiPred > 0.0 && !exactCopy && estMode != 1)
                {
                    float refBandEK = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                    float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                    blurrierK = td_ref_spatially_blurrier(curHVar, refBandEK, ownCkkK, gTermK, qMarginK, nEffOwnK, td_band_warp_gain(2, refMv[k]));
                }
                if (betaBiPred > 0.0)
                {
                    float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], poolBandGVar, bGain, psdScale, subBias);
                    float vExKBi = 0.0;
                    if (b >= 1)
                    {
                        float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                        float poolRefEP = (partner == 0) ? poolRefE.x : ((partner == 1) ? poolRefE.y : poolRefE.z);
                        float bwK = td_band_warp_gain(b, refMv[k]);
                        float bwP = td_band_warp_gain(b, refMv[partner]);
                        float vExK = td_nonsharper_excess_ref_noise(poolCurE, poolRefEK, C[k][k], poolGTermK, bwK, nEff, subBias);
                        float vExP = td_nonsharper_excess_ref_noise(poolCurE, poolRefEP, C[partner][partner], poolGTermK, bwP, nEff, subBias);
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
                        float curBandEBi = (b == 1) ? curMVar : curHVar;
                        float refBandEBi = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        float ownCkkBi = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float cohRefBiK = td_coherent_ref_band_energy(curBandEBi, refBandEBi, ownCkkBi, gTermK + uPerpClean, gTermK);
                        if (cohRefBiK >= cleanCurEK)
                        {
                            float deltaE = max(0.0, (cohRefBiK - cleanCurEK) - vExKBi);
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
                float cAsymK = 0.0;
                if (asymBlindC && b >= 1 && !blurrierK && !exactCopy)
                {
                    float curBandEK = (b == 1) ? curMVar : curHVar;
                    float refBandEK = (b == 1)
                        ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                        : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                    float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnK = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                    cAsymK = td_asymmetric_parseval_deficit_c(curBandEK, refBandEK, ownCkkK, C[k][k], gTermK, qMarginK, nEffOwnK);
                    if (cAsymK > 0.0)
                    {
                        cRaw = max(cRaw, cAsymK);
                        upperCap = max(upperCap, cAsymK);
                    }
                }
                if (blurrierK)
                {
                    cRaw = 0.0;
                    upperCap = 0.0;
                }
                float cOwnClip = clamp(cRaw, 0.0, upperCap);
                if (enableEbShrink && !exactCopy && ebValidK)
                {
                    float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                    cA1 = td_eb_shrink_c(cRaw, seSq, ebPriorUK, ebTauSqK, upperCap);
                }
                else
                {
                    cA1 = cOwnClip;
                }
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    betaBiPred = 0.0;
                    cOwnClip = 0.0;
                }
                if (asymBlindC)
                {
                    cVec[k] = exactCopy ? 0.0 : td_select_blind_c_own_bipred(estMode, cA1, cA2, cOwnClip, betaBiPred);
                    if (b >= 1 && !exactCopy && !blurrierK && estMode != 1 && cAsymK > cVec[k])
                        cVec[k] = cAsymK;
                }
                else
                {
                    cVec[k] = exactCopy ? 0.0 : td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred);
                }
            }
            else
            {
                if (estMode != 1)
                    cellSingleRefA2 = true;
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    betaBiPred = 0.0;
                }
                cVec[k] = exactCopy ? 0.0 : (asymBlindC
                    ? td_select_blind_c_own_bipred(estMode, cA1, cA2, cA1, betaBiPred)
                    : td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred));
                if (!exactCopy && estMode != 1)
                {
                    for (int j = 0; j < K; ++j)
                    {
                        if (j == k || td_is_exact_copy(j) || (cellActMask & (1 << j)) == 0) continue;
                        if (td_refs_collinear(C[k][k], C[j][j], C[k][j], bGain)) continue;
                        float capBias = useSubpixelH
                            ? td_subpixel_band_atten_bias(b, refMv[k], refMv[j], (b == 1) ? curMVar : curHVar, effRetGVar * bGain * psdScale)
                            : 0.0;
                        float cCap = td_est_c_a1(C[k][j], C[k][k], C[j][j], poolBandGVar, bGain, psdScale, capBias);
                        cVec[k] = min(cVec[k], cCap);
                    }
                    if (asymBlindC && b >= 1 && !blurrierK)
                    {
                        float curBandEK = (b == 1) ? curMVar : curHVar;
                        float refBandEK = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float nEffOwnK = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                        float cAsymS = td_asymmetric_parseval_deficit_c(curBandEK, refBandEK, ownCkkK, C[k][k], gTermK, qMarginK, nEffOwnK);
                        if (cAsymS > cVec[k])
                            cVec[k] = cAsymS;
                    }
                }
            }
        }

        // TD-U3 (H-1 / UPG-BLKR-4): Per-block own-error variance U_j(block) for the honest transform-unknown statistical limit.
)GLSL";

	extern const char* const kPass2MergeAndSolvePart2b = R"GLSL(
        float blockOwnU = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * bGain) : 0.0;
        if (u_use_empirical_u > 0.5 && anyEbValid)
        {
            float sumC = 0.0;
            float maxC = 0.0;
            float nC = 0.0;
            for (int k = 0; k < K; ++k)
            {
                if ((cellActMask & (1 << k)) != 0 && !td_is_exact_copy(k))
                {
                    float ck = max(0.0, cVec[k]);
                    sumC += ck;
                    maxC = max(maxC, ck);
                    nC += 1.0;
                }
            }
            blockOwnU = (nC > 0.5) ? (asymBlindC ? maxC : (sumC / nC)) : 0.0;
        }
        bandU[b] = blockOwnU;

        // Compact active subproblem so barred/occluded/blurrier references NEVER distort C^-1 or steal simplex budget.
        int subK = 0;
        int subMap[3];
        subMap[0] = 0; subMap[1] = 0; subMap[2] = 0;
        for (int k = 0; k < K; ++k)
        {
            bool blurKComp = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
            if (asymBlindC && b >= 1 && blurKComp && !td_is_exact_copy(k) && estMode != 1)
                continue;
            if ((cellActMask & (1 << k)) != 0)
            {
                subMap[subK] = k;
                subK += 1;
            }
        }
        float solvedW[3];
        solvedW[0] = 0.0; solvedW[1] = 0.0; solvedW[2] = 0.0;
        int status = 0;
        if (subK > 0)
        {
            float subC[3][3];
            float subCVec[3];
            subCVec[0] = 0.0; subCVec[1] = 0.0; subCVec[2] = 0.0;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    subC[i][j] = 0.0;
            for (int i = 0; i < subK; ++i)
            {
                subCVec[i] = cVec[subMap[i]];
                for (int j = 0; j < subK; ++j)
                    subC[i][j] = C[subMap[i]][subMap[j]];
            }
            float subW[3];
            status = td_solve_convex(subK, subC, subCVec, int(round(u_solver_mode)), subW);
            if (status == 0)
            {
                for (int i = 0; i < subK; ++i)
                    solvedW[subMap[i]] = subW[i];
            }
        }
        if (status == 2)
        {
            cellNonFinite = true;
        }
        else if (status == 1)
        {
            cellSingular = true;
        }
        else
        {
            // Focus & Bokeh Rule (H8 & Q4) + Stage A4-1 continuous per-region modulation & L-band debanding (H2/M2).
            int oofMinBandV = (u_bokeh_mode > 1.5) ? 2 : 1;
            bool bandFocusVeto = (bokehMatchDelta > 0.0)
                ? (expFocusChange || (regCurOutOfFocus && b >= oofMinBandV))
                : (focusChange || (isDefocused && (b >= oofMinBandV || !bokehAllowL)));
            float focusGate = bandFocusVeto ? 0.0 : 1.0;
            float regGain = (b == 0) ? regBandGain0 : ((b == 1) ? regBandGain1 : regBandGain2);
            float bokehFineGain = (b == 2 && u_skip_fine_in_bokeh > 0.5 && !enableRegionTailoring) ? bokehFocusConf : 1.0;

            float bandWSum = 0.0;
            float wFinal[3];
            wFinal[0] = 0.0; wFinal[1] = 0.0; wFinal[2] = 0.0;
            for (int k = 0; k < K; ++k)
            {
                wFinal[k] = solvedW[k] * cellMGate[k] * focusGate * regGain * bokehFineGain;
                bandWSum += wFinal[k];
            }

            if (enableRegionDeband && b == 0 && focusGate > 0.0)
            {
                float a2VarCell = (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var * cellStepScaleSq) : 0.0;
                float coherentVarL = max(TD_BASE_QUANT_VAR * cellStepScaleSq, max(a2VarCell, max(0.0, blockOwnU)));
                float quantStep = (u_has_step_prior > 0.5 && u_step_delta > 0.0)
                    ? max(TD_DEPTH_SCALE * cellStepScale, u_step_delta * cellStepScale)
                    : sqrt(12.0 * coherentVarL);
                float smoothL = 1.0 - td_smoothstep_c1(quantStep, 3.0 * quantStep, cellStdCleanY);
                float debandRegion = (1.0 - regEdgeStrength) * (1.0 - regTexDensity) * (1.0 - regP10gShare) * smoothL;
                if (debandRegion > TD_NUM_FLOOR)
                {
                    float ag0 = 0.0, ag1 = 0.0, ag2 = 0.0;
                    if (K > 0 && (cellActMask & 1) != 0 && !td_is_exact_copy(0))
                        ag0 = cellMGate[0] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[0][0]))));
                    if (K > 1 && (cellActMask & 2) != 0 && !td_is_exact_copy(1))
                        ag1 = cellMGate[1] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[1][1]))));
                    if (K > 2 && (cellActMask & 4) != 0 && !td_is_exact_copy(2))
                        ag2 = cellMGate[2] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[2][2]))));
                    float nAgree = ag0 + ag1 + ag2;
                    if (nAgree > TD_NUM_FLOOR)
                    {
                        float invDen = 1.0 / (1.0 + nAgree);
                        float wBaseSum = bandWSum;
                        float l0 = max(0.0, ag0 * invDen - wFinal[0]);
                        float l1 = max(0.0, ag1 * invDen - wFinal[1]);
                        float l2 = max(0.0, ag2 * invDen - wFinal[2]);
                        float liftSum = l0 + l1 + l2;
                        if (liftSum > TD_NUM_FLOOR)
                        {
                            float room = max(0.0, 1.0 - wBaseSum);
                            float liftScale = (liftSum > room) ? (room / liftSum) : 1.0;
                            wFinal[0] += debandRegion * liftScale * l0;
                            wFinal[1] += debandRegion * liftScale * l1;
                            wFinal[2] += debandRegion * liftScale * l2;
                            bandWSum = wFinal[0] + wFinal[1] + wFinal[2];
                            float debandAdded = max(0.0, bandWSum - wBaseSum);
                            if (debandAdded > TD_NUM_FLOOR)
                            {
                                cellDebandAddedShare = clamp(debandAdded / max(bandWSum, TD_NUM_FLOOR), 0.0, 1.0);
                                cellDebandQuantStep = quantStep;
                            }
                        }
                    }
                }
            }

            wOut = vec4(wFinal[0], wFinal[1], wFinal[2], 0.0);
            if (bandWSum > TD_NUM_FLOOR)
                activeBandBits |= (1 << b);
            cellWeightSumAll += bandWSum;
            cellResEnergy += ((cellActMask & 1) != 0) ? C[0][0] : 0.0;
        }
    }

    bandW[b] = wOut;
    if (b == 0)
    {
        diagOut.w = cellStdCleanY;
        imageStore(cell_diag_c, ivec2(cell.x, cell.y), diagOut);
    }
    else if (b == 1)
    {
        diagB1Out = diagOut;
    }
    else
    {
        diagOut.w = bandU[2];
        imageStore(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), diagOut);
    }
}
)GLSL";

	extern const char* const kPass2MergeAndSolvePart3 = R"GLSL(
// Layer 2/3 grain-leak transfer budget (refs/111 s7.3 & TdGuardPort::kMinVarianceRetention = 0.98^2):
// Skipped when rtLmOnly == true because W_H == 0 preserves 100% of fine-band grain algebraically.
if (!rtLmOnly && !isFace && estMode != 1 && cellRetGVar > TD_NUM_FLOOR)
{
    float alphaLeak = 0.0;
    if (u_has_clean_split < 0.5)
    {
        alphaLeak = 1.0;
    }
    else if (cellOwnGrainVar > cellRetGVar)
    {
        float sigmaLeak = sqrt(cellRetGVar);
        float sigmaOwn = sqrt(cellOwnGrainVar);
        float sigmaTotal = sigmaOwn + sigmaLeak;
        alphaLeak = (sigmaTotal > TD_NUM_FLOOR) ? (sigmaLeak / sigmaTotal) : 0.0;
    }
    // Pass 4 (Fix 2 / Owner P10g quantization-floor + C^1 continuity): 1:1 CPU parity.
    float totalGrainVar = (u_has_clean_split > 0.5) ? (cellOwnGrainVar + cellRetGVar) : cellRetGVar;
    float grainPresence = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, totalGrainVar);
    alphaLeak *= grainPresence;
    if (alphaLeak > TD_NUM_FLOOR)
    {
        float remGrainBudget = (1.0 - sqrt(TD_MIN_VAR_RETENTION)) / sqrt(2.0);
        activeBandBits = 0;
        cellWeightSumAll = 0.0;
        for (int b = 0; b < 3; ++b)
        {
            float bandWSum = bandW[b].x + bandW[b].y + bandW[b].z;
            float bandLossPerUnitW = alphaLeak * td_band_origin(b);
            if (bandLossPerUnitW > TD_NUM_FLOOR && bandWSum > TD_NUM_FLOOR)
            {
                float maxBandW = remGrainBudget / bandLossPerUnitW;
                if (bandWSum >= maxBandW)
                {
                    float scale = (maxBandW > 0.0) ? (maxBandW / bandWSum) : 0.0;
                    bandW[b].xyz *= scale;
                    bandWSum = (maxBandW > 0.0) ? maxBandW : 0.0;
                    remGrainBudget = 0.0;
                }
                else
                {
                    remGrainBudget = max(0.0, remGrainBudget - bandLossPerUnitW * bandWSum);
                }
            }
            if (bandWSum > TD_NUM_FLOOR)
                activeBandBits |= (1 << b);
            cellWeightSumAll += bandWSum;
        }
    }
}

// SOTA-7 + H1 (U7 gradual fadeKeep): taper BOTH recurrent Carry (RefRole::Carry == 3) AND anchored carry (k == p2bAncIdx)
// strictly AFTER enableRegionDeband & grain-budget scaling so no normalizer ever cancels fadeKeep!
if (u_fade_keep < 1.0)
{
    activeBandBits = 0;
    cellWeightSumAll = 0.0;
    for (int b = 0; b < 3; ++b)
    {
        if (K > 0 && (td_ref_role(0) == 3 || 0 == p2bAncIdx)) bandW[b].x *= u_fade_keep;
        if (K > 1 && (td_ref_role(1) == 3 || 1 == p2bAncIdx)) bandW[b].y *= u_fade_keep;
        if (K > 2 && (td_ref_role(2) == 3 || 2 == p2bAncIdx)) bandW[b].z *= u_fade_keep;
        float bandWSum = bandW[b].x + bandW[b].y + bandW[b].z;
        if (bandWSum > TD_NUM_FLOOR)
            activeBandBits |= (1 << b);
        cellWeightSumAll += bandWSum;
    }
}

float lowWeightSum = bandW[0].x + bandW[0].y + bandW[0].z;
midWeightSum = bandW[1].x + bandW[1].y + bandW[1].z;
float stabilityOut = clamp(cellWeightSumAll / 3.0, 0.0, 1.0);
diagB1Out.w = 0.0;
if (enableRegionDeband && cellDebandAddedShare > TD_NUM_FLOOR && lowWeightSum > TD_NUM_FLOOR)
{
    float debandApplied = clamp(cellDebandAddedShare * lowWeightSum, 0.0, 1.0);
    if (debandApplied > TD_NUM_FLOOR)
    {
        diagB1Out.w = debandApplied * 0.5 * cellDebandQuantStep;
        stabilityOut = max(stabilityOut, debandApplied);
        activeBandBits |= 8;
    }
}
imageStore(cell_diag_c, ivec2(TD_CW + cell.x, cell.y), diagB1Out);

bandW[0].w = cellMeanCleanY;
bandW[1].w = bandU[0];
bandW[2].w = bandU[1];
for (int b = 0; b < 3; ++b)
    imageStore(cell_weights, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);

// Populate U19 TdMapsView 12 channels across 3 RGBA16F slices (PROD-9.4 C21: plane p at y = p * TD_CH + cell.y).
// FXC-safe NaN guard before 65504.0 FP16 max clamp so NaN fails closed to 0.0 instead of saturating to 65504.0!
float measuredDriftPx = (u_has_cell_drift > 0.5) ? max(0.0, texelFetch(cell_drift, cell, 0).x) : 0.0;
float resEnergyClamped = td_is_bad(cellResEnergy) ? 0.0 : min(max(0.0, cellResEnergy / 3.0), 65504.0);
vec4 slice0 = vec4(
    (activeBandBits != 0) ? 1.0 : 0.0,
    clamp(cellWeightSumAll / 3.0, 0.0, 1.0),
    clamp(midWeightSum, 0.0, 1.0),
    resEnergyClamped);
float fp16DetailRms = td_is_bad(spatialDetailRms) ? 0.0 : clamp(spatialDetailRms, 0.0, 65504.0);
float fp16RetG = td_is_bad(cellRetGVar) ? 0.0 : clamp(sqrt(max(0.0, cellRetGVar)), 0.0, 65504.0);
float fp16A2Rms = (td_is_bad(u_a2_total_var) || td_is_bad(cellStepScaleSq)) ? 0.0 : clamp(sqrt(max(0.0, u_a2_total_var * cellStepScaleSq)), 0.0, 65504.0);
float fp16Drift = td_is_bad(measuredDriftPx) ? 0.0 : clamp(measuredDriftPx, 0.0, 65504.0);
vec4 slice1 = vec4(
    fp16DetailRms,
    stabilityOut,
    fp16RetG,
    fp16A2Rms);
vec4 slice2 = vec4(1.0, 0.0, fp16Drift, float(activeBandBits));

imageStore(td_maps, ivec2(cell.x, cell.y), slice0);
imageStore(td_maps, ivec2(cell.x, TD_CH + cell.y), slice1);
imageStore(td_maps, ivec2(cell.x, 2 * TD_CH + cell.y), slice2);
imageStore(cell_diag_flags, cell, vec4(
    (focusChange || isDefocused) ? 1.0 : 0.0,
    cellNonFinite ? 1.0 : 0.0,
    cellSingular ? 1.0 : 0.0,
    (cellSingleRefA2 ? 1.0 : 0.0) + (cellDpbVoterVetoed ? 2.0 : 0.0) + (cellOverlay ? 4.0 : 0.0)));
)GLSL";

	const std::string& CachedPass2MergeAndSolveBody()
	{
		static const std::string cached =
			std::string(kPass2MergeAndSolvePart1a) + kPass2MergeAndSolvePart1aTail + kPass2MergeAndSolvePart1b + kPass2MergeAndSolvePart2a + kPass2MergeAndSolvePart2aTail + kPass2MergeAndSolvePart2b + kPass2MergeAndSolvePart3;
		return cached;
	}

	std::string BuildPass2MergeAndSolveBody()
	{
		return CachedPass2MergeAndSolveBody();
	}

	// ---- PASS 1-ANC (UPG-BLKR-3 / H-4): GPU Per-Cell Held-Out Structure Check on Anchored Carry ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 threads (1 WG per cell, strided for any TD_CELL_PX).
	// Mirrors CPU TdV2ReferenceEngine.h held-out check:
	//   - Checks persistent anchor_barred (drift > kAnchorDriftBarPx or prior held-out failure awaiting next peak).
	//   - Computes mid-band NCC (invariant to detail loss) and coarse-band mean diff vs kappa * sqrt(U_L).
	//   - Zeroes anchor ref motion_gate on failure and latches anchor_barred = 1.0 until next confirmed peak.
	extern const char* const kPassAnchorHeldOutHeader = R"GLSL(
shared vec4 td_anc_s1[256];
#ifndef TD_CORR_AREA_M
#define TD_CORR_AREA_M 6.283185307179586
#endif
#ifndef TD_CORR_AREA_L
#define TD_CORR_AREA_L 39.269908169872416
#endif
#ifndef TD_ANC_NCC_CAP
#define TD_ANC_NCC_CAP 0.5
#endif
#ifndef TD_ANC_NCC_GAMMA
#define TD_ANC_NCC_GAMMA 3.0
#endif
shared vec2 td_anc_s2[256];
shared float td_anc_mu[4];
)GLSL";

	extern const char* const kPassAnchorHeldOutPrefix = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int ancIdx = int(round(u_anchor_ref_idx));
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));

vec4 mgOrig = texelFetch(motion_gate_in, ivec2(ancIdx * TD_CW + cell.x, cell.y), 0);
bool alreadyBarred = (texelFetch(anchor_barred_in, cell, 0).x > 0.5);
bool activeCell = (!alreadyBarred) && (mgOrig.x > 0.0 || mgOrig.y > 0.0);

vec4 loc1 = vec4(0.0); // (sumCurM, sumAncM, sumCurL, sumAncL)
float locCnt = 0.0;
const int subN = (TD_CELL_PX + 15) / 16;
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                vec3 cb = td_fetch_cur_band(p, halfActive).xyz;
                vec3 ab = td_fetch_ref_band(ancIdx, p, halfActive).xyz;
                loc1 += vec4(cb.y, ab.y, cb.x, ab.x);
                locCnt += 1.0;
            }
        }
    }
}
td_anc_s1[tid] = loc1;
td_anc_s2[tid] = vec2(locCnt, 0.0);
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_anc_s1[tid] += td_anc_s1[tid + s];
        td_anc_s2[tid] = vec2(td_anc_s2[tid].x + td_anc_s2[tid + s].x, 0.0);
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    float n = td_anc_s2[0].x;
    float invN = (n > 0.5) ? (1.0 / n) : 0.0;
    td_anc_mu[0] = td_anc_s1[0].x * invN;
    td_anc_mu[1] = td_anc_s1[0].y * invN;
    td_anc_mu[2] = td_anc_s1[0].z * invN;
    td_anc_mu[3] = td_anc_s1[0].w * invN;
}
memoryBarrierShared();
barrier();

float totN = td_anc_s2[0].x;
float muCurM = td_anc_mu[0];
float muAncM = td_anc_mu[1];
vec4 locCov = vec4(0.0); // (varCurM, varAncM, covM, 0)
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                float dc = td_fetch_cur_band(p, halfActive).y - muCurM;
                float da = td_fetch_ref_band(ancIdx, p, halfActive).y - muAncM;
                if (totN > 0.5)
                    locCov += vec4(dc * dc, da * da, dc * da, 0.0);
            }
        }
    }
}
td_anc_s1[tid] = locCov;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s) td_anc_s1[tid] += td_anc_s1[tid + s];
    memoryBarrierShared();
    barrier();
}
)GLSL";

	extern const char* const kPassAnchorHeldOutCheck = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int ancIdx = int(round(u_anchor_ref_idx));
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));

vec4 mgOrig = texelFetch(motion_gate_in, ivec2(ancIdx * TD_CW + cell.x, cell.y), 0);
bool alreadyBarred = (texelFetch(anchor_barred_in, cell, 0).x > 0.5);
bool activeCell = (!alreadyBarred) && (mgOrig.x > 0.0 || mgOrig.y > 0.0);

vec4 loc1 = vec4(0.0); // (sumCurM, sumAncM, sumCurL, sumAncL)
float locCnt = 0.0;
const int subN = (TD_CELL_PX + 15) / 16;
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                vec3 cb = td_fetch_cur_band(p, halfActive).xyz;
                vec3 ab = td_fetch_ref_band(ancIdx, p, halfActive).xyz;
                loc1 += vec4(cb.y, ab.y, cb.x, ab.x);
                locCnt += 1.0;
            }
        }
    }
}
td_anc_s1[tid] = loc1;
td_anc_s2[tid] = vec2(locCnt, 0.0);
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_anc_s1[tid] += td_anc_s1[tid + s];
        td_anc_s2[tid] = vec2(td_anc_s2[tid].x + td_anc_s2[tid + s].x, 0.0);
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    float n = td_anc_s2[0].x;
    float invN = (n > 0.5) ? (1.0 / n) : 0.0;
    td_anc_mu[0] = td_anc_s1[0].x * invN;
    td_anc_mu[1] = td_anc_s1[0].y * invN;
    td_anc_mu[2] = td_anc_s1[0].z * invN;
    td_anc_mu[3] = td_anc_s1[0].w * invN;
}
memoryBarrierShared();
barrier();

float totN = td_anc_s2[0].x;
float muCurM = td_anc_mu[0];
float muAncM = td_anc_mu[1];
vec4 locCov = vec4(0.0); // (varCurM, varAncM, covM, 0)
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                float dc = td_fetch_cur_band(p, halfActive).y - muCurM;
                float da = td_fetch_ref_band(ancIdx, p, halfActive).y - muAncM;
                if (totN > 0.5)
                    locCov += vec4(dc * dc, da * da, dc * da, 0.0);
            }
        }
    }
}
td_anc_s1[tid] = locCov;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s) td_anc_s1[tid] += td_anc_s1[tid + s];
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    if (alreadyBarred)
    {
        imageStore(anchor_barred_out, cell, vec4(1.0, 0.0, 0.0, 0.0));
        return;
    }
    if (!activeCell)
    {
        imageStore(anchor_barred_out, cell, vec4(0.0));
        return;
    }
    bool ok = (totN > 0.5);
    if (ok)
    {
        float invN = 1.0 / totN;
        float varCurM = td_anc_s1[0].x * invN;
        float varAncM = td_anc_s1[0].y * invN;
        float covM = td_anc_s1[0].z * invN;
        if (varCurM > u_mid_noise_floor && varAncM > u_mid_noise_floor)
        {
            float ncc = covM / sqrt(varCurM * varAncM);
            float nEffM = max(1.0, totN / TD_CORR_AREA_M);
            float nccMin = min(TD_ANC_NCC_CAP, TD_ANC_NCC_GAMMA / sqrt(nEffM));
            if (td_is_bad(ncc) || ncc < nccMin)
                ok = false;
        }
        vec4 pt = texelFetch(cell_prior, cell, 0);
        float sc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pt.z) && pt.z > 0.0)
            ? clamp(pt.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) * TD_GAIN_LOW;
        if (u_enable_asym_blind_c > 0.5)
        {
            float nEffOwnL = max(1.0, totN / TD_CORR_AREA_L);
            coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) / nEffOwnL;
        }
        float coarseLimit = u_kappa * sqrt(max(0.0, coarseVar));
        if (abs(td_anc_mu[3] - td_anc_mu[2]) > coarseLimit)
            ok = false;
    }
    imageStore(anchor_barred_out, cell, vec4(ok ? 0.0 : 1.0, 0.0, 0.0, 0.0));
}
)GLSL";

	// ---- PASS 1-DRIFT (UPG-BLKR-3 / UPG-HIGH-2): Real GPU kDrift Measurement & Bar Update ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8.
	// Mode 0 (u_drift_mode == 0): clear cell_drift to 0.0 (non-peak frames).
	// Mode 1 (u_drift_mode == 1): direct peak-to-peak vs composed trail vector difference.
	// Mode 2 (u_drift_mode == 2): seeded +/- 2 px bilinear sub-pixel search around exact float composed trail ("drift: reduced").
	extern const char* const kPassAnchorDriftAudit = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int mode = int(round(u_drift_mode));
float curBarred = texelFetch(anchor_barred_in, cell, 0).x;
if (mode == 0)
{
    imageStore(cell_drift_out, cell, vec4(0.0, curBarred, 0.0, 0.0));
    return;
}

vec4 compMv = texelFetch(anchor_comp_mv, cell, 0);
float drift = 0.0;
bool valid = (compMv.z > 0.5) && !td_is_bad(compMv.x) && !td_is_bad(compMv.y);

if (valid && mode == 1)
{
    vec4 dirMv = texelFetch(direct_p2p_mv, cell, 0);
    if (dirMv.z > 0.5 && !td_is_bad(dirMv.x) && !td_is_bad(dirMv.y))
        drift = length(dirMv.xy - compMv.xy);
}
else if (valid && mode == 2)
{
    int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
    int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
    int x0 = max(ax0, cell.x * TD_CELL_PX);
    int y0 = max(ay0, cell.y * TD_CELL_PX);
    int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX);
    int y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);
    float absDiffGrid[25];
    int bestDx = 0, bestDy = 0;
    float bestDiff = 1e30;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            float absDiffSum = 0.0;
            float cnt = 0.0;
            for (int y = y0; y < y1; y += 2)
            {
                float sy = float(y) + compMv.y + float(dy);
                if (sy < float(ay0) || sy > float(ay1 - 1)) continue;
                int iy0 = int(floor(sy));
                int iy1 = min(ay1 - 1, iy0 + 1);
                float fy = sy - float(iy0);
                for (int x = x0; x < x1; x += 2)
                {
                    float sx = float(x) + compMv.x + float(dx);
                    if (sx < float(ax0) || sx > float(ax1 - 1)) continue;
                    int ix0 = int(floor(sx));
                    int ix1 = min(ax1 - 1, ix0 + 1);
                    float fx = sx - float(ix0);
                    float a00 = texelFetch(anchor_clean, ivec2(ix0, iy0), 0).x;
                    float a10 = texelFetch(anchor_clean, ivec2(ix1, iy0), 0).x;
                    float a01 = texelFetch(anchor_clean, ivec2(ix0, iy1), 0).x;
                    float a11 = texelFetch(anchor_clean, ivec2(ix1, iy1), 0).x;
                    float aVal = mix(mix(a00, a10, fx), mix(a01, a11, fx), fy);
                    float cVal = td_in_code(texelFetch(cur_clean, ivec2(x, y), 0).x);
                    if (!td_is_bad(aVal) && !td_is_bad(cVal))
                    {
                        absDiffSum += abs(cVal - aVal);
                        cnt += 1.0;
                    }
                }
            }
            float meanDiff = (cnt > 0.5) ? (absDiffSum / cnt) : 1e30;
            absDiffGrid[(dy + 2) * 5 + (dx + 2)] = meanDiff;
            if (meanDiff < bestDiff) { bestDiff = meanDiff; bestDx = dx; bestDy = dy; }
        }
    }
    float subDx = float(bestDx), subDy = float(bestDy);
    if (bestDx > -2 && bestDx < 2)
    {
        float cL = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 1)];
        float c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)];
        float cR = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 3)];
        float den = cL - 2.0 * c0 + cR;
        if (!td_is_bad(den) && den > TD_NUM_FLOOR)
            subDx += clamp(0.5 * (cL - cR) / den, -0.5, 0.5);
    }
    if (bestDy > -2 && bestDy < 2)
    {
        float cU = absDiffGrid[(bestDy + 1) * 5 + (bestDx + 2)];
        float c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)];
        float cD = absDiffGrid[(bestDy + 3) * 5 + (bestDx + 2)];
        float den = cU - 2.0 * c0 + cD;
        if (!td_is_bad(den) && den > TD_NUM_FLOOR)
            subDy += clamp(0.5 * (cU - cD) / den, -0.5, 0.5);
    }
    drift = length(vec2(subDx, subDy));
}

imageStore(cell_drift_out, cell, vec4(drift, curBarred, 0.0, 0.0));
imageStore(anchor_barred_out, cell, vec4((drift > TD_ANCHOR_DRIFT_BAR_PX) ? 1.0 : 0.0, 0.0, 0.0, 0.0));
)GLSL";


	// ---- PASS 1-ANC-FUSED (Pillar-2 Speedup #5): Fused Held-Out Structure Check + Real kDrift Audit in ONE Dispatch ----
	// Combines kPassAnchorHeldOutCheck + kPassAnchorDriftAudit (saves 1 dispatch + 1 barrier on every anchored-carry frame!).
	extern const char* const kPassAnchorAuditFusedTail = R"GLSL(
if (tid == 0)
{
    bool curBar = alreadyBarred;
    if (!curBar && activeCell)
    {
        bool ok = (totN > 0.5);
        if (ok)
        {
            float invN = 1.0 / totN;
            float varCurM = td_anc_s1[0].x * invN;
            float varAncM = td_anc_s1[0].y * invN;
            float covM = td_anc_s1[0].z * invN;
            if (varCurM > u_mid_noise_floor && varAncM > u_mid_noise_floor)
            {
                float ncc = covM / sqrt(varCurM * varAncM);
                float nEffM = max(1.0, totN / TD_CORR_AREA_M);
                float nccMin = min(TD_ANC_NCC_CAP, TD_ANC_NCC_GAMMA / sqrt(nEffM));
                if (td_is_bad(ncc) || ncc < nccMin)
                    ok = false;
            }
            vec4 pt = texelFetch(cell_prior, cell, 0);
            float sc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pt.z) && pt.z > 0.0)
                ? clamp(pt.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
            float coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) * TD_GAIN_LOW;
            if (u_enable_asym_blind_c > 0.5)
            {
                float nEffOwnL = max(1.0, totN / TD_CORR_AREA_L);
                coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) / nEffOwnL;
            }
            float coarseLimit = u_kappa * sqrt(max(0.0, coarseVar));
            if (abs(td_anc_mu[3] - td_anc_mu[2]) > coarseLimit)
                ok = false;
        }
        curBar = !ok;
    }

    int dMode = int(round(u_drift_mode));
    float drift = 0.0;
    float nextBar = curBar ? 1.0 : 0.0;
#if defined(TD_ANCHOR_HAS_DRIFT) && TD_ANCHOR_HAS_DRIFT
    if (dMode > 0)
    {
        vec4 compMv = texelFetch(anchor_comp_mv, cell, 0);
        bool cValid = (compMv.z > 0.5) && !td_is_bad(compMv.x) && !td_is_bad(compMv.y);
        if (cValid && dMode == 1)
        {
            vec4 dirMv = texelFetch(direct_p2p_mv, cell, 0);
            if (dirMv.z > 0.5 && !td_is_bad(dirMv.x) && !td_is_bad(dirMv.y))
                drift = length(dirMv.xy - compMv.xy);
        }
        else if (cValid && dMode == 2)
        {
            int x0 = max(ax0, cell.x * TD_CELL_PX), y0 = max(ay0, cell.y * TD_CELL_PX);
            int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX), y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);
            float absDiffGrid[25];
            int bestDx = 0, bestDy = 0;
            float bestDiff = 1e30;
            for (int dy = -2; dy <= 2; ++dy)
            {
                for (int dx = -2; dx <= 2; ++dx)
                {
                    float absDiffSum = 0.0, cnt = 0.0;
                    for (int y = y0; y < y1; y += 2)
                    {
                        float sy = float(y) + compMv.y + float(dy);
                        if (sy < float(ay0) || sy > float(ay1 - 1)) continue;
                        int iy0 = int(floor(sy)), iy1 = min(ay1 - 1, iy0 + 1);
                        float fy = sy - float(iy0);
                        for (int x = x0; x < x1; x += 2)
                        {
                            float sx = float(x) + compMv.x + float(dx);
                            if (sx < float(ax0) || sx > float(ax1 - 1)) continue;
                            int ix0 = int(floor(sx)), ix1 = min(ax1 - 1, ix0 + 1);
                            float fx = sx - float(ix0);
                            float aVal = mix(
                                mix(texelFetch(anchor_clean, ivec2(ix0, iy0), 0).x, texelFetch(anchor_clean, ivec2(ix1, iy0), 0).x, fx),
                                mix(texelFetch(anchor_clean, ivec2(ix0, iy1), 0).x, texelFetch(anchor_clean, ivec2(ix1, iy1), 0).x, fx), fy);
                            float cVal = td_in_code(texelFetch(cur_clean, ivec2(x, y), 0).x);
                            if (!td_is_bad(aVal) && !td_is_bad(cVal)) { absDiffSum += abs(cVal - aVal); cnt += 1.0; }
                        }
                    }
                    float meanDiff = (cnt > 0.5) ? (absDiffSum / cnt) : 1e30;
                    absDiffGrid[(dy + 2) * 5 + (dx + 2)] = meanDiff;
                    if (meanDiff < bestDiff) { bestDiff = meanDiff; bestDx = dx; bestDy = dy; }
                }
            }
            float subDx = float(bestDx), subDy = float(bestDy);
            if (bestDx > -2 && bestDx < 2)
            {
                float cL = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 1)], c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)], cR = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 3)];
                float den = cL - 2.0 * c0 + cR;
                if (!td_is_bad(den) && den > TD_NUM_FLOOR) subDx += clamp(0.5 * (cL - cR) / den, -0.5, 0.5);
            }
            if (bestDy > -2 && bestDy < 2)
            {
                float cU = absDiffGrid[(bestDy + 1) * 5 + (bestDx + 2)], c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)], cD = absDiffGrid[(bestDy + 3) * 5 + (bestDx + 2)];
                float den = cU - 2.0 * c0 + cD;
                if (!td_is_bad(den) && den > TD_NUM_FLOOR) subDy += clamp(0.5 * (cU - cD) / den, -0.5, 0.5);
            }
            drift = length(vec2(subDx, subDy));
        }
        nextBar = (drift > TD_ANCHOR_DRIFT_BAR_PX) ? 1.0 : 0.0;
    }
#endif
    imageStore(cell_drift_out, cell, vec4(drift, curBar ? 1.0 : 0.0, 0.0, 0.0));
    imageStore(anchor_barred_out, cell, vec4(nextBar, 0.0, 0.0, 0.0));
}
)GLSL";

	const std::string& CachedPassAnchorAuditFusedBody()
	{
		static const std::string cached = std::string(kPassAnchorHeldOutPrefix) + kPassAnchorAuditFusedTail;
		return cached;
	}

	std::string BuildPassAnchorAuditFusedBody()
	{
		return CachedPassAnchorAuditFusedBody();
	}


} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
