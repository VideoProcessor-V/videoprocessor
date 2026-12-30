// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station6_CutPrep.hlsl — Stage A Pass A4:
//   1. outline_pull (station6_drawing.py:_apply_outline_pull) -> fg4_P / fg4_Q.
//   2. Rim soft-share prep (independent of s):
//      - Speed-adaptive blur width h = clamp(1.5 + |ma|*0.5, 0, 16) -> G (or G_eff for opt5).
//      - Interior mask & Tc pyramid init (filled via Station5_BgMotion pyramid passes).
//      - Colour projection est + along(1,2,4) isophote smoothing -> a_ (R32_FLOAT).
//      - Local foreground min/max bounds for keep (r=3) and opt5_rim_limits cascaded bounds.

#include "Access.hlsli"

cbuffer CutPrepParams : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
    int gRadius;           // morph/box/along step radius
    float gSc;             // noise scale P.s
    float gOpt5Scale;      // opt5_scale (default 1.0)
    float gAlongWd;        // along() width (0.12)
    uint gUseOpt5;         // opt5_rim_limits switch
    uint gUseSoftShare;    // soft_share switch
    uint gReplicatePad;    // 1 = replicate border pad, 0 = zero pad (avg_pool2d)
    uint gSelectStage;     // cascaded bound stage threshold selector (0..3)
    float gRangeLo;        // G band selection lower bound
    float gRangeHi;        // G band selection upper bound
    float gPad0;
    float gPad1;
};

Texture2D<uint> tFg4Pre : register(t0);        // fg4_pre_pull (bit0=fg4, bit1=fix_known)
Texture2D<float> tSrcY : register(t1);         // 4K Y (R16_UNORM)
Texture2D<float2> tSrcUV : register(t2);       // half UV (R16G16_UNORM)
Texture2D<float> tFixY0 : register(t3);        // clean bg Y0 (fix_Y0 or Wo_Y0)
Texture2D<float2> tFixC0 : register(t4);       // clean bg C0 (fix_C0 or Wo_C0)
Texture2D<uint> tFgZoneUn : register(t5);      // half-res fg_zone_un (bit0=fg)
Texture2D<float4> tMaMb : register(t6);        // half-res (ma.xy, mb.xy)
Texture2D<float4> tWork0 : register(t7);       // working RGBA32F / morph / box / Tc
Texture2D<float4> tWork1 : register(t8);       // secondary working buffer
Texture2D<float> tScalar0 : register(t9);      // scalar buffer (est / G / a)
Texture2D<float> tScalar1 : register(t10);     // secondary scalar (G / h)
Texture2D<uint> tWoFrIdx : register(t11);      // Wo fr_idx (bit26 = Wo_seen)
StructuredBuffer<uint> tWTcAny : register(t12); // opt5 non-empty w_tc indicator

RWTexture2D<float4> uOutF4 : register(u0);
RWTexture2D<float4> uOutF4B : register(u1);
RWStructuredBuffer<uint> uWTcAny : register(u2);
RWTexture2D<float> uOutF1 : register(u0);
RWTexture2D<uint> uOutU8 : register(u0);

// -----------------------------------------------------------------------------
// 1. Outline Pull helpers (r = 3 -> 7x7 morph & replicate box, 13x13 zero-padded sums)
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSPullMorph(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 max4 = int2(int(gW4) - 1, int(gH4) - 1);
    int r = gRadius;
    float minVal = 1.0f;
    float maxVal = 0.0f;
    float sumVal = 0.0f;
    float area = float((2 * r + 1) * (2 * r + 1));

    for (int dy = -r; dy <= r; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            int2 p = int2(id.xy) + int2(dx, dy);
            // PyTorch max_pool2d pads with -inf for dilate / +inf for erode; for {0,1}
            // out-of-bounds pixels are ignored in max/min, while G uses replicate pad!
            int2 pRep = clamp(p, int2(0, 0), max4);
            float fRep = ((tFg4Pre.Load(int3(pRep, 0)) & kBitFg4Pre) != 0u) ? 1.0f : 0.0f;
            sumVal += fRep;
            if (p.x >= 0 && p.x <= max4.x && p.y >= 0 && p.y <= max4.y) {
                minVal = min(minVal, fRep);
                maxVal = max(maxVal, fRep);
            }
        }
    }
    float ins = minVal;
    float outMask = 1.0f - maxVal;
    float gVal = sumVal / area;
    uint curBits = tFg4Pre.Load(int3(int2(id.xy), 0));
    float fg0 = ((curBits & kBitFg4Pre) != 0u) ? 1.0f : 0.0f;
    uOutF4[id.xy] = float4(ins, outMask, gVal, fg0);
}

// Separable 13-tap box sums for (P3 * ins, ins) and (P3 * out, out) — zero padded (avg_pool2d).
[numthreads(8, 8, 1)]
void CSPullBoxH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int rad = 2 * gRadius; // 2*3 = 6 -> 13 taps
    int y = int(id.y);
    int w4 = int(gW4);
    float4 sumIn = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 sumOut = float4(0.0f, 0.0f, 0.0f, 0.0f);

    for (int dx = -rad; dx <= rad; ++dx) {
        int sx = int(id.x) + dx;
        if (sx < 0 || sx >= w4) {
            continue;
        }
        float4 morph = tWork0.Load(int3(sx, y, 0));
        float ins = morph.x;
        float outM = morph.y;
        float yCode = tSrcY.Load(int3(sx, y, 0)) * kUnormToCode10;
        float2 uvCode = tSrcUV.Load(int3(sx >> 1, y >> 1, 0)).xy * kUnormToCode10;
        float3 p3 = float3(yCode, uvCode.x, uvCode.y);
        sumIn += float4(p3 * ins, ins);
        sumOut += float4(p3 * outM, outM);
    }
    uOutF4[id.xy] = sumIn;
    uOutF4B[id.xy] = sumOut;
}

[numthreads(8, 8, 1)]
void CSPullBoxVAndProject(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int rad = 2 * gRadius;
    int x = int(id.x);
    int h4 = int(gH4);
    float kArea = float((2 * rad + 1) * (2 * rad + 1));

    float4 sumIn = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 sumOut = float4(0.0f, 0.0f, 0.0f, 0.0f);
    for (int dy = -rad; dy <= rad; ++dy) {
        int sy = int(id.y) + dy;
        if (sy < 0 || sy >= h4) {
            continue;
        }
        sumIn += tWork0.Load(int3(x, sy, 0));
        sumOut += tWork1.Load(int3(x, sy, 0));
    }

    float avgInW = sumIn.w / kArea;
    float avgOutW = sumOut.w / kArea;
    float3 T = (sumIn.xyz / kArea) / max(avgInW, 1e-3f);
    float3 Bout = (sumOut.xyz / kArea) / max(avgOutW, 1e-3f);

    uint preBits = tFg4Pre.Load(int3(int2(id.xy), 0));
    bool kn = ((preBits & kBitFixKnown) != 0u);
    float3 W3 = float3(
        LoadRimWoYCode10(tFixY0, int2(id.xy)),
        LoadRimWoCHalfCode10(tFixC0, int2(id.xy / 2u)));
    float3 B = kn ? W3 : Bout;

    float3 P3 = float3(
        tSrcY.Load(int3(int2(id.xy), 0)) * kUnormToCode10,
        tSrcUV.Load(int3(int2(id.xy / 2u), 0)).xy * kUnormToCode10);

    float3 dd = T - B;
    float n2 = dot(dd * dd, kPhotoWT);
    float e = dot((P3 - B) * dd, kPhotoWT) / max(n2, 1.0f);
    e = saturate(e);

    // Pack (e, gVal, band, 0.0f) into uOutF4[id.xy].
    float gVal = tScalar1.Load(int3(int2(id.xy), 0));
    bool nonFin = AnyNonFiniteF32(T.xy) || IsNonFiniteF32(T.z)
        || AnyNonFiniteF32(B.xy) || IsNonFiniteF32(B.z)
        || AnyNonFiniteF32(P3.xy) || IsNonFiniteF32(P3.z)
        || IsNonFiniteF32(n2) || IsNonFiniteF32(gVal)
        || IsNonFiniteF32(e);
    bool band = !nonFin && (gVal > 0.0f) && (gVal < 1.0f)
        && (avgInW > 0.02f) && (kn || (avgOutW > 0.02f))
        && (sqrt(max(n2, 0.0f)) > 4.0f * gSc);
    if (nonFin) {
        e = 0.0f;
        if (IsNonFiniteF32(gVal)) {
            gVal = 0.0f;
        }
    }

    uOutF4[id.xy] = float4(e, gVal, band ? 1.0f : 0.0f, 0.0f);
}

// Generic along() step (ops.py:along): averages 8-connected neighbors weighted by exp(-((G_nb - G)/wd)^2).
// tScalar0 = current a, tScalar1 = G.
[numthreads(8, 8, 1)]
void CSAlongStep(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 max4 = int2(int(gW4) - 1, int(gH4) - 1);
    int r = gRadius;
    float a0 = tScalar0.Load(int3(int2(id.xy), 0));
    float g0 = tScalar1.Load(int3(int2(id.xy), 0));
    if (IsNonFiniteF32(a0) || IsNonFiniteF32(g0)) {
        uOutF1[id.xy] = 0.0f;
        return;
    }

    static const int2 kN8[8] = {
        int2(-1, -1), int2(0, -1), int2(1, -1),
        int2(-1,  0),              int2(1,  0),
        int2(-1,  1), int2(0,  1), int2(1,  1)
    };

    float z = a0;
    float n = 1.0f;
    [unroll]
    for (int k = 0; k < 8; ++k) {
        int2 p = clamp(int2(id.xy) + kN8[k] * r, int2(0, 0), max4);
        float gn = tScalar1.Load(int3(p, 0));
        float an = tScalar0.Load(int3(p, 0));
        if (IsNonFiniteF32(gn) || IsNonFiniteF32(an)) {
            continue;
        }
        float d = (gn - g0) / max(gAlongWd, 1e-6f);
        float w = exp(-(d * d));
        z += w * an;
        n += w;
    }
    float outVal = z / n;
    uOutF1[id.xy] = IsNonFiniteF32(outVal) ? 0.0f : outVal;
}

// Finalize post-pull fg4_P / fg4_Q (R8_UINT: preserves upper bits, updates bit0 fg4).
[numthreads(8, 8, 1)]
void CSPullFinalize(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    uint preBits = tFg4Pre.Load(int3(int2(id.xy), 0));
    float eSmooth = tScalar0.Load(int3(int2(id.xy), 0));
    bool band = (tWork0.Load(int3(int2(id.xy), 0)).z > 0.5f);
    bool fgNew = band ? (eSmooth > 0.5f) : ((preBits & kBitFg4Pre) != 0u);
    uint outBits = (preBits & ~kBitFg4Pre) | (fgNew ? kBitFg4Pre : 0u);
    uOutU8[id.xy] = outBits;
}

// Copy pre-pull fg4 directly when outline_pull is OFF or has_fix_bg is false.
[numthreads(8, 8, 1)]
void CSCopyFg4Direct(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    uOutU8[id.xy] = tFg4Pre.Load(int3(int2(id.xy), 0));
}

// Extract G scalar channel from CSPullMorph output into scalar texture for CSAlongStep.
[numthreads(8, 8, 1)]
void CSExtractPullFields(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    // gSelectStage == 0 -> extract G from tWork0.z; gSelectStage == 1 -> extract e from tWork0.x.
    float4 v = tWork0.Load(int3(int2(id.xy), 0));
    uOutF1[id.xy] = (gSelectStage == 0u) ? v.z : v.x;
}

// -----------------------------------------------------------------------------
// 2. Separable 4K Box Average (replicate pad) for speed-adaptive G (r = 1, 2, 4, 8, 16)
//    and for !soft_share 5x5 average (r = 2).
// -----------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void CSBoxAvgH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int r = gRadius;
    int maxX = int(gW4) - 1;
    int y = int(id.y);
    float sum = 0.0f;
    for (int dx = -r; dx <= r; ++dx) {
        int sx = int(id.x) + dx;
        if (gReplicatePad != 0u) {
            sx = clamp(sx, 0, maxX);
            float v = tScalar0.Load(int3(sx, y, 0));
            if (!IsNonFiniteF32(v)) {
                sum += v;
            }
        } else if (sx >= 0 && sx <= maxX) {
            float v = tScalar0.Load(int3(sx, y, 0));
            if (!IsNonFiniteF32(v)) {
                sum += v;
            }
        }
    }
    uOutF1[id.xy] = sum / float(2 * r + 1);
}

[numthreads(8, 8, 1)]
void CSBoxAvgV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int r = gRadius;
    int maxY = int(gH4) - 1;
    int x = int(id.x);
    float sum = 0.0f;
    for (int dy = -r; dy <= r; ++dy) {
        int sy = int(id.y) + dy;
        if (gReplicatePad != 0u) {
            sy = clamp(sy, 0, maxY);
            float v = tScalar0.Load(int3(x, sy, 0));
            if (!IsNonFiniteF32(v)) {
                sum += v;
            }
        } else if (sy >= 0 && sy <= maxY) {
            float v = tScalar0.Load(int3(x, sy, 0));
            if (!IsNonFiniteF32(v)) {
                sum += v;
            }
        }
    }
    uOutF1[id.xy] = sum / float(2 * r + 1);
}

// 3x3 dilation of scalar mask (PLAIN_D0["grow"] = 1) for !soft_share exact parity.
[numthreads(8, 8, 1)]
void CSDilateScalar1(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 fullDim = int2(int(gW4), int(gH4));
    float mx = 0.0f;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 p = int2(id.xy) + int2(dx, dy);
            if (p.x >= 0 && p.x < fullDim.x && p.y >= 0 && p.y < fullDim.y) {
                mx = max(mx, tScalar0.Load(int3(p, 0)));
            }
        }
    }
    uOutF1[id.xy] = mx;
}

// Convert fg4_P bit0 into float scalar (0.0 or 1.0) and compute 4K speed width h.
[numthreads(8, 8, 1)]
void CSRimInitFgAndSpeed(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    float g4 = ((tFg4Pre.Load(int3(int2(id.xy), 0)) & kBitFg4Pre) != 0u) ? 1.0f : 0.0f;
    float2 ma = LoadThingMotionHalf(tMaMb, false, int2(id.xy / 2u));
    float mag = AnyNonFiniteF32(ma) ? 0.0f : length(ma);
    float h = min(1.5f + mag * 0.5f, 16.0f);
    // gSelectStage == 0 -> write g4; gSelectStage == 1 -> write h.
    uOutF1[id.xy] = (gSelectStage == 0u) ? g4 : h;
}

// Accumulate speed-selected G across r in {2, 4, 8, 16} (and thin_zone4 max for opt5).
// tScalar0 = boxAvg(g4, r), tScalar1 = h, uOutF1 = G (in-place update).
[numthreads(8, 8, 1)]
void CSRimSelectG(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    float h = tScalar1.Load(int3(int2(id.xy), 0));
    float boxR = tScalar0.Load(int3(int2(id.xy), 0));
    if (gSelectStage == 0u) {
        // First band clears/initializes G.
        uOutF1[id.xy] = (h >= gRangeLo && h < gRangeHi) ? boxR : 0.0f;
    } else if (gSelectStage == 1u) {
        if (h >= gRangeLo && h < gRangeHi) {
            uOutF1[id.xy] = boxR;
        }
    } else {
        // opt5 thin_zone4 boost: G_eff = thin_zone4 ? max(G, G_thin) : G, gated on not_old_bg_4 (opt5_rim.py:164).
        int2 xy4 = int2(id.xy);
        int2 hxy = xy4 >> 1;
        float thinZone = tWork0.Load(int3(hxy, 0)).z;
        if (thinZone > 0.5f) {
            bool notOldBg4 = true;
            if (gUseOpt5 != 0u) {
                bool kn = LoadRimSeen(tWoFrIdx, xy4);
                if (kn) {
                    float scScale = max(gOpt5Scale, 1e-3f);
                    float thrLo = (3.0f / scScale) * gSc;
                    float yCode = tSrcY.Load(int3(xy4, 0)) * kUnormToCode10;
                    float2 pUV = tSrcUV.Load(int3(hxy, 0)).xy * kUnormToCode10;
                    float3 p3 = float3(yCode, pUV.x, pUV.y);
                    float2 wUV = LoadRimWoCHalfCode10(tFixC0, hxy);
                    float3 w3 = float3(LoadRimWoYCode10(tFixY0, xy4), wUV.x, wUV.y);
                    float3 d4 = p3 - w3;
                    float bgDiff4 = sqrt(max(dot(d4 * d4, kPhotoWT), 0.0f));
                    notOldBg4 = (bgDiff4 > thrLo);
                }
            }
            if (notOldBg4) {
                uOutF1[id.xy] = max(uOutF1[id.xy], boxR);
            }
        }
    }
}

// Half-res interior erosion & opt5 thin-structure weights + Tc level-0 pyramid init.
// Outputs:
//   uOutF4  (W x H): (I3_P * w_tc, w_tc) in 10-bit code units for shared Station5 pyramid fill -> Tc.
//   uOutF4B (W x H): (ins2_h, fg_ref_h, thin_zone_h, fg_h) for opt5 rim bounds & G_eff.
groupshared uint sGrpWTcAny;

[numthreads(8, 8, 1)]
void CSRimHalfMasksAndTcInit(uint3 id : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx == 0u) {
        sGrpWTcAny = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x < gW && id.y < gH) {
        int2 halfDim = int2(int(gW), int(gH));
        int2 c = int2(id.xy);
        bool fgC = ((tFgZoneUn.Load(int3(c, 0)) & kBitFg) != 0u);

        // ins2_h = erode(fg, r=2) (5x5), ins1_h = erode(fg, r=1) (3x3).
        bool ins2 = true;
        bool ins1 = true;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                int2 p = c + int2(dx, dy);
                if (p.x < 0 || p.x >= halfDim.x || p.y < 0 || p.y >= halfDim.y) {
                    continue;
                }
                bool f = ((tFgZoneUn.Load(int3(p, 0)) & kBitFg) != 0u);
                if (!f) {
                    ins2 = false;
                    if (abs(dx) <= 1 && abs(dy) <= 1) {
                        ins1 = false;
                    }
                }
            }
        }

        // Half-res I3_P = (2x2 mean Y_P, UV_P) in 10-bit code units.
        int2 c4 = c * 2;
        int2 max4 = int2(int(gW4) - 1, int(gH4) - 1);
        float yMean = (
            tSrcY.Load(int3(clamp(c4, int2(0, 0), max4), 0)) +
            tSrcY.Load(int3(clamp(c4 + int2(1, 0), int2(0, 0), max4), 0)) +
            tSrcY.Load(int3(clamp(c4 + int2(0, 1), int2(0, 0), max4), 0)) +
            tSrcY.Load(int3(clamp(c4 + int2(1, 1), int2(0, 0), max4), 0))) * (0.25f * kUnormToCode10);
        float2 uvCode = tSrcUV.Load(int3(c, 0)).xy * kUnormToCode10;
        float3 i3 = float3(yMean, uvCode.x, uvCode.y);

        float wTc = ins2 ? 1.0f : 0.0f;
        float fgRef = fgC ? 1.0f : 0.0f;
        float thinZone = 0.0f;

        if (gUseOpt5 != 0u) {
            int2 fullDim = int2(int(gW4), int(gH4));
            float scScale = max(gOpt5Scale, 1e-3f);
            float thrLo = (3.0f / scScale) * gSc;
            bool knHSrc = LoadRimSeen2x2All(tWoFrIdx, c, fullDim);
            float3 wh = float3(
                LoadRimWoYHalfMeanCode10(tFixY0, c, fullDim),
                LoadRimWoCHalfCode10(tFixC0, c));
            float3 dH = i3 - wh;
            float bgDiffH = sqrt(max(dot(dH * dH, kPhotoWT), 0.0f));
            bool notOldBgH = (!knHSrc) || (bgDiffH > thrLo);

            // Legacy cov2_h = dilate(ins2, r=3) [7x7] / cov1_h = dilate(ins1, r=2) [5x5].
            // PLANNED FOLLOW-UP (F4-01): Entry #41 (opt5_rim.py connected-body via 8-connected
            // components + r=8 [17x17] near_body_h + 3-tier w_tc fallback using ins1_h * not_old_bg_h)
            // is tracked as a dedicated multi-pass parity follow-up; not ported in this patch.
            bool cov2 = false;
            bool cov1 = false;
            for (int dy = -3; dy <= 3; ++dy) {
                for (int dx = -3; dx <= 3; ++dx) {
                    int2 q = c + int2(dx, dy);
                    if (q.x < 0 || q.x >= halfDim.x || q.y < 0 || q.y >= halfDim.y) {
                        continue;
                    }
                    // Check ins2(q) and ins1(q) locally.
                    bool qIns2 = true;
                    bool qIns1 = true;
                    for (int ky = -2; ky <= 2 && (qIns2 || qIns1); ++ky) {
                        for (int kx = -2; kx <= 2; ++kx) {
                            int2 r = q + int2(kx, ky);
                            if (r.x < 0 || r.x >= halfDim.x || r.y < 0 || r.y >= halfDim.y) continue;
                            if ((tFgZoneUn.Load(int3(r, 0)) & kBitFg) == 0u) {
                                qIns2 = false;
                                if (abs(kx) <= 1 && abs(ky) <= 1) qIns1 = false;
                            }
                        }
                    }
                    if (qIns2) cov2 = true;
                    if (qIns1 && abs(dx) <= 2 && abs(dy) <= 2) cov1 = true;
                }
            }
            wTc = cov2 ? (ins2 ? 1.0f : 0.0f) : (cov1 ? (ins1 ? 1.0f : 0.0f) : ((fgC && notOldBgH) ? 1.0f : 0.0f));
            fgRef = cov1 ? (ins1 ? 1.0f : 0.0f) : ((fgC && notOldBgH) ? 1.0f : 0.0f);
            bool thinC = fgC && !cov2;
            bool thinRealH = thinC && notOldBgH;
            // Store thinRealH in .z and dilate in CSRimThinDilate!
            thinZone = thinRealH ? 1.0f : 0.0f;
            if (wTc > 0.0f) {
                InterlockedOr(sGrpWTcAny, 1u);
            }
        }

        uOutF4[id.xy] = float4(i3 * wTc, wTc);
        uOutF4B[id.xy] = float4(ins2 ? 1.0f : 0.0f, fgRef, thinZone, fgC ? 1.0f : 0.0f);
    }

    GroupMemoryBarrierWithGroupSync();
    if (gidx == 0u && sGrpWTcAny != 0u) {
        InterlockedOr(uWTcAny[0], 1u);
    }
}

// Empty w_tc fallback (opt5_rim.py:149-150): when opt5 leaves no non-zero w_tc anywhere, fall back to fg_hf.
[numthreads(8, 8, 1)]
void CSRimTcFallback(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH || gUseOpt5 == 0u) {
        return;
    }
    if (tWTcAny[0] != 0u) {
        return;
    }
    int2 c = int2(id.xy);
    bool fgC = (tWork0.Load(int3(c, 0)).w > 0.5f);
    float w = fgC ? 1.0f : 0.0f;
    int2 c4 = c * 2;
    int2 max4 = int2(int(gW4) - 1, int(gH4) - 1);
    float yMean = (
        tSrcY.Load(int3(clamp(c4, int2(0, 0), max4), 0)) +
        tSrcY.Load(int3(clamp(c4 + int2(1, 0), int2(0, 0), max4), 0)) +
        tSrcY.Load(int3(clamp(c4 + int2(0, 1), int2(0, 0), max4), 0)) +
        tSrcY.Load(int3(clamp(c4 + int2(1, 1), int2(0, 0), max4), 0))) * (0.25f * kUnormToCode10);
    float2 uvCode = tSrcUV.Load(int3(c, 0)).xy * kUnormToCode10;
    float3 i3 = float3(yMean, uvCode.x, uvCode.y);
    uOutF4[id.xy] = float4(i3 * w, w);
}

// 3x3 dilate of thin_h in .z channel (exact match to max_pool2d(thin_h, 3, 1, 1)).
[numthreads(8, 8, 1)]
void CSRimThinDilate(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 halfDim = int2(int(gW), int(gH));
    float4 base = tWork0.Load(int3(int2(id.xy), 0));
    float anyThin = 0.0f;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 p = int2(id.xy) + int2(dx, dy);
            if (p.x >= 0 && p.x < halfDim.x && p.y >= 0 && p.y < halfDim.y) {
                anyThin = max(anyThin, tWork0.Load(int3(p, 0)).z);
            }
        }
    }
    base.z = anyThin;
    uOutF4[id.xy] = base;
}

// Compute 4K raw est = clamp(dot((P3 - W3) * u2(dd), WT) / max(u2(n2), 1.0), 0, 1)
// and store n2 at half-res inside tWork0->uOutF4B or recompute in finalize.
// Here: tWork0 = Tc (W x H RGBA32F in 10-bit code units), tFixY0 = Wo_Y0, tFixC0 = Wo_C0.
[numthreads(8, 8, 1)]
void CSRimEstInit(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 hxy = int2(id.xy / 2u);
    int2 fullDim = int2(int(gW4), int(gH4));

    float3 Tc = tWork0.Load(int3(hxy, 0)).xyz;
    float woHalfY = LoadRimWoYHalfMeanCode10(tFixY0, hxy, fullDim);
    float2 woC = LoadRimWoCHalfCode10(tFixC0, hxy);
    float3 Wh = float3(woHalfY, woC.x, woC.y);

    float3 dd = Tc - Wh;
    float n2 = dot(dd * dd, kPhotoWT);

    float3 P3 = float3(
        tSrcY.Load(int3(int2(id.xy), 0)) * kUnormToCode10,
        tSrcUV.Load(int3(hxy, 0)).xy * kUnormToCode10);
    float3 W3 = float3(
        LoadRimWoYCode10(tFixY0, int2(id.xy)),
        woC.x, woC.y);

    if (AnyNonFiniteF32(Tc.xy) || IsNonFiniteF32(Tc.z)
        || AnyNonFiniteF32(Wh.xy) || IsNonFiniteF32(Wh.z)
        || AnyNonFiniteF32(P3.xy) || IsNonFiniteF32(P3.z)
        || AnyNonFiniteF32(W3.xy) || IsNonFiniteF32(W3.z)
        || IsNonFiniteF32(n2)) {
        uOutF1[id.xy] = 0.0f;
        return;
    }

    float est = dot((P3 - W3) * dd, kPhotoWT) / max(n2, 1.0f);
    uOutF1[id.xy] = IsNonFiniteF32(est) ? 0.0f : saturate(est);
}

// Finalize 4K rim soft share a_ (R32_FLOAT) for standard L12 soft_share OR opt5_rim_limits.
// tScalar0 = smoothed est (or box5(dilate(fg4)) when !soft_share), tScalar1 = G (or G_eff),
// tWork0 = Tc (W x H), tWoFrIdx = Wo fr_idx (bit26 = Wo_seen).
[numthreads(8, 8, 1)]
void CSRimAlphaFinalize(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 hxy = int2(id.xy / 2u);
    float g4 = ((tFg4Pre.Load(int3(int2(id.xy), 0)) & kBitFg4Pre) != 0u) ? 1.0f : 0.0f;

    if (gUseSoftShare == 0u) {
        float rawBox = tScalar0.Load(int3(int2(id.xy), 0));
        float aBox = IsNonFiniteF32(rawBox) ? 0.0f : saturate(rawBox);
        uOutF1[id.xy] = (aBox > 0.999f) ? 1.0f : aBox;
        return;
    }

    int2 fullDim = int2(int(gW4), int(gH4));
    float3 Tc = tWork0.Load(int3(hxy, 0)).xyz;
    float woHalfY = LoadRimWoYHalfMeanCode10(tFixY0, hxy, fullDim);
    float2 woC = LoadRimWoCHalfCode10(tFixC0, hxy);
    float3 dd = Tc - float3(woHalfY, woC.x, woC.y);
    float sqrtN2 = sqrt(max(dot(dd * dd, kPhotoWT), 0.0f));

    float est = tScalar0.Load(int3(int2(id.xy), 0));
    float G = LoadRimG(tScalar1, int2(id.xy));
    if (AnyNonFiniteF32(Tc.xy) || IsNonFiniteF32(Tc.z)
        || IsNonFiniteF32(woHalfY) || AnyNonFiniteF32(woC)
        || IsNonFiniteF32(sqrtN2) || IsNonFiniteF32(est) || IsNonFiniteF32(G)) {
        uOutF1[id.xy] = g4;
        return;
    }
    bool kn = LoadRimSeen(tWoFrIdx, int2(id.xy));

    float aOut = g4;
    if (gUseOpt5 != 0u) {
        float scScale = max(gOpt5Scale, 1e-3f);
        float deltaA = min(0.35f * scScale, 0.5f);
        float thrLo = (3.0f / scScale) * gSc;
        float thrHi = (5.0f / scScale) * gSc;
        float wEst = (kn ? 1.0f : 0.0f) * saturate((sqrtN2 - thrLo) / max(thrHi - thrLo, 1e-6f));
        float estB = saturate(clamp(est, G - deltaA, G + deltaA));
        float aSrc = saturate(G + wEst * (estB - G));
        aSrc = (G >= 0.999f) ? 1.0f : ((G <= 0.001f) ? 0.0f : aSrc);
        aSrc = (aSrc < 0.03f) ? 0.0f : ((aSrc > 0.97f) ? 1.0f : aSrc);
        aOut = kn ? aSrc : g4;
    } else {
        bool clear = kn && (sqrtN2 > 4.0f * gSc);
        float aSrc = clear ? saturate(clamp(est, G - 0.4f, G + 0.4f)) : g4;
        aSrc = (G >= 0.999f) ? 1.0f : ((G <= 0.001f) ? 0.0f : aSrc);
        aSrc = (aSrc < 0.03f) ? 0.0f : ((aSrc > 0.97f) ? 1.0f : aSrc);
        aOut = aSrc;
    }
    uOutF1[id.xy] = IsNonFiniteF32(aOut) ? g4 : aOut;
}

// -----------------------------------------------------------------------------
// 3. Local Foreground Min/Max Bounds (keep r=3 AND opt5_rim_limits cascaded bounds)
//    Stores (lo, hi, lo_c2, hi_c2) in 10-bit code units (sentinel -1e5 when invalid).
// -----------------------------------------------------------------------------
static const float kBoundNegInf = -1e5f;

// Initialize 4K luma bounds (x = -lo, y = hi) on fg4_P (or opt5 fg_ref_4).
[numthreads(8, 8, 1)]
void CSInitFgBounds4K(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int2 fullDim = int2(int(gW4), int(gH4));
    int2 xy4 = int2(id.xy);
    bool fgC = ((tFg4Pre.Load(int3(xy4, 0)) & kBitFg4Pre) != 0u);
    bool usePx = fgC;
    float yCode = tSrcY.Load(int3(xy4, 0)) * kUnormToCode10;
    if (gUseOpt5 != 0u) {
        bool notOldBg4 = true;
        bool kn = LoadRimSeen(tWoFrIdx, xy4);
        if (kn) {
            float scScale = max(gOpt5Scale, 1e-3f);
            float thrLo = (3.0f / scScale) * gSc;
            int2 hxy = xy4 >> 1;
            float2 pUV = tSrcUV.Load(int3(hxy, 0)).xy * kUnormToCode10;
            float3 p3 = float3(yCode, pUV.x, pUV.y);
            float2 wUV = LoadRimWoCHalfCode10(tFixC0, hxy);
            float3 w3 = float3(LoadRimWoYCode10(tFixY0, xy4), wUV.x, wUV.y);
            float3 d4 = p3 - w3;
            float bgDiff4 = sqrt(max(dot(d4 * d4, kPhotoWT), 0.0f));
            notOldBg4 = (bgDiff4 > thrLo);
        }
        // opt5 fg_ref_4 = cov1_4 ? ins1_4 : (fg4 & not_old_bg_4) (erode 3x3, cov = dilate 5x5 of ins1_4).
        bool ins1 = true;
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            [unroll]
            for (int dx = -1; dx <= 1; ++dx) {
                int2 p = xy4 + int2(dx, dy);
                if (p.x >= 0 && p.x < fullDim.x && p.y >= 0 && p.y < fullDim.y) {
                    if ((tFg4Pre.Load(int3(p, 0)) & kBitFg4Pre) == 0u) ins1 = false;
                }
            }
        }
        bool cov1 = ins1;
        if (!cov1 && fgC) {
            for (int dy = -2; dy <= 2 && !cov1; ++dy) {
                for (int dx = -2; dx <= 2 && !cov1; ++dx) {
                    int2 q = xy4 + int2(dx, dy);
                    if (q.x < 0 || q.x >= fullDim.x || q.y < 0 || q.y >= fullDim.y) continue;
                    bool qIns = true;
                    [unroll]
                    for (int ky = -1; ky <= 1; ++ky) {
                        [unroll]
                        for (int kx = -1; kx <= 1; ++kx) {
                            int2 r = q + int2(kx, ky);
                            if (r.x >= 0 && r.x < fullDim.x && r.y >= 0 && r.y < fullDim.y) {
                                if ((tFg4Pre.Load(int3(r, 0)) & kBitFg4Pre) == 0u) qIns = false;
                            }
                        }
                    }
                    if (qIns) cov1 = true;
                }
            }
        }
        usePx = cov1 ? ins1 : (fgC && notOldBg4);
    }
    // Pack (-lo, hi, 0, 0) so max-pooling both channels gives (-min, max)!
    uOutF4[id.xy] = usePx ? float4(-yCode, yCode, 0.0f, 0.0f)
                         : float4(kBoundNegInf, kBoundNegInf, kBoundNegInf, kBoundNegInf);
}

// Initialize half-res chroma bounds (-lo_u, hi_u, -lo_v, hi_v) on opt5 fg_ref_h.
[numthreads(8, 8, 1)]
void CSInitFgBoundsHalfUV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    bool usePx = (tWork0.Load(int3(int2(id.xy), 0)).y > 0.5f);
    float2 uvCode = tSrcUV.Load(int3(int2(id.xy), 0)).xy * kUnormToCode10;
    uOutF4[id.xy] = usePx ? float4(-uvCode.x, uvCode.x, -uvCode.y, uvCode.y)
                         : float4(kBoundNegInf, kBoundNegInf, kBoundNegInf, kBoundNegInf);
}

// Separable max-pool with constant -1e5 border pad (works at either 4K or half-res via gW4/gH4).
[numthreads(8, 8, 1)]
void CSPoolMaxH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int r = gRadius;
    int w = int(gW4);
    int y = int(id.y);
    float4 best = float4(kBoundNegInf, kBoundNegInf, kBoundNegInf, kBoundNegInf);
    for (int dx = -r; dx <= r; ++dx) {
        int sx = int(id.x) + dx;
        if (sx >= 0 && sx < w) {
            best = max(best, tWork0.Load(int3(sx, y, 0)));
        }
    }
    uOutF4[id.xy] = best;
}

[numthreads(8, 8, 1)]
void CSPoolMaxV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    int r = gRadius;
    int h = int(gH4);
    int x = int(id.x);
    float4 best = float4(kBoundNegInf, kBoundNegInf, kBoundNegInf, kBoundNegInf);
    for (int dy = -r; dy <= r; ++dy) {
        int sy = int(id.y) + dy;
        if (sy >= 0 && sy < h) {
            best = max(best, tWork0.Load(int3(x, sy, 0)));
        }
    }
    uOutF4[id.xy] = best;
}

// Select wider cascaded bound when h >= gRangeLo OR current hi_sel < -5e4 (opt5_rim.py:_cascaded_fg_bounds).
// Ping-pongs cleanly via SRV tWork1 (curSel) + SRV tWork0 (wider) -> write-only UAV uOutF4 (zero typed UAV load).
// gSelectStage == 0 -> 4K luma bounds; gSelectStage == 1 -> half-res chroma bounds (h is constant per 2x2).
[numthreads(8, 8, 1)]
void CSSelectCascadedBounds(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW4 || id.y >= gH4) {
        return;
    }
    float4 wider = tWork0.Load(int3(int2(id.xy), 0));
    float4 curSel = tWork1.Load(int3(int2(id.xy), 0));
    int2 hCoord = (gSelectStage != 0u) ? int2(id.xy * 2u) : int2(id.xy);
    float h = tScalar1.Load(int3(hCoord, 0));
    uOutF4[id.xy] = (h >= gRangeLo || curSel.y < -5e4f) ? wider : curSel;
}
