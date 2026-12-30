// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station6_Prefilter.hlsl — Stage A Pass A3 (part_pixel_luma = true only):
//   Separable 17-tap (i = -8..+8) 2-copy cubic B-spline prefilter:
//     z = sqrt(3) - 2, n0 = sqrt(3), lifted copy a = 0.1 (t_i = 1.2*w_i - 0.1*(w_{i-1}+w_{i+1})).
//   DC-normalized so sum(W) == 1.0 and sum(T) == 1.0 exactly (zero flat-field drift).
//   Pass H writes full FP32 into transient scratch (zero intermediate quantization).
//   Pass V stores (val - 0.5) / 10.0 into R16G16_SNORM (Y) and R16G16B16A16_SNORM (UV),
//   eliminating g.hlsl's +/-2.0 clipping (max 2D span [-8.32, +9.32] -> [-0.882, +0.882] SNORM).

#include "Coord.hlsli"

cbuffer PrefilterParams : register(b0) {
    uint gW;
    uint gH;
    uint gPad0;
    uint gPad1;
};

// DC-normalized 17-tap causal+anticausal cubic B-spline prefilter weights (i = -8..+8).
static const float kBSplineW[17] = {
     0.000000000f, -0.000171775f,  0.000641072f, -0.002392514f,
     0.008928982f, -0.033323416f,  0.124364681f, -0.464135309f,
     1.732176555f,
    -0.464135309f,  0.124364681f, -0.033323416f,  0.008928982f,
    -0.002392514f,  0.000641072f, -0.000171775f,  0.000000000f
};

static const float kBSplineT[17] = {
     0.000017177f, -0.000270237f,  0.001025715f, -0.003828022f,
     0.014286372f, -0.053317465f,  0.198983490f, -0.742616495f,
     2.171438928f,
    -0.742616495f,  0.198983490f, -0.053317465f,  0.014286372f,
    -0.003828022f,  0.001025715f, -0.000270237f,  0.000017177f
};

Texture2D<float> tRawY : register(t0);
Texture2D<float2> tScratchY : register(t1);
Texture2D<float2> tRawUV : register(t2);
Texture2D<float4> tScratchUV : register(t3);

RWTexture2D<float2> uScratchY : register(u0);
RWTexture2D<snorm float2> uPreY : register(u0);
RWTexture2D<float4> uScratchUV : register(u0);
RWTexture2D<snorm float4> uPreUV : register(u0);

[numthreads(8, 8, 1)]
void CSPrefilterLumaH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int maxX = int(gW) - 1;
    int y = int(id.y);
    float2 acc = float2(0.0f, 0.0f);
    [unroll]
    for (int k = 0; k < 17; ++k) {
        int sx = clamp(int(id.x) + (k - 8), 0, maxX);
        float v = tRawY.Load(int3(sx, y, 0));
        acc.x += v * kBSplineW[k];
        acc.y += v * kBSplineT[k];
    }
    uScratchY[id.xy] = acc;
}

[numthreads(8, 8, 1)]
void CSPrefilterLumaV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int maxY = int(gH) - 1;
    int x = int(id.x);
    float2 acc = float2(0.0f, 0.0f);
    [unroll]
    for (int k = 0; k < 17; ++k) {
        int sy = clamp(int(id.y) + (k - 8), 0, maxY);
        float2 v = tScratchY.Load(int3(x, sy, 0)).xy;
        acc.x += v.x * kBSplineW[k];
        acc.y += v.y * kBSplineT[k];
    }
    uPreY[id.xy] = EncodeSnorm16Exact((acc - kPrefilterOffset) * kPrefilterInvScale);
}

[numthreads(8, 8, 1)]
void CSPrefilterChromaH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int maxX = int(gW) - 1;
    int y = int(id.y);
    float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [unroll]
    for (int k = 0; k < 17; ++k) {
        int sx = clamp(int(id.x) + (k - 8), 0, maxX);
        float2 v = tRawUV.Load(int3(sx, y, 0)).xy;
        acc.xy += v * kBSplineW[k];
        acc.zw += v * kBSplineT[k];
    }
    uScratchUV[id.xy] = acc;
}

[numthreads(8, 8, 1)]
void CSPrefilterChromaV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int maxY = int(gH) - 1;
    int x = int(id.x);
    float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [unroll]
    for (int k = 0; k < 17; ++k) {
        int sy = clamp(int(id.y) + (k - 8), 0, maxY);
        float4 v = tScratchUV.Load(int3(x, sy, 0));
        acc.xy += v.xy * kBSplineW[k];
        acc.zw += v.zw * kBSplineT[k];
    }
    uPreUV[id.xy] = EncodeSnorm16Exact((acc - kPrefilterOffset) * kPrefilterInvScale);
}
