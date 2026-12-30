// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Access.hlsli — Mandatory Exchangeable Storage Access Layer (Claude 10:15 Memory Limit).
//
// ARCHITECTURAL INVARIANT:
//   NO compute pass in Stations 5, 6, or 7 may directly index the backing grid/format of
//   motion fields, prefiltered planes, or rim data! ALL reads go strictly through the
//   accessors below so storage layouts can be exchanged cleanly without modifying any
//   algorithmic pass (big reference form for first clips -> <= 300 MiB player form after Clip 1):
//     1. Motion:    Reference 1920x1080 RGBA32F -> swappable to 8-px cell grid (two things
//                   per cell, same-thing interp) + analytic camera + 16-bit fixed-point (<0.02 px).
//     2. Prefilter: Reference 4-slot 2-copy R16*SNORM -> swappable to luma-only {k,k+1} +
//                   plain cubic on chroma & {k-1,k+2} + optional on-the-fly lift.
//     3. Rim:       Reference full-res textures -> swappable to sparse outline-tile table + pool.

#ifndef DJBASE_GPU_ACCESS_HLSLI
#define DJBASE_GPU_ACCESS_HLSLI

#include "Coord.hlsli"

// Storage backend selectors (default = big reference form for first clips & exact parity).
#ifndef DJ_MOTION_STORAGE_REFERENCE
#define DJ_MOTION_STORAGE_REFERENCE 1
#endif

#ifndef DJ_PREFILTER_STORAGE_REFERENCE
#define DJ_PREFILTER_STORAGE_REFERENCE 1
#endif

#ifndef DJ_RIM_STORAGE_REFERENCE
#define DJ_RIM_STORAGE_REFERENCE 1
#endif

// =============================================================================
// 1. MOTION ACCESSORS (Bg, Thing, Camera) — Grid- and Format-Agnostic
// =============================================================================

float2 SampleBgMotion(Texture2D<float4> baBbTex, bool useBwd, float2 coordHalf, int2 halfDim) {
#if DJ_MOTION_STORAGE_REFERENCE
    return SampleBilinearFP32_Float2(baBbTex, coordHalf, halfDim, useBwd);
#else
    return SampleBilinearFP32_Float2(baBbTex, coordHalf, halfDim, useBwd);
#endif
}

float2 LoadBgMotionHalf(Texture2D<float4> baBbTex, bool useBwd, int2 halfXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    float4 v = baBbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#else
    float4 v = baBbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#endif
}

float2 SampleThingMotion(Texture2D<float4> maMbTex, bool useBwd, float2 coordHalf, int2 halfDim) {
#if DJ_MOTION_STORAGE_REFERENCE
    return SampleBilinearFP32_Float2(maMbTex, coordHalf, halfDim, useBwd);
#else
    return SampleBilinearFP32_Float2(maMbTex, coordHalf, halfDim, useBwd);
#endif
}

float2 LoadThingMotionHalf(Texture2D<float4> maMbTex, bool useBwd, int2 halfXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    float4 v = maMbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#else
    float4 v = maMbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#endif
}

float2 SampleCameraMotion(Texture2D<float4> waWbTex, bool useBwd, float2 coordHalf, int2 halfDim) {
#if DJ_MOTION_STORAGE_REFERENCE
    return SampleBilinearFP32_Float2(waWbTex, coordHalf, halfDim, useBwd);
#else
    // Future swap point: evaluate 8-DOF analytic camera model cam_at(c, coordHalf, H, W)
    // directly with zero per-pixel camera texture memory.
    return SampleBilinearFP32_Float2(waWbTex, coordHalf, halfDim, useBwd);
#endif
}

float2 LoadCameraMotionHalf(Texture2D<float4> waWbTex, bool useBwd, int2 halfXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    float4 v = waWbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#else
    float4 v = waWbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#endif
}

float2 LoadOwnerMotionHalf(Texture2D<float4> vaVbTex, bool useBwd, int2 halfXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    float4 v = vaVbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#else
    float4 v = vaVbTex.Load(int3(halfXY, 0));
    return useBwd ? v.zw : v.xy;
#endif
}

float2 LoadRepairedMotionHalf(Texture2D<float2> repVTex, int2 halfXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    return repVTex.Load(int3(halfXY, 0)).xy;
#else
    return repVTex.Load(int3(halfXY, 0)).xy;
#endif
}

float LoadMatcherCellTrust(Texture2D<float4> cellTex, int2 cellXY) {
#if DJ_MOTION_STORAGE_REFERENCE
    return cellTex.Load(int3(cellXY, 0)).w;
#else
    return cellTex.Load(int3(cellXY, 0)).w;
#endif
}

// 5-iteration fixed-point lookback routed strictly through SampleBgMotion / SampleThingMotion.
float2 BackLookbackBg5(Texture2D<float4> baBbTex, bool useBwd, float2 xyh, float t, int2 halfDim) {
    float2 p = xyh;
    bool ok = !AnyNonFiniteF32(p);
    [unroll]
    for (int iter = 0; iter < 5; ++iter) {
        if (ok) {
            float2 v = SampleBgMotion(baBbTex, useBwd, p, halfDim);
            if (AnyNonFiniteF32(v)) {
                ok = false;
            } else {
                p = p * 0.3f + 0.7f * (xyh - t * v);
            }
        }
    }
    if (!ok) {
        float qnan = asfloat(0x7FC00000u);
        return float2(qnan, qnan);
    }
    float2 vFinal = SampleBgMotion(baBbTex, useBwd, p, halfDim);
    if (AnyNonFiniteF32(vFinal)) {
        float qnan = asfloat(0x7FC00000u);
        return float2(qnan, qnan);
    }
    return xyh - t * vFinal;
}

float2 BackLookbackThing5(Texture2D<float4> maMbTex, bool useBwd, float2 xyh, float t, int2 halfDim) {
    float2 p = xyh;
    bool ok = !AnyNonFiniteF32(p);
    [unroll]
    for (int iter = 0; iter < 5; ++iter) {
        if (ok) {
            float2 v = SampleThingMotion(maMbTex, useBwd, p, halfDim);
            if (AnyNonFiniteF32(v)) {
                ok = false;
            } else {
                p = p * 0.3f + 0.7f * (xyh - t * v);
            }
        }
    }
    if (!ok) {
        float qnan = asfloat(0x7FC00000u);
        return float2(qnan, qnan);
    }
    float2 vFinal = SampleThingMotion(maMbTex, useBwd, p, halfDim);
    if (AnyNonFiniteF32(vFinal)) {
        float qnan = asfloat(0x7FC00000u);
        return float2(qnan, qnan);
    }
    return xyh - t * vFinal;
}

// =============================================================================
// 2. PREFILTER ACCESSORS (Luma Y & Chroma UV) — Slot/Copy/Format-Agnostic
// =============================================================================

// Fetch single-frame 4K luma (UNORM [0..1]):
//   - Whole-px mode (usePartPx == false): exact point load (0 ULP vs Step 1 L12).
//   - Part-px mode  (usePartPx == true):  2-copy B-spline prefiltered fetch when hasPrefilter,
//     falling back cleanly to whole-px/cubic without touching any caller pass.
float SamplePrefilterY(
    Texture2D<float> rawY,
    Texture2D<float2> preY,
    SamplerState linearClamp,
    int2 wholeXY,
    float2 p4Continuous,
    int2 fullDim,
    bool usePartPx,
    bool hasPrefilter) {
    float val = 0.0f;
#if DJ_PREFILTER_STORAGE_REFERENCE
    if (usePartPx && hasPrefilter) {
        val = SamplePartPixelBSplineYUnorm(rawY, preY, linearClamp, p4Continuous, fullDim);
    } else {
        val = rawY.Load(int3(clamp(wholeXY, int2(0, 0), fullDim - 1), 0));
    }
#else
    if (usePartPx && hasPrefilter) {
        val = SamplePartPixelBSplineYUnorm(rawY, preY, linearClamp, p4Continuous, fullDim);
    } else {
        val = rawY.Load(int3(clamp(wholeXY, int2(0, 0), fullDim - 1), 0));
    }
#endif
    return val;
}

// Fetch single-frame half-res chroma (UNORM [0..1]):
//   - Whole-px mode or !hasPrefilter: exact (-1, 9, 9, -1)/16 cubic (ops.py:cub()).
//   - Part-px mode with prefilter: 2-copy B-spline prefiltered fetch.
float2 SamplePrefilterUV(
    Texture2D<float2> rawUV,
    Texture2D<float4> preUV,
    SamplerState linearClamp,
    int2 dstHalfXY,
    int2 dxdy4K,
    float2 p4EvenContinuous,
    int2 halfDim,
    bool usePartPx,
    bool hasPrefilter) {
    float2 val = float2(0.0f, 0.0f);
#if DJ_PREFILTER_STORAGE_REFERENCE
    if (usePartPx && hasPrefilter) {
        val = SamplePartPixelBSplineUVUnorm(rawUV, preUV, linearClamp, p4EvenContinuous, halfDim);
    } else {
        val = saturate(SampleCubicChromaCode10(
            rawUV, dstHalfXY, dxdy4K, int2(0, 0), halfDim - 1) * kCode10ToUnorm);
    }
#else
    val = saturate(SampleCubicChromaCode10(
        rawUV, dstHalfXY, dxdy4K, int2(0, 0), halfDim - 1) * kCode10ToUnorm);
#endif
    return val;
}

// =============================================================================
// 3. RIM DATA ACCESSORS (Wo_Y0, Wo_C0, a_, Wo_seen, G, FgBounds) — Tile-Swappable
// =============================================================================

float LoadRimWoYCode10(Texture2D<float> woY0Tex, int2 xy4) {
#if DJ_RIM_STORAGE_REFERENCE
    return woY0Tex.Load(int3(xy4, 0)) * kUnormToCode10;
#else
    return woY0Tex.Load(int3(xy4, 0)) * kUnormToCode10;
#endif
}

float LoadRimWoYHalfMeanCode10(Texture2D<float> woY0Tex, int2 halfXY, int2 fullDim) {
    int2 c4 = halfXY * 2;
    int2 max4 = fullDim - int2(1, 1);
    float s00 = LoadRimWoYCode10(woY0Tex, clamp(c4, int2(0, 0), max4));
    float s10 = LoadRimWoYCode10(woY0Tex, clamp(c4 + int2(1, 0), int2(0, 0), max4));
    float s01 = LoadRimWoYCode10(woY0Tex, clamp(c4 + int2(0, 1), int2(0, 0), max4));
    float s11 = LoadRimWoYCode10(woY0Tex, clamp(c4 + int2(1, 1), int2(0, 0), max4));
    return (s00 + s10 + s01 + s11) / 4.0f;
}

float2 LoadRimWoCHalfCode10(Texture2D<float2> woC0Tex, int2 halfXY) {
#if DJ_RIM_STORAGE_REFERENCE
    return woC0Tex.Load(int3(halfXY, 0)).xy * kUnormToCode10;
#else
    return woC0Tex.Load(int3(halfXY, 0)).xy * kUnormToCode10;
#endif
}

float2 SampleRimWoCCode10(
    Texture2D<float2> woC0Tex,
    int2 dstHalfXY,
    int2 dxdy4K,
    int2 clampLo,
    int2 clampHi) {
#if DJ_RIM_STORAGE_REFERENCE
    return SampleCubicChromaCode10(woC0Tex, dstHalfXY, dxdy4K, clampLo, clampHi);
#else
    return SampleCubicChromaCode10(woC0Tex, dstHalfXY, dxdy4K, clampLo, clampHi);
#endif
}

float LoadRimAlpha(Texture2D<float> alphaATex, int2 xy4) {
#if DJ_RIM_STORAGE_REFERENCE
    return alphaATex.Load(int3(xy4, 0));
#else
    return alphaATex.Load(int3(xy4, 0));
#endif
}

float LoadRimAlpha2x2Mean(Texture2D<float> alphaATex, int2 halfXY, int2 fullDim) {
    int2 c4 = halfXY * 2;
    int2 max4 = fullDim - int2(1, 1);
    float s00 = LoadRimAlpha(alphaATex, clamp(c4, int2(0, 0), max4));
    float s10 = LoadRimAlpha(alphaATex, clamp(c4 + int2(1, 0), int2(0, 0), max4));
    float s01 = LoadRimAlpha(alphaATex, clamp(c4 + int2(0, 1), int2(0, 0), max4));
    float s11 = LoadRimAlpha(alphaATex, clamp(c4 + int2(1, 1), int2(0, 0), max4));
    return (s00 + s10 + s01 + s11) / 4.0f;
}

float LoadRimShownAlpha2x2Mean(Texture2D<float> shownAlphaTex, int2 xy4, int2 fullDim) {
#if DJ_RIM_STORAGE_REFERENCE
    int2 max4 = fullDim - int2(1, 1);
    float s00 = shownAlphaTex.Load(int3(min(xy4, max4), 0));
    float s10 = shownAlphaTex.Load(int3(min(xy4 + int2(1, 0), max4), 0));
    float s01 = shownAlphaTex.Load(int3(min(xy4 + int2(0, 1), max4), 0));
    float s11 = shownAlphaTex.Load(int3(min(xy4 + int2(1, 1), max4), 0));
    return (s00 + s10 + s01 + s11) / 4.0f;
#else
    int2 max4 = fullDim - int2(1, 1);
    float s00 = shownAlphaTex.Load(int3(min(xy4, max4), 0));
    float s10 = shownAlphaTex.Load(int3(min(xy4 + int2(1, 0), max4), 0));
    float s01 = shownAlphaTex.Load(int3(min(xy4 + int2(0, 1), max4), 0));
    float s11 = shownAlphaTex.Load(int3(min(xy4 + int2(1, 1), max4), 0));
    return (s00 + s10 + s01 + s11) / 4.0f;
#endif
}

bool LoadRimDeepInteriorHalf(Texture2D<float4> halfMasksTex, int2 halfXY) {
#if DJ_RIM_STORAGE_REFERENCE
    return (halfMasksTex.Load(int3(halfXY, 0)).x > 0.5f);
#else
    return (halfMasksTex.Load(int3(halfXY, 0)).x > 0.5f);
#endif
}

bool LoadRimSeen(Texture2D<uint> woFrIdxTex, int2 xy4) {
#if DJ_RIM_STORAGE_REFERENCE
    return HasFlag(woFrIdxTex.Load(int3(xy4, 0)), kFrFlagSeen);
#else
    return HasFlag(woFrIdxTex.Load(int3(xy4, 0)), kFrFlagSeen);
#endif
}

bool LoadRimSeen2x2All(Texture2D<uint> woFrIdxTex, int2 halfXY, int2 fullDim) {
    int2 c4 = halfXY * 2;
    int2 max4 = fullDim - int2(1, 1);
    return LoadRimSeen(woFrIdxTex, clamp(c4, int2(0, 0), max4))
        && LoadRimSeen(woFrIdxTex, clamp(c4 + int2(1, 0), int2(0, 0), max4))
        && LoadRimSeen(woFrIdxTex, clamp(c4 + int2(0, 1), int2(0, 0), max4))
        && LoadRimSeen(woFrIdxTex, clamp(c4 + int2(1, 1), int2(0, 0), max4));
}

float LoadRimG(Texture2D<float> gMapTex, int2 xy4) {
#if DJ_RIM_STORAGE_REFERENCE
    return gMapTex.Load(int3(xy4, 0));
#else
    return gMapTex.Load(int3(xy4, 0));
#endif
}

float4 LoadRimFgBounds4K(Texture2D<float4> fgBoundsTex, int2 xy4) {
#if DJ_RIM_STORAGE_REFERENCE
    return fgBoundsTex.Load(int3(xy4, 0));
#else
    return fgBoundsTex.Load(int3(xy4, 0));
#endif
}

float4 LoadRimFgBoundsHalf(Texture2D<float4> fgBoundsTex, int2 halfXY) {
#if DJ_RIM_STORAGE_REFERENCE
    return fgBoundsTex.Load(int3(halfXY, 0));
#else
    return fgBoundsTex.Load(int3(halfXY, 0));
#endif
}

#endif // DJBASE_GPU_ACCESS_HLSLI
