// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Coord.hlsli — Single source of truth for coordinate transforms, manual FP32 bilinear
// sampling, cubic chroma interpolation, 2-copy B-spline prefilter decoding, and 32-bit
// packed fr_idx helpers across Stations 1..7.
//
// Coordinate Contract (Design C Section 7 — zero-offset invariant):
//   - Full-res pixel (x4, y4) has center (x4 + 0.5, y4 + 0.5)
//     which in half-res space is ((x4 + 0.5) * 0.5, (y4 + 0.5) * 0.5).
//   - Half-res pixel (xh, yh) has center (xh + 0.5, yh + 0.5).
//   - Stride-S cell (xc, yc) has center (xc + 0.5) * S.
//   - Bilinear UV (align_corners=False) is coord / dim.
//   - Discrete integer lookup ALWAYS uses clamp(int2(floor(coord)), 0, dim - 1)
//     — NEVER int2(coord) truncation toward zero, NEVER id.xy * k cross-grid point loads.

#ifndef DJBASE_GPU_COORD_HLSLI
#define DJBASE_GPU_COORD_HLSLI

// IEEE-754 float32 NaN / non-finite bitmask checks.
// Safe under FXC /WX without /Gis (avoids error X3577 on isnan/isinf).
bool IsNaNF32(float x) {
    return (asuint(x) & 0x7FFFFFFFu) > 0x7F800000u;
}

bool IsNonFiniteF32(float x) {
    return (asuint(x) & 0x7F800000u) == 0x7F800000u;
}

bool AnyNonFiniteF32(float2 v) {
    return IsNonFiniteF32(v.x) || IsNonFiniteF32(v.y);
}

// 10-bit code [0..1023] stored MSB-aligned (code10 * 64) in R16_UNORM / R16G16_UNORM.
// Exact 0 ULP round-trip for every 10-bit integer code while retaining 6 fractional bits.
static const float kUnormToCode10 = 65535.0f / 64.0f;
static const float kCode10ToUnorm = 64.0f / 65535.0f;

// Exact IEEE-754 round-to-nearest-even UNORM16 pre-rounding encoders.
// Neutralizes hardware SUST UNORM16 packer bias (e.g. NVIDIA Ampere rounding .52 down)
// while preserving bit-exact 0 ULP round-trip on integer R16_UNORM texel copies.
float EncodeCode10ToUnorm16Exact(float code10) {
    float safe = IsNonFiniteF32(code10) ? 0.0f : code10;
    return saturate(round(safe * 64.0f) * (1.0f / 65535.0f));
}

float2 EncodeCode10ToUnorm16Exact(float2 code10) {
    float2 safe = float2(
        IsNonFiniteF32(code10.x) ? 0.0f : code10.x,
        IsNonFiniteF32(code10.y) ? 0.0f : code10.y);
    return saturate(round(safe * 64.0f) * (1.0f / 65535.0f));
}

float EncodeUnormToUnorm16Exact(float u) {
    float safe = IsNonFiniteF32(u) ? 0.0f : u;
    return saturate(round(saturate(safe) * 65535.0f) * (1.0f / 65535.0f));
}

float2 EncodeUnormToUnorm16Exact(float2 u) {
    float2 safe = float2(
        IsNonFiniteF32(u.x) ? 0.0f : u.x,
        IsNonFiniteF32(u.y) ? 0.0f : u.y);
    return saturate(round(saturate(safe) * 65535.0f) * (1.0f / 65535.0f));
}

// Exact IEEE-754 round-to-nearest-even SNORM16 pre-rounding encoders.
// Neutralizes hardware SUST SNORM16 packer bias (matching EncodeCode10ToUnorm16Exact).
float2 EncodeSnorm16Exact(float2 s) {
    float2 safe = float2(
        IsNonFiniteF32(s.x) ? 0.0f : s.x,
        IsNonFiniteF32(s.y) ? 0.0f : s.y);
    return round(clamp(safe, -1.0f, 1.0f) * 32767.0f) * (1.0f / 32767.0f);
}

float4 EncodeSnorm16Exact(float4 s) {
    float4 safe = float4(
        IsNonFiniteF32(s.x) ? 0.0f : s.x,
        IsNonFiniteF32(s.y) ? 0.0f : s.y,
        IsNonFiniteF32(s.z) ? 0.0f : s.z,
        IsNonFiniteF32(s.w) ? 0.0f : s.w);
    return round(clamp(safe, -1.0f, 1.0f) * 32767.0f) * (1.0f / 32767.0f);
}

// 2-copy B-spline SNORM storage law: store (val - 0.5) / 10.0, decode 0.5 + 10.0 * s.
static const float kPrefilterOffset = 0.5f;
static const float kPrefilterScale = 10.0f;
static const float kPrefilterInvScale = 0.1f;

// Photometric channel weights (ops.py: Grid.WT = [1.0, 0.7, 0.7]).
static const float3 kPhotoWT = float3(1.0f, 0.7f, 0.7f);

// 10-bit ITU-R BT.709 studio neutral chroma & black pedestal.
static const float kStudioYBlack = 64.0f;
static const float kStudioUvNeutral = 512.0f;

// Packed 32-bit fr_idx layout (Design C Section 4: 23-bit idx < 2^23 + 9 flags):
//   bits  0..22 : flat full-res index iy * W4 + ix (0 .. 8,388,607)
//   bits 23..25 : source frame slot (0=A, 1=B, 2=K, 3=N, 7=unseen/invalid)
//   bit  26     : seen directly in background before hole fill
//   bit  27     : pasted_fg (foreground thing pasted on top)
//   bit  28     : water_replaced (opt3 binary replacement)
//   bit  29     : water_unsure (opt3 F unsure/beside mark)
//   bit  30     : opt4_unconf (opt4 unconfirmed foreground mark)
//   bit  31     : idx_invalid (1 when flat index is invalid / -1)
static const uint kFrIdxMask = 0x007FFFFFu;
static const uint kFrSlotShift = 23u;
static const uint kFrSlotMask = 0x7u;
static const uint kFrSlotInvalid = 7u;
static const uint kFrFlagSeen = 1u << 26;
static const uint kFrFlagPastedFg = 1u << 27;
static const uint kFrFlagWaterReplaced = 1u << 28;
static const uint kFrFlagWaterUnsure = 1u << 29;
static const uint kFrFlagOpt4Unconf = 1u << 30;
static const uint kFrFlagIdxInvalid = 1u << 31;

// fg_zone_un R8_UINT bit flags.
static const uint kBitFg = 1u << 0;
static const uint kBitZone = 1u << 1;
static const uint kBitUn = 1u << 2;
static const uint kBitBar = 1u << 3;
static const uint kBitUnk = 1u << 4;
static const uint kBitUnconfFg = 1u << 5;
static const uint kBitRepBgOn = 1u << 6;
static const uint kBitWaterMask = 1u << 7;

// fg4_pre_pull R8_UINT bit flags.
static const uint kBitFg4Pre = 1u << 0;
static const uint kBitFixKnown = 1u << 1;
static const uint kBitHookUnsure4 = 1u << 2;
static const uint kBitOpt4Unconf4 = 1u << 3;
static const uint kBitUndecidedOrder4 = 1u << 4;

// rep_flags R8_UINT bit flags.
static const uint kBitRepOnA = 1u << 0;
static const uint kBitRepOnB = 1u << 1;
static const uint kBitRepUnScene = 1u << 2;
static const uint kBitRepThingIs0 = 1u << 3;
static const uint kBitRepUnMark = 1u << 4;

// doubt_flags R8_UINT bit flags (optional half-res W x H tensor for unified Station 7 telemetry).
static const uint kBitDoubtMatcherTrustLow = 1u << 0;
static const uint kBitDoubtUndecidedOrder  = 1u << 1;
static const uint kBitDoubtRepairedUnknown = 1u << 2;
static const uint kBitDoubtHookUnsure      = 1u << 3;

uint PackFrIdx(uint flatIdx, uint slot, uint flags) {
    return (flatIdx & kFrIdxMask) | ((slot & kFrSlotMask) << kFrSlotShift) | flags;
}

uint UnpackFlatIdx(uint packed) {
    return packed & kFrIdxMask;
}

uint UnpackSlot(uint packed) {
    return (packed >> kFrSlotShift) & kFrSlotMask;
}

bool HasFlag(uint packed, uint flagBit) {
    return (packed & flagBit) != 0u;
}

float2 PixelCenter4K(int2 xy4) {
    return float2(xy4) + 0.5f;
}

float2 PixelCenterHalfFrom4K(int2 xy4) {
    return (float2(xy4) + 0.5f) * 0.5f;
}

float2 PixelCenterHalf(int2 xyh) {
    return float2(xyh) + 0.5f;
}

float2 CellCenter(int2 xyc, float stride) {
    return (float2(xyc) + 0.5f) * stride;
}

float2 CoordToUv(float2 coord, float2 dim) {
    return coord / dim;
}

int2 CoordToIndexClamped(float2 coord, int2 dim) {
    return clamp(int2(floor(coord)), int2(0, 0), dim - int2(1, 1));
}

int FloorDiv2(int v) {
    return v >> 1;
}

bool IsOddInt(int v) {
    return (v & 1) != 0;
}

// Manual FP32 bilinear lookup matching PyTorch grid_sample(mode="bilinear",
// padding_mode="border", align_corners=False) without D3D11 1/256 HW linear quantization.
float2 SampleBilinearFP32_Float2(Texture2D<float4> tex, float2 coord, int2 dim, bool useZW) {
    float2 p = coord - 0.5f;
    int2 p0 = int2(floor(p));
    float2 f = p - float2(p0);
    int2 c00 = clamp(p0, int2(0, 0), dim - 1);
    int2 c10 = clamp(p0 + int2(1, 0), int2(0, 0), dim - 1);
    int2 c01 = clamp(p0 + int2(0, 1), int2(0, 0), dim - 1);
    int2 c11 = clamp(p0 + int2(1, 1), int2(0, 0), dim - 1);

    float4 t00 = tex.Load(int3(c00, 0));
    float4 t10 = tex.Load(int3(c10, 0));
    float4 t01 = tex.Load(int3(c01, 0));
    float4 t11 = tex.Load(int3(c11, 0));

    float2 v00 = useZW ? t00.zw : t00.xy;
    float2 v10 = useZW ? t10.zw : t10.xy;
    float2 v01 = useZW ? t01.zw : t01.xy;
    float2 v11 = useZW ? t11.zw : t11.xy;

    float2 top = lerp(v00, v10, f.x);
    float2 bot = lerp(v01, v11, f.x);
    return lerp(top, bot, f.y);
}

float4 SampleBilinearFP32_Float4(Texture2D<float4> tex, float2 coord, int2 dim) {
    float2 p = coord - 0.5f;
    int2 p0 = int2(floor(p));
    float2 f = p - float2(p0);
    int2 c00 = clamp(p0, int2(0, 0), dim - 1);
    int2 c10 = clamp(p0 + int2(1, 0), int2(0, 0), dim - 1);
    int2 c01 = clamp(p0 + int2(0, 1), int2(0, 0), dim - 1);
    int2 c11 = clamp(p0 + int2(1, 1), int2(0, 0), dim - 1);

    float4 v00 = tex.Load(int3(c00, 0));
    float4 v10 = tex.Load(int3(c10, 0));
    float4 v01 = tex.Load(int3(c01, 0));
    float4 v11 = tex.Load(int3(c11, 0));

    float4 top = lerp(v00, v10, f.x);
    float4 bot = lerp(v01, v11, f.x);
    return lerp(top, bot, f.y);
}

// 5-iteration FP32 fixed-point lookback matching ops.py:back(m, t, grid, n=5).
float2 BackLookback5(Texture2D<float4> motionTex, bool useZW, float2 xyh, float t, int2 halfDim) {
    float2 p = xyh;
    bool ok = !AnyNonFiniteF32(p);
    [unroll]
    for (int iter = 0; iter < 5; ++iter) {
        if (ok) {
            float2 v = SampleBilinearFP32_Float2(motionTex, p, halfDim, useZW);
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
    float2 vFinal = SampleBilinearFP32_Float2(motionTex, p, halfDim, useZW);
    if (AnyNonFiniteF32(vFinal)) {
        float qnan = asfloat(0x7FC00000u);
        return float2(qnan, qnan);
    }
    return xyh - t * vFinal;
}

// Exact (-1, 9, 9, -1)/16 cubic chroma sampler matching ops.py:cub() and opt2_bar.py:cub_clamped().
// Returns UV in 10-bit code units [0..1023].
float2 SampleCubicChromaCode10(
    Texture2D<float2> uvTex,
    int2 dstHalfXY,
    int2 dxdy4K,
    int2 clampLo,
    int2 clampHi) {
    int bx = FloorDiv2(dxdy4K.x);
    int by = FloorDiv2(dxdy4K.y);
    bool fx = IsOddInt(dxdy4K.x);
    bool fy = IsOddInt(dxdy4K.y);
    int xi = dstHalfXY.x + bx;
    int yi = dstHalfXY.y + by;

    static const float kTap[4] = { -0.0625f, 0.5625f, 0.5625f, -0.0625f };
    float2 acc = float2(0.0f, 0.0f);
    [unroll]
    for (int a = 0; a < 4; ++a) {
        float wy = fy ? kTap[a] : ((a == 1) ? 1.0f : 0.0f);
        int yc = clamp(yi + a - 1, clampLo.y, clampHi.y);
        float2 row = float2(0.0f, 0.0f);
        [unroll]
        for (int b = 0; b < 4; ++b) {
            float wx = fx ? kTap[b] : ((b == 1) ? 1.0f : 0.0f);
            int xc = clamp(xi + b - 1, clampLo.x, clampHi.x);
            row += (uvTex.Load(int3(xc, yc, 0)).xy * kUnormToCode10) * wx;
        }
        acc += row * wy;
    }
    return acc;
}

// 2-copy B-spline part-pixel luma fetch (Design C Section 3 & 4).
// Continuous coord `p4` has pixel k centered at k + 0.5 (so pos = p4 - 0.5).
// Exact whole-pixel point load when f < 1e-3 guarantees 0 ULP on integer shifts.
// Returns normalized UNORM [0..1] value.
float SamplePartPixelBSplineYUnorm(
    Texture2D<float> rawY,
    Texture2D<float2> preY,
    SamplerState linearClamp,
    float2 p4,
    int2 dim4) {
    float2 pos = p4 - 0.5f;
    float2 fl = floor(pos);
    float2 f = pos - fl;
    float result = 0.0f;

    if (f.x < 1e-3f && f.y < 1e-3f) {
        int2 q = clamp(int2(fl), int2(0, 0), dim4 - 1);
        result = rawY.Load(int3(q, 0));
    } else if (f.x > 0.999f && f.y < 1e-3f) {
        int2 q = clamp(int2(fl) + int2(1, 0), int2(0, 0), dim4 - 1);
        result = rawY.Load(int3(q, 0));
    } else if (f.x < 1e-3f && f.y > 0.999f) {
        int2 q = clamp(int2(fl) + int2(0, 1), int2(0, 0), dim4 - 1);
        result = rawY.Load(int3(q, 0));
    } else if (f.x > 0.999f && f.y > 0.999f) {
        int2 q = clamp(int2(fl) + int2(1, 1), int2(0, 0), dim4 - 1);
        result = rawY.Load(int3(q, 0));
    } else {
        float2 f2 = f * f;
        float2 f3 = f2 * f;
        float2 g = 1.0f - f;
        float2 w0 = (g * g * g) * (1.0f / 6.0f);
        float2 w1 = 0.5f * f3 - f2 + (2.0f / 3.0f);
        float2 w3 = f3 * (1.0f / 6.0f);
        float2 w2 = 1.0f - w0 - w1 - w3;

        float wx[4] = { w0.x, w1.x, w2.x, w3.x };
        float wy[4] = { w0.y, w1.y, w2.y, w3.y };
        int2 flI = int2(clamp(fl, float2(-2.0f, -2.0f), float2(dim4) + 1.0f));
        int cx[4];
        int cy[4];
        [unroll]
        for (int d = 0; d < 4; ++d) {
            cx[d] = clamp(flI.x + d - 1, 0, dim4.x - 1);
            cy[d] = clamp(flI.y + d - 1, 0, dim4.y - 1);
        }

        // Exact FP32 separable 4x4 prefilter fetch (avoids D3D11 8-bit 1/256 HW bilinear
        // quantization on 10x-scaled R16G16_SNORM prefilter coefficients).
        float2 r = float2(0.0f, 0.0f);
        [unroll]
        for (int j = 0; j < 4; ++j) {
            float2 row = float2(0.0f, 0.0f);
            [unroll]
            for (int i = 0; i < 4; ++i) {
                row += preY.Load(int3(cx[i], cy[j], 0)) * wx[i];
            }
            r += row * wy[j];
        }

        // 2-copy B-spline sharpness blend (Design C Sec. 3): h = (4*f*(1-f))^(3/2) peaks at 1.0
        // at mid-pixel f = 0.5 and vanishes at integer taps f in {0,1}; weight 0.45 keeps k <= 0.90
        // at the 2D center (0.5, 0.5) to blend base copy r.x toward lifted copy r.y without overshoot.
        float2 h = 4.0f * f * g;
        h *= sqrt(max(h, 0.0f));
        float k = 0.45f * (h.x + h.y);
        float decoded = kPrefilterOffset + kPrefilterScale * lerp(r.x, r.y, k);
        result = saturate(decoded);
    }
    return result;
}

// 2-copy B-spline part-pixel chroma fetch (co-sited on even 4K pixels: pos_c = (p4_even - 0.5) * 0.5).
// Returns normalized UNORM [0..1] UV pair.
float2 SamplePartPixelBSplineUVUnorm(
    Texture2D<float2> rawUV,
    Texture2D<float4> preUV,
    SamplerState linearClamp,
    float2 p4Even,
    int2 dimHalf) {
    float2 pos = (p4Even - 0.5f) * 0.5f;
    float2 fl = floor(pos);
    float2 f = pos - fl;
    float2 result = float2(0.0f, 0.0f);

    if (f.x < 1e-3f && f.y < 1e-3f) {
        int2 q = clamp(int2(fl), int2(0, 0), dimHalf - 1);
        result = rawUV.Load(int3(q, 0)).xy;
    } else if (f.x > 0.999f && f.y < 1e-3f) {
        int2 q = clamp(int2(fl) + int2(1, 0), int2(0, 0), dimHalf - 1);
        result = rawUV.Load(int3(q, 0)).xy;
    } else if (f.x < 1e-3f && f.y > 0.999f) {
        int2 q = clamp(int2(fl) + int2(0, 1), int2(0, 0), dimHalf - 1);
        result = rawUV.Load(int3(q, 0)).xy;
    } else if (f.x > 0.999f && f.y > 0.999f) {
        int2 q = clamp(int2(fl) + int2(1, 1), int2(0, 0), dimHalf - 1);
        result = rawUV.Load(int3(q, 0)).xy;
    } else {
        float2 f2 = f * f;
        float2 f3 = f2 * f;
        float2 g = 1.0f - f;
        float2 w0 = (g * g * g) * (1.0f / 6.0f);
        float2 w1 = 0.5f * f3 - f2 + (2.0f / 3.0f);
        float2 w3 = f3 * (1.0f / 6.0f);
        float2 w2 = 1.0f - w0 - w1 - w3;

        float wx[4] = { w0.x, w1.x, w2.x, w3.x };
        float wy[4] = { w0.y, w1.y, w2.y, w3.y };
        int2 flI = int2(clamp(fl, float2(-2.0f, -2.0f), float2(dimHalf) + 1.0f));
        int cx[4];
        int cy[4];
        [unroll]
        for (int d = 0; d < 4; ++d) {
            cx[d] = clamp(flI.x + d - 1, 0, dimHalf.x - 1);
            cy[d] = clamp(flI.y + d - 1, 0, dimHalf.y - 1);
        }

        // Exact FP32 separable 4x4 prefilter fetch (avoids D3D11 8-bit 1/256 HW bilinear
        // quantization on 10x-scaled R16G16B16A16_SNORM prefilter coefficients).
        float4 r = float4(0.0f, 0.0f, 0.0f, 0.0f);
        [unroll]
        for (int j = 0; j < 4; ++j) {
            float4 row = float4(0.0f, 0.0f, 0.0f, 0.0f);
            [unroll]
            for (int i = 0; i < 4; ++i) {
                row += preUV.Load(int3(cx[i], cy[j], 0)) * wx[i];
            }
            r += row * wy[j];
        }

        // 2-copy B-spline sharpness blend (Design C Sec. 3): matches luma kernel above (k <= 0.90 at 2D midpoint).
        float2 h = 4.0f * f * g;
        h *= sqrt(max(h, 0.0f));
        float k = 0.45f * (h.x + h.y);
        float2 decoded = kPrefilterOffset + kPrefilterScale * lerp(r.xy, r.zw, k);
        result = saturate(decoded);
    }
    return result;
}

#endif // DJBASE_GPU_COORD_HLSLI
