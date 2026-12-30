// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CornerLabel.hlsl — Clip export ONLY minimal crisp top-left corner overlay (<= 160x32 px).
// NEVER runs during parity verification or scoring; NEVER writes outside the top-left corner box!

#include "Coord.hlsli"

cbuffer CornerLabelParams : register(b0) {
    uint gW4;
    uint gH4;
    uint gBoxW;        // clamped <= 160
    uint gBoxH;        // clamped <= 32
    uint gCharCount;   // <= 16 ASCII characters
    uint gScale;       // glyph pixel scale (2 -> 16x16 per glyph, fits 32 px height)
    uint gPad0;
    uint gPad1;
    uint4 gCharsPacked[4]; // 16 ASCII bytes packed in 16 uints (1 char per lane)
};

Texture2D<float> tSnapY : register(t0);
Texture2D<float2> tSnapUV : register(t1);

RWTexture2D<unorm float> uOutY : register(u0);
RWTexture2D<unorm float2> uOutUV : register(u1);

// Compact 5x7 uppercase/digit/symbol bitmap font (5 bits wide x 7 rows packed in uint2).
uint2 GlyphBitmap5x7(uint ch) {
    // Low 20 bits of .x = rows 0..3 (5 bits/row); low 15 bits of .y = rows 4..6.
    // Bit 4 is leftmost pixel of each 5-px row.
    if (ch == 0x41u) return uint2((0x0Eu) | (0x11u << 5) | (0x11u << 10) | (0x1Fu << 15), (0x11u) | (0x11u << 5) | (0x11u << 10)); // A
    if (ch == 0x42u) return uint2((0x1Eu) | (0x11u << 5) | (0x11u << 10) | (0x1Eu << 15), (0x11u) | (0x11u << 5) | (0x1Eu << 10)); // B
    if (ch == 0x43u) return uint2((0x0Eu) | (0x11u << 5) | (0x10u << 10) | (0x10u << 15), (0x10u) | (0x11u << 5) | (0x0Eu << 10)); // C
    if (ch == 0x44u) return uint2((0x1Cu) | (0x12u << 5) | (0x11u << 10) | (0x11u << 15), (0x11u) | (0x12u << 5) | (0x1Cu << 10)); // D
    if (ch == 0x45u) return uint2((0x1Fu) | (0x10u << 5) | (0x10u << 10) | (0x1Eu << 15), (0x10u) | (0x10u << 5) | (0x1Fu << 10)); // E
    if (ch == 0x46u) return uint2((0x1Fu) | (0x10u << 5) | (0x10u << 10) | (0x1Eu << 15), (0x10u) | (0x10u << 5) | (0x10u << 10)); // F
    if (ch == 0x48u) return uint2((0x11u) | (0x11u << 5) | (0x11u << 10) | (0x1Fu << 15), (0x11u) | (0x11u << 5) | (0x11u << 10)); // H
    if (ch == 0x49u) return uint2((0x0Eu) | (0x04u << 5) | (0x04u << 10) | (0x04u << 15), (0x04u) | (0x04u << 5) | (0x0Eu << 10)); // I
    if (ch == 0x4Cu) return uint2((0x10u) | (0x10u << 5) | (0x10u << 10) | (0x10u << 15), (0x10u) | (0x10u << 5) | (0x1Fu << 10)); // L
    if (ch == 0x4Du) return uint2((0x11u) | (0x1Bu << 5) | (0x15u << 10) | (0x15u << 15), (0x11u) | (0x11u << 5) | (0x11u << 10)); // M
    if (ch == 0x4Eu) return uint2((0x11u) | (0x19u << 5) | (0x15u << 10) | (0x13u << 15), (0x11u) | (0x11u << 5) | (0x11u << 10)); // N
    if (ch == 0x4Fu) return uint2((0x0Eu) | (0x11u << 5) | (0x11u << 10) | (0x11u << 15), (0x11u) | (0x11u << 5) | (0x0Eu << 10)); // O
    if (ch == 0x50u) return uint2((0x1Eu) | (0x11u << 5) | (0x11u << 10) | (0x1Eu << 15), (0x10u) | (0x10u << 5) | (0x10u << 10)); // P
    if (ch == 0x52u) return uint2((0x1Eu) | (0x11u << 5) | (0x11u << 10) | (0x1Eu << 15), (0x14u) | (0x12u << 5) | (0x11u << 10)); // R
    if (ch == 0x53u) return uint2((0x0Fu) | (0x10u << 5) | (0x10u << 10) | (0x0Eu << 15), (0x01u) | (0x01u << 5) | (0x1Eu << 10)); // S
    if (ch == 0x54u) return uint2((0x1Fu) | (0x04u << 5) | (0x04u << 10) | (0x04u << 15), (0x04u) | (0x04u << 5) | (0x04u << 10)); // T
    if (ch == 0x55u) return uint2((0x11u) | (0x11u << 5) | (0x11u << 10) | (0x11u << 15), (0x11u) | (0x11u << 5) | (0x0Eu << 10)); // U
    if (ch == 0x57u) return uint2((0x11u) | (0x11u << 5) | (0x11u << 10) | (0x15u << 15), (0x15u) | (0x1Bu << 5) | (0x11u << 10)); // W
    if (ch == 0x58u) return uint2((0x11u) | (0x11u << 5) | (0x0Au << 10) | (0x04u << 15), (0x0Au) | (0x11u << 5) | (0x11u << 10)); // X
    if (ch == 0x30u) return uint2((0x0Eu) | (0x11u << 5) | (0x13u << 10) | (0x15u << 15), (0x19u) | (0x11u << 5) | (0x0Eu << 10)); // 0
    if (ch == 0x31u) return uint2((0x04u) | (0x0Cu << 5) | (0x04u << 10) | (0x04u << 15), (0x04u) | (0x04u << 5) | (0x0Eu << 10)); // 1
    if (ch == 0x32u) return uint2((0x0Eu) | (0x11u << 5) | (0x01u << 10) | (0x06u << 15), (0x08u) | (0x10u << 5) | (0x1Fu << 10)); // 2
    if (ch == 0x33u) return uint2((0x1Eu) | (0x01u << 5) | (0x01u << 10) | (0x0Eu << 15), (0x01u) | (0x01u << 5) | (0x1Eu << 10)); // 3
    if (ch == 0x34u) return uint2((0x02u) | (0x06u << 5) | (0x0Au << 10) | (0x12u << 15), (0x1Fu) | (0x02u << 5) | (0x02u << 10)); // 4
    if (ch == 0x35u) return uint2((0x1Fu) | (0x10u << 5) | (0x1Eu << 10) | (0x01u << 15), (0x01u) | (0x11u << 5) | (0x0Eu << 10)); // 5
    if (ch == 0x36u) return uint2((0x0Eu) | (0x10u << 5) | (0x1Eu << 10) | (0x11u << 15), (0x11u) | (0x11u << 5) | (0x0Eu << 10)); // 6
    if (ch == 0x37u) return uint2((0x1Fu) | (0x01u << 5) | (0x02u << 10) | (0x04u << 15), (0x08u) | (0x08u << 5) | (0x08u << 10)); // 7
    if (ch == 0x38u) return uint2((0x0Eu) | (0x11u << 5) | (0x11u << 10) | (0x0Eu << 15), (0x11u) | (0x11u << 5) | (0x0Eu << 10)); // 8
    if (ch == 0x39u) return uint2((0x0Eu) | (0x11u << 5) | (0x11u << 10) | (0x0Fu << 15), (0x01u) | (0x02u << 5) | (0x0Cu << 10)); // 9
    if (ch == 0x2Eu) return uint2(0u, (0x0Cu << 10)); // .
    if (ch == 0x2Du) return uint2((0x1Fu << 15), 0u); // -
    return uint2(0u, 0u);
}

uint FetchChar(uint idx) {
    uint vecIdx = idx / 4u;
    uint lane = idx % 4u;
    uint4 v = gCharsPacked[vecIdx];
    if (lane == 0u) return v.x;
    if (lane == 1u) return v.y;
    if (lane == 2u) return v.z;
    return v.w;
}

[numthreads(8, 8, 1)]
void CSDrawCornerLabel(uint3 id : SV_DispatchThreadID) {
    // Hard clamp to <= 160x32 top-left corner box (never touches middle of picture!).
    uint boxW = min(gBoxW, min(160u, gW4));
    uint boxH = min(gBoxH, min(32u, gH4));
    if (id.x >= boxW || id.y >= boxH) {
        return;
    }

    uint sc = max(gScale, 1u);
    uint padX = 6u;
    uint padY = 6u;
    bool lit = false;

    if (id.x >= padX && id.y >= padY) {
        uint lx = (id.x - padX) / sc;
        uint ly = (id.y - padY) / sc;
        uint chIdx = lx / 6u;
        uint gx = lx % 6u;
        if (chIdx < gCharCount && gx < 5u && ly < 7u) {
            uint ch = FetchChar(chIdx);
            uint2 bits = GlyphBitmap5x7(ch);
            uint rowBits = (ly < 4u) ? ((bits.x >> (ly * 5u)) & 0x1Fu)
                                     : ((bits.y >> ((ly - 4u) * 5u)) & 0x1Fu);
            lit = ((rowBits >> (4u - gx)) & 1u) != 0u;
        }
    }

    float curY = tSnapY.Load(int3(int2(id.xy), 0)) * kUnormToCode10;
    float bgY = lerp(curY, 80.0f, 0.72f);
    float outY = lit ? 940.0f : bgY;
    uOutY[id.xy] = EncodeCode10ToUnorm16Exact(outY);

    if ((id.x & 1u) == 0u && (id.y & 1u) == 0u) {
        float2 curUV = tSnapUV.Load(int3(int2(id.xy / 2u), 0)).xy * kUnormToCode10;
        float2 outUV = lerp(curUV, float2(kStudioUvNeutral, kStudioUvNeutral), 0.72f);
        uOutUV[id.xy / 2u] = EncodeCode10ToUnorm16Exact(outUV);
    }
}
