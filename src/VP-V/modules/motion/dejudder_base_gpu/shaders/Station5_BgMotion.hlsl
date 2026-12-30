// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station5_BgMotion.hlsl — Stage A Pass A2:
//   Exact GPU port of station5_background.py:_bg_motion_for_cut + ops.py:calm() + ops.py:blur() + ops.py:fill().
//   Also provides generic RGBA32F pull-push pyramid (CSPyramidDown / Base / Up) shared with Station 6 Tc fill.

#include "Access.hlsli"

cbuffer BgMotionParams : register(b0) {
    uint gW;
    uint gH;
    uint gDstW;
    uint gDstH;
    uint gSide;            // 0 = forward (a / xy), 1 = backward (b / zw)
    uint gBlurRadius;      // int(2.5 * sig): 10 for sig=4.0, 5 for sig=2.0
    float gSigma;          // 4.0 or 2.0
    float gApart;          // PLAIN_D0["apart"] = 2.0
    float gLeast;          // fill() least weight (0.02 for bg, 1e-3 for Tc)
    float gWeightEps;      // 1e-6 for blur(r, w + 1e-6)
    uint gBlurWeightOnly;  // 1 when blurring w itself with weight=1.0
    uint gHasRepaired;     // 1 when motion_source==repaired && !low_other_motion
};

Texture2D<float4> tWaWb : register(t0);       // (wa_x, wa_y, wb_x, wb_y)
Texture2D<float4> tVaVb : register(t1);       // (va_x, va_y, vb_x, vb_y)
Texture2D<uint> tFgZoneUn : register(t2);     // R8_UINT masks
Texture2D<float> tTMat : register(t3);        // R32F threshold T_f
Texture2D<float4> tWorkA : register(t4);      // general working input (v.xy, w, 0) or (a.xyz, n)
Texture2D<float4> tWorkB : register(t5);      // secondary working input (blurred n or coarse f)
Texture2D<float2> tRepV : register(t6);       // optional repaired field side A (or active side in init)
Texture2D<uint> tRepFlags : register(t7);     // optional R8_UINT rep_flags
Texture2D<float2> tRepVB : register(t8);      // optional repaired field side B (used in CSBgComposeFinal)

RWTexture2D<float4> uOut : register(u0);
RWTexture2D<float4> uOutFinal : register(u1);

// 1. Initialize residual r = v_ - w_ and weight w = bg * (|r| < T_f * 1.5).
[numthreads(8, 8, 1)]
void CSBgInitResidual(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 p2 = int2(id.xy);
    int3 p = int3(p2, 0);
    uint m = tFgZoneUn.Load(p);
    float tVal = tTMat.Load(p);

    bool useBwd = (gSide != 0u);
    float2 wVec = LoadCameraMotionHalf(tWaWb, useBwd, p2);
    float2 vVec = LoadOwnerMotionHalf(tVaVb, useBwd, p2);
    if (AnyNonFiniteF32(wVec) || AnyNonFiniteF32(vVec) || IsNonFiniteF32(tVal)) {
        uOut[id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    float2 r = vVec - wVec;
    float bg = ((m & kBitZone) == 0u) ? 1.0f : 0.0f;
    float ok = (length(r) < tVal * 1.5f) ? 1.0f : 0.0f;
    uOut[id.xy] = float4(r.x, r.y, bg * ok, 0.0f);
}

// 2a. Separable weighted blur — Horizontal pass (replicate border clamping).
// Input tWorkA: (vx, vy, w, 0). Output uOut: (sum k*v*w, sum k*w, orig_w).
[numthreads(8, 8, 1)]
void CSWeightedBlurH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int rad = int(gBlurRadius);
    float invTwoSig2 = 1.0f / max(2.0f * gSigma * gSigma, 1e-6f);
    float2 accV = float2(0.0f, 0.0f);
    float accW = 0.0f;
    float kSum = 0.0f;
    int maxX = int(gW) - 1;
    int y = int(id.y);

    for (int d = -rad; d <= rad; ++d) {
        float fd = float(d);
        float k = exp(-(fd * fd) * invTwoSig2);
        int sx = clamp(int(id.x) + d, 0, maxX);
        float4 s = tWorkA.Load(int3(sx, y, 0));
        if (gBlurWeightOnly != 0u) {
            if (IsNonFiniteF32(s.z)) {
                continue;
            }
            kSum += k;
            accV.x += k * s.z;
            accW += k;
        } else {
            if (IsNonFiniteF32(s.x) || IsNonFiniteF32(s.y) || IsNonFiniteF32(s.z)) {
                continue;
            }
            kSum += k;
            float wt = s.z + gWeightEps;
            accV += (k * wt) * s.xy;
            accW += k * wt;
        }
    }
    float invK = 1.0f / max(kSum, 1e-6f);
    float origW = tWorkA.Load(int3(int2(id.xy), 0)).z;
    if (IsNonFiniteF32(origW)) {
        origW = 0.0f;
    }
    uOut[id.xy] = float4(accV * invK, accW * invK, origW);
}

// 2b. Separable weighted blur — Vertical pass.
// Output uOut: (blurred_vx, blurred_vy, orig_w or smoothed_w, 0).
[numthreads(8, 8, 1)]
void CSWeightedBlurV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int rad = int(gBlurRadius);
    float invTwoSig2 = 1.0f / max(2.0f * gSigma * gSigma, 1e-6f);
    float2 accV = float2(0.0f, 0.0f);
    float accW = 0.0f;
    float kSum = 0.0f;
    int maxY = int(gH) - 1;
    int x = int(id.x);

    for (int d = -rad; d <= rad; ++d) {
        float fd = float(d);
        float k = exp(-(fd * fd) * invTwoSig2);
        int sy = clamp(int(id.y) + d, 0, maxY);
        float4 s = tWorkA.Load(int3(x, sy, 0));
        if (IsNonFiniteF32(s.x) || IsNonFiniteF32(s.y) || IsNonFiniteF32(s.z)) {
            continue;
        }
        kSum += k;
        accV += k * s.xy;
        accW += k * s.z;
    }
    float invK = 1.0f / max(kSum, 1e-6f);
    float denom = max(accW * invK, 1e-3f);
    float2 res = (accV * invK) / denom;
    if (AnyNonFiniteF32(res)) {
        res = float2(0.0f, 0.0f);
    }
    float origW = tWorkA.Load(int3(int2(id.xy), 0)).w;
    if (IsNonFiniteF32(origW)) {
        origW = 0.0f;
    }
    if (gBlurWeightOnly != 0u) {
        float wSmooth = (res.x > 0.05f) ? 1.0f : 0.0f;
        // Preserve already-blurred residual in tWorkB.xy and attach thresholded weight.
        float2 rCur = tWorkB.Load(int3(int2(id.xy), 0)).xy;
        if (AnyNonFiniteF32(rCur)) {
            rCur = float2(0.0f, 0.0f);
        }
        uOut[id.xy] = float4(rCur.x, rCur.y, wSmooth, 0.0f);
    } else {
        uOut[id.xy] = float4(res.x, res.y, origW, 0.0f);
    }
}

// 3. calm() outlier weight rejection: w = w * (|r - n| < apart).
// tWorkA = (r.x, r.y, w, 0), tWorkB = (n.x, n.y, _, _).
[numthreads(8, 8, 1)]
void CSCalmOutlierUpdate(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int3 p = int3(int2(id.xy), 0);
    float4 rw = tWorkA.Load(p);
    float2 n = tWorkB.Load(p).xy;
    if (IsNonFiniteF32(rw.x) || IsNonFiniteF32(rw.y) || IsNonFiniteF32(rw.z) || AnyNonFiniteF32(n)) {
        uOut[id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    float keep = (length(rw.xy - n) < gApart) ? 1.0f : 0.0f;
    uOut[id.xy] = float4(rw.x, rw.y, rw.z * keep, 0.0f);
}

// 4a. Pull-push pyramid level 0 init: stores (v.xyz * w, w).
// When gHasRepaired != 0, prepares (rep_v - w_) weighted by (on & thing==0 & ~un_scene & ~zone).
[numthreads(8, 8, 1)]
void CSPyramidInit(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int3 p = int3(int2(id.xy), 0);
    if (gHasRepaired != 0u) {
        float2 wVec = LoadCameraMotionHalf(tWaWb, gSide != 0u, int2(id.xy));
        float2 repV = LoadRepairedMotionHalf(tRepV, int2(id.xy));
        uint rf = tRepFlags.Load(p);
        uint m = tFgZoneUn.Load(p);
        uint onBit = (gSide == 0u) ? kBitRepOnA : kBitRepOnB;
        bool nonFin = AnyNonFiniteF32(wVec) || AnyNonFiniteF32(repV);
        bool valid = !nonFin && ((rf & onBit) != 0u) && ((rf & kBitRepThingIs0) != 0u)
            && ((rf & kBitRepUnScene) == 0u) && ((m & kBitZone) == 0u);
        float wt = valid ? 1.0f : 0.0f;
        float2 diff = valid ? (repV - wVec) : float2(0.0f, 0.0f);
        uOut[id.xy] = float4(diff.x, diff.y, 0.0f, wt);
    } else {
        float4 rw = tWorkA.Load(p);
        if (IsNonFiniteF32(rw.x) || IsNonFiniteF32(rw.y) || IsNonFiniteF32(rw.z)) {
            uOut[id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        } else {
            float wt = rw.z;
            uOut[id.xy] = float4(rw.x * wt, rw.y * wt, 0.0f, wt);
        }
    }
}

// 4b. Pull-push pyramid 2x2 sum downsample with zero padding on odd dimensions
// matching ops.py:fill(): avg_pool2d(pad(q, (0, w%2, 0, h%2)), 2) * 4.
[numthreads(8, 8, 1)]
void CSPyramidDown(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gDstW || id.y >= gDstH) {
        return;
    }
    int sx = int(id.x * 2u);
    int sy = int(id.y * 2u);
    int srcW = int(gW);
    int srcH = int(gH);
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (sx < srcW && sy < srcH) {
        float4 v = tWorkA.Load(int3(sx, sy, 0));
        if (!AnyNonFiniteF32(v.xy) && !IsNonFiniteF32(v.z) && !IsNonFiniteF32(v.w)) sum += v;
    }
    if (sx + 1 < srcW && sy < srcH) {
        float4 v = tWorkA.Load(int3(sx + 1, sy, 0));
        if (!AnyNonFiniteF32(v.xy) && !IsNonFiniteF32(v.z) && !IsNonFiniteF32(v.w)) sum += v;
    }
    if (sx < srcW && sy + 1 < srcH) {
        float4 v = tWorkA.Load(int3(sx, sy + 1, 0));
        if (!AnyNonFiniteF32(v.xy) && !IsNonFiniteF32(v.z) && !IsNonFiniteF32(v.w)) sum += v;
    }
    if (sx + 1 < srcW && sy + 1 < srcH) {
        float4 v = tWorkA.Load(int3(sx + 1, sy + 1, 0));
        if (!AnyNonFiniteF32(v.xy) && !IsNonFiniteF32(v.z) && !IsNonFiniteF32(v.w)) sum += v;
    }
    uOut[id.xy] = sum;
}

// 4c. Pull-push pyramid coarsest level base: f = a / max(n, 1e-3).
[numthreads(8, 8, 1)]
void CSPyramidBase(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    float4 an = tWorkA.Load(int3(int2(id.xy), 0));
    if (AnyNonFiniteF32(an.xy) || IsNonFiniteF32(an.z) || IsNonFiniteF32(an.w)) {
        uOut[id.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }
    float denom = max(an.w, 1e-3f);
    float3 baseVal = an.xyz / denom;
    if (AnyNonFiniteF32(baseVal.xy) || IsNonFiniteF32(baseVal.z)) {
        baseVal = float3(0.0f, 0.0f, 0.0f);
    }
    uOut[id.xy] = float4(baseVal, 1.0f);
}

// 4d. Pull-push pyramid upsample + combine:
// f_up = bilinear_align_corners_false(tWorkB [gW x gH] -> [gDstW x gDstH]),
// f = (a + f_up * least) / (n + least).
[numthreads(8, 8, 1)]
void CSPyramidUp(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gDstW || id.y >= gDstH) {
        return;
    }
    float2 dstCoord = (float2(id.xy) + 0.5f) * (float2(gW, gH) / float2(gDstW, gDstH));
    float4 coarseF = SampleBilinearFP32_Float4(tWorkB, dstCoord, int2(int(gW), int(gH)));
    if (AnyNonFiniteF32(coarseF.xy) || IsNonFiniteF32(coarseF.z)) {
        coarseF.xyz = float3(0.0f, 0.0f, 0.0f);
    }
    float4 an = tWorkA.Load(int3(int2(id.xy), 0));
    if (AnyNonFiniteF32(an.xy) || IsNonFiniteF32(an.z) || IsNonFiniteF32(an.w)) {
        an = float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    float3 combined = (an.xyz + coarseF.xyz * gLeast) / max(an.w + gLeast, 1e-6f);
    if (AnyNonFiniteF32(combined.xy) || IsNonFiniteF32(combined.z)) {
        combined = float3(0.0f, 0.0f, 0.0f);
    }
    uOut[id.xy] = float4(combined, 1.0f);
}

// 5. Finalize ba/bb composition into RGBA32F (ba.xy, bb.xy) in a single write-only pass.
// tWorkA = filled residual for side a, tWorkB = filled residual for side b.
// gHasRepaired bit0 = apply repaired side A (tRepV), bit1 = apply repaired side B (tRepVB).
[numthreads(8, 8, 1)]
void CSBgComposeFinal(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 p2 = int2(id.xy);
    int3 p = int3(p2, 0);
    float2 fillA = tWorkA.Load(p).xy;
    float2 fillB = tWorkB.Load(p).xy;
    if (AnyNonFiniteF32(fillA)) fillA = float2(0.0f, 0.0f);
    if (AnyNonFiniteF32(fillB)) fillB = float2(0.0f, 0.0f);
    float2 wa = LoadCameraMotionHalf(tWaWb, false, p2);
    float2 wb = LoadCameraMotionHalf(tWaWb, true, p2);
    if (AnyNonFiniteF32(wa)) wa = float2(0.0f, 0.0f);
    if (AnyNonFiniteF32(wb)) wb = float2(0.0f, 0.0f);
    float2 ba = wa + fillA;
    float2 bb = wb + fillB;

    if (gHasRepaired != 0u) {
        uint rf = tRepFlags.Load(p);
        uint m = tFgZoneUn.Load(p);
        bool baseOk = ((rf & kBitRepThingIs0) != 0u) && ((rf & kBitRepUnScene) == 0u) && ((m & kBitZone) == 0u);
        if (((gHasRepaired & 1u) != 0u) && baseOk && ((rf & kBitRepOnA) != 0u)) {
            float2 repVecA = LoadRepairedMotionHalf(tRepV, p2);
            if (!AnyNonFiniteF32(repVecA)) {
                ba = repVecA;
            }
        }
        if (((gHasRepaired & 2u) != 0u) && baseOk && ((rf & kBitRepOnB) != 0u)) {
            float2 repVecB = LoadRepairedMotionHalf(tRepVB, p2);
            if (!AnyNonFiniteF32(repVecB)) {
                bb = repVecB;
            }
        }
    }
    uOutFinal[id.xy] = float4(ba, bb);
}
