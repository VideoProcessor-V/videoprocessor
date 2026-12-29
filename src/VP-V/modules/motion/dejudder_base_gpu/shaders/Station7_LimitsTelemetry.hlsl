// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station7_LimitsTelemetry.hlsl — Stage B Pass B4:
//   1. Picture border & black-bar enforcement:
//      - opt2_black_bar ON: active-box clamped re-fetch (fetch_clamped / cub_clamped) so nothing
//        is taken from a bar, plus canonical still-bar strip lock (0 ULP, straddling chroma blend).
//      - opt2_black_bar OFF & barp > 0: exact L12 bar lock from A (0 ULP).
//   2. Parallel shared-memory reduction of 8 uint32 post-decision unsure counters
//      -> exact would_need_fallback_pct + 6-component breakdown matching station7_limits_checks.py.

#include "Access.hlsli"

cbuffer Station7Params : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
    uint gUseOpt2;         // opt2_black_bar switch
    uint gHasL12Bar;       // 1 when !gUseOpt2 && barp > 0
    uint gAvailMask;       // available candidate masks bit0..3
    uint gPad0;
    int4 gBarBox4;         // (x0, y0, x1, y1) active 4K box
};

// Source 4-slot raw planes for active-box clamped re-fetch (non-overlapping t0..t15!).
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

// Masks for L12 bar and Station 7 unsure telemetry.
Texture2D<uint> tMask0 : register(t5);       // A fg_zone_un (bit0=fg, bit2=un, bit3=bar, bit4=unk)
Texture2D<uint> tMask1 : register(t6);       // B fg_zone_un
Texture2D<uint> tMask2 : register(t7);       // K fg_zone_un
Texture2D<uint> tMask3 : register(t8);       // N fg_zone_un
Texture2D<uint> tFg4PreA : register(t9);     // A fg4_pre_pull (bit2 = hook_unsure4)
Texture2D<uint> tFrIdxIn : register(t10);    // final packed fr_idx

RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<unorm float2> uOutUV : register(u0);
RWTexture2D<uint> uFrIdx : register(u1);

// 8 uint32 counters:
//   [0] active_px
//   [1] unsure_union_px
//   [2] bg_unseen_px
//   [3] bg_un_used_px
//   [4] fg_unk_used_px
//   [5] opt4_unconf_px
//   [6] hook_unsure_px
//   [7] opt3_water_unsure_px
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
            uint flatSelf = id.y * gW4 + id.x;
            uFrIdx[id.xy] = PackFrIdx(flatSelf, 0u, packed & (kFrFlagSeen | kFrFlagOpt4Unconf));
            return;
        }
        // Active pixel: if source index touched the bar, re-fetch strictly clamped inside bar_box4.
        uint slot = UnpackSlot(packed);
        bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u);
        if (validIdx) {
            uint flatIdx = UnpackFlatIdx(packed);
            int2 srcXY = int2(int(flatIdx % gW4), int(flatIdx / gW4));
            bool fromBar = (srcXY.x < gBarBox4.x) || (srcXY.x >= gBarBox4.z)
                || (srcXY.y < gBarBox4.y) || (srcXY.y >= gBarBox4.w);
            if (fromBar) {
                int lxLo = clamp(gBarBox4.x, 0, int(gW4) - 1);
                int lxHi = max(clamp(gBarBox4.z - 1, 0, int(gW4) - 1), lxLo);
                int lyLo = clamp(gBarBox4.y, 0, int(gH4) - 1);
                int lyHi = max(clamp(gBarBox4.w - 1, 0, int(gH4) - 1), lyLo);
                int2 cl = int2(clamp(srcXY.x, lxLo, lxHi), clamp(srcXY.y, lyLo, lyHi));
                uOutY[id.xy] = LoadSrcYClamped(slot, cl);
            }
        }
    } else if (gHasL12Bar != 0u) {
        if ((tMask0.Load(int3(xy4 >> 1, 0)) & kBitBar) != 0u) {
            uOutY[id.xy] = tSrcY0.Load(int3(xy4, 0));
            uint flatSelf = id.y * gW4 + id.x;
            uFrIdx[id.xy] = PackFrIdx(flatSelf, 0u, packed & (kFrFlagSeen | kFrFlagOpt4Unconf));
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
        uint packed = tFrIdxIn.Load(int3(xy4, 0));
        uint slot = UnpackSlot(packed);
        bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u);
        if (validIdx) {
            uint flatIdx = UnpackFlatIdx(packed);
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
            }
        }

        if (barCnt > 0) {
            float barFrac = float(barCnt) * 0.25f;
            float2 cCode = uvCur * kUnormToCode10;
            float2 straddle = (1.0f - barFrac) * cCode + barFrac * float2(kStudioUvNeutral, kStudioUvNeutral);
            uvCur = saturate(straddle * kCode10ToUnorm);
        }
        uOutUV[id.xy] = uvCur;
    } else if (gHasL12Bar != 0u) {
        if ((tMask0.Load(int3(hxy, 0)) & kBitBar) != 0u) {
            uOutUV[id.xy] = tSrcUV0.Load(int3(hxy, 0)).xy;
        }
    }
}

// -----------------------------------------------------------------------------
// 2. CSReduceUnsureCounters (16x16 threadgroups): exact post-decision unsure
//    counters matching station7_limits_checks.py:_compute_post_decision_unsure_mask.
// -----------------------------------------------------------------------------
groupshared uint sGrpCounters[8];

uint LoadSlotMask(uint slot, int2 hxy) {
    int3 p = int3(hxy, 0);
    uint m = 0u;
    if (slot == 0u)      m = tMask0.Load(p);
    else if (slot == 1u) m = tMask1.Load(p);
    else if (slot == 2u) m = tMask2.Load(p);
    else                 m = tMask3.Load(p);
    return m;
}

[numthreads(16, 16, 1)]
void CSReduceUnsureCounters(uint3 id : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx < 8u) {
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
            bool validIdx = !HasFlag(packed, kFrFlagIdxInvalid) && (slot <= 3u);
            bool l12Owned = (!waterRepl) && validIdx;

            bool bgUnseen = (!seen) && (!pastedFg) && (!waterRepl);
            bool bgUnUsed = false;
            bool fgUnkUsed = false;

            if (l12Owned && ((gAvailMask & (1u << slot)) != 0u)) {
                uint flatIdx = UnpackFlatIdx(packed);
                int2 srcHalf = int2(int((flatIdx % gW4) >> 1), int((flatIdx / gW4) >> 1));
                uint srcMask = LoadSlotMask(slot, srcHalf);
                if (!pastedFg) {
                    bgUnUsed = ((srcMask & kBitUn) != 0u);
                } else if (slot <= 1u) {
                    fgUnkUsed = ((srcMask & kBitUnk) != 0u) && ((srcMask & kBitFg) != 0u);
                }
            }

            bool hookUnsure = ((tFg4PreA.Load(int3(xy4, 0)) & kBitHookUnsure4) != 0u);
            bool anyUnsure = bgUnseen || bgUnUsed || fgUnkUsed || opt4Unconf || hookUnsure || waterUnsure;

            InterlockedAdd(sGrpCounters[0], 1u);
            if (anyUnsure)    InterlockedAdd(sGrpCounters[1], 1u);
            if (bgUnseen)     InterlockedAdd(sGrpCounters[2], 1u);
            if (bgUnUsed)     InterlockedAdd(sGrpCounters[3], 1u);
            if (fgUnkUsed)    InterlockedAdd(sGrpCounters[4], 1u);
            if (opt4Unconf)   InterlockedAdd(sGrpCounters[5], 1u);
            if (hookUnsure)   InterlockedAdd(sGrpCounters[6], 1u);
            if (waterUnsure)  InterlockedAdd(sGrpCounters[7], 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (gidx < 8u && sGrpCounters[gidx] > 0u) {
        InterlockedAdd(uCounters[gidx], sGrpCounters[gidx]);
    }
}
