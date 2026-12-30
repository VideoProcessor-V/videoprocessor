// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station7_LimitsTelemetry.hlsl — Stage B Pass B4:
//   1. Picture border & black-bar enforcement:
//      - opt2_black_bar ON: active-box clamped re-fetch (fetch_clamped / cub_clamped) so nothing
//        is taken from a bar, plus canonical still-bar strip lock (0 ULP, straddling chroma blend).
//      - opt2_black_bar OFF & barp > 0: exact L12 bar lock from A (0 ULP).
//   2. Parallel shared-memory reduction of 12 uint32 post-decision unsure counters
//      -> exact would_need_fallback_pct + 10-component unified doubt breakdown matching
//      station7_limits_checks.py (lines 31-402) bit-for-bit.

#include "Access.hlsli"

// Exact midpoint of binary {0, 1} block-matcher trust map (station7_limits_checks.py:MATCHER_TRUST_MID).
static const float kMatcherTrustMid = 0.5f;

cbuffer Station7Params : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
    uint gUseOpt2;         // opt2_black_bar switch
    uint gHasL12Bar;       // 1 when !gUseOpt2 && barp > 0
    uint gAvailMask;       // available candidate masks bit0..3
    uint gHasAgreeBad;     // 1 when Stage B bg_frame_agreement ran on >= 3 candidates
    int4 gBarBox4;         // (x0, y0, x1, y1) active 4K box
    uint gUseRepaired;     // 1 when motion_source == Repaired
    uint gRepValidMask;    // bit0..3 set when slot has valid rep_flags uploaded
    uint gCellTrustMask;   // bit0..3 set when slot has live Station 2 cellF/cellG trust uploaded
    uint gWaterHoldFilm;   // 1 when opt3_water_alone is active in hold_film mode
    uint gWC;              // cell grid width (W / 4)
    uint gHC;              // cell grid height (H / 4)
    uint gRepHasUnMarkMask; // bit0..3 set when slot rep_flags carries explicit rep.un_mark (suppress kBitRepUnScene fallback)
    uint gDoubtValidMask;   // bit0..3 set when slot has valid doubt_flags uploaded
    uint gWriteP4;          // 1 when parity p4 dump UAV (u2) is bound during CSBarClampLockLuma
    uint gPad7_0;
    uint gPad7_1;
    uint gPad7_2;
};

// Source 4-slot raw planes for active-box clamped re-fetch (non-overlapping t0..t29!).
Texture2D<float> tSrcY0 : register(t0);
Texture2D<float> tSrcY1 : register(t1);
Texture2D<float> tSrcY2 : register(t2);
Texture2D<float> tSrcY3 : register(t3);
Texture2D<float> tBarRefY : register(t4);

Texture2D<float2> tSrcUV0 : register(t11);
Texture2D<float2> tSrcUV1 : register(t12);
Texture2D<float2> tSrcUV2 : register(t13);
Texture2D<float2> tSrcUV3 : register(t14);
Texture2D<float2> tBarRefUV : register(t15);
Texture2D<float2> tSnapUV : register(t16);   // snapshot SRV of ActiveOutUV (zero typed UAV load!)

// Masks for L12 bar and Station 7 unified 10-source doubt telemetry.
Texture2D<uint> tMask0 : register(t5);       // A fg_zone_un (bit0=fg, bit2=un, bit3=bar, bit4=unk)
Texture2D<uint> tMask1 : register(t6);       // B fg_zone_un
Texture2D<uint> tMask2 : register(t7);       // K fg_zone_un
Texture2D<uint> tMask3 : register(t8);       // N fg_zone_un
Texture2D<uint> tFg4PreA : register(t9);     // A fg4_pre_pull (bit2=hook_unsure4, bit4=undecided_order4)
Texture2D<uint> tFrIdxIn : register(t10);    // final packed fr_idx

Texture2D<uint> tAgreeBad : register(t17);   // Stage B bg_frame_agreement half-res bad bits
Texture2D<uint> tDoubt0 : register(t18);     // A doubt_flags (R8_UINT half-res)
Texture2D<uint> tDoubt1 : register(t19);     // B doubt_flags
Texture2D<uint> tDoubt2 : register(t20);     // K doubt_flags
Texture2D<uint> tDoubt3 : register(t21);     // N doubt_flags
Texture2D<uint> tRepFlags0 : register(t22);  // A rep_flags (R8_UINT half-res)
Texture2D<uint> tRepFlags1 : register(t23);  // B rep_flags
Texture2D<uint> tRepFlags2 : register(t24);  // K rep_flags
Texture2D<uint> tRepFlags3 : register(t25);  // N rep_flags
Texture2D<float4> tCellTrust0 : register(t26); // A cellF (slot 0: pair k tf in .w)
Texture2D<float4> tCellTrust1 : register(t27); // B cellG (slot 1: pair k tg in .w)
Texture2D<float4> tCellTrust2 : register(t28); // K cellF (slot 2: pair k-1 tf in .w)
Texture2D<float4> tCellTrust3 : register(t29); // N cellG (slot 3: pair k+1 tg in .w)

RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<unorm float2> uOutUV : register(u0);
RWTexture2D<uint> uFrIdx : register(u1);
RWTexture2D<float2> uP4Out : register(u2);       // optional parity p4 dump (bound only when gWriteP4!=0)

// 12 uint32 counters:
//   [0]  active_px
//   [1]  unsure_union_px
//   [2]  bg_unseen_px
//   [3]  bg_un_used_px
//   [4]  fg_unk_used_px
//   [5]  opt4_unconf_px
//   [6]  hook_unsure_px
//   [7]  opt3_water_unsure_px
//   [8]  matcher_trust_low_px
//   [9]  odd_frame_disagree_px
//   [10] undecided_order_px
//   [11] repaired_unknown_px
RWStructuredBuffer<uint> uCounters : register(u0);

bool IsBar4Pixel(int2 xy4) {
    bool isBar = false;
    if (gUseOpt2 != 0u) {
        isBar = (xy4.x < gBarBox4.x) || (xy4.x >= gBarBox4.z)
            || (xy4.y < gBarBox4.y) || (xy4.y >= gBarBox4.w);
    } else if (gHasL12Bar != 0u) {
        isBar = ((tMask0.Load(int3(xy4 >> 1, 0)) & kBitBar) != 0u);
    }
    return isBar;
}

float LoadSrcYClamped(uint slot, int2 p) {
    int3 q = int3(p, 0);
    float v = 0.0f;
    if (slot == 0u)      v = tSrcY0.Load(q);
    else if (slot == 1u) v = tSrcY1.Load(q);
    else if (slot == 2u) v = tSrcY2.Load(q);
    else                 v = tSrcY3.Load(q);
    return v;
}

// -----------------------------------------------------------------------------
// 1a. CSBarClampLockLuma (4K): enforces opt2 active-box clamp + canonical bar lock
//     or L12 bar lock (0 ULP on bar strips).
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSBarClampLockLuma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 xy4 = int2(id.xy);
    uint packed = uFrIdx[id.xy];

    if (gUseOpt2 != 0u) {
        bool hasBar = (gBarBox4.x > 0 || gBarBox4.y > 0
            || gBarBox4.z < int(gW4) || gBarBox4.w < int(gH4));
        if (!hasBar) {
            return;
        }
        bool inBar = IsBar4Pixel(xy4);
        if (inBar) {
            uOutY[id.xy] = tBarRefY.Load(int3(xy4, 0));
            // Locked bar pixels clear kFrFlagOpt4Unconf (opt4_unsure.py:1286-1287).
            uFrIdx[id.xy] = PackFrIdx(UnpackFlatIdx(packed), 0u, packed & (kFrFlagSeen | kFrFlagIdxInvalid));
            if (gWriteP4 != 0u) {
                uP4Out[id.xy] = float2(xy4) + 0.5f;
            }
            return;
        }
        // Active pixel: if source index touched the bar, re-fetch strictly clamped inside bar_box4.
        uint slot = UnpackSlot(packed);
        uint flatIdx = UnpackFlatIdx(packed);
        bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u) && (flatIdx < gW4 * gH4);
        if (validIdx) {
            int2 srcXY = int2(int(flatIdx % gW4), int(flatIdx / gW4));
            bool fromBar = (srcXY.x < gBarBox4.x) || (srcXY.x >= gBarBox4.z)
                || (srcXY.y < gBarBox4.y) || (srcXY.y >= gBarBox4.w);
            if (fromBar) {
                int lxLo = clamp(gBarBox4.x, 0, int(gW4) - 1);
                int lxHi = max(clamp(gBarBox4.z - 1, 0, int(gW4) - 1), lxLo);
                int lyLo = clamp(gBarBox4.y, 0, int(gH4) - 1);
                int lyHi = max(clamp(gBarBox4.w - 1, 0, int(gH4) - 1), lyLo);
                int2 cl = int2(clamp(srcXY.x, lxLo, lxHi), clamp(srcXY.y, lyLo, lyHi));
                // Re-fetch luma strictly inside bar_box4; leave uFrIdx unchanged to match Python
                // station7_limits_checks.py:489-495 parity.
                uOutY[id.xy] = LoadSrcYClamped(slot, cl);
                if (gWriteP4 != 0u) {
                    uP4Out[id.xy] = float2(cl) + 0.5f;
                }
            }
        }
    } else if (gHasL12Bar != 0u) {
        if ((tMask0.Load(int3(xy4 >> 1, 0)) & kBitBar) != 0u) {
            uOutY[id.xy] = tSrcY0.Load(int3(xy4, 0));
            // Locked bar pixels clear kFrFlagOpt4Unconf (opt4_unsure.py:1286-1287).
            uFrIdx[id.xy] = PackFrIdx(UnpackFlatIdx(packed), 0u, packed & (kFrFlagSeen | kFrFlagIdxInvalid));
            if (gWriteP4 != 0u) {
                uP4Out[id.xy] = float2(xy4) + 0.5f;
            }
        }
    }
}

// -----------------------------------------------------------------------------
// 1b. CSBarClampLockChroma (half-res W x H): active-box clamped cubic re-fetch near
//     bar borders + canonical still bar chroma lock + straddling half-px blend.
// -----------------------------------------------------------------------------
float2 SampleSrcUVClamped(uint slot, int2 dstHalf, int2 dxdy4K, int2 cLo, int2 cHi) {
    float2 v = float2(0.0f, 0.0f);
    if (slot == 0u)      v = SampleCubicChromaCode10(tSrcUV0, dstHalf, dxdy4K, cLo, cHi) * kCode10ToUnorm;
    else if (slot == 1u) v = SampleCubicChromaCode10(tSrcUV1, dstHalf, dxdy4K, cLo, cHi) * kCode10ToUnorm;
    else if (slot == 2u) v = SampleCubicChromaCode10(tSrcUV2, dstHalf, dxdy4K, cLo, cHi) * kCode10ToUnorm;
    else                 v = SampleCubicChromaCode10(tSrcUV3, dstHalf, dxdy4K, cLo, cHi) * kCode10ToUnorm;
    return v;
}

[numthreads(8, 8, 1)]
void CSBarClampLockChroma(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 hxy = int2(id.xy);
    int2 xy4 = hxy * 2;

    if (gUseOpt2 != 0u) {
        bool hasBar = (gBarBox4.x > 0 || gBarBox4.y > 0
            || gBarBox4.z < int(gW4) || gBarBox4.w < int(gH4));
        if (!hasBar) {
            return;
        }
        bool b00 = IsBar4Pixel(xy4);
        bool b10 = IsBar4Pixel(xy4 + int2(1, 0));
        bool b01 = IsBar4Pixel(xy4 + int2(0, 1));
        bool b11 = IsBar4Pixel(xy4 + int2(1, 1));
        int barCnt = (b00 ? 1 : 0) + (b10 ? 1 : 0) + (b01 ? 1 : 0) + (b11 ? 1 : 0);

        if (barCnt == 4) {
            uOutUV[id.xy] = tBarRefUV.Load(int3(hxy, 0)).xy;
            return;
        }

        // Re-fetch active chroma if source touched bar or sits within 4 full-res px of an actual bar border.
        float2 uvCur = tSnapUV.Load(int3(hxy, 0)).xy;
        bool didRefetch = false;
        uint packed = tFrIdxIn.Load(int3(xy4, 0));
        uint slot = UnpackSlot(packed);
        uint flatIdx = UnpackFlatIdx(packed);
        bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u) && (flatIdx < gW4 * gH4);
        if (validIdx) {
            int2 srcXY = int2(int(flatIdx % gW4), int(flatIdx / gW4));
            bool fromBar = (srcXY.x < gBarBox4.x) || (srcXY.x >= gBarBox4.z)
                || (srcXY.y < gBarBox4.y) || (srcXY.y >= gBarBox4.w);
            bool nearBorder = ((gBarBox4.x > 0) && (srcXY.x < gBarBox4.x + 4))
                || ((gBarBox4.z < int(gW4)) && (srcXY.x >= gBarBox4.z - 4))
                || ((gBarBox4.y > 0) && (srcXY.y < gBarBox4.y + 4))
                || ((gBarBox4.w < int(gH4)) && (srcXY.y >= gBarBox4.w - 4));
            if (fromBar || nearBorder) {
                int lxLo = clamp(gBarBox4.x, 0, int(gW4) - 1);
                int lxHi = max(clamp(gBarBox4.z - 1, 0, int(gW4) - 1), lxLo);
                int lyLo = clamp(gBarBox4.y, 0, int(gH4) - 1);
                int lyHi = max(clamp(gBarBox4.w - 1, 0, int(gH4) - 1), lyLo);
                int2 cl4 = int2(clamp(srcXY.x, lxLo, lxHi), clamp(srcXY.y, lyLo, lyHi));

                int cxLo = clamp((gBarBox4.x + 1) >> 1, 0, int(gW) - 1);
                int cxHi = max(clamp((gBarBox4.z >> 1) - 1, 0, int(gW) - 1), cxLo);
                int cyLo = clamp((gBarBox4.y + 1) >> 1, 0, int(gH) - 1);
                int cyHi = max(clamp((gBarBox4.w >> 1) - 1, 0, int(gH) - 1), cyLo);

                uvCur = saturate(SampleSrcUVClamped(
                    slot, hxy, cl4 - xy4, int2(cxLo, cyLo), int2(cxHi, cyHi)));
                didRefetch = true;
            }
        } else {
            // Unassigned/invalid index (e.g. >256-px unfillable hole): clamp to nearest active chroma
            // texel matching opt2_bar.py:739-744.
            int cxLo = clamp((gBarBox4.x + 1) >> 1, 0, int(gW) - 1);
            int cxHi = max(clamp((gBarBox4.z >> 1) - 1, 0, int(gW) - 1), cxLo);
            int cyLo = clamp((gBarBox4.y + 1) >> 1, 0, int(gH) - 1);
            int cyHi = max(clamp((gBarBox4.w >> 1) - 1, 0, int(gH) - 1), cyLo);
            int2 clH = int2(clamp(hxy.x, cxLo, cxHi), clamp(hxy.y, cyLo, cyHi));
            if (clH.x != hxy.x || clH.y != hxy.y) {
                uvCur = tSnapUV.Load(int3(clH, 0)).xy;
                didRefetch = true;
            }
        }

        if (barCnt > 0) {
            float barFrac = float(barCnt) * 0.25f;
            float2 cCode = uvCur * kUnormToCode10;
            float2 straddle = (1.0f - barFrac) * cCode + barFrac * float2(kStudioUvNeutral, kStudioUvNeutral);
            uOutUV[id.xy] = EncodeCode10ToUnorm16Exact(straddle);
        } else if (didRefetch) {
            uOutUV[id.xy] = EncodeUnormToUnorm16Exact(uvCur);
        }
    } else if (gHasL12Bar != 0u) {
        if ((tMask0.Load(int3(hxy, 0)) & kBitBar) != 0u) {
            uOutUV[id.xy] = tSrcUV0.Load(int3(hxy, 0)).xy;
        }
    }
}

// -----------------------------------------------------------------------------
// 2. CSReduceUnsureCounters (16x16 threadgroups): exact post-decision unsure
//    counters matching station7_limits_checks.py:_compute_post_decision_unsure_mask
//    across ALL 10 unified doubt sources + union (strictly excluding black bars).
// -----------------------------------------------------------------------------
groupshared uint sGrpCounters[12];

uint LoadSlotMask(uint slot, int2 hxy) {
    int3 p = int3(hxy, 0);
    uint m = 0u;
    if (slot == 0u)      m = tMask0.Load(p);
    else if (slot == 1u) m = tMask1.Load(p);
    else if (slot == 2u) m = tMask2.Load(p);
    else                 m = tMask3.Load(p);
    return m;
}

uint LoadSlotDoubt(uint slot, int2 hxy) {
    int3 p = int3(hxy, 0);
    uint d = 0u;
    if (slot == 0u)      d = tDoubt0.Load(p);
    else if (slot == 1u) d = tDoubt1.Load(p);
    else if (slot == 2u) d = tDoubt2.Load(p);
    else                 d = tDoubt3.Load(p);
    return d;
}

uint LoadSlotRepFlags(uint slot, int2 hxy) {
    int3 p = int3(hxy, 0);
    uint rf = 0u;
    if (slot == 0u)      rf = tRepFlags0.Load(p);
    else if (slot == 1u) rf = tRepFlags1.Load(p);
    else if (slot == 2u) rf = tRepFlags2.Load(p);
    else                 rf = tRepFlags3.Load(p);
    return rf;
}

float LoadSlotCellTrust(uint slot, int2 cellXY) {
    float tr = 1.0f;
    if (slot == 0u)      tr = LoadMatcherCellTrust(tCellTrust0, cellXY);
    else if (slot == 1u) tr = LoadMatcherCellTrust(tCellTrust1, cellXY);
    else if (slot == 2u) tr = LoadMatcherCellTrust(tCellTrust2, cellXY);
    else                 tr = LoadMatcherCellTrust(tCellTrust3, cellXY);
    return tr;
}

[numthreads(16, 16, 1)]
void CSReduceUnsureCounters(uint3 id : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx < 12u) {
        sGrpCounters[gidx] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x < gW4 && id.y < gH4) {
        int2 xy4 = int2(id.xy);
        bool active = !IsBar4Pixel(xy4);
        if (active) {
            uint packed = tFrIdxIn.Load(int3(xy4, 0));
            uint slot = UnpackSlot(packed);
            bool seen = HasFlag(packed, kFrFlagSeen);
            bool pastedFg = HasFlag(packed, kFrFlagPastedFg);
            bool waterRepl = HasFlag(packed, kFrFlagWaterReplaced);
            bool waterUnsure = HasFlag(packed, kFrFlagWaterUnsure);
            bool opt4Unconf = HasFlag(packed, kFrFlagOpt4Unconf);
            uint flatIdx = UnpackFlatIdx(packed);
            bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u) && (flatIdx < gW4 * gH4);
            bool l12Owned = (!waterRepl) && validIdx;
            bool trustValid = validIdx && !(waterRepl && (gWaterHoldFilm != 0u));
            bool slotAvail = validIdx && ((gAvailMask & (1u << slot)) != 0u);

            int2 srcHalf = int2(0, 0);
            uint srcDoubt = 0u;
            if (slotAvail) {
                srcHalf = int2(int((flatIdx % gW4) >> 1), int((flatIdx / gW4) >> 1));
                if ((gDoubtValidMask & (1u << slot)) != 0u) {
                    srcDoubt = LoadSlotDoubt(slot, srcHalf);
                }
            }

            uint fg4PreA = tFg4PreA.Load(int3(xy4, 0));

            // 1. Exposed unseen background holes
            bool bgUnseen = (!seen) && (!pastedFg) && (!waterRepl);
            // 2. Covered-everywhere unsure background (C.un) referenced in drawn background
            bool bgUnUsed = false;
            // 3. Foreground pixels with no finite match on either neighbour (C.unk & C.fg) actually pasted
            bool fgUnkUsed = false;
            if (l12Owned && slotAvail) {
                uint srcMask = LoadSlotMask(slot, srcHalf);
                if (!pastedFg) {
                    bgUnUsed = ((srcMask & kBitUn) != 0u);
                } else if (slot <= 1u) {
                    fgUnkUsed = ((srcMask & kBitUnk) != 0u) && ((srcMask & kBitFg) != 0u);
                }
            }

            // 4. Matcher trust < 0.5 at drawn source pixel (skips hold_film water pixels)
            bool matcherTrustLow = false;
            if (trustValid && slotAvail) {
                if ((srcDoubt & kBitDoubtMatcherTrustLow) != 0u) {
                    matcherTrustLow = true;
                }
                if (((gCellTrustMask & (1u << slot)) != 0u) && (gWC > 0u) && (gHC > 0u)) {
                    int2 cellXY = clamp(srcHalf >> 2, int2(0, 0), int2(int(gWC) - 1, int(gHC) - 1));
                    float tr = LoadSlotCellTrust(slot, cellXY);
                    if (tr < kMatcherTrustMid || IsNonFiniteF32(tr)) {
                        matcherTrustLow = true;
                    }
                }
            }

            // 5. Odd-frame disagreement votes from Station 5 bg_frame_agreement
            bool oddFrameDisagree = false;
            if ((gHasAgreeBad != 0u) && (!pastedFg) && (!waterRepl)) {
                oddFrameDisagree = (tAgreeBad.Load(int3(xy4 >> 1, 0)) != 0u);
            }

            // 6. Undecided front/behind order (4K hook/fold marks + half-res owner-map |q|<0.3 / |D|<0.3)
            bool undecidedOrder = ((fg4PreA & kBitUndecidedOrder4) != 0u);
            if (l12Owned && slotAvail && (slot <= 1u)) {
                if ((srcDoubt & kBitDoubtUndecidedOrder) != 0u) {
                    undecidedOrder = true;
                }
            }

            // 7. Repaired motion "unknown" marks whenever motion_source == Repaired
            bool repairedUnknown = false;
            if ((gUseRepaired != 0u) && l12Owned && slotAvail) {
                if ((srcDoubt & kBitDoubtRepairedUnknown) != 0u) {
                    repairedUnknown = true;
                }
                if ((gRepValidMask & (1u << slot)) != 0u) {
                    uint rf = LoadSlotRepFlags(slot, srcHalf);
                    if ((gRepHasUnMarkMask & (1u << slot)) != 0u) {
                        if ((rf & kBitRepUnMark) != 0u) {
                            repairedUnknown = true;
                        }
                    } else if ((rf & kBitRepUnScene) != 0u) {
                        repairedUnknown = true;
                    }
                }
            }

            // 8. Option 4 unconfirmed foreground patches (opt4Unconf)
            // 9. Station 3/4 hook unsure marks (4K fg4PreA bit2 + per-cut half-res doubt_flags bit3)
            bool hookUnsure = ((fg4PreA & kBitHookUnsure4) != 0u);
            if (l12Owned && slotAvail && (slot <= 1u)) {
                if ((srcDoubt & kBitDoubtHookUnsure) != 0u) {
                    hookUnsure = true;
                }
            }

            // 10. Option 3 water-replaced unsure pixels (waterUnsure)

            bool anyUnsure = bgUnseen || bgUnUsed || fgUnkUsed || opt4Unconf || hookUnsure || waterUnsure
                || matcherTrustLow || oddFrameDisagree || undecidedOrder || repairedUnknown;

            InterlockedAdd(sGrpCounters[0], 1u);
            if (anyUnsure)        InterlockedAdd(sGrpCounters[1], 1u);
            if (bgUnseen)         InterlockedAdd(sGrpCounters[2], 1u);
            if (bgUnUsed)         InterlockedAdd(sGrpCounters[3], 1u);
            if (fgUnkUsed)        InterlockedAdd(sGrpCounters[4], 1u);
            if (opt4Unconf)       InterlockedAdd(sGrpCounters[5], 1u);
            if (hookUnsure)       InterlockedAdd(sGrpCounters[6], 1u);
            if (waterUnsure)      InterlockedAdd(sGrpCounters[7], 1u);
            if (matcherTrustLow)  InterlockedAdd(sGrpCounters[8], 1u);
            if (oddFrameDisagree) InterlockedAdd(sGrpCounters[9], 1u);
            if (undecidedOrder)   InterlockedAdd(sGrpCounters[10], 1u);
            if (repairedUnknown)  InterlockedAdd(sGrpCounters[11], 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (gidx < 12u && sGrpCounters[gidx] > 0u) {
        InterlockedAdd(uCounters[gidx], sGrpCounters[gidx]);
    }
}
