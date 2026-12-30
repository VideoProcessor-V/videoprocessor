// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Station2_MotionIn.hlsl — Station 2 GPU motion binding and cell->half-res upsampling.
// Uses Coord.hlsli exclusively (align_corners=False, zero cross-grid id.xy*k point loads).

#include "Coord.hlsli"

cbuffer Station2Params : register(b0) {
    uint gWC;
    uint gHC;
    uint gW;
    uint gH;
    uint gMirrorSwap; // 1 when Station 1 mirrored time (swaps forward/backward channels)
    uint gHasCamFwd;
    uint gHasCamBwd;
    uint gPad0;
};

Texture2D<float4> tCellF : register(t0);    // (Fx, Fy, Ferr, tf)
Texture2D<float4> tCellG : register(t1);    // (Gx, Gy, Gerr, tg)
Texture2D<float4> tCellCam : register(t2);  // (wa_x, wa_y, wb_x, wb_y)

RWTexture2D<float4> uPackedF : register(u0);
RWTexture2D<float4> uPackedG : register(u1);
RWTexture2D<float4> uPackedCam : register(u2);
RWTexture2D<float4> uHalfWaWb : register(u0);

// Standalone helper (not dispatched by DjBaseGpuPipeline; UploadStation2Cells expects pre-swapped
// mirrored-time inputs matching direction-specific .djpack exports).
[numthreads(8, 8, 1)]
void CSPackMotionCells(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gWC || id.y >= gHC) {
        return;
    }
    int3 p = int3(int2(id.xy), 0);
    float4 fVal = tCellF.Load(p);
    float4 gVal = tCellG.Load(p);
    float4 cVal = tCellCam.Load(p);

    if (gMirrorSwap != 0u) {
        uPackedF[id.xy] = gVal;
        uPackedG[id.xy] = fVal;
        uPackedCam[id.xy] = float4(cVal.zw, cVal.xy);
    } else {
        uPackedF[id.xy] = fVal;
        uPackedG[id.xy] = gVal;
        uPackedCam[id.xy] = cVal;
    }
}

// Bilinear cell->half-res upsample matching Fn.interpolate(scale_factor=4, mode="bilinear", align_corners=False).
[numthreads(8, 8, 1)]
void CSUpsampleCameraHalf(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gW || id.y >= gH) {
        return;
    }
    // Half-res pixel center in half-res coords, mapped to cell coords by dividing by stride 4.
    float2 halfCenter = PixelCenterHalf(int2(id.xy));
    float2 cellCoord = halfCenter * (1.0f / 4.0f);
    float4 cam = SampleBilinearFP32_Float4(tCellCam, cellCoord, int2(int(gWC), int(gHC)));

    float2 wa = cam.xy;
    float2 wb = cam.zw;
    if (gHasCamFwd == 0u && gHasCamBwd != 0u) {
        wa = -wb;
    } else if (gHasCamBwd == 0u && gHasCamFwd != 0u) {
        wb = -wa;
    } else if (gHasCamFwd == 0u && gHasCamBwd == 0u) {
        wa = float2(0.0f, 0.0f);
        wb = float2(0.0f, 0.0f);
    }
    wa = float2(
        IsNonFiniteF32(wa.x) ? 0.0f : wa.x,
        IsNonFiniteF32(wa.y) ? 0.0f : wa.y);
    wb = float2(
        IsNonFiniteF32(wb.x) ? 0.0f : wb.x,
        IsNonFiniteF32(wb.y) ? 0.0f : wb.y);
    uHalfWaWb[id.xy] = float4(wa, wb);
}
