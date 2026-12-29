// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FrameFetchContract.hlsli — Added 11:40 shared single-frame fetch unit (interface only).
//
// ONE contract shared by Station 5 (Background) and future Temporal Detail borrowing:
//   Inputs:  target frame number `frameIdx` (any int, not restricted to 4 slots),
//            `place4K`, `thingId` (0 = background, >0 = foreground/thing), `moment`.
//   Outputs: `FramePlaceSample` -> continuous `position4K`, part-pixel capable
//            `lumaUnorm` + `chromaUnorm`, tri-state `visibility` (Visible / Hidden /
//            Outside), and scalar `trust` in [0.0, 1.0].
//
// Invariants:
//   - Multi-frame agreement and choice of winning frame stay STRICTLY OUTSIDE this unit.
//   - ALL motion and prefilter reads route strictly through Access.hlsli (Added 10:15).
//   - Zero extra textures, zero extra frames, 0.0 ULP change to Station 5 pictures.

#ifndef DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI
#define DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI

#include "Access.hlsli"

static const uint kFrameFetchVisible = 0u;
static const uint kFrameFetchHidden  = 1u;
static const uint kFrameFetchOutside = 2u;
static const uint kFrameFetchThingBg = 0u;

struct FramePlaceLocation {
    float2 position4K;   // Continuous 4K source position in target frame
    int2 wholeXY4;       // Clamped integer floor(position4K)
    float2 frac4K;       // Sub-pixel fraction position4K - wholeXY4 in [0, 1]
    uint visibility;     // kFrameFetchVisible | kFrameFetchHidden | kFrameFetchOutside
    float trust;         // 0.0 (outside/hidden), 0.5 (visible but un/unk), 1.0 (clean visible)
};

struct FramePlaceSample {
    float2 position4K;   // Continuous 4K source position in target frame
    float lumaUnorm;     // Sampled luma Y in [0, 1] UNORM
    float2 chromaUnorm;  // Sampled chroma UV in [0, 1] UNORM
    uint visibility;     // kFrameFetchVisible | kFrameFetchHidden | kFrameFetchOutside
    float trust;         // 0.0 (outside/hidden), 0.5 (visible but un/unk), 1.0 (clean visible)
    int2 wholeXY4;       // Clamped integer floor(position4K)
    float2 frac4K;       // Sub-pixel fraction in [0, 1]
};

// Maps any requested frame number onto the current 4-frame window {k, k+1, k-1, k+2},
// or returns -1 if `frameIdx` lies outside the active window.
int FrameFetchWindowSlot(int frameIdx, int anchorFrameIdx) {
    int delta = frameIdx - anchorFrameIdx;
    if (delta == 0)  return 0;
    if (delta == 1)  return 1;
    if (delta == -1) return 2;
    if (delta == 2)  return 3;
    return -1;
}

// Classifies visibility (Visible / Hidden / Outside) and scalar trust [0, 1] at a projected
// half-res source coordinate `ptHalf` in target frame `frameIdx` for `thingId`.
FramePlaceLocation LocateFramePlaceAt(
    int frameIdx,
    int anchorFrameIdx,
    bool frameAvailable,
    float2 ptHalf,
    Texture2D<uint> targetMaskTex,
    uint thingId,
    int2 fullDim) {
    FramePlaceLocation loc;
    float2 p4 = 2.0f * ptHalf;
    int2 ixy = int2(floor(p4));
    int2 cl4 = clamp(ixy, int2(0, 0), fullDim - int2(1, 1));
    loc.position4K = p4;
    loc.wholeXY4 = cl4;
    loc.frac4K = saturate(p4 - float2(cl4));
    loc.visibility = kFrameFetchOutside;
    loc.trust = 0.0f;

    if (!frameAvailable) {
        return loc;
    }

    bool ins = (ixy.x >= 0 && ixy.x < fullDim.x && ixy.y >= 0 && ixy.y < fullDim.y);
    if (!ins) {
        loc.visibility = kFrameFetchOutside;
        loc.trust = 0.0f;
        return loc;
    }

    uint m = targetMaskTex.Load(int3(cl4 >> 1, 0));
    if (thingId == kFrameFetchThingBg) {
        if ((m & kBitZone) != 0u) {
            loc.visibility = kFrameFetchHidden;
            loc.trust = 0.0f;
        } else if ((m & kBitUn) != 0u) {
            loc.visibility = kFrameFetchVisible;
            loc.trust = 0.5f;
        } else {
            loc.visibility = kFrameFetchVisible;
            loc.trust = 1.0f;
        }
    } else {
        if ((m & kBitFg) == 0u) {
            loc.visibility = kFrameFetchHidden;
            loc.trust = 0.0f;
        } else if ((m & kBitUnk) != 0u) {
            loc.visibility = kFrameFetchVisible;
            loc.trust = 0.5f;
        } else {
            loc.visibility = kFrameFetchVisible;
            loc.trust = 1.0f;
        }
    }
    return loc;
}

// Projects `place4K` at `moment` into any target `frameIdx` relative to `anchorFrameIdx`
// using the exchangeable Access.hlsli motion accessors (background or thing field).
bool ProjectPlaceToFrameHalf(
    int frameIdx,
    int anchorFrameIdx,
    float2 place4K,
    uint thingId,
    float moment,
    Texture2D<float4> anchorMotionTex,
    Texture2D<float4> nextMotionTex,
    int2 halfDim,
    out float2 outPtHalf) {
    outPtHalf = float2(0.0f, 0.0f);
    bool ok = false;
    float2 xyh = (place4K + 0.5f) * 0.5f;
    int delta = frameIdx - anchorFrameIdx;

    if (thingId == kFrameFetchThingBg) {
        if (delta >= -1 && delta <= 2) {
            float2 p0 = BackLookbackBg5(anchorMotionTex, false, xyh, moment, halfDim);
            if (delta == 0) {
                outPtHalf = p0;
                ok = true;
            } else if (delta == -1) {
                outPtHalf = p0 + SampleBgMotion(anchorMotionTex, true, p0, halfDim);
                ok = true;
            } else {
                float2 p1 = p0 + SampleBgMotion(anchorMotionTex, false, p0, halfDim);
                if (delta == 1) {
                    outPtHalf = p1;
                    ok = true;
                } else {
                    outPtHalf = p1 + SampleBgMotion(nextMotionTex, false, p1, halfDim);
                    ok = true;
                }
            }
        }
    } else {
        // Thing motion (forward from anchor k, backward from k+1).
        if (delta == 0) {
            outPtHalf = BackLookbackThing5(anchorMotionTex, false, xyh, moment, halfDim);
            ok = true;
        } else if (delta == 1) {
            outPtHalf = BackLookbackThing5(nextMotionTex, true, xyh, 1.0f - moment, halfDim);
            ok = true;
        }
    }
    return ok;
}

// Picture sampling helpers routed strictly through Access.hlsli (part-pixel capable).
float SampleFramePlaceLuma(
    Texture2D<float> rawY,
    Texture2D<float2> preY,
    SamplerState linearClamp,
    int2 wholeXY4,
    float2 pos4K,
    int2 fullDim,
    bool usePartPixel,
    bool hasPrefilter) {
    return SamplePrefilterY(rawY, preY, linearClamp, wholeXY4, pos4K, fullDim, usePartPixel, hasPrefilter);
}

float2 SampleFramePlaceChroma(
    Texture2D<float2> rawUV,
    Texture2D<float4> preUV,
    SamplerState linearClamp,
    int2 dstHalfXY,
    int2 dxdy4K,
    float2 pos4K,
    int2 halfDim,
    bool usePartPixel,
    bool hasPrefilter) {
    return saturate(SamplePrefilterUV(
        rawUV, preUV, linearClamp, dstHalfXY, dxdy4K, pos4K, halfDim, usePartPixel, hasPrefilter));
}

// -----------------------------------------------------------------------------
// ONE unified single-frame fetch function (Added 11:40 contract entry point):
//   Inputs:  frameIdx (any int), anchorFrameIdx, place4K, thingId, moment,
//            target frame availability, motion/mask/picture textures, part-pixel flag.
//   Outputs: FramePlaceSample { position4K, lumaUnorm, chromaUnorm, visibility, trust }.
//   Multi-frame agreement and winning-frame choice stay strictly outside this function.
// -----------------------------------------------------------------------------
FramePlaceSample FetchFramePlace(
    int frameIdx,
    int anchorFrameIdx,
    bool frameAvailable,
    int2 place4K,
    uint thingId,
    float moment,
    Texture2D<float4> anchorMotionTex,
    Texture2D<float4> nextMotionTex,
    Texture2D<uint> targetMaskTex,
    Texture2D<float> targetRawY,
    Texture2D<float2> targetPreY,
    Texture2D<float2> targetRawUV,
    Texture2D<float4> targetPreUV,
    SamplerState linearClamp,
    int2 fullDim,
    int2 halfDim,
    bool usePartPixel,
    bool hasPrefilter) {
    FramePlaceSample sampleOut;
    sampleOut.position4K = float2(0.0f, 0.0f);
    sampleOut.lumaUnorm = 0.0f;
    sampleOut.chromaUnorm = float2(0.0f, 0.0f);
    sampleOut.visibility = kFrameFetchOutside;
    sampleOut.trust = 0.0f;
    sampleOut.wholeXY4 = int2(0, 0);
    sampleOut.frac4K = float2(0.5f, 0.5f);

    // Explicit early return (HLSL && does not short-circuit texture loads).
    if (!frameAvailable) {
        return sampleOut;
    }

    float2 ptHalf = float2(0.0f, 0.0f);
    if (!ProjectPlaceToFrameHalf(
            frameIdx, anchorFrameIdx, float2(place4K), thingId, moment,
            anchorMotionTex, nextMotionTex, halfDim, ptHalf)) {
        return sampleOut;
    }

    FramePlaceLocation loc = LocateFramePlaceAt(
        frameIdx, anchorFrameIdx, true, ptHalf, targetMaskTex, thingId, fullDim);
    sampleOut.position4K = loc.position4K;
    sampleOut.visibility = loc.visibility;
    sampleOut.trust = loc.trust;
    sampleOut.wholeXY4 = loc.wholeXY4;
    sampleOut.frac4K = loc.frac4K;

    if (loc.visibility != kFrameFetchOutside) {
        sampleOut.lumaUnorm = SampleFramePlaceLuma(
            targetRawY, targetPreY, linearClamp, loc.wholeXY4, loc.position4K,
            fullDim, usePartPixel, hasPrefilter);
        int2 dstHalf = place4K >> 1;
        int2 dxdy4K = loc.wholeXY4 - (dstHalf * 2);
        sampleOut.chromaUnorm = SampleFramePlaceChroma(
            targetRawUV, targetPreUV, linearClamp, dstHalf, dxdy4K, loc.position4K,
            halfDim, usePartPixel, hasPrefilter);
    }
    return sampleOut;
}

#endif // DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI
