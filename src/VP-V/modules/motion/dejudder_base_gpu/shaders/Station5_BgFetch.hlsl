// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station5_BgFetch.hlsl — Stage B Pass B1 (and Stage A Wo prep with s=0, skipA=1):
//   - CSSoft3Half: 3x3 replicate-padded box mean of I_half.
//   - CSBgAgreeSamples & CSBgAgreeVote: optional 3/4-frame bg_frame_agreement.
//   - CSBgAssemble: 5-iter FP32 back(), clean 4->3->2 step-down via gAvailMask,
//     priority VAL then LAST (bg_covered_stays_bg), tile unseen flag for hole fill.
//   - CSBgHoleFill: tile-culled 6-ring (8,16,32,64,128,256) motion-aligned ~seen fill.
//   - CSBgFetchLuma & CSBgFetchChroma: whole-px + cubic chroma OR 2-copy B-spline part-px
//     (strictly 1 source frame per pixel/patch, zero multi-frame blending).

#include "Access.hlsli"
#include "FrameFetchContract.hlsli"

cbuffer BgFetchParams : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
    float gSEff;           // effective shift in [0, 0.5] (0.0 for Wo)
    float gScMax;          // max(A_c.sc, B_c.sc) for bg_frame_agreement
    uint gAvailMask;       // bit0=A, bit1=B, bit2=K, bit3=N (4->3->2 clean step-down)
    uint gSkipA;           // 1 for Station 6 Wo_Y0/C0 prep, 0 for Stage B O_bg/C_bg
    uint gUseAgree;        // bg_frame_agreement switch
    uint gUseCoveredBg;    // bg_covered_stays_bg switch
    uint gPartPixelLuma;   // 0 = whole-px L12 parity; 1 = 2-copy B-spline part-px
    uint gPrefilterMask;   // bitmask of slots [0..3] with valid prefilter textures
    uint gTilesX;          // ceil(gW4 / 16)
    uint gTilesY;          // ceil(gH4 / 16)
    uint gWriteP4;         // 1 when parity p4 dump UAV (u1) is bound during CSBgFetchLuma
    uint gPad1;
};

// Motion fields for active pair {A=k, B=k+1}.
Texture2D<float4> tBaBbA : register(t0);      // (ba_k.xy, bb_k.xy)
Texture2D<float4> tBaBbB : register(t1);      // (ba_k1.xy, bb_k1.xy)

// 4-slot candidate masks (fg_zone_un R8_UINT at half-res).
Texture2D<uint> tMask0 : register(t2);
Texture2D<uint> tMask1 : register(t3);
Texture2D<uint> tMask2 : register(t4);
Texture2D<uint> tMask3 : register(t5);

// 4-slot soft3(I_half) or I_half (R16G16B16A16_UNORM at half-res).
Texture2D<float4> tSoft0 : register(t6);
Texture2D<float4> tSoft1 : register(t7);
Texture2D<float4> tSoft2 : register(t8);
Texture2D<float4> tSoft3 : register(t9);

// Agreement bad mask (half-res R8_UINT: bits 0..3 = bad candidate).
Texture2D<uint> tAgreeBad : register(t10);

// Packed fr_idx & subpixel frac inputs for hole-fill / fetch passes.
Texture2D<uint> tFrIdxIn : register(t11);
Texture2D<float2> tFracIn : register(t12);
StructuredBuffer<uint> tTileUnseen : register(t13);

// Source 4-slot raw planes & prefilter planes (non-overlapping t14..t29 registers!).
Texture2D<float> tSrcY0 : register(t14);
Texture2D<float> tSrcY1 : register(t15);
Texture2D<float> tSrcY2 : register(t16);
Texture2D<float> tSrcY3 : register(t17);

Texture2D<float2> tPreY0 : register(t18);
Texture2D<float2> tPreY1 : register(t19);
Texture2D<float2> tPreY2 : register(t20);
Texture2D<float2> tPreY3 : register(t21);

Texture2D<float2> tSrcUV0 : register(t22);
Texture2D<float2> tSrcUV1 : register(t23);
Texture2D<float2> tSrcUV2 : register(t24);
Texture2D<float2> tSrcUV3 : register(t25);

Texture2D<float4> tPreUV0 : register(t26);
Texture2D<float4> tPreUV1 : register(t27);
Texture2D<float4> tPreUV2 : register(t28);
Texture2D<float4> tPreUV3 : register(t29);

SamplerState sLinearClamp : register(s0);

// UAVs (<= 8 per CS pass; distinct passes bind only their active subset).
// uSoftOut and uFracOut are internal intermediate UNORM buffers (not final 10-bit quantized output).
RWTexture2D<unorm float4> uSoftOut : register(u0);

RWTexture2D<float4> uCandSample0 : register(u0);
RWTexture2D<float4> uCandSample1 : register(u1);
RWTexture2D<float4> uCandSample2 : register(u2);
RWTexture2D<float4> uCandSample3 : register(u3);

RWTexture2D<uint> uAgreeBadOut : register(u0);

RWTexture2D<uint> uFrIdxOut : register(u0);
RWTexture2D<unorm float2> uFracOut : register(u1);
RWStructuredBuffer<uint> uTileUnseen : register(u2);

RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<float2> uP4Out : register(u1);
RWTexture2D<unorm float2> uOutUV : register(u0);

// -----------------------------------------------------------------------------
// 1. CSSoft3Half: 3x3 replicate-padded box mean of I_half (ops.py:soft3).
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSSoft3Half(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 maxH = int2(int(gW) - 1, int(gH) - 1);
    float3 acc = float3(0.0f, 0.0f, 0.0f);
    [unroll]
    for (int j = -1; j <= 1; ++j) {
        [unroll]
        for (int i = -1; i <= 1; ++i) {
            int2 q = clamp(int2(id.xy) + int2(i, j), int2(0, 0), maxH);
            acc += tSoft0.Load(int3(q, 0)).xyz;
        }
    }
    uSoftOut[id.xy] = float4(acc * (1.0f / 9.0f), 1.0f);
}

float4 EvalAgreeCand(
    uint slot,
    int frameDelta,
    Texture2D<uint> maskTex,
    Texture2D<float4> softTex,
    float2 ptHalf,
    int2 halfDim,
    int2 fullDim) {
    bool active = ((gAvailMask & (1u << slot)) != 0u) && !(gSkipA != 0u && slot == 0u);
    float4 res = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (active && !AnyNonFiniteF32(ptHalf)) {
        FramePlaceLocation loc = LocateFramePlaceAt(
            frameDelta, 0, true, ptHalf, maskTex, kFrameFetchThingBg, fullDim);
        bool ok = (loc.visibility == kFrameFetchVisible) && (loc.trust >= 1.0f);
        // Match station5_background.py:140: always bilinear-sample soft3(I_c) on finite ptHalf
        // (border-clamped), even when !ok, so finite occluded/border neighbors enter the 5x5
        // agreement mean. Non-finite sampled colors still zero out to preserve NaN safety (H3/D7d).
        float3 col = SampleBilinearFP32_Float4(softTex, ptHalf, halfDim).xyz * kUnormToCode10;
        if (!AnyNonFiniteF32(col.xy) && !IsNonFiniteF32(col.z)) {
            res = float4(col, ok ? 1.0f : 0.0f);
        }
    }
    return res;
}

// -----------------------------------------------------------------------------
// 2a. CSBgAgreeSamples (half-res W x H): evaluates even-4K-pixel back() coordinates
// and writes (Y, U, V in 10-bit codes, valid_for_agree) for all 4 candidates.
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSBgAgreeSamples(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    // Even 4K pixel (2*xh, 2*yh) matches station5_background.py lo() = [::2, ::2].
    int2 xy4 = int2(id.x * 2u, id.y * 2u);
    float2 xyh = PixelCenterHalfFrom4K(xy4);

    float2 p0 = BackLookbackBg5(tBaBbA, false, xyh, gSEff, halfDim);
    float qNaN = asfloat(0x7FC00000u);
    float2 p1 = float2(qNaN, qNaN);
    float2 p2 = float2(qNaN, qNaN);
    float2 p3 = float2(qNaN, qNaN);
    if (!AnyNonFiniteF32(p0)) {
        p1 = p0 + SampleBgMotion(tBaBbA, false, p0, halfDim);
        if ((gAvailMask & (1u << 2)) != 0u) {
            p2 = p0 + SampleBgMotion(tBaBbA, true, p0, halfDim);
        } else {
            p2 = p0;
        }
        if ((gAvailMask & (1u << 3)) != 0u) {
            if (!AnyNonFiniteF32(p1)) {
                p3 = p1 + SampleBgMotion(tBaBbB, false, p1, halfDim);
            }
        } else {
            p3 = p1;
        }
    }

    uCandSample0[id.xy] = EvalAgreeCand(0u,  0, tMask0, tSoft0, p0, halfDim, fullDim);
    uCandSample1[id.xy] = EvalAgreeCand(1u,  1, tMask1, tSoft1, p1, halfDim, fullDim);
    uCandSample2[id.xy] = EvalAgreeCand(2u, -1, tMask2, tSoft2, p2, halfDim, fullDim);
    uCandSample3[id.xy] = EvalAgreeCand(3u,  2, tMask3, tSoft3, p3, halfDim, fullDim);
}

// -----------------------------------------------------------------------------
// 2b. CSBgAgreeVote (half-res W x H): 5x5 zero-padded avg_pool2d agreement voting
// matching station5_background.py lines 96-107 (2 frames within 1.5*sc outvote odd 3rd).
// -----------------------------------------------------------------------------
float4 LoadAgreeSample(uint n, int2 p) {
    float4 v = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (n == 0u)      v = tSoft0.Load(int3(p, 0));
    else if (n == 1u) v = tSoft1.Load(int3(p, 0));
    else if (n == 2u) v = tSoft2.Load(int3(p, 0));
    else              v = tSoft3.Load(int3(p, 0));
    return v;
}

bool PairNear5x5(uint c1, uint c2, int2 center, int2 halfDim, float thr) {
    float sumD = 0.0f;
    [unroll]
    for (int j = -2; j <= 2; ++j) {
        int y = center.y + j;
        if (y < 0 || y >= halfDim.y) {
            continue;
        }
        [unroll]
        for (int i = -2; i <= 2; ++i) {
            int x = center.x + i;
            if (x < 0 || x >= halfDim.x) {
                continue;
            }
            float4 sa = LoadAgreeSample(c1, int2(x, y));
            float4 sb = LoadAgreeSample(c2, int2(x, y));
            // Match station5_background.py:148: zero-padded 5x5 avg_pool2d divided by fixed 25.0.
            // Finite neighbors with .w == 0 (occluded/border-clamped) still contribute their color
            // difference; only non-finite texels are skipped so poisoned NaNs never contaminate (H3/D7d).
            if (!AnyNonFiniteF32(sa.xy) && !IsNonFiniteF32(sa.z)
                && !AnyNonFiniteF32(sb.xy) && !IsNonFiniteF32(sb.z)) {
                sumD += dot(abs(sa.xyz - sb.xyz), kPhotoWT);
            }
        }
    }
    return (sumD * (1.0f / 25.0f)) < thr;
}

[numthreads(8, 8, 1)]
void CSBgAgreeVote(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 c = int2(id.xy);
    bool v0 = (LoadAgreeSample(0u, c).w > 0.5f);
    bool v1 = (LoadAgreeSample(1u, c).w > 0.5f);
    bool v2 = (LoadAgreeSample(2u, c).w > 0.5f);
    bool v3 = (LoadAgreeSample(3u, c).w > 0.5f);

    float thr = 1.5f * gScMax;
    bool n01 = (v0 && v1) ? PairNear5x5(0u, 1u, c, halfDim, thr) : false;
    bool n02 = (v0 && v2) ? PairNear5x5(0u, 2u, c, halfDim, thr) : false;
    bool n03 = (v0 && v3) ? PairNear5x5(0u, 3u, c, halfDim, thr) : false;
    bool n12 = (v1 && v2) ? PairNear5x5(1u, 2u, c, halfDim, thr) : false;
    bool n13 = (v1 && v3) ? PairNear5x5(1u, 3u, c, halfDim, thr) : false;
    bool n23 = (v2 && v3) ? PairNear5x5(2u, 3u, c, halfDim, thr) : false;

    uint badBits = 0u;
    if (v0 && ((v1 && v2 && n12 && !n01 && !n02)
            || (v1 && v3 && n13 && !n01 && !n03)
            || (v2 && v3 && n23 && !n02 && !n03))) {
        badBits |= 1u;
    }
    if (v1 && ((v0 && v2 && n02 && !n01 && !n12)
            || (v0 && v3 && n03 && !n01 && !n13)
            || (v2 && v3 && n23 && !n12 && !n13))) {
        badBits |= 2u;
    }
    if (v2 && ((v0 && v1 && n01 && !n02 && !n12)
            || (v0 && v3 && n03 && !n02 && !n23)
            || (v1 && v3 && n13 && !n12 && !n23))) {
        badBits |= 4u;
    }
    if (v3 && ((v0 && v1 && n01 && !n03 && !n13)
            || (v0 && v2 && n02 && !n03 && !n23)
            || (v1 && v2 && n12 && !n13 && !n23))) {
        badBits |= 8u;
    }
    uAgreeBadOut[id.xy] = badBits;
}

// -----------------------------------------------------------------------------
// 3. CSBgAssemble (4K W4 x H4): 5-iter back(), 4->3->2 validity, priority VAL then LAST.
// -----------------------------------------------------------------------------
groupshared uint sTileHasUnseen;

struct AssembleCandResult {
    bool okVal;
    bool okLast;
    uint flatQ;
    float2 fracQ;
};

AssembleCandResult EvalAssembleCand(
    uint slot,
    int frameDelta,
    Texture2D<uint> maskTex,
    float2 ptHalf,
    uint agreeBad,
    int2 fullDim) {
    AssembleCandResult r;
    r.okVal = false;
    r.okLast = false;
    r.flatQ = 0u;
    r.fracQ = float2(0.5f, 0.5f);

    bool active = ((gAvailMask & (1u << slot)) != 0u) && !(gSkipA != 0u && slot == 0u);
    if (active) {
        FramePlaceLocation loc = LocateFramePlaceAt(
            frameDelta, 0, true, ptHalf, maskTex, kFrameFetchThingBg, fullDim);
        bool isBad = ((agreeBad & (1u << slot)) != 0u);
        bool isVis = (loc.visibility == kFrameFetchVisible);

        r.okVal = isVis && (loc.trust >= 1.0f) && !isBad;
        r.okLast = (gUseCoveredBg != 0u) && isVis && (loc.trust > 0.0f) && (loc.trust < 1.0f);
        r.flatQ = uint(loc.wholeXY4.y) * gW4 + uint(loc.wholeXY4.x);
        r.fracQ = loc.frac4K;
    }
    return r;
}

[numthreads(16, 16, 1)]
void CSBgAssemble(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gidx : SV_GroupIndex) {
    if (gidx == 0u) {
        sTileHasUnseen = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x < gW4 && id.y < gH4) {
        int2 halfDim = int2(int(gW), int(gH));
        int2 fullDim = int2(int(gW4), int(gH4));
        float2 xyh = PixelCenterHalfFrom4K(int2(id.xy));

        float2 p0 = BackLookbackBg5(tBaBbA, false, xyh, gSEff, halfDim);
        float qNaN = asfloat(0x7FC00000u);
        float2 p1 = float2(qNaN, qNaN);
        float2 p2 = float2(qNaN, qNaN);
        float2 p3 = float2(qNaN, qNaN);
        if (!AnyNonFiniteF32(p0)) {
            p1 = p0 + SampleBgMotion(tBaBbA, false, p0, halfDim);
            if ((gAvailMask & (1u << 2)) != 0u) {
                p2 = p0 + SampleBgMotion(tBaBbA, true, p0, halfDim);
            } else {
                p2 = p0;
            }
            if ((gAvailMask & (1u << 3)) != 0u) {
                if (!AnyNonFiniteF32(p1)) {
                    p3 = p1 + SampleBgMotion(tBaBbB, false, p1, halfDim);
                }
            } else {
                p3 = p1;
            }
        }

        uint agreeBad = (gUseAgree != 0u) ? tAgreeBad.Load(int3(int2(id.xy / 2u), 0)) : 0u;
        AssembleCandResult c0 = EvalAssembleCand(0u,  0, tMask0, p0, agreeBad, fullDim);
        AssembleCandResult c1 = EvalAssembleCand(1u,  1, tMask1, p1, agreeBad, fullDim);
        AssembleCandResult c2 = EvalAssembleCand(2u, -1, tMask2, p2, agreeBad, fullDim);
        AssembleCandResult c3 = EvalAssembleCand(3u,  2, tMask3, p3, agreeBad, fullDim);

        uint chosenSlot = kFrSlotInvalid;
        uint chosenIdx = 0u;
        float2 chosenFrac = float2(0.5f, 0.5f);

        // Priority 1: unoccluded agreeing candidates (VAL: 0 -> 1 -> 2 -> 3).
        if (c0.okVal)      { chosenSlot = 0u; chosenIdx = c0.flatQ; chosenFrac = c0.fracQ; }
        else if (c1.okVal) { chosenSlot = 1u; chosenIdx = c1.flatQ; chosenFrac = c1.fracQ; }
        else if (c2.okVal) { chosenSlot = 2u; chosenIdx = c2.flatQ; chosenFrac = c2.fracQ; }
        else if (c3.okVal) { chosenSlot = 3u; chosenIdx = c3.flatQ; chosenFrac = c3.fracQ; }
        // Priority 2: covered-stays-bg fallback candidates (LAST: 0 -> 1 -> 2 -> 3).
        else if (c0.okLast) { chosenSlot = 0u; chosenIdx = c0.flatQ; chosenFrac = c0.fracQ; }
        else if (c1.okLast) { chosenSlot = 1u; chosenIdx = c1.flatQ; chosenFrac = c1.fracQ; }
        else if (c2.okLast) { chosenSlot = 2u; chosenIdx = c2.flatQ; chosenFrac = c2.fracQ; }
        else if (c3.okLast) { chosenSlot = 3u; chosenIdx = c3.flatQ; chosenFrac = c3.fracQ; }

        if (chosenSlot != kFrSlotInvalid) {
            uFrIdxOut[id.xy] = PackFrIdx(chosenIdx, chosenSlot, kFrFlagSeen);
            uFracOut[id.xy] = chosenFrac;
        } else {
            uFrIdxOut[id.xy] = PackFrIdx(0u, kFrSlotInvalid, kFrFlagIdxInvalid);
            uFracOut[id.xy] = float2(0.5f, 0.5f);
            InterlockedOr(sTileHasUnseen, 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (gidx == 0u && gid.x < gTilesX && gid.y < gTilesY) {
        uTileUnseen[gid.y * gTilesX + gid.x] = sTileHasUnseen;
    }
}

// -----------------------------------------------------------------------------
// 4. CSBgHoleFill (4K W4 x H4): tile-culled 6-ring ~seen hole fill matching
// station5_background.py lines 113-132.
// -----------------------------------------------------------------------------
[numthreads(16, 16, 1)]
void CSBgHoleFill(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    uint packed = tFrIdxIn.Load(int3(int2(id.xy), 0));
    float2 frac = tFracIn.Load(int3(int2(id.xy), 0)).xy;
    if (HasFlag(packed, kFrFlagSeen) || tTileUnseen[gid.y * gTilesX + gid.x] == 0u) {
        uFrIdxOut[id.xy] = packed;
        uFracOut[id.xy] = frac;
        return;
    }

    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    float2 xyh = PixelCenterHalfFrom4K(int2(id.xy));
    float2 w = SampleBgMotion(tBaBbA, false, xyh, halfDim);
    if (AnyNonFiniteF32(w)) {
        w = float2(0.0f, 0.0f);
    }
    float2 u = w / max(length(w), 1.0f);

    static const int kRings[6] = { 8, 16, 32, 64, 128, 256 };
    static const int2 kN8[8] = {
        int2(-1, -1), int2(0, -1), int2(1, -1),
        int2(-1,  0),              int2(1,  0),
        int2(-1,  1), int2(0,  1), int2(1,  1)
    };
    static const float kInvLenN8[8] = {
        0.70710678f, 1.0f, 0.70710678f,
        1.0f,              1.0f,
        0.70710678f, 1.0f, 0.70710678f
    };

    float bestCost = 1e9f;
    uint bestSlot = kFrSlotInvalid;
    uint bestIdx = 0u;
    float2 bestFrac = float2(0.5f, 0.5f);

    [unroll]
    for (int ri = 0; ri < 6; ++ri) {
        int r = kRings[ri];
        [unroll]
        for (int di = 0; di < 8; ++di) {
            int2 q = int2(id.xy) + kN8[di] * r;
            if (q.x < 0 || q.x >= fullDim.x || q.y < 0 || q.y >= fullDim.y) {
                continue;
            }
            uint cand = tFrIdxIn.Load(int3(q, 0));
            uint cSlot = UnpackSlot(cand);
            if (cSlot == kFrSlotInvalid) {
                continue;
            }
            float cost = float(r) * (2.0f - abs(u.x * float(kN8[di].x) + u.y * float(kN8[di].y)) * kInvLenN8[di]);
            if (!IsNonFiniteF32(cost) && cost < bestCost) {
                bestCost = cost;
                bestSlot = cSlot;
                bestIdx = UnpackFlatIdx(cand);
                bestFrac = tFracIn.Load(int3(q, 0)).xy;
            }
        }
    }

    if (bestSlot != kFrSlotInvalid) {
        // Keep kFrFlagSeen = 0 so Station 7 honestly tracks bg_unseen pixels!
        uFrIdxOut[id.xy] = PackFrIdx(bestIdx, bestSlot, 0u);
        uFracOut[id.xy] = bestFrac;
    } else {
        uFrIdxOut[id.xy] = packed;
        uFracOut[id.xy] = frac;
    }
}

// -----------------------------------------------------------------------------
// 5a. CSBgFetchLuma (4K W4 x H4): fetches 1 source frame per pixel (whole-px or B-spline).
// -----------------------------------------------------------------------------
float FetchSlotY(uint slot, int2 ixiy, float2 frac, int2 fullDim) {
    bool usePart = (gPartPixelLuma != 0u);
    bool hasPre = ((gPrefilterMask & (1u << slot)) != 0u);
    float2 p4 = float2(ixiy) + frac;
    float outVal = 0.0f;
    if (slot == 0u)      outVal = SampleFramePlaceLuma(tSrcY0, tPreY0, sLinearClamp, ixiy, p4, fullDim, usePart, hasPre);
    else if (slot == 1u) outVal = SampleFramePlaceLuma(tSrcY1, tPreY1, sLinearClamp, ixiy, p4, fullDim, usePart, hasPre);
    else if (slot == 2u) outVal = SampleFramePlaceLuma(tSrcY2, tPreY2, sLinearClamp, ixiy, p4, fullDim, usePart, hasPre);
    else                 outVal = SampleFramePlaceLuma(tSrcY3, tPreY3, sLinearClamp, ixiy, p4, fullDim, usePart, hasPre);
    return outVal;
}

[numthreads(8, 8, 1)]
void CSBgFetchLuma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    uint packed = tFrIdxIn.Load(int3(int2(id.xy), 0));
    uint slot = UnpackSlot(packed);
    if (slot > 3u) {
        uOutY[id.xy] = 0.0f;
        if (gWriteP4 != 0u) {
            uP4Out[id.xy] = float2(-1.0f, -1.0f);
        }
        return;
    }
    uint flatIdx = UnpackFlatIdx(packed);
    int2 ixiy = int2(int(flatIdx % gW4), int(flatIdx / gW4));
    float2 frac = tFracIn.Load(int3(int2(id.xy), 0)).xy;
    if (gWriteP4 != 0u) {
        uP4Out[id.xy] = float2(ixiy) + frac;
    }
    uOutY[id.xy] = EncodeUnormToUnorm16Exact(FetchSlotY(slot, ixiy, frac, int2(int(gW4), int(gH4))));
}

// -----------------------------------------------------------------------------
// 5b. CSBgFetchChroma (half-res W x H): fetches 1 source frame per chroma sample
// (exact cubic (-1,9,9,-1)/16 in whole-px mode or 2-copy B-spline in part-px mode).
// -----------------------------------------------------------------------------
float2 FetchSlotUV(uint slot, int2 halfXY, int2 dxdy4K, float2 p4Even, int2 halfDim) {
    bool usePart = (gPartPixelLuma != 0u);
    bool hasPre = ((gPrefilterMask & (1u << slot)) != 0u);
    float2 outVal = float2(0.0f, 0.0f);
    if (slot == 0u)      outVal = SampleFramePlaceChroma(tSrcUV0, tPreUV0, sLinearClamp, halfXY, dxdy4K, p4Even, halfDim, usePart, hasPre);
    else if (slot == 1u) outVal = SampleFramePlaceChroma(tSrcUV1, tPreUV1, sLinearClamp, halfXY, dxdy4K, p4Even, halfDim, usePart, hasPre);
    else if (slot == 2u) outVal = SampleFramePlaceChroma(tSrcUV2, tPreUV2, sLinearClamp, halfXY, dxdy4K, p4Even, halfDim, usePart, hasPre);
    else                 outVal = SampleFramePlaceChroma(tSrcUV3, tPreUV3, sLinearClamp, halfXY, dxdy4K, p4Even, halfDim, usePart, hasPre);
    return outVal;
}

[numthreads(8, 8, 1)]
void CSBgFetchChroma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 xy4 = int2(id.x * 2u, id.y * 2u);
    uint packed = tFrIdxIn.Load(int3(xy4, 0));
    uint slot = UnpackSlot(packed);
    if (slot > 3u) {
        uOutUV[id.xy] = float2(0.0f, 0.0f);
        return;
    }
    uint flatIdx = UnpackFlatIdx(packed);
    int2 ixiy = int2(int(flatIdx % gW4), int(flatIdx / gW4));
    int2 dxdy4K = ixiy - xy4;
    float2 frac = tFracIn.Load(int3(xy4, 0)).xy;
    float2 p4Even = float2(ixiy) + frac;
    uOutUV[id.xy] = EncodeUnormToUnorm16Exact(FetchSlotUV(slot, int2(id.xy), dxdy4K, p4Even, int2(int(gW), int(gH))));
}
