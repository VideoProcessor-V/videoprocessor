// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station6_Draw.hlsl — Stage B Pass B2-3:
//   1. Paste B (other frame Q, n_src=1) where out_q | hid_q (Wo = None).
//   2. Paste A (closest frame P, n_src=0) on top with Wo rim exchange + keep OR opt5_rim_limits
//      (strictly opt2=0 parity matching station6_drawing.py:165).
//   3. Apply optional opt4_unsure_no_vote unconfirmed marking / separate opt4_hold.
//   4. Apply optional opt3_water_alone binary switch (F sidecar or hold_film, zero blending).
//   Whole-pixel + cubic chroma OR 2-copy B-spline part-pixel fetch (strictly 1 source frame/patch).

#include "Access.hlsli"

cbuffer DrawParams : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
    float gSEff;           // effective shift in [0, 0.5]
    uint gUseSoftShare;    // soft_share switch
    uint gUseOpt5;         // opt5_rim_limits switch
    uint gUseKeep;         // PLAIN_D0["keep"] = 1
    uint gPartPixelLuma;   // 0 = whole-px L12 parity; 1 = 2-copy B-spline part-px
    uint gHasPrefilterA;   // 1 if A prefilter valid
    uint gHasPrefilterB;   // 1 if B prefilter valid
    uint gHasWo;           // 1 if Wo_Y0/C0 valid
    uint gOpt4Hold;        // 1 if opt4_hold active
    uint gWaterMode;       // 0 = off, 1 = BaseF sidecar, 2 = hold_film
    uint gWriteP4;         // 1 when parity p4 dump UAV (u4) is bound during PasteB/PasteA luma
    uint gPad1;
};

// Source planes (A = slot 0, B = slot 1) + prefilters.
Texture2D<float> tSrcYA : register(t0);
Texture2D<float2> tSrcUVA : register(t1);
Texture2D<float2> tPreYA : register(t2);
Texture2D<float4> tPreUVA : register(t3);

Texture2D<float> tSrcYB : register(t4);
Texture2D<float2> tSrcUVB : register(t5);
Texture2D<float2> tPreYB : register(t6);
Texture2D<float4> tPreUVB : register(t7);

// Cut masks, motion fields, Wo, a_, local fg bounds, background plate, sidecars.
Texture2D<uint> tFg4P : register(t8);         // post-pull fg4_P (bit0=fg4, bit3=opt4_unconf_fg4)
Texture2D<uint> tFg4Q : register(t9);         // post-pull fg4_Q (bit0=fg4, bit3=opt4_unconf_fg4)
Texture2D<float4> tMaMbP : register(t10);     // (ma_P.xy, mb_P.xy)
Texture2D<float4> tMaMbQ : register(t11);     // (ma_Q.xy, mb_Q.xy)

Texture2D<float> tWoY0 : register(t12);       // Wo_Y0 (R16_UNORM)
Texture2D<float2> tWoC0 : register(t13);      // Wo_C0 (R16G16_UNORM)
Texture2D<uint> tWoFrIdx : register(t14);     // Wo fr_idx (bit26 = Wo_seen)
Texture2D<float> tAlphaA : register(t15);     // a_ (R32_FLOAT 4K)

// Extra SRVs bound on specific passes (t16..t21; D3D11 supports up to 128 SRVs!).
Texture2D<float4> tFgBounds : register(t16);  // (-lo, hi) for Y (4K) or (-loU, hiU, -loV, hiV) for UV (half)
Texture2D<float> tGMap : register(t17);       // G or G_eff (4K R32F) for opt5 rim gate
Texture2D<float4> tHalfMasks : register(t18); // (ins2_h, fg_ref_h, thin_zone, fg_h) for opt5 chroma deep_c
Texture2D<float> tBgYIn : register(t19);      // background O_bg (or O snapshot for 3x3 bg bounds)
Texture2D<float2> tBgUVIn : register(t20);    // background C_bg (or C snapshot for 3x3 bg bounds)
Texture2D<uint> tBgFrIdx : register(t21);     // background fr_idx (for opt4_hold restore)
Texture2D<uint> tFgZoneUnA : register(t22);   // half-res fg_zone_un (bit7 = water_mask)
Texture2D<float> tSidecarOF : register(t23);  // .djpair O_F (R16_UNORM)
Texture2D<float2> tSidecarCF : register(t24); // .djpair C_F (R16G16_UNORM)
Texture2D<uint> tSidecarFrF : register(t25);  // .djpair fr_F (bits0..1=fr, bit7=water_unsure)
Texture2D<uint> tSidecarIdxF : register(t26); // .djpair idx_F (R32_UINT, 0xFFFFFFFF = -1)
Texture2D<float> tShownAlphaA : register(t27); // SRV of shown 4K aa written by CSPasteALuma (zero UAV load!)

SamplerState sLinearClamp : register(s0);

RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<unorm float2> uOutUV : register(u1);
RWTexture2D<uint> uFrIdx : register(u2);
RWTexture2D<float> uShownAlphaA : register(u3); // stores shown 4K aa (R32_FLOAT) for exact opt5 avg2x2(aa) al2
RWTexture2D<float2> uP4Out : register(u4);       // optional parity p4 dump (R32G32_FLOAT, bound only when gWriteP4!=0)

// Helper: 3x3 dilate of bit0 on fg4 (PLAIN_D0["grow"] = 1).
bool DilateFg4Grow1(Texture2D<uint> fgTex, int2 p, int2 fullDim) {
    bool hit = false;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 q = p + int2(dx, dy);
            if (q.x >= 0 && q.x < fullDim.x && q.y >= 0 && q.y < fullDim.y) {
                if ((fgTex.Load(int3(q, 0)) & kBitFg4Pre) != 0u) {
                    hit = true;
                }
            }
        }
    }
    return hit;
}

// -----------------------------------------------------------------------------
// 1a. CSPasteBLuma (4K): pastes Q (other frame B, n_src=1) where out_q | hid_q.
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSPasteBLuma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    float2 xyh = PixelCenterHalfFrom4K(int2(id.xy));

    float tB = 1.0f - gSEff;
    float2 pq = BackLookbackThing5(tMaMbQ, true, xyh, tB, halfDim);
    if (AnyNonFiniteF32(pq)) {
        return;
    }
    float2 vq = SampleThingMotion(tMaMbQ, true, pq, halfDim);
    float2 pa = pq + vq;
    if (AnyNonFiniteF32(pa)) {
        return;
    }

    bool outQ = (pa.x < 1.0f) || (pa.x > float(gW) - 1.0f)
        || (pa.y < 1.0f) || (pa.y > float(gH) - 1.0f);
    // For !outQ, pa >= 1 so floor(2*pa) == int(2*pa) bit-exact!
    int2 pa4 = CoordToIndexClamped(2.0f * pa, fullDim);
    bool hidQ = ((tFg4P.Load(int3(pa4, 0)) & kBitFg4Pre) != 0u);
    if (!(outQ || hidQ)) {
        return;
    }

    float2 p4 = 2.0f * pq;
    int2 ixy = int2(floor(p4));
    if (ixy.x < 0 || ixy.x >= fullDim.x || ixy.y < 0 || ixy.y >= fullDim.y) {
        return;
    }
    if (!DilateFg4Grow1(tFg4Q, ixy, fullDim)) {
        return;
    }
    if (gWriteP4 != 0u) {
        uP4Out[id.xy] = p4;
    }

    float yVal = SamplePrefilterY(
        tSrcYB, tPreYB, sLinearClamp, ixy, p4, fullDim, gPartPixelLuma != 0u, gHasPrefilterB != 0u);

    uint flatQ = uint(ixy.y) * gW4 + uint(ixy.x);
    uint oldPack = uFrIdx[id.xy];
    uint seenBit = oldPack & kFrFlagSeen;
    uOutY[id.xy] = EncodeUnormToUnorm16Exact(yVal);
    uFrIdx[id.xy] = PackFrIdx(flatQ, 1u, seenBit | kFrFlagPastedFg);
}

// -----------------------------------------------------------------------------
// 1b. CSPasteBChroma (half-res W x H): pastes Q chroma on even-4K-pixel hit.
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSPasteBChroma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    int2 xy4 = int2(id.x * 2u, id.y * 2u);
    float2 xyh = PixelCenterHalfFrom4K(xy4);

    float tB = 1.0f - gSEff;
    float2 pq = BackLookbackThing5(tMaMbQ, true, xyh, tB, halfDim);
    if (AnyNonFiniteF32(pq)) {
        return;
    }
    float2 vq = SampleThingMotion(tMaMbQ, true, pq, halfDim);
    float2 pa = pq + vq;
    if (AnyNonFiniteF32(pa)) {
        return;
    }

    bool outQ = (pa.x < 1.0f) || (pa.x > float(gW) - 1.0f)
        || (pa.y < 1.0f) || (pa.y > float(gH) - 1.0f);
    int2 pa4 = CoordToIndexClamped(2.0f * pa, fullDim);
    bool hidQ = ((tFg4P.Load(int3(pa4, 0)) & kBitFg4Pre) != 0u);
    if (!(outQ || hidQ)) {
        return;
    }

    float2 p4 = 2.0f * pq;
    int2 ixy = int2(floor(p4));
    if (ixy.x < 0 || ixy.x >= fullDim.x || ixy.y < 0 || ixy.y >= fullDim.y) {
        return;
    }
    if (!DilateFg4Grow1(tFg4Q, ixy, fullDim)) {
        return;
    }

    float2 uvVal = SamplePrefilterUV(
        tSrcUVB, tPreUVB, sLinearClamp, int2(id.xy), ixy - xy4, p4, halfDim,
        gPartPixelLuma != 0u, gHasPrefilterB != 0u);
    uOutUV[id.xy] = EncodeUnormToUnorm16Exact(uvVal);
}

// -----------------------------------------------------------------------------
// 2a. CSPasteALuma (4K): pastes P (closest frame A, n_src=0) with rim Wo exchange
//     + keep OR opt5_rim_limits convex decontamination/envelope.
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSPasteALuma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    float2 xyh = PixelCenterHalfFrom4K(int2(id.xy));

    float2 pp = BackLookbackThing5(tMaMbP, false, xyh, gSEff, halfDim);
    if (AnyNonFiniteF32(pp)) {
        uShownAlphaA[id.xy] = 0.0f;
        return;
    }
    float2 p4 = 2.0f * pp;
    int2 ixy = int2(floor(p4));
    bool ins = (ixy.x >= 0 && ixy.x < fullDim.x && ixy.y >= 0 && ixy.y < fullDim.y);
    if (!ins) {
        uShownAlphaA[id.xy] = 0.0f;
        return;
    }

    float aQ = LoadRimAlpha(tAlphaA, ixy);
    bool on = (gUseSoftShare != 0u) ? (aQ > 0.0f) : DilateFg4Grow1(tFg4P, ixy, fullDim);
    if (!on) {
        uShownAlphaA[id.xy] = 0.0f;
        return;
    }
    if (gWriteP4 != 0u) {
        uP4Out[id.xy] = p4;
    }

    float aa = (gUseSoftShare != 0u) ? aQ : ((aQ > 0.999f) ? 1.0f : aQ);
    uShownAlphaA[id.xy] = aa;

    float yUnorm = SamplePrefilterY(
        tSrcYA, tPreYA, sLinearClamp, ixy, p4, fullDim, gPartPixelLuma != 0u, gHasPrefilterA != 0u);
    float yCode = yUnorm * kUnormToCode10;
    float oBgCode = tBgYIn.Load(int3(int2(id.xy), 0)) * kUnormToCode10;

    if (gHasWo != 0u) {
        bool knQ = LoadRimSeen(tWoFrIdx, ixy);
        float woQ = LoadRimWoYCode10(tWoY0, ixy);

        if (gUseOpt5 != 0u) {
            // Exact opt5_rim.py lines 168-194 (Luma).
            float4 fgB = LoadRimFgBounds4K(tFgBounds, ixy);
            float lwT4 = -fgB.x;
            float hiT4 = fgB.y;
            bool validT4 = (hiT4 > -5e4f);

            // 3x3 replicate-padded local background envelope on tBgYIn (O before paste A).
            float bLo = 1e9f;
            float bHi = -1e9f;
            [unroll]
            for (int dy = -1; dy <= 1; ++dy) {
                [unroll]
                for (int dx = -1; dx <= 1; ++dx) {
                    int2 q = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), fullDim - 1);
                    float bv = tBgYIn.Load(int3(q, 0)) * kUnormToCode10;
                    bLo = min(bLo, bv);
                    bHi = max(bHi, bv);
                }
            }
            float loY = validT4 ? min(lwT4, bLo) : bLo;
            float hiY = validT4 ? max(hiT4, bHi) : bHi;
            float fLoY = validT4 ? lwT4 : loY;
            float fHiY = validT4 ? hiT4 : hiY;
            float gQ = LoadRimG(tGMap, ixy);

            if (knQ && aa < 1.0f) {
                float aaSafe = max(aa, 0.03f);
                float fDec = (yCode - (1.0f - aa) * woQ) / aaSafe;
                fDec = clamp(fDec, fLoY, fHiY);
                float yMix = aa * fDec + (1.0f - aa) * oBgCode;
                yCode = clamp(yMix, loY, hiY);
            } else if (gQ < 0.999f || aa < 1.0f) {
                yCode = clamp(yCode, loY, hiY);
            }
        } else {
            // Standard L12 rim exchange + keep (station6_drawing.py lines 191-208).
            if (knQ && aa < 1.0f) {
                yCode = yCode + (1.0f - aa) * (oBgCode - woQ);
            }
            if (gUseKeep != 0u && aa > 0.0f && aa < 1.0f) {
                float4 fgB = LoadRimFgBounds4K(tFgBounds, ixy);
                float lw = -fgB.x;
                float hi = fgB.y;
                if (hi > -1e3f) {
                    yCode = clamp(yCode, min(lw, oBgCode) - 8.0f, max(hi, oBgCode) + 8.0f);
                }
            }
        }
    }

    uint flatQ = uint(ixy.y) * gW4 + uint(ixy.x);
    uint oldPack = uFrIdx[id.xy];
    uint seenBit = oldPack & kFrFlagSeen;
    uOutY[id.xy] = EncodeCode10ToUnorm16Exact(yCode);
    uFrIdx[id.xy] = PackFrIdx(flatQ, 0u, seenBit | kFrFlagPastedFg);
}

// -----------------------------------------------------------------------------
// 2b. CSPasteAChroma (half-res W x H): pastes P chroma with Wo exchange + opt5
//     exact 4:2:0 subpixel-aligned decontamination & convex range bound.
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSPasteAChroma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    int2 fullDim = int2(int(gW4), int(gH4));
    int2 xy4 = int2(id.x * 2u, id.y * 2u);
    float2 xyh = PixelCenterHalfFrom4K(xy4);

    float2 pp = BackLookbackThing5(tMaMbP, false, xyh, gSEff, halfDim);
    if (AnyNonFiniteF32(pp)) {
        return;
    }
    float2 p4 = 2.0f * pp;
    int2 ixy = int2(floor(p4));
    if (ixy.x < 0 || ixy.x >= fullDim.x || ixy.y < 0 || ixy.y >= fullDim.y) {
        return;
    }

    float aQ = LoadRimAlpha(tAlphaA, ixy);
    bool onC = (gUseSoftShare != 0u) ? (aQ > 0.0f) : DilateFg4Grow1(tFg4P, ixy, fullDim);
    if (!onC) {
        return;
    }

    float2 cCode = SamplePrefilterUV(
        tSrcUVA, tPreUVA, sLinearClamp, int2(id.xy), ixy - xy4, p4, halfDim,
        gPartPixelLuma != 0u, gHasPrefilterA != 0u) * kUnormToCode10;
    float2 cBgCode = tBgUVIn.Load(int3(int2(id.xy), 0)).xy * kUnormToCode10;

    if (gHasWo != 0u) {
        float2 wcQ = SampleRimWoCCode10(tWoC0, int2(id.xy), ixy - xy4, int2(0, 0), halfDim - 1);

        if (gUseOpt5 != 0u) {
            // Exact opt5_rim.py lines 196-292 (subpixel-aligned 4:2:0 chroma bounds & decontamination).
            int xi0 = FloorDiv2(ixy.x);
            int yi0 = FloorDiv2(ixy.y);
            bool fxC = IsOddInt(ixy.x);
            bool fyC = IsOddInt(ixy.y);

            int xc0 = clamp(xi0, 0, halfDim.x - 1);
            int xc1 = clamp(xi0 + 1, 0, halfDim.x - 1);
            int yc0 = clamp(yi0, 0, halfDim.y - 1);
            int yc1 = clamp(yi0 + 1, 0, halfDim.y - 1);

            float4 b00 = LoadRimFgBoundsHalf(tFgBounds, int2(xc0, yc0));
            float2 lwTc = float2(-b00.x, -b00.z);
            float2 hiTc = float2(b00.y, b00.w);
            if (fxC) {
                float4 b10 = LoadRimFgBoundsHalf(tFgBounds, int2(xc1, yc0));
                lwTc = min(lwTc, float2(-b10.x, -b10.z));
                hiTc = max(hiTc, float2(b10.y, b10.w));
            }
            if (fyC) {
                float4 b01 = LoadRimFgBoundsHalf(tFgBounds, int2(xc0, yc1));
                lwTc = min(lwTc, float2(-b01.x, -b01.z));
                hiTc = max(hiTc, float2(b01.y, b01.w));
            }
            if (fxC && fyC) {
                float4 b11 = LoadRimFgBoundsHalf(tFgBounds, int2(xc1, yc1));
                lwTc = min(lwTc, float2(-b11.x, -b11.z));
                hiTc = max(hiTc, float2(b11.y, b11.w));
            }

            float2 bLo = float2(1e9f, 1e9f);
            float2 bHi = float2(-1e9f, -1e9f);
            [unroll]
            for (int dy = -1; dy <= 1; ++dy) {
                [unroll]
                for (int dx = -1; dx <= 1; ++dx) {
                    int2 q = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), halfDim - 1);
                    float2 bv = tBgUVIn.Load(int3(q, 0)).xy * kUnormToCode10;
                    bLo = min(bLo, bv);
                    bHi = max(bHi, bv);
                }
            }
            float2 loC = float2(
                (hiTc.x > -5e4f) ? min(lwTc.x, bLo.x) : bLo.x,
                (hiTc.y > -5e4f) ? min(lwTc.y, bLo.y) : bLo.y);
            float2 hiC = float2(
                (hiTc.x > -5e4f) ? max(hiTc.x, bHi.x) : bHi.x,
                (hiTc.y > -5e4f) ? max(hiTc.y, bHi.y) : bHi.y);
            float2 fLoC = float2(
                (hiTc.x > -5e4f) ? lwTc.x : loC.x,
                (hiTc.y > -5e4f) ? lwTc.y : loC.y);
            float2 fHiC = float2(
                (hiTc.x > -5e4f) ? hiTc.x : hiC.x,
                (hiTc.y > -5e4f) ? hiTc.y : hiC.y);

            // Shown 2x2 average of aa via SRV + exchangeable rim accessor (exact opt5_rim.py line 164).
            float al2 = LoadRimShownAlpha2x2Mean(tShownAlphaA, xy4, fullDim);

            // Source 2x2 average of a_src bilinearly sampled at (xi0 + 0.5*fxC, yi0 + 0.5*fyC).
            float a00 = LoadRimAlpha2x2Mean(tAlphaA, int2(xc0, yc0), fullDim);
            float a10 = LoadRimAlpha2x2Mean(tAlphaA, int2(xc1, yc0), fullDim);
            float a01 = LoadRimAlpha2x2Mean(tAlphaA, int2(xc0, yc1), fullDim);
            float a11 = LoadRimAlpha2x2Mean(tAlphaA, int2(xc1, yc1), fullDim);

            float wx1 = fxC ? 0.5f : 0.0f;
            float wy1 = fyC ? 0.5f : 0.0f;
            float alSrc = saturate(lerp(lerp(a00, a10, wx1), lerp(a01, a11, wx1), wy1));

            // 2x2 all-known Wo check across subpixel footprint via exchangeable rim accessor.
            bool knC = LoadRimSeen2x2All(tWoFrIdx, int2(xc0, yc0), fullDim);
            if (fxC) knC = knC && LoadRimSeen2x2All(tWoFrIdx, int2(xc1, yc0), fullDim);
            if (fyC) knC = knC && LoadRimSeen2x2All(tWoFrIdx, int2(xc0, yc1), fullDim);
            if (fxC && fyC) knC = knC && LoadRimSeen2x2All(tWoFrIdx, int2(xc1, yc1), fullDim);

            bool deepC = LoadRimDeepInteriorHalf(tHalfMasks, int2(xc0, yc0));
            if (fxC) deepC = deepC && LoadRimDeepInteriorHalf(tHalfMasks, int2(xc1, yc0));
            if (fyC) deepC = deepC && LoadRimDeepInteriorHalf(tHalfMasks, int2(xc0, yc1));
            if (fxC && fyC) deepC = deepC && LoadRimDeepInteriorHalf(tHalfMasks, int2(xc1, yc1));

            if (knC && alSrc >= 0.03f && al2 < 1.0f) {
                float2 fDecC = (cCode - (1.0f - alSrc) * wcQ) / max(alSrc, 0.03f);
                fDecC = clamp(fDecC, fLoC, fHiC);
                cCode = clamp(al2 * fDecC + (1.0f - al2) * cBgCode, loC, hiC);
            } else if (!deepC || al2 < 1.0f) {
                cCode = clamp(cCode, loC, hiC);
            }
        } else {
            // Standard L12 chroma rim exchange (station6_drawing.py lines 195-196).
            float al2 = (gUseSoftShare != 0u) ? aQ : ((aQ > 0.999f) ? 1.0f : aQ);
            bool knQ = LoadRimSeen(tWoFrIdx, ixy);
            if (knQ && al2 < 1.0f) {
                cCode = cCode + (1.0f - al2) * (cBgCode - wcQ);
            }
        }
    }

    uOutUV[id.xy] = EncodeCode10ToUnorm16Exact(cCode);
}

// -----------------------------------------------------------------------------
// 3. CSApplyOpt4MaskAndHold (4K): marks opt4_unconf in fr_idx (bit30) using
//    pre-projected fg4_pre_pull bit3 (opt4_unconf_fg4) and optional opt4_hold.
//    2x2 half-res chroma updates use groupshared OR reduction matching
//    opt4_unsure.py:1330,1335-1338,1345 (hold_c takes priority over restore_c).
// -----------------------------------------------------------------------------
groupshared uint sOpt4Hold4[8][8];
groupshared uint sOpt4Restore4[8][8];

[numthreads(8, 8, 1)]
void CSApplyOpt4MaskAndHold(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
    bool inBounds = (id.x < gW4 && id.y < gH4);
    uint localHold = 0u;
    uint localRestore = 0u;

    if (inBounds) {
        int2 halfDim = int2(int(gW), int(gH));
        int2 fullDim = int2(int(gW4), int(gH4));
        float2 xyh = PixelCenterHalfFrom4K(int2(id.xy));

        uint curPack = uFrIdx[id.xy];
        uint curSlot = UnpackSlot(curPack);

        float2 pp = BackLookbackThing5(tMaMbP, false, xyh, gSEff, halfDim);
        int2 ixp = int2(floor(2.0f * pp));
        bool markP = !AnyNonFiniteF32(pp)
            && (ixp.x >= 0 && ixp.x < fullDim.x && ixp.y >= 0 && ixp.y < fullDim.y)
            && ((tFg4P.Load(int3(ixp, 0)) & kBitOpt4Unconf4) != 0u);

        float2 pq = BackLookbackThing5(tMaMbQ, true, xyh, 1.0f - gSEff, halfDim);
        int2 ixq = int2(floor(2.0f * pq));
        bool markQ = (curSlot == 1u)
            && !AnyNonFiniteF32(pq)
            && (ixq.x >= 0 && ixq.x < fullDim.x && ixq.y >= 0 && ixq.y < fullDim.y)
            && ((tFg4Q.Load(int3(ixq, 0)) & kBitOpt4Unconf4) != 0u);

        bool markOpt4 = markP || markQ;
        if (markOpt4) {
            curPack |= kFrFlagOpt4Unconf;
        }

        if (gOpt4Hold != 0u) {
            // Dilate unconf_P4 by r=4 full-res px for foot_A (opt4_unsure.py HOLD_RIM_DILATE_FULL_PX = 4).
            bool footA = false;
            for (int dy = -4; dy <= 4 && !footA; ++dy) {
                for (int dx = -4; dx <= 4 && !footA; ++dx) {
                    int2 q = int2(id.xy) + int2(dx, dy);
                    if (q.x >= 0 && q.x < fullDim.x && q.y >= 0 && q.y < fullDim.y) {
                        if ((tFg4P.Load(int3(q, 0)) & kBitOpt4Unconf4) != 0u) {
                            footA = true;
                        }
                    }
                }
            }
            bool hold4 = footA || (markQ && !markP);
            bool restore4 = markP && !hold4;
            localHold = hold4 ? 1u : 0u;
            localRestore = restore4 ? 1u : 0u;
            if (hold4) {
                uOutY[id.xy] = tSrcYA.Load(int3(int2(id.xy), 0));
                uint flatSelf = id.y * gW4 + id.x;
                curPack = PackFrIdx(flatSelf, 0u, (curPack & (kFrFlagSeen | kFrFlagOpt4Unconf)));
                if (gWriteP4 != 0u) {
                    uP4Out[id.xy] = float2(id.xy) + 0.5f;
                }
            } else if (restore4) {
                uOutY[id.xy] = tBgYIn.Load(int3(int2(id.xy), 0));
                uint bgPack = tBgFrIdx.Load(int3(int2(id.xy), 0));
                curPack = (bgPack & ~kFrFlagOpt4Unconf) | (markOpt4 ? kFrFlagOpt4Unconf : 0u);
                if (gWriteP4 != 0u) {
                    uP4Out[id.xy] = float2(-1.0f, -1.0f);
                }
            }
        }

        uFrIdx[id.xy] = curPack;
    }

    sOpt4Hold4[gtid.y][gtid.x] = localHold;
    sOpt4Restore4[gtid.y][gtid.x] = localRestore;
    GroupMemoryBarrierWithGroupSync();

    // 2x2 quads are strictly aligned inside 8x8 threadgroups (gW4, gH4 are multiples of 8).
    if (inBounds && gOpt4Hold != 0u && (gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u) {
        uint holdC = sOpt4Hold4[gtid.y][gtid.x]
            | sOpt4Hold4[gtid.y][gtid.x + 1u]
            | sOpt4Hold4[gtid.y + 1u][gtid.x]
            | sOpt4Hold4[gtid.y + 1u][gtid.x + 1u];
        uint restoreC = sOpt4Restore4[gtid.y][gtid.x]
            | sOpt4Restore4[gtid.y][gtid.x + 1u]
            | sOpt4Restore4[gtid.y + 1u][gtid.x]
            | sOpt4Restore4[gtid.y + 1u][gtid.x + 1u];
        uint2 hxy = id.xy / 2u;
        if (hxy.x < gW && hxy.y < gH) {
            if (holdC != 0u) {
                uOutUV[hxy] = tSrcUVA.Load(int3(int2(hxy), 0)).xy;
            } else if (restoreC != 0u) {
                uOutUV[hxy] = tBgUVIn.Load(int3(int2(hxy), 0)).xy;
            }
        }
    }
}

// -----------------------------------------------------------------------------
// 4. CSApplyOpt3Water (4K): binary replacement on water_mask (fg_zone_un bit7)
//    with either hold_film (A) or .djpair base F sidecar (ZERO blending!).
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSApplyOpt3Water(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4 || gWaterMode == 0u) {
        return;
    }
    int2 hxy = int2(id.xy / 2u);
    bool isWater = ((tFgZoneUnA.Load(int3(hxy, 0)) & kBitWaterMask) != 0u);
    if (!isWater) {
        return;
    }

    uint curPack = uFrIdx[id.xy];
    uint seenBit = curPack & kFrFlagSeen;
    uint opt4Bit = curPack & kFrFlagOpt4Unconf;

    if (gWaterMode == 2u) {
        // hold_film: direct copy from closest film frame A.
        uOutY[id.xy] = tSrcYA.Load(int3(int2(id.xy), 0));
        if ((id.x & 1u) == 0u && (id.y & 1u) == 0u) {
            uOutUV[hxy] = tSrcUVA.Load(int3(hxy, 0)).xy;
        }
        if (gWriteP4 != 0u) {
            uP4Out[id.xy] = float2(id.xy) + 0.5f;
        }
        uint flatSelf = id.y * gW4 + id.x;
        uFrIdx[id.xy] = PackFrIdx(flatSelf, 0u, seenBit | opt4Bit | kFrFlagWaterReplaced);
    } else {
        // BaseF sidecar (.djpair).
        uOutY[id.xy] = tSidecarOF.Load(int3(int2(id.xy), 0));
        if ((id.x & 1u) == 0u && (id.y & 1u) == 0u) {
            uOutUV[hxy] = tSidecarCF.Load(int3(hxy, 0)).xy;
        }
        if (gWriteP4 != 0u) {
            uP4Out[id.xy] = float2(-1.0f, -1.0f);
        }
        uint frMeta = tSidecarFrF.Load(int3(int2(id.xy), 0));
        uint fSlot = frMeta & 0x3u;
        bool fUnsure = ((frMeta & 0x80u) != 0u);
        uint idxRaw = tSidecarIdxF.Load(int3(int2(id.xy), 0));
        bool idxInv = (idxRaw == 0xFFFFFFFFu) || (idxRaw >= gW4 * gH4);
        uint flags = seenBit | opt4Bit | kFrFlagWaterReplaced
            | (fUnsure ? kFrFlagWaterUnsure : 0u)
            | (idxInv ? kFrFlagIdxInvalid : 0u);
        uFrIdx[id.xy] = PackFrIdx(idxInv ? 0u : idxRaw, fSlot, flags);
    }
}
