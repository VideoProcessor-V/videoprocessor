// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// test_adversarial_kernels.hlsl — Red-Team GPU test & negative-control compute kernels.
// Strictly test-only; never linked into production or VideoProcessor-Lib.
//
// Kernels:
//   1. CSNegControlProdCrossGridBias : reproduces soft.hlsl:60-63 PROD's `id.xy * k`
//      cross-grid point load (P=8, k=P/4=2) on the exact same cell motion grid, proving
//      Suite B catches the 4.0-px bias bug that Coord.hlsli eliminates.
//   2. CSTestCoordTruncationNegControl : compares CoordToIndexClamped (floor) vs naive
//      int2(coord) truncation toward zero on negative coordinates.
//   3. CSTestBSplineSampleY / CSTestBSplineSampleUV : exercises Coord.hlsli's exact
//      SamplePartPixelBSplineYUnorm / SamplePartPixelBSplineUVUnorm at arbitrary shifts.
//   4. CSTestBSplineLatticeDirect / CSTestBSplineLatticeDirectUV : evaluates
//      0.5 + 10.0 * cubic_bspline(pre) directly at integer lattice sites WITHOUT the
//      f < 1e-3 raw bypass for W (gMode==0) and lifted T (gMode==3) on both Y and UV.
//   5. CSNegControlPrefilterHalfScaleV & CSTestBSplineLatticeBadScale : reproduces
//      g.hlsl's +/-2.0 (0.5x) SNORM storage scale on the exact same checkerboard to prove
//      Suite C catches heavy (>100 10-bit code) clipping error.
//   6. CSTestFetchFramePlace : invokes production FrameFetchContract.hlsli::FetchFramePlace(...)
//      24-argument contract directly across arbitrary frameIdx, thingId (bg vs labeled/unlabeled fg),
//      moment, pictureSet (Source vs Finished), scale, frameAvailable, usePartPixel, and hasPrefilter
//      into write-only FP32/UINT32 readback UAVs (Suite G).

#include "../shaders/Coord.hlsli"
#include "../shaders/FrameFetchContract.hlsli"

cbuffer TestKernelParams : register(b0) {
    uint gW;
    uint gH;
    uint gSrcW;
    uint gSrcH;
    float gShiftX;
    float gShiftY;
    uint gMode;
    uint gPad0;
};

cbuffer TestFetchFramePlaceParams : register(b1) {
    uint gFetchSrcW4;
    uint gFetchSrcH4;
    uint gFetchSrcW;
    uint gFetchSrcH;
    uint gFetchPicW4;
    uint gFetchPicH4;
    uint gFetchPicW;
    uint gFetchPicH;
    int gFetchFrameIdx;
    int gFetchAnchorIdx;
    uint gFetchFrameAvail;
    uint gFetchThingId;
    float gFetchMoment;
    uint gFetchUsePartPixel;
    uint gFetchHasPrefilter;
    uint gFetchHasThingLabels;
    uint gFetchPictureSet;
    float gFetchScale;
    uint gFetchPad0;
    uint gFetchPad1;
};

Texture2D<float4> tCellIn : register(t0);
Texture2D<float> tRawYIn : register(t1);
Texture2D<float2> tPreYIn : register(t2);
Texture2D<float2> tRawUVIn : register(t3);
Texture2D<float4> tPreUVIn : register(t4);
Texture2D<float2> tScratchYIn : register(t5);
Texture2D<float4> tAnchorMotionIn : register(t6);
Texture2D<float4> tNextMotionIn : register(t7);
Texture2D<uint> tTargetMaskIn : register(t8);
Texture2D<uint> tTargetThingLabelIn : register(t9);

SamplerState sLinearClamp : register(s0);

RWTexture2D<float4> uOutF4 : register(u0);
RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<unorm float2> uOutUV : register(u0);
RWTexture2D<snorm float2> uOutPreBad : register(u0);
RWTexture2D<int2> uOutI2 : register(u0);
RWTexture2D<float4> uFetchChromaFrac : register(u1);
RWTexture2D<uint4> uFetchMeta : register(u2);
RWTexture2D<uint> uFetchPicSet : register(u3);

// 1. Negative Control for Design C Section 7 (soft.hlsl:60-63 PROD bug):
// Cell grid sits at stride 4 half-px (= 8 full-res px, cell center (xc + 0.5) * 4 half-px).
// Naive PROD block (P=8 half-px blocks, k = P/4 = 2) has block center c0 = (bx + 0.5) * 8
// = (2*bx + 1) * 4 half-px, but point-loads T0[bx * 2] sitting at (2*bx + 0.5) * 4 = c0 - 2
// half-px = c0 - 4 full-res px! Writing that block's sampled value across its 8x8 half-px
// (= 16x16 full-res) footprint reproduces the exact +4.0 full-res px shifted step edge.
[numthreads(8, 8, 1)]
void CSNegControlProdCrossGridBias(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    // Map half-res pixel to its P=8 half-px PROD block index `blk = floor(halfXY / 8)`,
    // then reproduce soft.hlsl:60's buggy point load `tCellIn[blk * k]` with k = P / 4 = 2.
    int2 blk = int2(id.xy / 8u);
    int2 badCell = clamp(blk * 2, int2(0, 0), int2(int(gSrcW) - 1, int(gSrcH) - 1));
    uOutF4[id.xy] = tCellIn.Load(int3(badCell, 0));
}

// 2. Negative Control for Design C Section 7 sibling trap: int2(coord) vs floor(coord).
// gMode == 0 -> CoordToIndexClamped (floor); gMode == 1 -> broken int2(coord) truncation.
[numthreads(8, 1, 1)]
void CSTestCoordTruncationNegControl(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= 1u) {
        return;
    }
    // Probe coordinates spanning [-2.75 .. +2.75] around origin with 0.25 spacing.
    float c = (float(id.x) - 11.0f) * 0.25f;
    float2 coord = float2(c, c);
    int2 dim = int2(int(gSrcW), int(gSrcH));
    int2 res = int2(0, 0);
    if (gMode == 0u) {
        // Return unclamped floor(coord) in .x and CoordToIndexClamped in .y.
        res.x = int(floor(coord.x));
        res.y = CoordToIndexClamped(coord, dim).x;
    } else {
        // Broken truncation toward zero (soft.hlsl:60 int2(q/4) trap).
        res.x = int(coord.x);
        res.y = clamp(int(coord.x), 0, dim.x - 1);
    }
    uOutI2[id.xy] = res;
}

// 3a. Direct SamplePartPixelBSplineYUnorm harness at shift (gShiftX, gShiftY) in full-res px.
[numthreads(8, 8, 1)]
void CSTestBSplineSampleY(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    float2 p4 = PixelCenter4K(int2(id.xy)) - float2(gShiftX, gShiftY);
    uOutY[id.xy] = SamplePartPixelBSplineYUnorm(
        tRawYIn, tPreYIn, sLinearClamp, p4, int2(int(gSrcW), int(gSrcH)));
}

// 3b. Direct SamplePartPixelBSplineUVUnorm harness at shift (gShiftX, gShiftY) in full-res px.
[numthreads(8, 8, 1)]
void CSTestBSplineSampleUV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    float2 p4Even = PixelCenter4K(int2(id.xy * 2u)) - float2(gShiftX, gShiftY);
    uOutUV[id.xy] = SamplePartPixelBSplineUVUnorm(
        tRawUVIn, tPreUVIn, sLinearClamp, p4Even, int2(int(gSrcW), int(gSrcH)));
}

// 4a. Direct cubic B-spline lattice reconstruction WITHOUT the f < 1e-3 raw bypass:
//     Evaluates 2D separable (1/6, 2/3, 1/6) on preY.x (W: gMode==0,1,2) or preY.y (lifted T: gMode==3)
//     and decodes via production law (gMode==0,3: 0.5 + 10.0 * s) or negative-control g.hlsl
//     +/-2.0 law (gMode == 1: 2.0 * s; gMode == 2: 0.5 + 2.0 * s).
[numthreads(8, 8, 1)]
void CSTestBSplineLatticeDirect(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 maxP = int2(int(gSrcW) - 1, int(gSrcH) - 1);
    int2 baseP = int2(id.xy) - int2(int(round(gShiftX)), int(round(gShiftY)));
    static const float kW[3] = { 1.0f / 6.0f, 2.0f / 3.0f, 1.0f / 6.0f };
    bool useLiftT = (gMode == 3u);

    float acc = 0.0f;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        int sy = clamp(baseP.y + dy, 0, maxP.y);
        float row = 0.0f;
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int sx = clamp(baseP.x + dx, 0, maxP.x);
            float2 pre = tPreYIn.Load(int3(sx, sy, 0)).xy;
            row += (useLiftT ? pre.y : pre.x) * kW[dx + 1];
        }
        acc += row * kW[dy + 1];
    }

    float decoded = 0.0f;
    if (gMode == 0u || gMode == 3u) {
        decoded = kPrefilterOffset + kPrefilterScale * acc;
    } else if (gMode == 1u) {
        decoded = 2.0f * acc;
    } else {
        decoded = kPrefilterOffset + 2.0f * acc;
    }
    uOutY[id.xy] = saturate(decoded);
}

// 4b. Direct unbypassed cubic B-spline lattice reconstruction for R16G16B16A16_SNORM preUV
//     (gMode == 0: .xy W channel; gMode == 3: .zw lifted T channel).
[numthreads(8, 8, 1)]
void CSTestBSplineLatticeDirectUV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 maxP = int2(int(gSrcW) - 1, int(gSrcH) - 1);
    int2 baseP = int2(id.xy) - int2(int(round(gShiftX)), int(round(gShiftY)));
    static const float kW[3] = { 1.0f / 6.0f, 2.0f / 3.0f, 1.0f / 6.0f };
    bool useLiftT = (gMode == 3u);

    float2 acc = float2(0.0f, 0.0f);
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        int sy = clamp(baseP.y + dy, 0, maxP.y);
        float2 row = float2(0.0f, 0.0f);
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int sx = clamp(baseP.x + dx, 0, maxP.x);
            float4 pre = tPreUVIn.Load(int3(sx, sy, 0));
            row += (useLiftT ? pre.zw : pre.xy) * kW[dx + 1];
        }
        acc += row * kW[dy + 1];
    }

    uOutUV[id.xy] = saturate(kPrefilterOffset + kPrefilterScale * acc);
}

// 5. Negative Control for Station 6 prefilter scale: exact same 17-tap V pass as
//    Station6_Prefilter.hlsl, but stores with g.hlsl's +/-2.0 (0.5x) SNORM scale
//    (gMode == 1: acc * 0.5; gMode == 2: (acc - 0.5) * 0.5) instead of (acc - 0.5) / 10.0.
static const float kNegBSplineW[17] = {
     0.000000000f, -0.000171775f,  0.000641072f, -0.002392514f,
     0.008928982f, -0.033323416f,  0.124364681f, -0.464135309f,
     1.732176555f,
    -0.464135309f,  0.124364681f, -0.033323416f,  0.008928982f,
    -0.002392514f,  0.000641072f, -0.000171775f,  0.000000000f
};

static const float kNegBSplineT[17] = {
     0.000017177f, -0.000270237f,  0.001025715f, -0.003828022f,
     0.014286372f, -0.053317465f,  0.198983490f, -0.742616495f,
     2.171438928f,
    -0.742616495f,  0.198983490f, -0.053317465f,  0.014286372f,
    -0.003828022f,  0.001025715f, -0.000270237f,  0.000017177f
};

[numthreads(8, 8, 1)]
void CSNegControlPrefilterHalfScaleV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int maxY = int(gH) - 1;
    int x = int(id.x);
    float2 acc = float2(0.0f, 0.0f);
    [unroll]
    for (int k = 0; k < 17; ++k) {
        int sy = clamp(int(id.y) + (k - 8), 0, maxY);
        float2 v = tScratchYIn.Load(int3(x, sy, 0)).xy;
        acc.x += v.x * kNegBSplineW[k];
        acc.y += v.y * kNegBSplineT[k];
    }
    if (gMode == 1u) {
        uOutPreBad[id.xy] = clamp(acc * 0.5f, -1.0f, 1.0f);
    } else {
        uOutPreBad[id.xy] = clamp((acc - kPrefilterOffset) * 0.5f, -1.0f, 1.0f);
    }
}

// 6. Direct production FetchFramePlace(...) 24-arg contract harness (Added 11:40 + Entry #26, Suite G2).
//    Strictly write-only typed UAV outputs (zero D3D11.0 UAV loads):
//      u0 (uOutF4)           : (position4K.x, position4K.y, lumaUnorm, trust)
//      u1 (uFetchChromaFrac) : (chromaUnorm.x, chromaUnorm.y, frac4K.x, frac4K.y)
//      u2 (uFetchMeta)       : (visibility, uint(wholeXY4.x), uint(wholeXY4.y), asuint(winSlot))
//      u3 (uFetchPicSet)     : (s.pictureSet)
[numthreads(8, 8, 1)]
void CSTestFetchFramePlace(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gFetchPicW4 || id.y >= gFetchPicH4) {
        return;
    }
    FramePlaceSample s = FetchFramePlace(
        gFetchFrameIdx,
        gFetchAnchorIdx,
        gFetchFrameAvail != 0u,
        int2(id.xy),
        gFetchThingId,
        gFetchMoment,
        gFetchPictureSet,
        gFetchScale,
        tAnchorMotionIn,
        tNextMotionIn,
        tTargetMaskIn,
        tTargetThingLabelIn,
        gFetchHasThingLabels != 0u,
        tRawYIn,
        tPreYIn,
        tRawUVIn,
        tPreUVIn,
        sLinearClamp,
        int2(int(gFetchSrcW4), int(gFetchSrcH4)),
        int2(int(gFetchSrcW), int(gFetchSrcH)),
        int2(int(gFetchPicW4), int(gFetchPicH4)),
        int2(int(gFetchPicW), int(gFetchPicH)),
        gFetchUsePartPixel != 0u,
        gFetchHasPrefilter != 0u);
    int winSlot = FrameFetchWindowSlot(gFetchFrameIdx, gFetchAnchorIdx);
    uOutF4[id.xy] = float4(s.position4K.x, s.position4K.y, s.lumaUnorm, s.trust);
    uFetchChromaFrac[id.xy] = float4(s.chromaUnorm.x, s.chromaUnorm.y, s.frac4K.x, s.frac4K.y);
    uFetchMeta[id.xy] = uint4(s.visibility, uint(s.wholeXY4.x), uint(s.wholeXY4.y), asuint(winSlot));
    uFetchPicSet[id.xy] = s.pictureSet;
}
