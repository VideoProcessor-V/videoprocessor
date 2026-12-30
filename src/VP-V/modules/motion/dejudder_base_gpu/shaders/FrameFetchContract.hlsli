// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FrameFetchContract.hlsli — Added 11:40 + Entry #26 shared single-frame fetch unit.
//
// ONE contract shared by Station 5 (Background), Temporal Detail borrowing at the front
// (`kFrameFetchPictureSetSource`), and De-Judder / Frame Interpolator at the end
// (`kFrameFetchPictureSetFinished` with output-to-source coordinate `scale`):
//   Inputs:  target frame number `frameIdx` (any int, not restricted to 4 slots),
//            `place4K` (on picture grid), `thingId` (0 = background, >0 = foreground/thing),
//            `moment`, `pictureSet`, `scale` (> 0.0f; 1.0f = native source grid),
//            source mask + optional per-thing label map (`targetThingLabelTex`).
//   Outputs: `FramePlaceSample` -> continuous `position4K`, part-pixel capable
//            `lumaUnorm` + `chromaUnorm`, 4-state `visibility` (Visible / Hidden /
//            Outside / Unknown), scalar `trust` in [0.0, 1.0], and `pictureSet`.
//
// Invariants:
//   - Multi-frame agreement and choice of winning frame stay STRICTLY OUTSIDE this unit.
//   - ALL motion and prefilter reads route strictly through Access.hlsli (Added 10:15).
//   - Foreground thing queries without per-thing labels ALWAYS fail closed to Unknown (3),
//     trust = 0.0 — NEVER claiming Visible.
//   - Zero extra textures, zero extra frames, 0.0 ULP change to Station 5 pictures.

#ifndef DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI
#define DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI

#include "Access.hlsli"

static const uint kFrameFetchVisible = 0u;
static const uint kFrameFetchHidden  = 1u;
static const uint kFrameFetchOutside = 2u;
static const uint kFrameFetchUnknown = 3u;
static const uint kFrameFetchThingBg = 0u;

static const uint kFrameFetchPictureSetSource   = 0u;
static const uint kFrameFetchPictureSetFinished = 1u;

struct FramePlaceLocation {
    float2 position4K;   // Continuous picture-grid full-res position in target frame
    int2 wholeXY4;       // Clamped integer floor(position4K) in picFullDim
    float2 frac4K;       // Sub-pixel fraction position4K - wholeXY4 in [0, 1]
    uint visibility;     // kFrameFetchVisible | kFrameFetchHidden | kFrameFetchOutside | kFrameFetchUnknown
    float trust;         // 0.0 (outside/hidden/unknown), 0.5 (visible but un/unconfFg), 1.0 (clean visible)
};

struct FramePlaceSample {
    float2 position4K;   // Continuous picture-grid full-res position in target frame
    float lumaUnorm;     // Sampled luma Y in [0, 1] UNORM
    float2 chromaUnorm;  // Sampled chroma UV in [0, 1] UNORM
    uint visibility;     // kFrameFetchVisible | kFrameFetchHidden | kFrameFetchOutside | kFrameFetchUnknown
    float trust;         // 0.0 (outside/hidden/unknown), 0.5 (visible but un/unconfFg), 1.0 (clean visible)
    int2 wholeXY4;       // Clamped integer floor(position4K) in picFullDim
    float2 frac4K;       // Sub-pixel fraction in [0, 1]
    uint pictureSet;     // kFrameFetchPictureSetSource (0) | kFrameFetchPictureSetFinished (1)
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

// Classifies 4-state visibility (Visible / Hidden / Outside / Unknown) and scalar trust [0, 1]
// at a projected source half-res coordinate `ptHalf` in target frame `frameIdx` for `thingId`,
// mapping source coordinates to picture coordinates via `scale` (Entry #26).
FramePlaceLocation LocateFramePlaceAt(
    int frameIdx,
    int anchorFrameIdx,
    bool frameAvailable,
    float2 ptHalf,
    Texture2D<uint> targetMaskTex,
    Texture2D<uint> targetThingLabelTex,
    bool hasThingLabels,
    uint thingId,
    int2 srcFullDim,
    int2 picFullDim,
    float scale) {
    FramePlaceLocation loc;
    loc.position4K = float2(0.0f, 0.0f);
    loc.wholeXY4 = int2(0, 0);
    loc.frac4K = float2(0.5f, 0.5f);
    loc.visibility = kFrameFetchOutside;
    loc.trust = 0.0f;

    if (!frameAvailable || IsNonFiniteF32(scale) || !(scale > 0.0f)
        || srcFullDim.x <= 0 || srcFullDim.y <= 0 || picFullDim.x <= 0 || picFullDim.y <= 0) {
        return loc;
    }

    float2 srcP4 = 2.0f * ptHalf;
    float2 picP4 = (scale == 1.0f) ? srcP4 : (srcP4 * scale);
    if (AnyNonFiniteF32(srcP4) || AnyNonFiniteF32(picP4)) {
        return loc;
    }

    int2 srcIxy = int2(floor(srcP4));
    int2 picIxy = int2(floor(picP4));
    int2 clPic4 = clamp(picIxy, int2(0, 0), picFullDim - int2(1, 1));
    loc.position4K = picP4;
    loc.wholeXY4 = clPic4;
    loc.frac4K = saturate(picP4 - float2(clPic4));

    bool ins = (srcP4.x >= 0.0f && srcP4.x < float(srcFullDim.x)
        && srcP4.y >= 0.0f && srcP4.y < float(srcFullDim.y)
        && picP4.x >= 0.0f && picP4.x < float(picFullDim.x)
        && picP4.y >= 0.0f && picP4.y < float(picFullDim.y)
        && srcIxy.x >= 0 && srcIxy.x < srcFullDim.x && srcIxy.y >= 0 && srcIxy.y < srcFullDim.y
        && picIxy.x >= 0 && picIxy.x < picFullDim.x && picIxy.y >= 0 && picIxy.y < picFullDim.y);
    if (!ins) {
        loc.visibility = kFrameFetchOutside;
        loc.trust = 0.0f;
        return loc;
    }

    int2 srcHalfXY = clamp(srcIxy, int2(0, 0), srcFullDim - int2(1, 1)) >> 1;
    uint m = targetMaskTex.Load(int3(srcHalfXY, 0));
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
        } else if (!hasThingLabels) {
            loc.visibility = kFrameFetchUnknown;
            loc.trust = 0.0f;
        } else {
            uint lbl = targetThingLabelTex.Load(int3(srcHalfXY, 0));
            if (lbl != thingId) {
                loc.visibility = kFrameFetchHidden;
                loc.trust = 0.0f;
            } else if ((m & kBitUnk) != 0u) {
                // Fail closed to Unknown(3), trust=0.0 per AUDIT-COMMON-BASE.md:31 and Suite G2d
                // (matches dj-base frame_fetch.py @ de9b6ea2b).
                loc.visibility = kFrameFetchUnknown;
                loc.trust = 0.0f;
            } else if ((m & kBitUnconfFg) != 0u) {
                loc.visibility = kFrameFetchVisible;
                loc.trust = 0.5f;
            } else {
                loc.visibility = kFrameFetchVisible;
                loc.trust = 1.0f;
            }
        }
    }
    return loc;
}

// 7-argument native-grid overload (preserves 0.0 ULP parity & zero extra SRV slots for Station 5).
FramePlaceLocation LocateFramePlaceAt(
    int frameIdx,
    int anchorFrameIdx,
    bool frameAvailable,
    float2 ptHalf,
    Texture2D<uint> targetMaskTex,
    uint thingId,
    int2 fullDim) {
    return LocateFramePlaceAt(
        frameIdx, anchorFrameIdx, frameAvailable, ptHalf,
        targetMaskTex, targetMaskTex, false, thingId, fullDim, fullDim, 1.0f);
}

// Projects `place4K` (on picture grid at output-to-source `scale`) at `moment` into any
// target `frameIdx` relative to `anchorFrameIdx` in source half-res coordinates using the
// exchangeable Access.hlsli motion accessors (background or thing field).
bool ProjectPlaceToFrameHalf(
    int frameIdx,
    int anchorFrameIdx,
    float2 place4K,
    uint thingId,
    float moment,
    float scale,
    Texture2D<float4> anchorMotionTex,
    Texture2D<float4> nextMotionTex,
    int2 halfDim,
    out float2 outPtHalf) {
    outPtHalf = float2(0.0f, 0.0f);
    bool ok = false;
    if (!IsNonFiniteF32(scale) && (scale > 0.0f)) {
        float invScale = (scale == 1.0f) ? 1.0f : (1.0f / scale);
        float2 xyh = (place4K + 0.5f) * (0.5f * invScale);
        int delta = frameIdx - anchorFrameIdx;

        if (thingId == kFrameFetchThingBg) {
            if (delta >= -1 && delta <= 2) {
                float2 p0 = BackLookbackBg5(anchorMotionTex, false, xyh, moment, halfDim);
                if (!AnyNonFiniteF32(p0)) {
                    if (delta == 0) {
                        outPtHalf = p0;
                        ok = true;
                    } else if (delta == -1) {
                        outPtHalf = p0 + SampleBgMotion(anchorMotionTex, true, p0, halfDim);
                        ok = !AnyNonFiniteF32(outPtHalf);
                    } else {
                        float2 p1 = p0 + SampleBgMotion(anchorMotionTex, false, p0, halfDim);
                        if (!AnyNonFiniteF32(p1)) {
                            if (delta == 1) {
                                outPtHalf = p1;
                                ok = true;
                            } else {
                                outPtHalf = p1 + SampleBgMotion(nextMotionTex, false, p1, halfDim);
                                ok = !AnyNonFiniteF32(outPtHalf);
                            }
                        }
                    }
                }
            }
        } else {
            // Thing motion (forward from anchor k, backward from k+1).
            if (delta == 0) {
                outPtHalf = BackLookbackThing5(anchorMotionTex, false, xyh, moment, halfDim);
                ok = !AnyNonFiniteF32(outPtHalf);
            } else if (delta == 1) {
                outPtHalf = BackLookbackThing5(nextMotionTex, true, xyh, 1.0f - moment, halfDim);
                ok = !AnyNonFiniteF32(outPtHalf);
            }
        }
        if (!ok) {
            outPtHalf = float2(0.0f, 0.0f);
        }
    }
    return ok;
}

// 9-argument native-grid overload (`scale = 1.0f`).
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
    return ProjectPlaceToFrameHalf(
        frameIdx, anchorFrameIdx, place4K, thingId, moment, 1.0f,
        anchorMotionTex, nextMotionTex, halfDim, outPtHalf);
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
// ONE unified single-frame fetch function (Added 11:40 + Entry #26 contract):
//   Inputs:  frameIdx (any int), anchorFrameIdx, place4K (picture grid), thingId,
//            moment, pictureSet (Source/Finished), scale (> 0), target availability,
//            motion/mask/thing-label/picture textures, src & pic dims, part-pixel flag.
//   Outputs: FramePlaceSample { position4K, lumaUnorm, chromaUnorm, visibility,
//            trust, wholeXY4, frac4K, pictureSet }.
//   Multi-frame agreement and winning-frame choice stay strictly outside this function.
// -----------------------------------------------------------------------------
FramePlaceSample FetchFramePlace(
    int frameIdx,
    int anchorFrameIdx,
    bool frameAvailable,
    int2 place4K,
    uint thingId,
    float moment,
    uint pictureSet,
    float scale,
    Texture2D<float4> anchorMotionTex,
    Texture2D<float4> nextMotionTex,
    Texture2D<uint> targetMaskTex,
    Texture2D<uint> targetThingLabelTex,
    bool hasThingLabels,
    Texture2D<float> targetRawY,
    Texture2D<float2> targetPreY,
    Texture2D<float2> targetRawUV,
    Texture2D<float4> targetPreUV,
    SamplerState linearClamp,
    int2 srcFullDim,
    int2 srcHalfDim,
    int2 picFullDim,
    int2 picHalfDim,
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
    sampleOut.pictureSet = pictureSet;

    // Explicit early returns (HLSL && does not short-circuit texture loads).
    if (!frameAvailable) {
        return sampleOut;
    }
    if (pictureSet > kFrameFetchPictureSetFinished) {
        return sampleOut;
    }
    if (IsNonFiniteF32(scale) || !(scale > 0.0f)) {
        return sampleOut;
    }

    float2 ptHalf = float2(0.0f, 0.0f);
    if (!ProjectPlaceToFrameHalf(
            frameIdx, anchorFrameIdx, float2(place4K), thingId, moment, scale,
            anchorMotionTex, nextMotionTex, srcHalfDim, ptHalf)) {
        return sampleOut;
    }

    FramePlaceLocation loc = LocateFramePlaceAt(
        frameIdx, anchorFrameIdx, true, ptHalf,
        targetMaskTex, targetThingLabelTex, hasThingLabels, thingId,
        srcFullDim, picFullDim, scale);
    sampleOut.position4K = loc.position4K;
    sampleOut.visibility = loc.visibility;
    sampleOut.trust = loc.trust;
    sampleOut.wholeXY4 = loc.wholeXY4;
    sampleOut.frac4K = loc.frac4K;

    if (loc.visibility != kFrameFetchOutside) {
        sampleOut.lumaUnorm = SampleFramePlaceLuma(
            targetRawY, targetPreY, linearClamp, loc.wholeXY4, loc.position4K,
            picFullDim, usePartPixel, hasPrefilter);
        int2 dstHalf = place4K >> 1;
        int2 dxdy4K = loc.wholeXY4 - (dstHalf * 2);
        sampleOut.chromaUnorm = SampleFramePlaceChroma(
            targetRawUV, targetPreUV, linearClamp, dstHalf, dxdy4K, loc.position4K,
            picHalfDim, usePartPixel, hasPrefilter);
    }
    return sampleOut;
}

// 18-argument native-grid overload (`pictureSet = Source`, `scale = 1.0f`, `hasThingLabels = false`).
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
    return FetchFramePlace(
        frameIdx, anchorFrameIdx, frameAvailable, place4K, thingId, moment,
        kFrameFetchPictureSetSource, 1.0f,
        anchorMotionTex, nextMotionTex, targetMaskTex, targetMaskTex, false,
        targetRawY, targetPreY, targetRawUV, targetPreUV, linearClamp,
        fullDim, halfDim, fullDim, halfDim, usePartPixel, hasPrefilter);
}

#endif // DJBASE_GPU_FRAME_FETCH_CONTRACT_HLSLI
