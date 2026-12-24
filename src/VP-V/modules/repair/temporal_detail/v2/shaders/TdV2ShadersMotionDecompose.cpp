// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Shaders — Pass 1A Motion Gate, Pass 1B Warp, Pass 1C Band Decomposition, Pass 1-WARP-BANDS.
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
	// ---- PASS 1A: Camera-Relative Motion Gate + Karis 3x3 Silhouette Dilation ----
	// Dispatch: ceil((K * TD_CW) / 16) x ceil(TD_CH / 16), group 16x16.
	// Inputs: motion_vec (3*cw x ch RGBA32F: fixed slots prev=0, next=1, carry=2), motion_meta (3*cw x ch RG32F: cls, valid).
	// Uniforms: u_k, u_ref_motion_slot_0/1/2 mapping compacted ref index rk -> fixed motion slot {0,1,2}.
	// Output: motion_gate (3*cw x ch RGBA32F: compacted rk -> gateL, gateMH, nonFiniteCell, gateH).
	extern const char* const kPass1MotionGateHeader = R"GLSL(
int td_motion_slot(int rk)
{
    if (rk == 0) return int(round(u_ref_motion_slot_0));
    if (rk == 1) return int(round(u_ref_motion_slot_1));
    return int(round(u_ref_motion_slot_2));
}

float td_ref_frame_span(int rk)
{
    if (rk == 0) return max(1.0, u_frame_span_0);
    if (rk == 1) return max(1.0, u_frame_span_1);
    return max(1.0, u_frame_span_2);
}

bool td_cell_rel_motion(
    int rk, int cx, int cy,
    out vec2 relVec, out float spanDist, out float spdPerFrame,
    out int clsOut, out float confOut, out float fbErrOut, out float fbGateOut,
    out bool hasFbOut, out bool fastMaskHit, out bool wasNonFinite)
{
    relVec = vec2(0.0);
    spanDist = 0.0;
    spdPerFrame = 0.0;
    confOut = 1.0;
    fbErrOut = 0.0;
    fbGateOut = 1.0;
    hasFbOut = false;
    fastMaskHit = (u_has_fast_obj_mask > 0.5) && (texelFetch(fast_object_mask, ivec2(cx, cy), 0).x > 0.5);
    wasNonFinite = false;
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec4 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0);
    vec4 mm = texelFetch(motion_meta, ivec2(slot * TD_CW + cx, cy), 0);
    clsOut = int(round(mm.x));
    if (mm.y < 0.5)
    {
        spdPerFrame = TD_FAST_CUTOFF * 2.0;
        confOut = 0.0;
        fbGateOut = 0.0;
        return false;
    }
    if (td_is_bad(mv.x) || td_is_bad(mv.y) || td_is_bad(mv.z) || td_is_bad(mv.w))
    {
        spdPerFrame = TD_FAST_CUTOFF * 2.0;
        confOut = 0.0;
        fbGateOut = 0.0;
        wasNonFinite = true;
        return false;
    }
    if (u_motion_meta_has_conf > 0.5)
    {
        if (td_is_bad(mm.z))
        {
            spdPerFrame = TD_FAST_CUTOFF * 2.0;
            confOut = 0.0;
            fbGateOut = 0.0;
            wasNonFinite = true;
            return false;
        }
        confOut = clamp(mm.z, 0.0, 1.0);
    }
    if ((int(round(u_motion_meta_has_fb)) & (1 << slot)) != 0)
    {
        if (td_is_bad(mm.w))
        {
            spdPerFrame = TD_FAST_CUTOFF * 2.0;
            confOut = 0.0;
            fbGateOut = 0.0;
            wasNonFinite = true;
            return false;
        }
        if (mm.w >= 0.0)
        {
            hasFbOut = true;
            fbErrOut = mm.w;
            if (u_enable_hard_fb_gate > 0.5)
                fbGateOut = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, mm.w);
        }
    }
    relVec = mv.xy - mv.zw;
    spanDist = sqrt(dot(relVec, relVec));
    spdPerFrame = spanDist / td_ref_frame_span(rk);
    return true;
}

float td_cell_shear(int rk, int cx, int cy, vec2 selfRelVec)
{
    int slot = clamp(td_motion_slot(rk), 0, 2);
    float invSpan = 1.0 / td_ref_frame_span(rk);
    float maxShear = 0.0;
    for (int k4 = 0; k4 < 4; ++k4)
    {
        int nx = cx + ((k4 == 0) ? -1 : ((k4 == 1) ? 1 : 0));
        int ny = cy + ((k4 == 2) ? -1 : ((k4 == 3) ? 1 : 0));
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec4 nmv = texelFetch(motion_vec, ivec2(slot * TD_CW + nx, ny), 0);
        vec4 nmm = texelFetch(motion_meta, ivec2(slot * TD_CW + nx, ny), 0);
        if (td_is_bad(nmm.x) || td_is_bad(nmm.y)) continue;
        if (u_motion_meta_has_conf > 0.5 && td_is_bad(nmm.z)) continue;
        if (((int(round(u_motion_meta_has_fb)) & (1 << slot)) != 0) && td_is_bad(nmm.w)) continue;
        int nCls = int(round(nmm.x));
        if (nmm.y < 0.5 || nCls == TD_CLS_OVERLAY) continue;
        if (td_is_bad(nmv.x) || td_is_bad(nmv.y) || td_is_bad(nmv.z) || td_is_bad(nmv.w)) continue;
        vec2 nRel = nmv.xy - nmv.zw;
        float sh = length(nRel - selfRelVec) * invSpan;
        maxShear = max(maxShear, sh);
    }
    return maxShear;
}

float td_ring_raw_shear(int rk, int cx, int cy)
{
    // BandFromBase::kSigmaBase = 2.5 -> exact 17-tap radius ceil(3 * 2.5) = 8 px = cellPx / 2.
    // A cell's quadrant only overlaps its 3 adjacent quadrant neighbors; hard-zero the cell gate only
    // when all 4 quadrants touch a motion jump (sheared quadrants stay masked pixel-exact by pxFl = 0).
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec2 selfMv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0).xy;
    float minQuadJump = 1e9;
    for (int qy = 0; qy < 2; ++qy)
    {
        int syDir = (qy == 0) ? -1 : 1;
        for (int qx = 0; qx < 2; ++qx)
        {
            int sxDir = (qx == 0) ? -1 : 1;
            float qJump = 0.0;
            for (int nIdx = 0; nIdx < 3; ++nIdx)
            {
                int nx = cx + ((nIdx == 1) ? 0 : sxDir);
                int ny = cy + ((nIdx == 0) ? 0 : syDir);
                if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
                vec4 nmv = texelFetch(motion_vec, ivec2(slot * TD_CW + nx, ny), 0);
                vec4 nmm = texelFetch(motion_meta, ivec2(slot * TD_CW + nx, ny), 0);
                bool nOk = (nmm.y >= 0.5) && !td_is_bad(nmv.x) && !td_is_bad(nmv.y);
                float jmp = nOk ? length(nmv.xy - selfMv) : length(selfMv);
                qJump = max(qJump, jmp);
            }
            minQuadJump = min(minQuadJump, qJump);
        }
    }
    return minQuadJump;
}

#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
void td_mg_band_axis(float v, out float outUf, out float outUb, out float outCfb)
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
    outUf  = c0 * TD_AC_FF0 + c1 * TD_AC_FF1 + c2 * TD_AC_FF2 + c3 * TD_AC_FF3;
    outUb  = c0 * TD_AC_BB0 + c1 * TD_AC_BB1 + c2 * TD_AC_BB2 + c3 * TD_AC_BB3;
    outCfb = c0 * TD_AC_FB0 + c1 * TD_AC_FB1 + c2 * TD_AC_FB2 + c3 * TD_AC_FB3;
}
float td_mg_mid_warp_gain(int rk, int cx, int cy)
{
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec2 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0).xy;
    if (td_is_bad(mv.x) || td_is_bad(mv.y)) return 1.0;
    if (!(TD_DEN_M > TD_NUM_FLOOR)) return 1.0;
    float ufx = 0.0, ubx = 0.0, cfbx = 0.0, ufy = 0.0, uby = 0.0, cfby = 0.0;
    td_mg_band_axis(mv.x, ufx, ubx, cfbx);
    td_mg_band_axis(mv.y, ufy, uby, cfby);
    float ratio = (ufx * ufy - 2.0 * cfbx * cfby + ubx * uby) / TD_DEN_M;
    return td_is_bad(ratio) ? 1.0 : clamp(ratio, 0.05, 1.0);
}
#endif
)GLSL";

	extern const char* const kPass1MotionGate = R"GLSL(
ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
int K = int(round(u_k));
int totalW = K * TD_CW;
if (gid.x >= totalW || gid.y >= TD_CH)
    return;

int rk = gid.x / TD_CW;
int cx = gid.x % TD_CW;
int cy = gid.y;

vec2 selfRelVec = vec2(0.0);
float selfSpanDist = 0.0;
float selfSpd = 0.0;
int selfCls = 0;
float selfConf = 1.0;
float selfFbErr = 0.0;
float selfFbGate = 1.0;
bool selfHasFb = false;
bool selfFastMask = false;
bool selfBad = false;
bool selfOk = td_cell_rel_motion(
    rk, cx, cy, selfRelVec, selfSpanDist, selfSpd,
    selfCls, selfConf, selfFbErr, selfFbGate, selfHasFb, selfFastMask, selfBad);
if (!selfOk)
{
    float zFlag = selfBad ? 1.0 : ((selfCls == TD_CLS_OVERLAY) ? -1.0 : 0.0);
    imageStore(motion_gate, gid, vec4(0.0, 0.0, zFlag, 0.0));
    return;
}

if (selfCls == TD_CLS_OVERLAY || selfFastMask || selfFbGate <= 0.0)
{
    imageStore(motion_gate, gid, vec4(0.0, 0.0, (selfCls == TD_CLS_OVERLAY) ? -1.0 : 0.0, 0.0));
    return;
}

bool trajDilation = (u_enable_traj_dilation > 0.5);
int maxRad = trajDilation ? TD_MAX_TRAJ_CELLS : 1;
float invCellPx = 1.0 / max(1.0, float(TD_CELL_PX));

if (u_enable_evidence_motion_gate > 0.5)
{
    float selfShear = td_cell_shear(rk, cx, cy, selfRelVec);
    bool lockedInterior = selfHasFb && (u_enable_hard_fb_gate > 0.5) && (selfFbErr <= TD_STILL_SPEED) && (selfShear <= TD_STILL_SPEED);
    float fbDilatedSpd = 0.0;
    if (!lockedInterior)
    {
        float invSpanEv = 1.0 / td_ref_frame_span(rk);
        for (int dy = -maxRad; dy <= maxRad; ++dy)
        {
            int ny = cy + dy;
            if (ny < 0 || ny >= TD_CH) continue;
            for (int dx = -maxRad; dx <= maxRad; ++dx)
            {
                if (dx == 0 && dy == 0) continue;
                int nx = cx + dx;
                if (nx < 0 || nx >= TD_CW) continue;
                vec2 nRelVec = vec2(0.0);
                float nSpanDist = 0.0;
                float nSpd = 0.0;
                int nCls = 0;
                float nConf = 1.0;
                float nFbErr = 0.0;
                float nFbGate = 1.0;
                bool nHasFb = false;
                bool nFastMask = false;
                bool nBad = false;
                if (!td_cell_rel_motion(
                        rk, nx, ny, nRelVec, nSpanDist, nSpd,
                        nCls, nConf, nFbErr, nFbGate, nHasFb, nFastMask, nBad) || nCls == TD_CLS_OVERLAY)
                    continue;

                float nShear = td_cell_shear(rk, nx, ny, nRelVec);
                float nFbStr = nFastMask
                    ? 1.0
                    : ((nHasFb && u_enable_hard_fb_gate > 0.5)
                        ? td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, nFbErr)
                        : 0.0);
                float nShearStr = td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, nShear);
                float emitStr = max(nShearStr, nFbStr);
                if (emitStr <= 0.0)
                    continue;

                if (!selfHasFb && nFbStr <= 0.0 && selfShear <= TD_STILL_SPEED)
                {
                    float vDiff = length(nRelVec - selfRelVec) * invSpanEv;
                    if (vDiff <= TD_STILL_SPEED)
                        continue;
                }

                float emitSpd = max(nShear, nFbStr * TD_FAST_CUTOFF);
                if (!trajDilation)
                {
                    fbDilatedSpd = max(fbDilatedSpd, emitSpd * emitStr);
                    continue;
                }

                float reachCells = min(float(TD_MAX_TRAJ_CELLS), nSpanDist * invCellPx);
                float pCx = float(cx - nx);
                float pCy = float(cy - ny);
                float geomWeight = 0.0;
                if (nSpanDist > TD_STILL_SPEED)
                {
                    vec2 uDir = nRelVec / nSpanDist;
                    float dPar = abs(pCx * uDir.x + pCy * uDir.y);
                    float dSq = pCx * pCx + pCy * pCy;
                    float dPerp = sqrt(max(0.0, dSq - dPar * dPar));
                    float alongW = 1.0 - td_hermite_ramp(1.0 + reachCells, 1.5 + reachCells, dPar);
                    float perpW = 1.0 - td_hermite_ramp(0.25, 0.75, dPerp);
                    geomWeight = alongW * perpW;
                }
                else if (nFbStr > 0.0 && abs(dx) <= 1 && abs(dy) <= 1)
                {
                    geomWeight = nFbStr;
                }
                fbDilatedSpd = max(fbDilatedSpd, emitSpd * emitStr * geomWeight);
            }
        }
    }
    float effShear = max(selfShear, fbDilatedSpd);
    float shearGateLM = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, effShear);
    float shearGateH = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_FINE_CUTOFF, effShear);
    float reliability = selfConf * selfFbGate;
    float gateL = shearGateLM * reliability;
    float gateMH = (selfCls == TD_CLS_DYN_TEX) ? 0.0 : (shearGateLM * reliability);
    float gateH = (selfCls == TD_CLS_DYN_TEX) ? 0.0 : (shearGateH * reliability);
#if defined(TD_HAS_BAND_RING_MASK) && TD_HAS_BAND_RING_MASK
    if ((int(round(u_band_ring_ref_mask)) & (1 << rk)) != 0)
    {
        float rShear = td_ring_raw_shear(rk, cx, cy);
        float rGateLM = 1.0 - td_hermite_ramp(1.0, 2.5, rShear);
        float rGateH = 1.0 - td_hermite_ramp(0.75, 2.0, rShear);
        gateL *= rGateLM; gateMH *= rGateLM; gateH *= rGateH;
    }
#endif
    float mgZEnc = 0.0;
#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
    mgZEnc = 0.45 * clamp(1.0 - td_mg_mid_warp_gain(rk, cx, cy), 0.0, 0.95);
#endif
    imageStore(motion_gate, gid, vec4(gateL, gateMH, mgZEnc, gateH));
    return;
}

float dilatedSpd = selfSpd;
for (int dy = -maxRad; dy <= maxRad; ++dy)
{
    int ny = cy + dy;
    if (ny < 0 || ny >= TD_CH) continue;
    for (int dx = -maxRad; dx <= maxRad; ++dx)
    {
        if (dx == 0 && dy == 0) continue;
        int nx = cx + dx;
        if (nx < 0 || nx >= TD_CW) continue;
        vec2 nRelVec = vec2(0.0);
        float nSpanDist = 0.0;
        float nSpd = 0.0;
        int nCls = 0;
        float nConf = 1.0;
        float nFbErr = 0.0;
        float nFbGate = 1.0;
        bool nHasFb = false;
        bool nFastMask = false;
        bool nBad = false;
        if (!td_cell_rel_motion(
                rk, nx, ny, nRelVec, nSpanDist, nSpd,
                nCls, nConf, nFbErr, nFbGate, nHasFb, nFastMask, nBad) || nCls == TD_CLS_OVERLAY)
            continue;

        float nFbStr = nFastMask
            ? 1.0
            : ((nHasFb && u_enable_hard_fb_gate > 0.5)
                ? td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, nFbErr)
                : 0.0);
        float nSpdStr = td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, nSpd);
        float emitStr = max(nSpdStr, nFbStr);
        if (emitStr <= 0.0)
            continue;

        float emitSpd = max(nSpd, nFbStr * TD_FAST_CUTOFF);
        if (!trajDilation)
        {
            dilatedSpd = max(dilatedSpd, emitSpd * emitStr);
            continue;
        }

        float reachCells = min(float(TD_MAX_TRAJ_CELLS), nSpanDist * invCellPx);
        float pCx = float(cx - nx);
        float pCy = float(cy - ny);
        float geomWeight = 0.0;
        if (nSpanDist > TD_STILL_SPEED)
        {
            vec2 uDir = nRelVec / nSpanDist;
            float dPar = abs(pCx * uDir.x + pCy * uDir.y);
            float dSq = pCx * pCx + pCy * pCy;
            float dPerp = sqrt(max(0.0, dSq - dPar * dPar));
            float alongW = 1.0 - td_hermite_ramp(1.0 + reachCells, 1.5 + reachCells, dPar);
            float perpW = 1.0 - td_hermite_ramp(0.25, 0.75, dPerp);
            geomWeight = alongW * perpW;
        }
        else if (nFbStr > 0.0 && abs(dx) <= 1 && abs(dy) <= 1)
        {
            geomWeight = nFbStr;
        }
        dilatedSpd = max(dilatedSpd, emitSpd * emitStr * geomWeight);
    }
}

float speedGateLM = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, dilatedSpd);
float speedGateH = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_FINE_CUTOFF, dilatedSpd);
float reliability = selfConf * selfFbGate;
float gateL = ((selfCls == TD_CLS_OBJECT) ? speedGateLM : 1.0) * reliability;
float gateMH = ((selfCls == TD_CLS_DYN_TEX) ? 0.0 : speedGateLM) * reliability;
float gateH = ((selfCls == TD_CLS_DYN_TEX) ? 0.0 : speedGateH) * reliability;
#if defined(TD_HAS_BAND_RING_MASK) && TD_HAS_BAND_RING_MASK
if ((int(round(u_band_ring_ref_mask)) & (1 << rk)) != 0)
{
    float rShear = td_ring_raw_shear(rk, cx, cy);
    float rGateLM = 1.0 - td_hermite_ramp(1.0, 2.5, rShear);
    float rGateH = 1.0 - td_hermite_ramp(0.75, 2.0, rShear);
    gateL *= rGateLM; gateMH *= rGateLM; gateH *= rGateH;
}
#endif
float mgZEnc = 0.0;
#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
mgZEnc = 0.45 * clamp(1.0 - td_mg_mid_warp_gain(rk, cx, cy), 0.0, 0.95);
#endif
imageStore(motion_gate, gid, vec4(gateL, gateMH, mgZEnc, gateH));
)GLSL";

	// ---- PASS 1B: 20x20 LDS-Tiled Active-Rect Safe Bicubic Warp + Packed 3-Ref Flags (Speedups 5 & 6) ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Inputs: ref_clean (w x h R32F), cur_clean (w x h R32F), motion_vec (3*cw x ch RGBA32F), ref_flags_in (w x h R16).
	// Outputs: warped_val (w x h R32F), ref_flags_out (w x h R16, bits [3*k .. 3*k+2]: 1=valid, 2=borderBilin, 4=nonFinite).
	// Note: cur_clean is fetched ONLY on slow paths (bar pixel, non-finite MV, or non-finite ref tap).
	extern const char* const kPass1WarpHeader = R"GLSL(
#if TD_CELL_PX == 16
shared float td_sh_w[24][25];
shared uint td_sh_any_bad;
shared float td_sh_mvx[9];
shared float td_sh_mvy[9];
shared uint td_sh_mvok[9];
shared int td_sh_tbase[4];
shared uint td_sh_lds_flags;
#endif

float td_fetch_cur_fallback(ivec2 gq)
{
    float v = (u_same_ref_cur > 0.5) ? texelFetch(ref_clean, gq, 0).x : texelFetch(cur_clean, gq, 0).x;
    return td_is_bad(v) ? 0.0 : td_in_code(v);
}

float td_fetch_active_safe(ivec2 qLocal, ivec4 activeRect, out bool isBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    ivec2 gq = activeRect.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    float rawV = texelFetch(ref_clean, gq, 0).x;
    if (td_is_bad(rawV))
    {
        isBad = true;
        float fb = td_fetch_cur_fallback(gq);
        return td_is_bad(fb) ? 0.0 : fb;
    }
    isBad = false;
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
    return td_unpack_bridge_code(rawV, u_ref_code_scale);
#else
    return rawV;
#endif
}

float td_sample_bilinear_active(vec2 sLocal, ivec4 activeRect, out bool anyBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    bool b00 = false, b10 = false, b01 = false, b11 = false;
    float v00 = td_fetch_active_safe(ivec2(i0.x, i0.y), activeRect, b00);
    float v10 = td_fetch_active_safe(ivec2(i1.x, i0.y), activeRect, b10);
    float v01 = td_fetch_active_safe(ivec2(i0.x, i1.y), activeRect, b01);
    float v11 = td_fetch_active_safe(ivec2(i1.x, i1.y), activeRect, b11);
    anyBad = b00 || b10 || b01 || b11;
    float top = v00 + (v10 - v00) * f.x;
    float bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

void td_sample_bicubic_active_direct(vec2 sLocal, ivec4 activeRect, ivec2 p, out float outVal, out int outFlags)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    outFlags = 0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
        sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = bBit | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#else
    if (sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
        sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
    {
        ivec2 i0 = ivec2(floor(sLocal));
        vec4 wx = td_cubic_weights(sLocal.x - float(i0.x));
        vec4 wy = td_cubic_weights(sLocal.y - float(i0.y));
        bool anyBad = false;
        float acc = 0.0;
        for (int j = 0; j < 4; ++j)
        {
            float row = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                bool badTap = false;
                float tap = td_fetch_active_safe(ivec2(i0.x - 1 + i, i0.y - 1 + j), activeRect, badTap);
                anyBad = anyBad || badTap;
                row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        if (td_is_bad(acc))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = 4;
        }
        else
        {
            outVal = acc;
            outFlags = anyBad ? 4 : 1;
        }
    }
    else if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
             sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = 2 | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = 2 | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#endif
}
)GLSL";

	extern const char* const kPass1WarpAndGatePart1 = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int baseX = wg.x * 16;
int baseY = wg.y * 16;
ivec2 p = ivec2(baseX + loc.x, baseY + loc.y);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 activeRect = ivec4(ax0, ay0, ax1, ay1);
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);

// Pass 3A Phase A + Speedup #4: True zero-fetch bar workgroup early-out BEFORE any LDS load or barrier!
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
        imageStore(warped_val, p, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

// Workgroup-uniform 24x24 LDS tile fill + 3x3 cell MV cache for canonical TD_CELL_PX == 16 (supports BOTH nearest & smooth warp!).
// Disabled on Camera cells when P7 per-pixel homography is active so zooms/rotations/perspective have zero 16-px tile seams.
bool useH = (u_use_homography > 0.5);
bool smoothWarp = (u_enable_smooth_warp > 0.5);
#if TD_CELL_PX == 16
int tid = loc.y * 16 + loc.x;
int wgCx = min(TD_CW - 1, wg.x);
int wgCy = min(TD_CH - 1, wg.y);
vec2 wgMv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + wgCx, wgCy), 0).xy;
vec2 wgMeta = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + wgCx, wgCy), 0).xy;
int wgCls = int(round(wgMeta.x));
bool wgValid = (wgMeta.y >= 0.5);
bool canSmoothLds = smoothWarp && (!useH || wgCls != TD_CLS_CAMERA) && validRect;

if (canSmoothLds && tid < 9)
{
    int ddy = (tid / 3) - 1;
    int ddx = (tid % 3) - 1;
    int ncx = clamp(wgCx + ddx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + ddy, 0, TD_CH - 1);
    vec2 nmv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    float nval = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + ncx, ncy), 0).y;
    bool nok = (nval >= 0.5) && (!td_is_bad(nmv.x)) && (!td_is_bad(nmv.y));
    td_sh_mvx[tid] = nok ? nmv.x : 0.0;
    td_sh_mvy[tid] = nok ? nmv.y : 0.0;
    td_sh_mvok[tid] = nok ? 1u : 0u;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint ldsFl = 0u;
    int tbX = 0;
    int tbY = 0;
    int tW = 24;
    int tH = 24;
    if (canSmoothLds)
    {
        float minVx = 1e30;
        float minVy = 1e30;
        float maxVx = -1e30;
        float maxVy = -1e30;
        int okCnt = 0;
        for (int q = 0; q < 9; ++q)
        {
            if (td_sh_mvok[q] != 0u)
            {
                float vx = td_sh_mvx[q];
                float vy = td_sh_mvy[q];
                minVx = min(minVx, vx);
                minVy = min(minVy, vy);
                maxVx = max(maxVx, vx);
                maxVy = max(maxVy, vy);
                okCnt += 1;
            }
        }
        if (okCnt > 0 && abs(minVx) <= float(TD_W) && abs(maxVx) <= float(TD_W) &&
            abs(minVy) <= float(TD_H) && abs(maxVy) <= float(TD_H))
        {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
            tbX = int(floor(float(baseX - ax0) + minVx));
            tbY = int(floor(float(baseY - ay0) + minVy));
            int mxX = int(floor(float(baseX + 15 - ax0) + maxVx)) + 1;
            int mxY = int(floor(float(baseY + 15 - ay0) + maxVy)) + 1;
#else
            tbX = int(floor(float(baseX - ax0) + minVx)) - 1;
            tbY = int(floor(float(baseY - ay0) + minVy)) - 1;
            int mxX = int(floor(float(baseX + 15 - ax0) + maxVx)) + 2;
            int mxY = int(floor(float(baseY + 15 - ay0) + maxVy)) + 2;
#endif
            int reqW = mxX - tbX + 1;
            int reqH = mxY - tbY + 1;
            if (reqW > 0 && reqW <= 24 && reqH > 0 && reqH <= 24)
            {
                tW = reqW;
                tH = reqH;
                ldsFl |= 1u;
            }
            if (okCnt == 9 && minVx == maxVx && minVy == maxVy)
                ldsFl |= 2u;
        }
    }
    else if ((!smoothWarp) && (!useH || wgCls != TD_CLS_CAMERA) && validRect && wgValid &&
             (!td_is_bad(wgMv.x)) && (!td_is_bad(wgMv.y)) &&
             (abs(wgMv.x) <= float(TD_W)) && (abs(wgMv.y) <= float(TD_H)))
    {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
        tbX = int(floor(float(baseX - ax0) + wgMv.x));
        tbY = int(floor(float(baseY - ay0) + wgMv.y));
        int mxX = int(floor(float(baseX + 15 - ax0) + wgMv.x)) + 1;
        int mxY = int(floor(float(baseY + 15 - ay0) + wgMv.y)) + 1;
#else
        tbX = int(floor(float(baseX - ax0) + wgMv.x)) - 1;
        tbY = int(floor(float(baseY - ay0) + wgMv.y)) - 1;
        int mxX = int(floor(float(baseX + 15 - ax0) + wgMv.x)) + 2;
        int mxY = int(floor(float(baseY + 15 - ay0) + wgMv.y)) + 2;
#endif
        int reqW = mxX - tbX + 1;
        int reqH = mxY - tbY + 1;
        if (reqW > 0 && reqW <= 24 && reqH > 0 && reqH <= 24)
        {
            tW = reqW;
            tH = reqH;
            ldsFl |= 1u;
        }
    }
    td_sh_tbase[0] = tbX;
    td_sh_tbase[1] = tbY;
    td_sh_tbase[2] = tW;
    td_sh_tbase[3] = tH;
    td_sh_lds_flags = ldsFl;
    td_sh_any_bad = 0u;
}
memoryBarrierShared();
barrier();

uint ldsFlags = td_sh_lds_flags;
bool useLds = ((ldsFlags & 1u) != 0u);
bool allSameMv = ((ldsFlags & 2u) != 0u);
int tileBaseX = td_sh_tbase[0];
int tileBaseY = td_sh_tbase[1];
int tileW = td_sh_tbase[2];
int tileH = td_sh_tbase[3];
if (useLds)
{
    int tileN = tileW * tileH;
    for (int idx = tid; idx < tileN; idx += 256)
    {
        int ty = idx / tileW;
        int tx = idx - ty * tileW;
        bool bad = false;
        td_sh_w[ty][tx] = td_fetch_active_safe(ivec2(tileBaseX + tx, tileBaseY + ty), activeRect, bad);
        if (bad)
            atomicOr(td_sh_any_bad, 1u);
    }
}
memoryBarrierShared();
barrier();

bool ldsClean = useLds && (td_sh_any_bad == 0u);
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

uint prevPacked = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    float fb = td_fetch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

)GLSL";

	extern const char* const kPass1WarpAndGatePart2 = R"GLSL(
#if TD_CELL_PX == 16
int cellCx = wgCx;
int cellCy = wgCy;
vec2 mv = wgMv;
int mvCls = wgCls;
bool mvValid = wgValid;
#else
int cellCx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cellCy = min(TD_CH - 1, p.y / TD_CELL_PX);
vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cellCx, cellCy), 0).xy;
vec2 pm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cellCx, cellCy), 0).xy;
int mvCls = int(round(pm.x));
bool mvValid = (pm.y >= 0.5);
#endif

// Detect non-finite pixels at `p` in ref_clean even if motion shifts away from `p` (zero-cost when ldsClean covers p).
int extraBad = 0;
int plx = p.x - ax0;
int ply = p.y - ay0;
#if TD_CELL_PX == 16
if (!(ldsClean && plx >= tileBaseX && plx < tileBaseX + tileW && ply >= tileBaseY && ply < tileBaseY + tileH))
#endif
{
    float selfRef = texelFetch(ref_clean, p, 0).x;
    extraBad = td_is_bad(selfRef) ? 4 : 0;
}

if (!mvValid)
{
    float fb = td_fetch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    if (extraBad != 0)
        np |= 512u;
    imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

ivec2 sz = activeRect.zw - activeRect.xy;
vec2 sLocal = vec2(0.0);
if (useH && mvCls == TD_CLS_CAMERA)
{
    float px = float(p.x);
    float py = float(p.y);
    float hw = u_h6 * px + u_h7 * py + u_h8;
    float hsx = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h0 * px + u_h1 * py + u_h2) / hw) : 0.0;
    float hsy = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h3 * px + u_h4 * py + u_h5) / hw) : 0.0;
    bool hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                td_is_bad(hw) || !(abs(hw) > TD_HOMOGRAPHY_W_FLOOR) || td_is_bad(hsx) || td_is_bad(hsy);
    if (hBad)
    {
        float fb = td_fetch_cur_fallback(p);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4) | 512u;
        imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    vec2 camRes = td_cam_subblock_res(mv, cellCx, cellCy, u_h0, u_h1, u_h2, u_h3, u_h4, u_h5, u_h6, u_h7, u_h8);
    sLocal = vec2((hsx + camRes.x) - float(ax0), (hsy + camRes.y) - float(ay0));
}
else
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
    {
        float fb = td_fetch_cur_fallback(p);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4);
        if (extraBad != 0)
            np |= 512u;
        imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    vec2 effMv = mv;
#if TD_CELL_PX == 16
    if (smoothWarp && !allSameMv)
#else
    if (smoothWarp)
#endif
    {
        float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
        float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
        int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
        int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
        int x1 = min(TD_CW - 1, x0 + 1);
        int y1 = min(TD_CH - 1, y0 + 1);
        float tx = clamp(gx - float(x0), 0.0, 1.0);
        float ty = clamp(gy - float(y0), 0.0, 1.0);
        float w00 = (1.0 - tx) * (1.0 - ty);
        float w10 = tx * (1.0 - ty);
        float w01 = (1.0 - tx) * ty;
        float w11 = tx * ty;
        float wSum = 0.0;
        vec2 accMv = vec2(0.0);
#if TD_CELL_PX == 16
        if (canSmoothLds)
        {
            int l00 = (y0 - wgCy + 1) * 3 + (x0 - wgCx + 1);
            int l10 = (y0 - wgCy + 1) * 3 + (x1 - wgCx + 1);
            int l01 = (y1 - wgCy + 1) * 3 + (x0 - wgCx + 1);
            int l11 = (y1 - wgCy + 1) * 3 + (x1 - wgCx + 1);
            if (td_sh_mvok[l00] != 0u) { wSum += w00; accMv += w00 * vec2(td_sh_mvx[l00], td_sh_mvy[l00]); }
            if (td_sh_mvok[l10] != 0u) { wSum += w10; accMv += w10 * vec2(td_sh_mvx[l10], td_sh_mvy[l10]); }
            if (td_sh_mvok[l01] != 0u) { wSum += w01; accMv += w01 * vec2(td_sh_mvx[l01], td_sh_mvy[l01]); }
            if (td_sh_mvok[l11] != 0u) { wSum += w11; accMv += w11 * vec2(td_sh_mvx[l11], td_sh_mvy[l11]); }
        }
        else
#endif
        {
            ivec2 tc00 = ivec2(motionSlot * TD_CW + x0, y0);
            if (texelFetch(motion_meta, tc00, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc00, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w00; accMv += w00 * qv; } }
            ivec2 tc10 = ivec2(motionSlot * TD_CW + x1, y0);
            if (texelFetch(motion_meta, tc10, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc10, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w10; accMv += w10 * qv; } }
            ivec2 tc01 = ivec2(motionSlot * TD_CW + x0, y1);
            if (texelFetch(motion_meta, tc01, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc01, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w01; accMv += w01 * qv; } }
            ivec2 tc11 = ivec2(motionSlot * TD_CW + x1, y1);
            if (texelFetch(motion_meta, tc11, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc11, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w11; accMv += w11 * qv; } }
        }
        if (wSum > TD_NUM_FLOOR)
            effMv = accMv / wSum;
    }
    sLocal = vec2(float(plx), float(ply)) + effMv;
}
float outVal = 0.0;
int outFlags = 0;

bool ldsHit = false;
#if TD_CELL_PX == 16
#if !(defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP)
if (ldsClean &&
    sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
    sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
{
    ivec2 ldsI0 = ivec2(floor(sLocal));
    int ldsRx = (ldsI0.x - 1) - tileBaseX;
    int ldsRy = (ldsI0.y - 1) - tileBaseY;
    if (ldsRx >= 0 && ldsRx + 3 < tileW && ldsRy >= 0 && ldsRy + 3 < tileH)
    {
        vec4 wx = td_cubic_weights(sLocal.x - float(ldsI0.x));
        vec4 wy = td_cubic_weights(sLocal.y - float(ldsI0.y));
        float r0 = wx.x * td_sh_w[ldsRy    ][ldsRx] + wx.y * td_sh_w[ldsRy    ][ldsRx + 1] + wx.z * td_sh_w[ldsRy    ][ldsRx + 2] + wx.w * td_sh_w[ldsRy    ][ldsRx + 3];
        float r1 = wx.x * td_sh_w[ldsRy + 1][ldsRx] + wx.y * td_sh_w[ldsRy + 1][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 1][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 1][ldsRx + 3];
        float r2 = wx.x * td_sh_w[ldsRy + 2][ldsRx] + wx.y * td_sh_w[ldsRy + 2][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 2][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 2][ldsRx + 3];
        float r3 = wx.x * td_sh_w[ldsRy + 3][ldsRx] + wx.y * td_sh_w[ldsRy + 3][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 3][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 3][ldsRx + 3];
        float acc = wy.x * r0 + wy.y * r1 + wy.z * r2 + wy.w * r3;
        if (td_is_bad(acc))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = 4;
        }
        else
        {
            outVal = acc;
            outFlags = 1;
        }
        ldsHit = true;
    }
}
#endif
if (!ldsHit && ldsClean &&
    sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
    sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
{
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    int r0x = i0.x - tileBaseX;
    int r0y = i0.y - tileBaseY;
    int r1x = i1.x - tileBaseX;
    int r1y = i1.y - tileBaseY;
    if (r0x >= 0 && r1x < tileW && r0y >= 0 && r1y < tileH)
    {
        vec2 f = cl - vec2(i0);
        float v00 = td_sh_w[r0y][r0x];
        float v10 = td_sh_w[r0y][r1x];
        float v01 = td_sh_w[r1y][r0x];
        float v11 = td_sh_w[r1y][r1x];
        float top = v00 + (v10 - v00) * f.x;
        float bot = v01 + (v11 - v01) * f.x;
        float bVal = top * (1.0 - f.y) + bot * f.y;
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = bBit | 1;
        }
        ldsHit = true;
    }
}
#endif
if (!ldsHit)
{
    td_sample_bicubic_active_direct(sLocal, activeRect, p, outVal, outFlags);
}

uint newPacked = td_pack_ref_flags(prevPacked, refIdx, outFlags);
if (extraBad != 0)
    newPacked |= 512u; // Bit 9: ref_clean itself is non-finite at pixel p (for unique-cell nonFiniteCells parity)
imageStore(warped_val, p, vec4(td_pack_band_l(outVal), 0.0, 0.0, 0.0));
imageStore(ref_flags_out, p, vec4(float(newPacked) / 65535.0, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 1C (Reference): LDS-Tiled Single-Loop Separable Blurs (Speedup 1 — Bit-Exact FP32) ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// kPass1BandH: src_tex (.x) -> band_tmp_h (gFine_H, gBase_H, gLow_H, srcVal), 16x52 float LDS (3,328 B).
	// kPass1BandV: band_tmp_h   -> bands_out  (L, M, H, D3),                     52x16 vec4  LDS (13,312 B).
	const std::string& CachedPass1WarpAndGateBody()
	{
		static const std::string kBody = std::string(kPass1WarpAndGatePart1) + kPass1WarpAndGatePart2;
		return kBody;
	}

	// ---- PASS 1B+1C FUSED (Phase 2B F5): 30x31 Raw + 22x23 Warped LDS Warp + G_fine + 2x2 Downsample ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16. LDS: 7,408 B <= 8,192 B (max occupancy on GA107).
	// Eliminates warpedVal DRAM write+read and -K full-4K p1_cur_fine_down dispatches; L1 fallback when MV > +-2.5 px.
	extern const char* const kPass1WarpFineDownHeader = R"GLSL(
shared float td_wfd_w[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE + 1];
shared float td_wfd_h[16 + 2 * TD_RAD_FINE][17];
#if TD_CELL_PX == 16
shared float td_wfd_raw[30][31];
shared uint td_wfd_any_bad;
shared float td_wfd_mvx[9];
shared float td_wfd_mvy[9];
shared uint td_wfd_mvok[9];
shared int td_wfd_mvcls[9];
shared int td_wfd_tbase[4];
shared uint td_wfd_lds_flags;
#endif

float td_wfd_fetch_cur_fallback(ivec2 gq)
{
    float v = (u_same_ref_cur > 0.5) ? texelFetch(ref_clean, gq, 0).x : texelFetch(cur_clean, gq, 0).x;
    return td_is_bad(v) ? 0.0 : td_in_code(v);
}

float td_wfd_fetch_active_safe(ivec2 qLocal, ivec4 activeRect, out bool isBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    ivec2 gq = activeRect.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    float rawV = texelFetch(ref_clean, gq, 0).x;
    if (td_is_bad(rawV))
    {
        isBad = true;
        float fb = td_wfd_fetch_cur_fallback(gq);
        return td_is_bad(fb) ? 0.0 : fb;
    }
    isBad = false;
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
    return td_unpack_bridge_code(rawV, u_ref_code_scale);
#else
    return rawV;
#endif
}

float td_wfd_bilinear_active(vec2 sLocal, ivec4 activeRect, out bool anyBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    bool b00 = false, b10 = false, b01 = false, b11 = false;
    float v00 = td_wfd_fetch_active_safe(ivec2(i0.x, i0.y), activeRect, b00);
    float v10 = td_wfd_fetch_active_safe(ivec2(i1.x, i0.y), activeRect, b10);
    float v01 = td_wfd_fetch_active_safe(ivec2(i0.x, i1.y), activeRect, b01);
    float v11 = td_wfd_fetch_active_safe(ivec2(i1.x, i1.y), activeRect, b11);
    anyBad = b00 || b10 || b01 || b11;
    float top = v00 + (v10 - v00) * f.x;
    float bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

void td_wfd_sample_direct(vec2 sLocal, ivec4 activeRect, ivec2 p, out float outVal, out int outFlags)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    outFlags = 0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
        sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_wfd_bilinear_active(sLocal, activeRect, anyBad);
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bVal))
        {
            outVal = td_wfd_fetch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = bBit | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_wfd_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_wfd_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#else
    if (sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
        sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
    {
        ivec2 i0 = ivec2(floor(sLocal));
        vec4 wx = td_cubic_weights(sLocal.x - float(i0.x));
        vec4 wy = td_cubic_weights(sLocal.y - float(i0.y));
        bool anyBad = false;
        float acc = 0.0;
        for (int j = 0; j < 4; ++j)
        {
            float row = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                bool badTap = false;
                float tap = td_wfd_fetch_active_safe(ivec2(i0.x - 1 + i, i0.y - 1 + j), activeRect, badTap);
                anyBad = anyBad || badTap;
                row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        if (td_is_bad(acc))
        {
            outVal = td_wfd_fetch_cur_fallback(p);
            outFlags = 4;
        }
        else
        {
            outVal = acc;
            outFlags = anyBad ? 4 : 1;
        }
    }
    else if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
             sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_wfd_bilinear_active(sLocal, activeRect, anyBad);
        if (td_is_bad(bVal))
        {
            outVal = td_wfd_fetch_cur_fallback(p);
            outFlags = 2 | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = 2 | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_wfd_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_wfd_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#endif
}
)GLSL";

	extern const char* const kPass1WarpFineDownPart1 = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
ivec4 activeRect = ivec4(ax0, ay0, ax1, ay1);
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);
bool useH = (u_use_homography > 0.5);
bool smoothWarp = (u_enable_smooth_warp > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (lx < 8 && ly < 8)
    {
        ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
        if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
    }
    if (p.x < TD_W && p.y < TD_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
        imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

ivec2 sz = activeRect.zw - activeRect.xy;
#if TD_CELL_PX == 16
int wgCx = min(TD_CW - 1, wgX);
int wgCy = min(TD_CH - 1, wgY);
bool canCache3x3 = validRect;
if (canCache3x3 && tid < 9)
{
    int ddy = (tid / 3) - 1;
    int ddx = (tid % 3) - 1;
    int ncx = clamp(wgCx + ddx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + ddy, 0, TD_CH - 1);
    vec2 nmv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    vec2 nmm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    bool nVal = (nmm.y >= 0.5);
    bool nFin = (!td_is_bad(nmv.x)) && (!td_is_bad(nmv.y));
    td_wfd_mvx[tid] = (nVal && nFin) ? nmv.x : 0.0;
    td_wfd_mvy[tid] = (nVal && nFin) ? nmv.y : 0.0;
    td_wfd_mvok[tid] = (nVal ? 1u : 0u) | (nFin ? 2u : 0u);
    td_wfd_mvcls[tid] = int(round(nmm.x));
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint ldsFl = 0u;
    int tbX = 0, tbY = 0, tW = 30, tH = 30;
    if (canCache3x3)
    {
        float minVx = 1e30, minVy = 1e30, maxVx = -1e30, maxVy = -1e30;
        int okCnt = 0;
        bool anyCamH = false;
        for (int q = 0; q < 9; ++q)
        {
            if (useH && td_wfd_mvcls[q] == TD_CLS_CAMERA)
                anyCamH = true;
            if ((td_wfd_mvok[q] & 3u) == 3u)
            {
                float vx = td_wfd_mvx[q];
                float vy = td_wfd_mvy[q];
                minVx = min(minVx, vx);
                minVy = min(minVy, vy);
                maxVx = max(maxVx, vx);
                maxVy = max(maxVy, vy);
                okCnt += 1;
            }
        }
        int hMinX = clamp(baseX - TD_RAD_FINE, xMin, xMax) - ax0;
        int hMaxX = clamp(baseX + 15 + TD_RAD_FINE, xMin, xMax) - ax0;
        int hMinY = clamp(baseY - TD_RAD_FINE, yMin, yMax) - ay0;
        int hMaxY = clamp(baseY + 15 + TD_RAD_FINE, yMin, yMax) - ay0;
        if (!anyCamH && okCnt > 0 && abs(minVx) <= float(TD_W) && abs(maxVx) <= float(TD_W) &&
            abs(minVy) <= float(TD_H) && abs(maxVy) <= float(TD_H))
        {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
            tbX = int(floor(float(hMinX) + minVx));
            tbY = int(floor(float(hMinY) + minVy));
            int mxX = int(floor(float(hMaxX) + maxVx)) + 1;
            int mxY = int(floor(float(hMaxY) + maxVy)) + 1;
#else
            tbX = int(floor(float(hMinX) + minVx)) - 1;
            tbY = int(floor(float(hMinY) + minVy)) - 1;
            int mxX = int(floor(float(hMaxX) + maxVx)) + 2;
            int mxY = int(floor(float(hMaxY) + maxVy)) + 2;
#endif
            int reqW = mxX - tbX + 1;
            int reqH = mxY - tbY + 1;
            if (reqW > 0 && reqW <= 30 && reqH > 0 && reqH <= 30)
            {
                tW = reqW; tH = reqH; ldsFl |= 1u;
            }
            else if ((td_wfd_mvok[4] & 3u) == 3u && abs(td_wfd_mvx[4]) <= float(TD_W) && abs(td_wfd_mvy[4]) <= float(TD_H))
            {
                // Motion deviates > +-2.5 px across 3x3: center 30x30 raw LDS on center cell MV; outliers use L1 fallback!
                tbX = int(floor(float(hMinX) + td_wfd_mvx[4])) - 3;
                tbY = int(floor(float(hMinY) + td_wfd_mvy[4])) - 3;
                tW = 30; tH = 30; ldsFl |= 1u;
            }
            if (okCnt == 9 && minVx == maxVx && minVy == maxVy)
            {
                ldsFl |= 2u;
                // Workgroup-uniform interior fast path (bit 2): entire 22x22 halo strictly inside activeRect,
                // warped halo strictly inside interior [1, sz-2), and tap footprint strictly inside td_wfd_raw!
                int rF0 = TD_RAD_FINE;
                if (baseX - rF0 >= ax0 && baseX + 15 + rF0 < ax1 &&
                    baseY - rF0 >= ay0 && baseY + 15 + rF0 < ay1 &&
                    (ldsFl & 1u) != 0u)
                {
                    float sMinX = float(hMinX) + minVx;
                    float sMaxX = float(hMaxX) + minVx;
                    float sMinY = float(hMinY) + minVy;
                    float sMaxY = float(hMaxY) + minVy;
                    int szX = ax1 - ax0;
                    int szY = ay1 - ay0;
                    if (sMinX >= 1.0 && sMinY >= 1.0 &&
                        sMaxX < float(szX) - 2.0 && sMaxY < float(szY) - 2.0)
                    {
                        int iMinX = int(floor(sMinX));
                        int iMinY = int(floor(sMinY));
                        int iMaxX = int(floor(sMaxX));
                        int iMaxY = int(floor(sMaxY));
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
                        int rMinX = iMinX - tbX;
                        int rMinY = iMinY - tbY;
                        int rMaxX = iMaxX + 1 - tbX;
                        int rMaxY = iMaxY + 1 - tbY;
#else
                        int rMinX = (iMinX - 1) - tbX;
                        int rMinY = (iMinY - 1) - tbY;
                        int rMaxX = (iMaxX + 2) - tbX;
                        int rMaxY = (iMaxY + 2) - tbY;
#endif
                        if (rMinX >= 0 && rMinY >= 0 && rMaxX < tW && rMaxY < tH)
                            ldsFl |= 4u;
                    }
                }
            }
        }
    }
    td_wfd_tbase[0] = tbX;
    td_wfd_tbase[1] = tbY;
    td_wfd_tbase[2] = tW;
    td_wfd_tbase[3] = tH;
    td_wfd_lds_flags = ldsFl;
    td_wfd_any_bad = 0u;
}
memoryBarrierShared();
barrier();

uint ldsFlags = td_wfd_lds_flags;
bool useLds = ((ldsFlags & 1u) != 0u);
bool allSameMv = ((ldsFlags & 2u) != 0u);
int tileBaseX = td_wfd_tbase[0];
int tileBaseY = td_wfd_tbase[1];
int tileW = td_wfd_tbase[2];
int tileH = td_wfd_tbase[3];
if (useLds)
{
    int rawN = tileW * tileH;
    for (int idx = tid; idx < rawN; idx += 256)
    {
        int ry = idx / tileW;
        int rx = idx - ry * tileW;
        ivec2 gq = activeRect.xy + clamp(ivec2(tileBaseX + rx, tileBaseY + ry), ivec2(0), sz - ivec2(1));
        float rawV = texelFetch(ref_clean, gq, 0).x;
        if (td_is_bad(rawV))
        {
            atomicOr(td_wfd_any_bad, 1u);
            td_wfd_raw[ry][rx] = 0.0;
        }
        else
        {
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
            td_wfd_raw[ry][rx] = td_unpack_bridge_code(rawV, u_ref_code_scale);
#else
            td_wfd_raw[ry][rx] = rawV;
#endif
        }
    }
}
memoryBarrierShared();
barrier();

bool ldsClean = useLds && (td_wfd_any_bad == 0u);
bool fastUniformLds = ldsClean && ((ldsFlags & 4u) != 0u);
#endif
int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
)GLSL";

	static const char* const kPass1WarpFineDownPart1b = R"GLSL(
#if TD_CELL_PX == 16
if (fastUniformLds)
{
    // Workgroup-uniform interior LDS fast path: uniform fractional weights + unrolled 2-step fill (zero branches/loop!).
    vec2 mv0 = vec2(td_wfd_mvx[4], td_wfd_mvy[4]);
    float s0x = float(baseX - TD_RAD_FINE - ax0) + mv0.x;
    float s0y = float(baseY - TD_RAD_FINE - ay0) + mv0.y;
    int i0x = int(floor(s0x));
    int i0y = int(floor(s0y));
    float fxU = s0x - float(i0x);
    float fyU = s0y - float(i0y);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    int offX = i0x - tileBaseX;
    int offY = i0y - tileBaseY;
    float w00 = (1.0 - fxU) * (1.0 - fyU);
    float w10 = fxU * (1.0 - fyU);
    float w01 = (1.0 - fxU) * fyU;
    float w11 = fxU * fyU;
    {
        int ty0 = tid / tileDim;
        int tx0 = tid - ty0 * tileDim;
        int rx0 = tx0 + offX;
        int ry0 = ty0 + offY;
        td_wfd_w[ty0][tx0] = w00 * td_wfd_raw[ry0][rx0] + w10 * td_wfd_raw[ry0][rx0 + 1] +
                             w01 * td_wfd_raw[ry0 + 1][rx0] + w11 * td_wfd_raw[ry0 + 1][rx0 + 1];
    }
    int idx1 = tid + 256;
    if (idx1 < tileN)
    {
        int ty1 = idx1 / tileDim;
        int tx1 = idx1 - ty1 * tileDim;
        int rx1 = tx1 + offX;
        int ry1 = ty1 + offY;
        td_wfd_w[ty1][tx1] = w00 * td_wfd_raw[ry1][rx1] + w10 * td_wfd_raw[ry1][rx1 + 1] +
                             w01 * td_wfd_raw[ry1 + 1][rx1] + w11 * td_wfd_raw[ry1 + 1][rx1 + 1];
    }
#else
    int offX = (i0x - 1) - tileBaseX;
    int offY = (i0y - 1) - tileBaseY;
    vec4 wxU = td_cubic_weights(fxU);
    vec4 wyU = td_cubic_weights(fyU);
    for (int idx = tid; idx < tileN; idx += 256)
    {
        int ty0 = idx / tileDim;
        int tx0 = idx - ty0 * tileDim;
        int rx0 = tx0 + offX;
        int ry0 = ty0 + offY;
        float r0 = wxU.x * td_wfd_raw[ry0    ][rx0] + wxU.y * td_wfd_raw[ry0    ][rx0 + 1] + wxU.z * td_wfd_raw[ry0    ][rx0 + 2] + wxU.w * td_wfd_raw[ry0    ][rx0 + 3];
        float r1 = wxU.x * td_wfd_raw[ry0 + 1][rx0] + wxU.y * td_wfd_raw[ry0 + 1][rx0 + 1] + wxU.z * td_wfd_raw[ry0 + 1][rx0 + 2] + wxU.w * td_wfd_raw[ry0 + 1][rx0 + 3];
        float r2 = wxU.x * td_wfd_raw[ry0 + 2][rx0] + wxU.y * td_wfd_raw[ry0 + 2][rx0 + 1] + wxU.z * td_wfd_raw[ry0 + 2][rx0 + 2] + wxU.w * td_wfd_raw[ry0 + 2][rx0 + 3];
        float r3 = wxU.x * td_wfd_raw[ry0 + 3][rx0] + wxU.y * td_wfd_raw[ry0 + 3][rx0 + 1] + wxU.z * td_wfd_raw[ry0 + 3][rx0 + 2] + wxU.w * td_wfd_raw[ry0 + 3][rx0 + 3];
        td_wfd_w[ty0][tx0] = wyU.x * r0 + wyU.y * r1 + wyU.z * r2 + wyU.w * r3;
    }
#endif
    uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
    int selfRx = (p.x - ax0) - tileBaseX;
    int selfRy = (p.y - ay0) - tileBaseY;
    int extraBadF = (!(selfRx >= 0 && selfRx < tileW && selfRy >= 0 && selfRy < tileH) &&
                     td_is_bad(texelFetch(ref_clean, p, 0).x)) ? 4 : 0;
    uint np = td_pack_ref_flags(prevP, refIdx, 1);
    if (extraBadF != 0) np |= 512u;
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
}
else
#endif
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx - ty * tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    ivec2 sp = ivec2(sx, sy);

    bool isInner = (tx >= TD_RAD_FINE && tx < TD_RAD_FINE + 16 && ty >= TD_RAD_FINE && ty < TD_RAD_FINE + 16);
    ivec2 qp = ivec2(gx, gy);
    bool innerInBounds = isInner && (qp.x < TD_W && qp.y < TD_H);
    bool innerInActive = innerInBounds && validRect && (qp.x >= ax0 && qp.x < ax1 && qp.y >= ay0 && qp.y < ay1);

    float outVal = 0.0;
    int outFlags = 0;
    int extraBad = 0;
    bool mvValid = false;
    bool mvBad = false;
    bool hBad = false;

    if (validRect)
    {
        int spCx = min(TD_CW - 1, sp.x / TD_CELL_PX);
        int spCy = min(TD_CH - 1, sp.y / TD_CELL_PX);
        vec2 mv = vec2(0.0);
        int mvCls = 0;
#if TD_CELL_PX == 16
        if (canCache3x3 && spCx >= wgCx - 1 && spCx <= wgCx + 1 && spCy >= wgCy - 1 && spCy <= wgCy + 1)
        {
            int ci = (spCy - wgCy + 1) * 3 + (spCx - wgCx + 1);
            uint okb = td_wfd_mvok[ci];
            mvValid = ((okb & 1u) != 0u);
            mvBad = mvValid && ((okb & 2u) == 0u);
            mv = vec2(td_wfd_mvx[ci], td_wfd_mvy[ci]);
            mvCls = td_wfd_mvcls[ci];
        }
        else
#endif
        {
            mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + spCx, spCy), 0).xy;
            vec2 pm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + spCx, spCy), 0).xy;
            mvCls = int(round(pm.x));
            mvValid = (pm.y >= 0.5);
            mvBad = mvValid && (td_is_bad(mv.x) || td_is_bad(mv.y));
        }

        int plx = sp.x - ax0;
        int ply = sp.y - ay0;
#if TD_CELL_PX == 16
        if (innerInActive && !(ldsClean && plx >= tileBaseX && plx < tileBaseX + tileW && ply >= tileBaseY && ply < tileBaseY + tileH))
#else
        if (innerInActive)
#endif
        {
            float selfRef = texelFetch(ref_clean, qp, 0).x;
            extraBad = td_is_bad(selfRef) ? 4 : 0;
        }

        bool needDirect = false;
        vec2 directSLocal = vec2(0.0);
        if (!mvValid)
        {
            outVal = td_wfd_fetch_cur_fallback(sp);
            outFlags = 0;
        }
        else if (useH && mvCls == TD_CLS_CAMERA)
        {
            float pxF = float(sp.x);
            float pyF = float(sp.y);
            float hw = u_h6 * pxF + u_h7 * pyF + u_h8;
            float hsx = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h0 * pxF + u_h1 * pyF + u_h2) / hw) : 0.0;
            float hsy = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h3 * pxF + u_h4 * pyF + u_h5) / hw) : 0.0;
            hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                   td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                   td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                   td_is_bad(hw) || !(abs(hw) > TD_HOMOGRAPHY_W_FLOOR) || td_is_bad(hsx) || td_is_bad(hsy);
            if (hBad)
            {
                outVal = td_wfd_fetch_cur_fallback(sp);
                outFlags = 4;
            }
            else
            {
                vec2 camRes = td_cam_subblock_res(mv, spCx, spCy, u_h0, u_h1, u_h2, u_h3, u_h4, u_h5, u_h6, u_h7, u_h8);
                directSLocal = vec2((hsx + camRes.x) - float(ax0), (hsy + camRes.y) - float(ay0));
                needDirect = true;
            }
        }
        else if (mvBad)
        {
            outVal = td_wfd_fetch_cur_fallback(sp);
            outFlags = 4;
        }
        else
        {
            vec2 effMv = mv;
#if TD_CELL_PX == 16
            if (smoothWarp && !allSameMv)
#else
            if (smoothWarp)
#endif
            {
                float gxM = (float(sp.x) + 0.5) / float(TD_CELL_PX) - 0.5;
                float gyM = (float(sp.y) + 0.5) / float(TD_CELL_PX) - 0.5;
                int x0 = clamp(int(floor(gxM)), 0, TD_CW - 1);
                int y0 = clamp(int(floor(gyM)), 0, TD_CH - 1);
                int x1 = min(TD_CW - 1, x0 + 1);
                int y1 = min(TD_CH - 1, y0 + 1);
                float fx = clamp(gxM - float(x0), 0.0, 1.0);
                float fy = clamp(gyM - float(y0), 0.0, 1.0);
                float w00 = (1.0 - fx) * (1.0 - fy);
                float w10 = fx * (1.0 - fy);
                float w01 = (1.0 - fx) * fy;
                float w11 = fx * fy;
                float wSum = 0.0;
                vec2 accMv = vec2(0.0);
#if TD_CELL_PX == 16
                if (canCache3x3 && x0 >= wgCx - 1 && x1 <= wgCx + 1 && y0 >= wgCy - 1 && y1 <= wgCy + 1)
                {
                    int l00 = (y0 - wgCy + 1) * 3 + (x0 - wgCx + 1);
                    int l10 = (y0 - wgCy + 1) * 3 + (x1 - wgCx + 1);
                    int l01 = (y1 - wgCy + 1) * 3 + (x0 - wgCx + 1);
                    int l11 = (y1 - wgCy + 1) * 3 + (x1 - wgCx + 1);
                    if ((td_wfd_mvok[l00] & 3u) == 3u) { wSum += w00; accMv += w00 * vec2(td_wfd_mvx[l00], td_wfd_mvy[l00]); }
                    if ((td_wfd_mvok[l10] & 3u) == 3u) { wSum += w10; accMv += w10 * vec2(td_wfd_mvx[l10], td_wfd_mvy[l10]); }
                    if ((td_wfd_mvok[l01] & 3u) == 3u) { wSum += w01; accMv += w01 * vec2(td_wfd_mvx[l01], td_wfd_mvy[l01]); }
                    if ((td_wfd_mvok[l11] & 3u) == 3u) { wSum += w11; accMv += w11 * vec2(td_wfd_mvx[l11], td_wfd_mvy[l11]); }
                }
                else
#endif
                {
                    ivec2 tc00 = ivec2(motionSlot * TD_CW + x0, y0);
                    if (texelFetch(motion_meta, tc00, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc00, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w00; accMv += w00 * qv; } }
                    ivec2 tc10 = ivec2(motionSlot * TD_CW + x1, y0);
                    if (texelFetch(motion_meta, tc10, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc10, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w10; accMv += w10 * qv; } }
                    ivec2 tc01 = ivec2(motionSlot * TD_CW + x0, y1);
                    if (texelFetch(motion_meta, tc01, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc01, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w01; accMv += w01 * qv; } }
                    ivec2 tc11 = ivec2(motionSlot * TD_CW + x1, y1);
                    if (texelFetch(motion_meta, tc11, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc11, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w11; accMv += w11 * qv; } }
                }
                if (wSum > TD_NUM_FLOOR)
                    effMv = accMv / wSum;
            }
            vec2 sLocal = vec2(float(plx), float(ply)) + effMv;
            bool ldsHit = false;
#if TD_CELL_PX == 16
#if !(defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP)
            if (ldsClean && sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
                sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
            {
                ivec2 ldsI0 = ivec2(floor(sLocal));
                int ldsRx = (ldsI0.x - 1) - tileBaseX;
                int ldsRy = (ldsI0.y - 1) - tileBaseY;
                if (ldsRx >= 0 && ldsRx + 3 < tileW && ldsRy >= 0 && ldsRy + 3 < tileH)
                {
                    vec4 wx = td_cubic_weights(sLocal.x - float(ldsI0.x));
                    vec4 wy = td_cubic_weights(sLocal.y - float(ldsI0.y));
                    float r0 = wx.x * td_wfd_raw[ldsRy    ][ldsRx] + wx.y * td_wfd_raw[ldsRy    ][ldsRx + 1] + wx.z * td_wfd_raw[ldsRy    ][ldsRx + 2] + wx.w * td_wfd_raw[ldsRy    ][ldsRx + 3];
                    float r1 = wx.x * td_wfd_raw[ldsRy + 1][ldsRx] + wx.y * td_wfd_raw[ldsRy + 1][ldsRx + 1] + wx.z * td_wfd_raw[ldsRy + 1][ldsRx + 2] + wx.w * td_wfd_raw[ldsRy + 1][ldsRx + 3];
                    float r2 = wx.x * td_wfd_raw[ldsRy + 2][ldsRx] + wx.y * td_wfd_raw[ldsRy + 2][ldsRx + 1] + wx.z * td_wfd_raw[ldsRy + 2][ldsRx + 2] + wx.w * td_wfd_raw[ldsRy + 2][ldsRx + 3];
                    float r3 = wx.x * td_wfd_raw[ldsRy + 3][ldsRx] + wx.y * td_wfd_raw[ldsRy + 3][ldsRx + 1] + wx.z * td_wfd_raw[ldsRy + 3][ldsRx + 2] + wx.w * td_wfd_raw[ldsRy + 3][ldsRx + 3];
                    float acc = wy.x * r0 + wy.y * r1 + wy.z * r2 + wy.w * r3;
                    if (td_is_bad(acc)) { outVal = td_wfd_fetch_cur_fallback(sp); outFlags = 4; }
                    else                { outVal = acc; outFlags = 1; }
                    ldsHit = true;
                }
            }
#endif
            if (!ldsHit && ldsClean && sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
                sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
            {
                vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
                ivec2 i0 = ivec2(floor(cl));
                ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
                int r0x = i0.x - tileBaseX;
                int r0y = i0.y - tileBaseY;
                int r1x = i1.x - tileBaseX;
                int r1y = i1.y - tileBaseY;
                if (r0x >= 0 && r1x < tileW && r0y >= 0 && r1y < tileH)
                {
                    vec2 f = cl - vec2(i0);
                    float v00 = td_wfd_raw[r0y][r0x];
                    float v10 = td_wfd_raw[r0y][r1x];
                    float v01 = td_wfd_raw[r1y][r0x];
                    float v11 = td_wfd_raw[r1y][r1x];
                    float top = v00 + (v10 - v00) * f.x;
                    float bot = v01 + (v11 - v01) * f.x;
                    float bVal = top * (1.0 - f.y) + bot * f.y;
                    bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
                    int bBit = isBorder ? 2 : 0;
                    if (td_is_bad(bVal)) { outVal = td_wfd_fetch_cur_fallback(sp); outFlags = bBit | 4; }
                    else                 { outVal = bVal; outFlags = bBit | 1; }
                    ldsHit = true;
                }
            }
#endif
            if (!ldsHit)
            {
                directSLocal = sLocal;
                needDirect = true;
            }
        }
        if (needDirect)
            td_wfd_sample_direct(directSLocal, activeRect, sp, outVal, outFlags);
    }

    td_wfd_w[ty][tx] = td_is_bad(outVal) ? 0.0 : outVal;

    if (innerInBounds)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, qp, 0).x * 65535.0));
        uint np = 0u;
        if (!innerInActive)
        {
            np = td_pack_ref_flags(prevP, refIdx, 0);
        }
        else if (!mvValid)
        {
            np = td_pack_ref_flags(prevP, refIdx, 0);
            if (extraBad != 0) np |= 512u;
        }
        else if (hBad)
        {
            np = td_pack_ref_flags(prevP, refIdx, 4) | 512u;
        }
        else if (mvBad)
        {
            np = td_pack_ref_flags(prevP, refIdx, 4);
            if (extraBad != 0) np |= 512u;
        }
        else
        {
            np = td_pack_ref_flags(prevP, refIdx, outFlags);
            if (extraBad != 0) np |= 512u;
        }
        imageStore(ref_flags_out, qp, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
}
memoryBarrierShared();
barrier();
)GLSL";

	extern const char* const kPass1WarpFineDownPart2 = R"GLSL(
if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        if (!validRect || !validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
        }
        else
        {
            int bx = TD_RAD_FINE + 2 * lx;
            int by = TD_RAD_FINE + 2 * ly;
            float s00 = td_wfd_w[by][bx];
            float s10 = td_wfd_w[by][bx + 1];
            float s01 = td_wfd_w[by + 1][bx];
            float s11 = td_wfd_w[by + 1][bx + 1];
            imageStore(half_area_out, hp, vec4(td_pack_band_l((s00 + s10 + s01 + s11) / 4.0), 0.0, 0.0, 0.0));
        }
    }
}

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float acc = TD_TAP_FINE[TD_RAD_FINE] * td_wfd_w[ty][c];
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[TD_RAD_FINE + k] * (td_wfd_w[ty][c - k] + td_wfd_w[ty][c + k]);
    td_wfd_h[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

int cyCenter = ly + TD_RAD_FINE;
float gFine = TD_TAP_FINE[TD_RAD_FINE] * td_wfd_h[cyCenter][lx];
for (int k = 1; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[TD_RAD_FINE + k] * (td_wfd_h[cyCenter - k][lx] + td_wfd_h[cyCenter + k][lx]);

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float accTop = TD_TAP_TOP[TD_RAD_TOP] * td_wfd_w[ty][c];
    for (int k = 1; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[TD_RAD_TOP + k] * (td_wfd_w[ty][c - k] + td_wfd_w[ty][c + k]);
    td_wfd_h[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = TD_TAP_TOP[TD_RAD_TOP] * td_wfd_h[cyCenter][lx];
for (int k = 1; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[TD_RAD_TOP + k] * (td_wfd_h[cyCenter - k][lx] + td_wfd_h[cyCenter + k][lx]);
#else
float topSrc = td_wfd_w[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
    return;
}

imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(gFine, topSrc - gFine)), 0.0, 0.0));
)GLSL";

	const std::string& CachedPass1WarpFineDownBody()
	{
		static const std::string kBody =
			std::string(kPass1WarpFineDownPart1) + kPass1WarpFineDownPart1b + kPass1WarpFineDownPart2;
		return kBody;
	}

	extern const char* const kPass1BandHHeader = R"GLSL(
shared float td_sh_h[16][16 + 2 * TD_RAD_LOW];
)GLSL";

	extern const char* const kPass1BandH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int safeY = clamp(baseY + ly, 0, TD_H - 1);

int tileW = 16 + 2 * TD_RAD_LOW;
for (int col = lx; col < tileW; col += 16)
{
    int gx = baseX - TD_RAD_LOW + col;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    float sv = td_in_code(texelFetch(src_tex, ivec2(sx, safeY), 0).x);
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && safeY >= ay0 && safeY < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : td_in_code(texelFetch(cur_fallback, ivec2(sx, safeY), 0).x);
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_h[ly][col] = sv;
}
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(band_tmp_h, p, vec4(0.0));
    return;
}

int center = lx + TD_RAD_LOW;
// Shift-invariant DC-centered accumulation (sum(taps) == 1): storing (F_H - B_H, B_H, L_H - B_H, T_H - F_H)
// preserves full 24-bit FP32 mantissa in M/H/D3 across high-DC baselines (~480-1000 codes) without changing math.
float dc = td_sh_h[ly][center];
float dTop = 0.0;
float dFine = 0.0;
float dBase = 0.0;
float dLow = 0.0;
for (int k = -TD_RAD_LOW; k <= TD_RAD_LOW; ++k)
{
    float dv = td_sh_h[ly][center + k] - dc;
    dLow += TD_TAP_LOW[k + TD_RAD_LOW] * dv;
    if (abs(k) <= TD_RAD_BASE)
        dBase += TD_TAP_BASE[k + TD_RAD_BASE] * dv;
    if (abs(k) <= TD_RAD_FINE)
        dFine += TD_TAP_FINE[k + TD_RAD_FINE] * dv;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
    if (abs(k) <= TD_RAD_TOP)
        dTop += TD_TAP_TOP[k + TD_RAD_TOP] * dv;
#endif
}

imageStore(band_tmp_h, p, vec4(dFine - dBase, dc + dBase, dLow - dBase, dTop - dFine));
)GLSL";

	extern const char* const kPass1BandVHeader = R"GLSL(
shared vec4 td_sh_v[16 + 2 * TD_RAD_LOW][16];
)GLSL";

	extern const char* const kPass1BandV = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int safeX = clamp(baseX + lx, 0, TD_W - 1);

int tileH = 16 + 2 * TD_RAD_LOW;
for (int row = ly; row < tileH; row += 16)
{
    int gy = baseY - TD_RAD_LOW + row;
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    td_sh_v[row][lx] = texelFetch(band_tmp_h, ivec2(safeX, sy), 0);
}
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_out, p, vec4(0.0));
    return;
}

int center = ly + TD_RAD_LOW;
float dcV = td_sh_v[center][lx].y;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
float gTopD = 0.0;
#else
float gTopD = td_sh_v[center][lx].w + td_sh_v[center][lx].x;
#endif
float gFineD = 0.0;
float gBaseD = 0.0;
float gLowD = 0.0;
for (int k = -TD_RAD_LOW; k <= TD_RAD_LOW; ++k)
{
    vec4 v = td_sh_v[center + k][lx];
    float dy = v.y - dcV;
    gLowD += TD_TAP_LOW[k + TD_RAD_LOW] * (v.z + dy);
    if (abs(k) <= TD_RAD_BASE)
        gBaseD += TD_TAP_BASE[k + TD_RAD_BASE] * dy;
    if (abs(k) <= TD_RAD_FINE)
        gFineD += TD_TAP_FINE[k + TD_RAD_FINE] * (v.x + dy);
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
    if (abs(k) <= TD_RAD_TOP)
        gTopD += TD_TAP_TOP[k + TD_RAD_TOP] * (v.w + v.x + dy);
#endif
}

float bL  = dcV + gBaseD;
float bM  = gFineD - gBaseD;
float bH  = gTopD - gFineD;
float bD3 = gBaseD - gLowD;
imageStore(bands_out, p, vec4(bL, bM, bH, bD3));
)GLSL";

	// ---- PASS 1C (RealTime Compact — SC-05): Half-Res FP32 (L, D3) + 1-Pass Fused 2D LDS Full-Res FP32 RG32F (M, H) ----
	// Honest SC-05 trade-off: half-res 2x2 area-reduced (L, D3) with U2 HalfSigma taps; all band storage & moment inputs stay FP32 (plan L60).
	// kPass1HalfH: reduces active-clamped 2x2 area into LDS + horizontal blur at half-res (wHalf x hHalf RG32F).
	extern const char* const kPass1HalfHHeader = R"GLSL(
shared float td_sh_hh[16][16 + 2 * TD_RAD_HLOW];
)GLSL";

	extern const char* const kPass1HalfH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0) && (hax1 > hax0) && (hay1 > hay0);

int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

int chy = validRect ? clamp(baseY + ly, hyMin, hyMax) : clamp(baseY + ly, 0, TD_HALF_H - 1);
int fy0 = validRect ? clamp(2 * chy,     yMin, yMax) : clamp(2 * chy,     0, TD_H - 1);
int fy1 = validRect ? clamp(2 * chy + 1, yMin, yMax) : clamp(2 * chy + 1, 0, TD_H - 1);

int tileW = 16 + 2 * TD_RAD_HLOW;
for (int col = lx; col < tileW; col += 16)
{
    int ghx = baseX - TD_RAD_HLOW + col;
    int chx = validRect ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int fx0 = validRect ? clamp(2 * chx,     xMin, xMax) : clamp(2 * chx,     0, TD_W - 1);
    int fx1 = validRect ? clamp(2 * chx + 1, xMin, xMax) : clamp(2 * chx + 1, 0, TD_W - 1);
    float s00 = texelFetch(src_tex, ivec2(fx0, fy0), 0).x;
    float s10 = texelFetch(src_tex, ivec2(fx1, fy0), 0).x;
    float s01 = texelFetch(src_tex, ivec2(fx0, fy1), 0).x;
    float s11 = texelFetch(src_tex, ivec2(fx1, fy1), 0).x;
    if (td_is_bad(s00)) s00 = 0.0;
    if (td_is_bad(s10)) s10 = 0.0;
    if (td_is_bad(s01)) s01 = 0.0;
    if (td_is_bad(s11)) s11 = 0.0;
    td_sh_hh[ly][col] = (s00 + s10 + s01 + s11) / 4.0;
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validRect || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(band_half_tmp, hp, vec4(0.0));
    return;
}

int center = lx + TD_RAD_HLOW;
float accBase = 0.0;
float accLow = 0.0;
for (int k = -TD_RAD_HLOW; k <= TD_RAD_HLOW; ++k)
{
    float v = td_sh_hh[ly][center + k];
    accLow += TD_TAP_HLOW[k + TD_RAD_HLOW] * v;
    if (abs(k) <= TD_RAD_HBASE)
        accBase += TD_TAP_HBASE[k + TD_RAD_HBASE] * v;
}

imageStore(band_half_tmp, hp, vec4(accBase, accLow, 0.0, 0.0));
)GLSL";

	// kPass1HalfV: vertical half-res blur -> (L, D3) strictly in FP32 RG32F (wHalf x hHalf).
	extern const char* const kPass1HalfVHeader = R"GLSL(
shared vec2 td_sh_hv[16 + 2 * TD_RAD_HLOW][16];
)GLSL";

	extern const char* const kPass1HalfV = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);
int safeX = clamp(baseX + lx, 0, TD_HALF_W - 1);

int tileH = 16 + 2 * TD_RAD_HLOW;
for (int row = ly; row < tileH; row += 16)
{
    int ghy = baseY - TD_RAD_HLOW + row;
    int sy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    td_sh_hv[row][lx] = texelFetch(band_half_tmp, ivec2(safeX, sy), 0).xy;
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(bands_ld3_out, hp, vec4(0.0));
    return;
}

int center = ly + TD_RAD_HLOW;
float gBase = 0.0;
float gLow = 0.0;
for (int k = -TD_RAD_HLOW; k <= TD_RAD_HLOW; ++k)
{
    vec2 v = td_sh_hv[center + k][lx];
    gLow += TD_TAP_HLOW[k + TD_RAD_HLOW] * v.y;
    if (abs(k) <= TD_RAD_HBASE)
        gBase += TD_TAP_HBASE[k + TD_RAD_HBASE] * v.x;
}

imageStore(bands_ld3_out, hp, vec4(gBase, gBase - gLow, 0.0, 0.0));
)GLSL";

	// kPass1FullMH: 1-pass fused 2D LDS G_fine (22x22 halo) -> full-res FP32 RG32F (gFine, H); M = gFine - bL in 1 sub!
	extern const char* const kPass1FullMHHeader = R"GLSL(
shared float td_sh_f0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE + 1];
shared float td_sh_f1[16 + 2 * TD_RAD_FINE][17];
)GLSL";

	extern const char* const kPass1FullMH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float svRaw = texelFetch(src_tex, ivec2(sx, sy), 0).x;
#if defined(TD_SRC_NORM16) && TD_SRC_NORM16
    float sv = td_unpack_band_l(svRaw);
#else
    float sv = td_in_code(svRaw);
#endif
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && gy >= ay0 && gy < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : td_in_code(texelFetch(cur_fallback, ivec2(sx, sy), 0).x);
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_f0[ty][tx] = sv;
}
memoryBarrierShared();
barrier();

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float acc = 0.0;
    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_f0[ty][c + k];
    td_sh_f1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

int cyCenter = ly + TD_RAD_FINE;
float gFine = 0.0;
for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_f1[cyCenter + k][lx];

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float accTop = 0.0;
    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_f0[ty][c + k];
    td_sh_f1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = 0.0;
for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_f1[cyCenter + k][lx];
#else
float topSrc = td_sh_f0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_mh_out, p, vec4(0.0));
    return;
}

imageStore(bands_mh_out, p, vec4(gFine, topSrc - gFine, 0.0, 0.0));
)GLSL";

	// ---- PASS 1C-OPT2 (Luma Fusion 2): Fused Cur Fine + 2x2 Area Downsample + 1-Pass 2D Half-Res (L, D3) ----
	// Eliminates 2nd full-res read of curCleanTex, eliminates p1_full_mh dispatch, and fuses p1_half_h + p1_half_v into 1 pass!
	extern const char* const kPass1CurFineDown = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (lx < 8 && ly < 8)
    {
        ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
        if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
    }
    if (p.x < TD_W && p.y < TD_H)
        imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float svRaw = texelFetch(src_tex, ivec2(sx, sy), 0).x;
#if defined(TD_SRC_NORM16) && TD_SRC_NORM16
    float sv = td_unpack_band_l(svRaw);
#else
    float sv = td_in_code(svRaw);
#endif
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && gy >= ay0 && gy < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : td_in_code(texelFetch(cur_fallback, ivec2(sx, sy), 0).x);
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_f0[ty][tx] = sv;
}
memoryBarrierShared();
barrier();

if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        if (!validRect || !validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
        }
        else
        {
            int bx = TD_RAD_FINE + 2 * lx;
            int by = TD_RAD_FINE + 2 * ly;
            float s00 = td_sh_f0[by][bx];
            float s10 = td_sh_f0[by][bx + 1];
            float s01 = td_sh_f0[by + 1][bx];
            float s11 = td_sh_f0[by + 1][bx + 1];
            imageStore(half_area_out, hp, vec4(td_pack_band_l((s00 + s10 + s01 + s11) / 4.0), 0.0, 0.0, 0.0));
        }
    }
}

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float acc = TD_TAP_FINE[TD_RAD_FINE] * td_sh_f0[ty][c];
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[TD_RAD_FINE + k] * (td_sh_f0[ty][c - k] + td_sh_f0[ty][c + k]);
    td_sh_f1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

int cyCenter = ly + TD_RAD_FINE;
float gFine = TD_TAP_FINE[TD_RAD_FINE] * td_sh_f1[cyCenter][lx];
for (int k = 1; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[TD_RAD_FINE + k] * (td_sh_f1[cyCenter - k][lx] + td_sh_f1[cyCenter + k][lx]);

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float accTop = TD_TAP_TOP[TD_RAD_TOP] * td_sh_f0[ty][c];
    for (int k = 1; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[TD_RAD_TOP + k] * (td_sh_f0[ty][c - k] + td_sh_f0[ty][c + k]);
    td_sh_f1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = TD_TAP_TOP[TD_RAD_TOP] * td_sh_f1[cyCenter][lx];
for (int k = 1; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[TD_RAD_TOP + k] * (td_sh_f1[cyCenter - k][lx] + td_sh_f1[cyCenter + k][lx]);
#else
float topSrc = td_sh_f0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
    return;
}

imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(gFine, topSrc - gFine)), 0.0, 0.0));
)GLSL";

	// kPass1Half2D: 1-pass 2D LDS half-res Gaussian (L, D3) from half_area_in.x (9.2 KB LDS, eliminates H+V split!).
	extern const char* const kPass1Half2DHeader = R"GLSL(
shared float td_sh_h2d0[16 + 2 * TD_RAD_HLOW][16 + 2 * TD_RAD_HLOW + 1];
shared vec2 td_sh_h2d1[16 + 2 * TD_RAD_HLOW][17];
)GLSL";

	extern const char* const kPass1Half2D = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validHalf || (baseX + 15 < hax0) || (baseX >= hax1) || (baseY + 15 < hay0) || (baseY >= hay1))
{
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
        imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_HLOW;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int ghx = baseX - TD_RAD_HLOW + tx;
    int ghy = baseY - TD_RAD_HLOW + ty;
    int sx = validHalf ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int sy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    td_sh_h2d0[ty][tx] = td_unpack_band_l(texelFetch(half_area_in, ivec2(sx, sy), 0).x);
}
memoryBarrierShared();
barrier();

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_HLOW;
    float cVal = td_sh_h2d0[ty][c];
    float accBase = TD_TAP_HBASE[TD_RAD_HBASE] * cVal;
    float accLow = TD_TAP_HLOW[TD_RAD_HLOW] * cVal;
    for (int k = 1; k <= TD_RAD_HBASE; ++k)
    {
        float s = td_sh_h2d0[ty][c - k] + td_sh_h2d0[ty][c + k];
        accBase += TD_TAP_HBASE[TD_RAD_HBASE + k] * s;
        accLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * s;
    }
    for (int k = TD_RAD_HBASE + 1; k <= TD_RAD_HLOW; ++k)
    {
        accLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * (td_sh_h2d0[ty][c - k] + td_sh_h2d0[ty][c + k]);
    }
    td_sh_h2d1[ty][tx] = vec2(accBase, accLow);
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}

int cyCenter = ly + TD_RAD_HLOW;
vec2 cV = td_sh_h2d1[cyCenter][lx];
float gBase = TD_TAP_HBASE[TD_RAD_HBASE] * cV.x;
float gLow = TD_TAP_HLOW[TD_RAD_HLOW] * cV.y;
for (int k = 1; k <= TD_RAD_HBASE; ++k)
{
    vec2 s = td_sh_h2d1[cyCenter - k][lx] + td_sh_h2d1[cyCenter + k][lx];
    gBase += TD_TAP_HBASE[TD_RAD_HBASE + k] * s.x;
    gLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * s.y;
}
for (int k = TD_RAD_HBASE + 1; k <= TD_RAD_HLOW; ++k)
{
    gLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * (td_sh_h2d1[cyCenter - k][lx].y + td_sh_h2d1[cyCenter + k][lx].y);
}

imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(gBase, gBase - gLow)), 0.0, 0.0));
)GLSL";

	// ---- PASS 1C (SOTA #10 — kBandMemo Shared Current-Frame Low-Band Zero-Duplicate Reuse) ----
	// Single fused 16x16 LDS compute pass taking curCleanY + precomputed curLowBandTex (G(kSigmaBase)):
	// - Computes exact G(kSigmaFine) via 22x22 LDS -> exact M = G_fine - L and H = src - G_fine.
	// - Computes D3 = L - G(kSigmaLow) via exact Gaussian semigroup G(sqrt(6.0^2 - 2.5^2)) at half-res (7.8 KB total LDS).
	// - Reference (TD_MEMO_COMPACT == 0): writes full-res RGBA32F bands_out in 1 dispatch (replaces 2 passes).
	// - RealTime  (TD_MEMO_COMPACT == 1): writes full-res RG32F bands_mh_out + half-res RG32F bands_ld3_out in 1 dispatch (replaces 3 passes).
	extern const char* const kPass1BandFromMemoHeader = R"GLSL(
shared float td_sh_m0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE];
shared float td_sh_m1[16 + 2 * TD_RAD_FINE][16];
#if TD_MEMO_FULL_D3
shared float td_sh_fd0[16 + 2 * TD_RAD_FDIFF][16 + 2 * TD_RAD_FDIFF];
shared float td_sh_fd1[16 + 2 * TD_RAD_FDIFF][16];
#else
shared float td_sh_mh0[10 + 2 * TD_RAD_HDIFF][10 + 2 * TD_RAD_HDIFF];
shared float td_sh_mh1[10 + 2 * TD_RAD_HDIFF][10];
shared float td_sh_ml[10][10];
#endif
)GLSL";

	extern const char* const kPass1BandFromMemo = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int hBaseX = wgX * 8;
int hBaseY = wgY * 8;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
ivec4 halfActive = ivec4(hax0, hay0, hax1, hay1);
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

// 1. Load 22x22 fine tile of curCleanY + full-res (OPUS-L1) or half-res tile of cur_low_band into LDS.
int fTileDim = 16 + 2 * TD_RAD_FINE;
int fTileN = fTileDim * fTileDim;
for (int idx = tid; idx < fTileN; idx += 256)
{
    int ty = idx / fTileDim;
    int tx = idx % fTileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float sv = td_in_code(texelFetch(src_tex, ivec2(sx, sy), 0).x);
    td_sh_m0[ty][tx] = td_is_bad(sv) ? 0.0 : sv;
}

#if TD_MEMO_FULL_D3
int fdTileDim = 16 + 2 * TD_RAD_FDIFF;
int fdTileN = fdTileDim * fdTileDim;
for (int idx = tid; idx < fdTileN; idx += 256)
{
    int ty = idx / fdTileDim;
    int tx = idx % fdTileDim;
    int gx = baseX - TD_RAD_FDIFF + tx;
    int gy = baseY - TD_RAD_FDIFF + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float lv = texelFetch(cur_low_band, ivec2(sx, sy), 0).x;
    td_sh_fd0[ty][tx] = td_is_bad(lv) ? 0.0 : lv;
}
#else
int hTileDim = 10 + 2 * TD_RAD_HDIFF;
int hTileN = hTileDim * hTileDim;
for (int idx = tid; idx < hTileN; idx += 256)
{
    int ty = idx / hTileDim;
    int tx = idx % hTileDim;
    int ghx = (hBaseX - 1) - TD_RAD_HDIFF + tx;
    int ghy = (hBaseY - 1) - TD_RAD_HDIFF + ty;
    int chx = validHalf ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int chy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    float lv = texelFetch(cur_low_band, ivec2(chx, chy), 0).x;
    td_sh_mh0[ty][tx] = td_is_bad(lv) ? 0.0 : lv;
}
#endif
memoryBarrierShared();
barrier();

// 2. Separable horizontal convolutions in LDS (G_fine on src_tex, G_diff on cur_low_band).
int fHN = fTileDim * 16;
for (int idx = tid; idx < fHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float acc = 0.0;
    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_m0[ty][c + k];
    td_sh_m1[ty][tx] = acc;
}
#if TD_MEMO_FULL_D3
int fdHN = fdTileDim * 16;
for (int idx = tid; idx < fdHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FDIFF;
    float acc = 0.0;
    for (int k = -TD_RAD_FDIFF; k <= TD_RAD_FDIFF; ++k)
        acc += TD_TAP_FDIFF[k + TD_RAD_FDIFF] * td_sh_fd0[ty][c + k];
    td_sh_fd1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();
#else
int hHN = hTileDim * 10;
for (int idx = tid; idx < hHN; idx += 256)
{
    int ty = idx / 10;
    int tx = idx % 10;
    int c = tx + TD_RAD_HDIFF;
    float acc = 0.0;
    for (int k = -TD_RAD_HDIFF; k <= TD_RAD_HDIFF; ++k)
        acc += TD_TAP_HDIFF[k + TD_RAD_HDIFF] * td_sh_mh0[ty][c + k];
    td_sh_mh1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

// 3. Vertical half-res G_diff -> 10x10 gLow tile in td_sh_ml.
if (tid < 100)
{
    int ty = tid / 10;
    int tx = tid % 10;
    int c = ty + TD_RAD_HDIFF;
    float gLow = 0.0;
    for (int k = -TD_RAD_HDIFF; k <= TD_RAD_HDIFF; ++k)
        gLow += TD_TAP_HDIFF[k + TD_RAD_HDIFF] * td_sh_mh1[c + k][tx];
    td_sh_ml[ty][tx] = gLow;
}
memoryBarrierShared();
barrier();
#endif

// 4. Write compact half-res (L, D3) when TD_MEMO_COMPACT == 1 (first 8x8 threads of each WG).
#if TD_MEMO_COMPACT
if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(hBaseX + lx, hBaseY + ly);
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
        }
        else
        {
            float lH = td_sh_mh0[ly + 1 + TD_RAD_HDIFF][lx + 1 + TD_RAD_HDIFF];
            float gLowH = td_sh_ml[ly + 1][lx + 1];
            imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(lH, lH - gLowH)), 0.0, 0.0));
        }
    }
}
#endif

int cyCenter = ly + TD_RAD_FINE;
float gFine = 0.0;
for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_m1[cyCenter + k][lx];
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < fHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float accTop = 0.0;
    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_m0[ty][c + k];
    td_sh_m1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = 0.0;
for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_m1[cyCenter + k][lx];
#else
float topSrc = td_sh_m0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
#if TD_MEMO_COMPACT
    imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
#else
    imageStore(bands_out, p, vec4(0.0));
#endif
    return;
}

#if TD_MEMO_FULL_D3
float bL = td_sh_fd0[ly + TD_RAD_FDIFF][lx + TD_RAD_FDIFF];
#elif TD_MEMO_IS_HALF
float rawL = td_sample_half_ld3_raw(cur_low_band, p, halfActive).x;
float bL = td_is_bad(rawL) ? 0.0 : rawL;
#else
float rawL = texelFetch(cur_low_band, p, 0).x;
float bL = td_is_bad(rawL) ? 0.0 : rawL;
#endif
float bM = gFine - bL;
float bH = topSrc - gFine;

#if TD_MEMO_COMPACT
imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(gFine, bH)), 0.0, 0.0));
#elif TD_MEMO_FULL_D3
int fdCenter = ly + TD_RAD_FDIFF;
float gLow = 0.0;
for (int k = -TD_RAD_FDIFF; k <= TD_RAD_FDIFF; ++k)
    gLow += TD_TAP_FDIFF[k + TD_RAD_FDIFF] * td_sh_fd1[fdCenter + k][lx];
imageStore(bands_out, p, vec4(bL, bM, bH, bL - gLow));
#else
vec2 hc = (vec2(p) - vec2(0.5)) / 2.0;
vec2 hLo = vec2(float(hax0), float(hay0));
vec2 hHi = vec2(float(max(hax0, hax1 - 1)), float(max(hay0, hay1 - 1)));
vec2 hCl = clamp(hc, hLo, hHi) - vec2(float(hBaseX - 1), float(hBaseY - 1));
vec2 locCl = clamp(hCl, vec2(0.0), vec2(9.0));
ivec2 i0 = ivec2(floor(locCl));
ivec2 i1 = min(ivec2(9), i0 + ivec2(1));
vec2 f = locCl - vec2(i0);
float g00 = td_sh_ml[i0.y][i0.x];
float g10 = td_sh_ml[i0.y][i1.x];
float g01 = td_sh_ml[i1.y][i0.x];
float g11 = td_sh_ml[i1.y][i1.x];
float gLow = (g00 + (g10 - g00) * f.x) * (1.0 - f.y) + (g01 + (g11 - g01) * f.x) * f.y;
imageStore(bands_out, p, vec4(bL, bM, bH, bL - gLow));
#endif
)GLSL";


	// ---- PASS 1-WARP-BANDS (Pillar-2 Speedup #3 / BLOCKER-1): TRUE Pre-Warp 3-Frame Band Ring Warp ----
	// Warps cached pre-split bands directly from bandRing_ (1 band split per unique decoded frame instead of 3-4!).
	// Uses 4x4 Catmull-Rom cubic resampling unless TD_BILINEAR_WARP == 1, preserves exact ref_flags bits (0=valid, 1=border, 2=bad, 9=nonFinite).
	extern const char* const kPass1WarpBands = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 wg = ivec2(gl_WorkGroupID.xy);
int baseX = wg.x * 16;
int baseY = wg.y * 16;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
#if TD_COMPACT_BANDS
        imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
        if ((p.x & 1) == 0 && (p.y & 1) == 0)
        {
            ivec2 hpE = p >> 1;
            if (hpE.x < TD_HALF_W && hpE.y < TD_HALF_H)
                imageStore(dst_bands_ld3, hpE, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
        }
#else
        imageStore(dst_bands_full, p, vec4(0.0));
#endif
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

uint prevPacked = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
#if TD_COMPACT_BANDS
    imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
#else
    imageStore(dst_bands_full, p, vec4(0.0));
#endif
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
}
else
{

int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
vec2 mm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
int cls = int(round(mm.x));
bool mRawValid = (mm.y >= 0.5);
bool mBad = mRawValid && (td_is_bad(mv.x) || td_is_bad(mv.y));
bool mValid = mRawValid && !mBad;

// Pass 4 (Workstream 4) + HIGH-A (BLOCKER-1c): GPU-resident per-ring-slot non-finite flag skips
// all 17 raw ref_clean taps on clean frames (~1-2 ms saved at 4K60) while keeping NaN/Inf frames 100% exact!
bool slotHasNonFinite = (u_ring_check_nonfinite > 0.5) &&
                        (texelFetch(ring_nonfinite, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), 0).x > 0.5);
bool selfBad = slotHasNonFinite && td_is_bad(texelFetch(ref_clean, p, 0).x);
float sx = float(p.x) + mv.x;
float sy = float(p.y) + mv.y;
bool useH = (u_use_homography > 0.5) && (cls == TD_CLS_CAMERA);
bool nonFiniteFlag = mBad || selfBad;
if (mValid && !useH)
{
    // Exact G(2.5) 17-tap radius = 8 px = cellPx / 2: check only the 3 neighbors adjacent to this pixel's quadrant.
    int localX = p.x - cx * TD_CELL_PX;
    int localY = p.y - cy * TD_CELL_PX;
    int sxDir = (localX * 2 < TD_CELL_PX) ? -1 : 1;
    int syDir = (localY * 2 < TD_CELL_PX) ? -1 : 1;
    float ringJump = 0.0;
    for (int nIdx = 0; nIdx < 3; ++nIdx)
    {
        int nx = cx + ((nIdx == 1) ? 0 : sxDir);
        int ny = cy + ((nIdx == 0) ? 0 : syDir);
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        bool qOk = (qm.y >= 0.5) && !td_is_bad(qv.x) && !td_is_bad(qv.y);
        ringJump = max(ringJump, qOk ? length(qv - mv) : length(mv));
    }
    if (ringJump > 2.5)
        mValid = false;
}
if (mValid && useH)
{
    float px = float(p.x), py = float(p.y);
    float hw = u_h6 * px + u_h7 * py + u_h8;
    bool hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                td_is_bad(hw) || abs(hw) <= TD_HOMOGRAPHY_W_FLOOR;
    if (!hBad)
    {
        vec2 camResWB = td_cam_subblock_res(mv, min(TD_CW - 1, p.x / TD_CELL_PX), min(TD_CH - 1, p.y / TD_CELL_PX), u_h0, u_h1, u_h2, u_h3, u_h4, u_h5, u_h6, u_h7, u_h8);
        sx = (u_h0 * px + u_h1 * py + u_h2) / hw + camResWB.x;
        sy = (u_h3 * px + u_h4 * py + u_h5) / hw + camResWB.y;
        if (td_is_bad(sx) || td_is_bad(sy)) { mValid = false; nonFiniteFlag = true; }
    }
    else
    {
        mValid = false;
        nonFiniteFlag = true;
    }
}
else if (mValid && u_enable_smooth_warp > 0.5)
{
    float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);
    float a00 = (1.0 - tx) * (1.0 - ty), a10 = tx * (1.0 - ty), a01 = (1.0 - tx) * ty, a11 = tx * ty;
    vec2 sSum = vec2(0.0);
    float wSum = 0.0;
    ivec2 cs[4] = ivec2[4](ivec2(x0, y0), ivec2(x1, y0), ivec2(x0, y1), ivec2(x1, y1));
    float ws[4] = float[4](a00, a10, a01, a11);
    for (int qi = 0; qi < 4; ++qi)
    {
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        if (qm.y >= 0.5 && !td_is_bad(qv.x) && !td_is_bad(qv.y))
        {
            sSum += ws[qi] * qv;
            wSum += ws[qi];
        }
    }
    if (wSum > TD_NUM_FLOOR)
    {
        vec2 smv = sSum / wSum;
        sx = float(p.x) + smv.x;
        sy = float(p.y) + smv.y;
    }
}

bool inBounds = mValid && (sx >= float(ax0)) && (sx <= float(ax1 - 1)) && (sy >= float(ay0)) && (sy <= float(ay1 - 1));
bool inCubicInterior = inBounds && (sx >= float(ax0 + 1)) && (sy >= float(ay0 + 1)) &&
                       (sx < float(ax1 - 2)) && (sy < float(ay1 - 2));
int pxFl = mBad ? 4 : 0;
#if TD_COMPACT_BANDS
vec2 outMH = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
if (inBounds)
{
    int bBit = inCubicInterior ? 0 : 2;
    bool anyBadTap = false;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    int ix0 = int(floor(sx)), iy0 = int(floor(sy));
    int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
    float fx = sx - float(ix0), fy = sy - float(iy0);
    vec2 v00 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy0), 0).xy);
    vec2 v10 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy0), 0).xy);
    vec2 v01 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy1), 0).xy);
    vec2 v11 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy1), 0).xy);
    anyBadTap = (slotHasNonFinite && (
                    td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v10.x) || td_is_bad(v10.y) ||
                td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v11.x) || td_is_bad(v11.y);
    outMH = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
#else
    if (inCubicInterior)
    {
        ivec2 i0 = ivec2(floor(vec2(sx, sy)));
        vec4 wx = td_cubic_weights(sx - float(i0.x));
        vec4 wy = td_cubic_weights(sy - float(i0.y));
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 tc = ivec2(i0.x - 1 + i, i0.y - 1 + j);
                vec2 tap = td_unpack_band_mh(texelFetch(src_bands_mh, tc, 0).xy);
                if (slotHasNonFinite && td_is_bad(texelFetch(ref_clean, tc, 0).x)) anyBadTap = true;
                if (td_is_bad(tap.x) || td_is_bad(tap.y)) anyBadTap = true;
                else row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        outMH = acc;
    }
    else
    {
        int ix0 = int(floor(sx)), iy0 = int(floor(sy));
        int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
        float fx = sx - float(ix0), fy = sy - float(iy0);
        vec2 v00 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy0), 0).xy);
        vec2 v10 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy0), 0).xy);
        vec2 v01 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy1), 0).xy);
        vec2 v11 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy1), 0).xy);
        anyBadTap = (slotHasNonFinite && (
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                    td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v10.x) || td_is_bad(v10.y) ||
                    td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v11.x) || td_is_bad(v11.y);
        outMH = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
    }
#endif
    if (!anyBadTap && !td_is_bad(outMH.x) && !td_is_bad(outMH.y))
    {
        pxFl = bBit | 1;
    }
    else
    {
        // Keep finite neighbor-interpolated outMH so Pass 2A refM2 = (gFine - L)^2 never spikes to (-L)^2 on NaN pixels!
        if (td_is_bad(outMH.x) || td_is_bad(outMH.y))
            outMH = vec2(0.0);
        pxFl = bBit | 4;
        nonFiniteFlag = true;
    }
}
imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(outMH), 0.0, 0.0));
#else
vec4 outFull = texelFetch(cur_bands_full, p, 0);
if (inBounds)
{
    int bBit = inCubicInterior ? 0 : 2;
    bool anyBadTap = false;
    if (inCubicInterior)
    {
        ivec2 i0 = ivec2(floor(vec2(sx, sy)));
        vec4 wx = td_cubic_weights(sx - float(i0.x));
        vec4 wy = td_cubic_weights(sy - float(i0.y));
        vec4 acc = vec4(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec4 row = vec4(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 tc = ivec2(i0.x - 1 + i, i0.y - 1 + j);
                vec4 tap = texelFetch(src_bands_full, tc, 0);
                if (slotHasNonFinite && td_is_bad(texelFetch(ref_clean, tc, 0).x)) anyBadTap = true;
                if (td_is_bad(tap.x) || td_is_bad(tap.y) || td_is_bad(tap.z) || td_is_bad(tap.w)) anyBadTap = true;
                else row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        outFull = acc;
    }
    else
    {
        int ix0 = int(floor(sx)), iy0 = int(floor(sy));
        int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
        float fx = sx - float(ix0), fy = sy - float(iy0);
        vec4 v00 = texelFetch(src_bands_full, ivec2(ix0, iy0), 0);
        vec4 v10 = texelFetch(src_bands_full, ivec2(ix1, iy0), 0);
        vec4 v01 = texelFetch(src_bands_full, ivec2(ix0, iy1), 0);
        vec4 v11 = texelFetch(src_bands_full, ivec2(ix1, iy1), 0);
        anyBadTap = (slotHasNonFinite && (
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                    td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v00.z) || td_is_bad(v00.w) ||
                    td_is_bad(v10.x) || td_is_bad(v10.y) || td_is_bad(v10.z) || td_is_bad(v10.w) ||
                    td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v01.z) || td_is_bad(v01.w) ||
                    td_is_bad(v11.x) || td_is_bad(v11.y) || td_is_bad(v11.z) || td_is_bad(v11.w);
        outFull = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
    }
    if (!anyBadTap && !td_is_bad(outFull.x) && !td_is_bad(outFull.y) && !td_is_bad(outFull.z) && !td_is_bad(outFull.w))
    {
        pxFl = bBit | 1;
    }
    else
    {
        if (td_is_bad(outFull.x) || td_is_bad(outFull.y) || td_is_bad(outFull.z) || td_is_bad(outFull.w))
            outFull = vec4(0.0);
        pxFl = bBit | 4;
        nonFiniteFlag = true;
    }
}
imageStore(dst_bands_full, p, outFull);
#endif
uint np = td_pack_ref_flags(prevPacked, refIdx, pxFl);
if (nonFiniteFlag)
    np |= 512u;
imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
}
)GLSL";

	static const char* const kPass1WarpBandsCompactHalfTail = R"GLSL(
#if TD_COMPACT_BANDS
if ((p.x & 1) == 0 && (p.y & 1) == 0)
{
    ivec2 hp = p >> 1;
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        int hax0 = int(round(u_hax0)), hay0 = int(round(u_hay0));
        int hax1 = int(round(u_hax1)), hay1 = int(round(u_hay1));
        if (hax1 <= hax0 || hay1 <= hay0 || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
        }
        else
        {
            float hpx = float(hp.x) * 2.0 + 0.5;
            float hpy = float(hp.y) * 2.0 + 0.5;
            int hcx = min(TD_CW - 1, int(hpx) / TD_CELL_PX);
            int hcy = min(TD_CH - 1, int(hpy) / TD_CELL_PX);
            vec2 hmv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + hcx, hcy), 0).xy;
            vec2 hmm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + hcx, hcy), 0).xy;
            int hcls = int(round(hmm.x));
            bool hmValid = (hmm.y >= 0.5) && !td_is_bad(hmv.x) && !td_is_bad(hmv.y);
            float hsx = hpx + hmv.x;
            float hsy = hpy + hmv.y;
            bool useHHalf = (u_use_homography > 0.5) && (hcls == TD_CLS_CAMERA);
            if (hmValid && !useHHalf)
            {
                int localX = int(hp.x * 2) - hcx * TD_CELL_PX;
                int localY = int(hp.y * 2) - hcy * TD_CELL_PX;
                int sxDir = (localX * 2 < TD_CELL_PX) ? -1 : 1;
                int syDir = (localY * 2 < TD_CELL_PX) ? -1 : 1;
                float ringJump = 0.0;
                for (int nIdx = 0; nIdx < 3; ++nIdx)
                {
                    int nx = hcx + ((nIdx == 1) ? 0 : sxDir);
                    int ny = hcy + ((nIdx == 0) ? 0 : syDir);
                    if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
                    vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
                    vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
                    bool qOk = (qm.y >= 0.5) && !td_is_bad(qv.x) && !td_is_bad(qv.y);
                    ringJump = max(ringJump, qOk ? length(qv - hmv) : length(hmv));
                }
                if (ringJump > 2.5)
                    hmValid = false;
            }
            if (hmValid && useHHalf)
            {
                float hw = u_h6 * hpx + u_h7 * hpy + u_h8;
                if (!td_is_bad(hw) && abs(hw) > TD_HOMOGRAPHY_W_FLOOR)
                {
                    vec2 camResWH = td_cam_subblock_res(hmv, hcx, hcy, u_h0, u_h1, u_h2, u_h3, u_h4, u_h5, u_h6, u_h7, u_h8);
                    hsx = (u_h0 * hpx + u_h1 * hpy + u_h2) / hw + camResWH.x;
                    hsy = (u_h3 * hpx + u_h4 * hpy + u_h5) / hw + camResWH.y;
                }
                else hmValid = false;
            }
            else if (hmValid && u_enable_smooth_warp > 0.5)
            {
                float hgx = (hpx + 0.5) / float(TD_CELL_PX) - 0.5;
                float hgy = (hpy + 0.5) / float(TD_CELL_PX) - 0.5;
                int x0 = clamp(int(floor(hgx)), 0, TD_CW - 1);
                int y0 = clamp(int(floor(hgy)), 0, TD_CH - 1);
                int x1 = min(TD_CW - 1, x0 + 1);
                int y1 = min(TD_CH - 1, y0 + 1);
                float tx = clamp(hgx - float(x0), 0.0, 1.0);
                float ty = clamp(hgy - float(y0), 0.0, 1.0);
                float a00 = (1.0 - tx) * (1.0 - ty), a10 = tx * (1.0 - ty), a01 = (1.0 - tx) * ty, a11 = tx * ty;
                vec2 sSum = vec2(0.0);
                float wSum = 0.0;
                ivec2 cs[4] = ivec2[4](ivec2(x0, y0), ivec2(x1, y0), ivec2(x0, y1), ivec2(x1, y1));
                float ws[4] = float[4](a00, a10, a01, a11);
                for (int qi = 0; qi < 4; ++qi)
                {
                    vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
                    vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
                    if (qm.y >= 0.5 && !td_is_bad(qv.x) && !td_is_bad(qv.y))
                    {
                        sSum += ws[qi] * qv;
                        wSum += ws[qi];
                    }
                }
                if (wSum > TD_NUM_FLOOR)
                {
                    vec2 smv = sSum / wSum;
                    hsx = hpx + smv.x;
                    hsy = hpy + smv.y;
                }
            }
            vec2 outLD3 = td_unpack_band_ld3(texelFetch(cur_bands_ld3, hp, 0).xy);
            bool hInBounds = hmValid && !td_is_bad(hsx) && !td_is_bad(hsy) &&
                             validRect && (hsx >= float(ax0)) && (hsx <= float(ax1 - 1)) &&
                             (hsy >= float(ay0)) && (hsy <= float(ay1 - 1));
            if (hInBounds)
            {
                vec2 hc = clamp((vec2(hsx, hsy) - vec2(0.5)) / 2.0, vec2(float(hax0), float(hay0)), vec2(float(hax1 - 1), float(hay1 - 1)));
                ivec2 i0 = ivec2(floor(hc));
                ivec2 i1 = min(ivec2(hax1 - 1, hay1 - 1), i0 + ivec2(1));
                vec2 f = hc - vec2(i0);
                vec2 v00 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i0.y), 0).xy);
                vec2 v10 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i0.y), 0).xy);
                vec2 v01 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i1.y), 0).xy);
                vec2 v11 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i1.y), 0).xy);
                vec2 interp = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
                if (!td_is_bad(interp.x) && !td_is_bad(interp.y))
                    outLD3 = interp;
            }
            imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(outLD3), 0.0, 0.0));
        }
    }
}
#endif
)GLSL";

	const std::string& CachedPass1WarpBandsBody()
	{
		static const std::string kBody = std::string(kPass1WarpBands) + kPass1WarpBandsCompactHalfTail;
		return kBody;
	}

	// Half-res (L, D3) companion warp for compact RealTime pre-warp band ring (quarter pixel count!).
	// BLOCKER-1(a) / BLOCKER-A: Mirrors u_enable_smooth_warp bilinear cell MV interpolation identically to kPass1WarpBands so M = gFine - L has zero boundary ghosts!
	extern const char* const kPass1WarpHalfLD3 = R"GLSL(
ivec2 hp = ivec2(gl_GlobalInvocationID.xy);
if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0)), hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1)), hay1 = int(round(u_hay1));
if (hax1 <= hax0 || hay1 <= hay0 || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}
float px = float(hp.x) * 2.0 + 0.5;
float py = float(hp.y) * 2.0 + 0.5;
int cx = min(TD_CW - 1, int(px) / TD_CELL_PX);
int cy = min(TD_CH - 1, int(py) / TD_CELL_PX);
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
vec2 mm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
int cls = int(round(mm.x));
bool mValid = (mm.y >= 0.5) && !td_is_bad(mv.x) && !td_is_bad(mv.y);
float sx = px + mv.x;
float sy = py + mv.y;
bool useHHalf = (u_use_homography > 0.5) && (cls == TD_CLS_CAMERA);
if (mValid && !useHHalf)
{
    // Exact G(2.5) 17-tap radius = 8 px = cellPx / 2: check only the 3 neighbors adjacent to this half-res sample's quadrant.
    int localX = int(hp.x * 2) - cx * TD_CELL_PX;
    int localY = int(hp.y * 2) - cy * TD_CELL_PX;
    int sxDir = (localX * 2 < TD_CELL_PX) ? -1 : 1;
    int syDir = (localY * 2 < TD_CELL_PX) ? -1 : 1;
    float ringJump = 0.0;
    for (int nIdx = 0; nIdx < 3; ++nIdx)
    {
        int nx = cx + ((nIdx == 1) ? 0 : sxDir);
        int ny = cy + ((nIdx == 0) ? 0 : syDir);
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        bool qOk = (qm.y >= 0.5) && !td_is_bad(qv.x) && !td_is_bad(qv.y);
        ringJump = max(ringJump, qOk ? length(qv - mv) : length(mv));
    }
    if (ringJump > 2.5)
        mValid = false;
}
if (mValid && useHHalf)
{
    float hw = u_h6 * px + u_h7 * py + u_h8;
    if (!td_is_bad(hw) && abs(hw) > TD_HOMOGRAPHY_W_FLOOR)
    {
        vec2 camResWH = td_cam_subblock_res(mv, min(TD_CW - 1, int(px) / TD_CELL_PX), min(TD_CH - 1, int(py) / TD_CELL_PX), u_h0, u_h1, u_h2, u_h3, u_h4, u_h5, u_h6, u_h7, u_h8);
        sx = (u_h0 * px + u_h1 * py + u_h2) / hw + camResWH.x;
        sy = (u_h3 * px + u_h4 * py + u_h5) / hw + camResWH.y;
    }
    else mValid = false;
}
else if (mValid && u_enable_smooth_warp > 0.5)
{
    float gx = (px + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (py + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);
    float a00 = (1.0 - tx) * (1.0 - ty), a10 = tx * (1.0 - ty), a01 = (1.0 - tx) * ty, a11 = tx * ty;
    vec2 sSum = vec2(0.0);
    float wSum = 0.0;
    ivec2 cs[4] = ivec2[4](ivec2(x0, y0), ivec2(x1, y0), ivec2(x0, y1), ivec2(x1, y1));
    float ws[4] = float[4](a00, a10, a01, a11);
    for (int qi = 0; qi < 4; ++qi)
    {
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        if (qm.y >= 0.5 && !td_is_bad(qv.x) && !td_is_bad(qv.y))
        {
            sSum += ws[qi] * qv;
            wSum += ws[qi];
        }
    }
    if (wSum > TD_NUM_FLOOR)
    {
        vec2 smv = sSum / wSum;
        sx = px + smv.x;
        sy = py + smv.y;
    }
}
vec2 outLD3 = td_unpack_band_ld3(texelFetch(cur_bands_ld3, hp, 0).xy);
bool inBounds = mValid && !td_is_bad(sx) && !td_is_bad(sy) &&
                (ax1 > ax0) && (ay1 > ay0) &&
                (sx >= float(ax0)) && (sx <= float(ax1 - 1)) &&
                (sy >= float(ay0)) && (sy <= float(ay1 - 1));
if (inBounds)
{
    vec2 hc = clamp((vec2(sx, sy) - vec2(0.5)) / 2.0, vec2(float(hax0), float(hay0)), vec2(float(hax1 - 1), float(hay1 - 1)));
    ivec2 i0 = ivec2(floor(hc));
    ivec2 i1 = min(ivec2(hax1 - 1, hay1 - 1), i0 + ivec2(1));
    vec2 f = hc - vec2(i0);
    vec2 v00 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i0.y), 0).xy);
    vec2 v10 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i0.y), 0).xy);
    vec2 v01 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i1.y), 0).xy);
    vec2 v11 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i1.y), 0).xy);
    vec2 interp = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
    if (!td_is_bad(interp.x) && !td_is_bad(interp.y))
        outLD3 = interp;
}
imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(outLD3), 0.0, 0.0));
)GLSL";


} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
