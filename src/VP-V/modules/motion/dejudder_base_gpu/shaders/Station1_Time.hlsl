// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station1_Time.hlsl — Station 1 GPU helpers:
//   - CSBuildHalfFrame: builds half-res YUV I_half (R16G16B16A16_UNORM) matching ops.py:half_frame
//     (standalone stand-in for skeleton product kP1HalfLuma).
//   - CSPassthroughCopy: diagnostic passthrough copy (normal Stage B B0 passthrough uses CopyResource).

#include "Coord.hlsli"

cbuffer Station1Params : register(b0) {
    uint gW4;
    uint gH4;
    uint gW;
    uint gH;
};

Texture2D<float> tSrcY : register(t0);
Texture2D<float2> tSrcUV : register(t1);

// Internal intermediate UNORM buffer (not final 10-bit quantized output).
RWTexture2D<unorm float4> uHalfYuv : register(u0);
RWTexture2D<unorm float> uOutY : register(u1);
RWTexture2D<unorm float2> uOutUV : register(u2);

[numthreads(8, 8, 1)]
void CSBuildHalfFrame(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    int2 c00 = int2(id.x * 2u, id.y * 2u);
    int2 max4 = int2(int(gW4) - 1, int(gH4) - 1);
    float y00 = tSrcY.Load(int3(clamp(c00, int2(0, 0), max4), 0));
    float y10 = tSrcY.Load(int3(clamp(c00 + int2(1, 0), int2(0, 0), max4), 0));
    float y01 = tSrcY.Load(int3(clamp(c00 + int2(0, 1), int2(0, 0), max4), 0));
    float y11 = tSrcY.Load(int3(clamp(c00 + int2(1, 1), int2(0, 0), max4), 0));
    float yMean = (y00 + y10 + y01 + y11) / 4.0f;
    float2 uv = tSrcUV.Load(int3(int2(id.xy), 0)).xy;
    uHalfYuv[id.xy] = float4(yMean, uv.x, uv.y, 1.0f);
}

[numthreads(8, 8, 1)]
void CSPassthroughCopy(uint3 id : SV_DispatchThreadID) {
    if (id.x < gW4 && id.y < gH4) {
        uOutY[id.xy] = tSrcY.Load(int3(int2(id.xy), 0));
    }
    if (id.x < gW && id.y < gH) {
        uOutUV[id.xy] = tSrcUV.Load(int3(int2(id.xy), 0)).xy;
    }
}
