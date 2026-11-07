// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// S-16 stage-0 microbenchmark kernels (proxy kernels with representative memory traffic and arithmetic).
// Formats: luma R16_UNORM (full res), chroma R16G16_UNORM 4:2:0 (half res). "1/4" = quarter per axis.

cbuffer CB : register(b0)
{
    uint W, H, frame, nBlk;          // full size, frame counter, number of 16x16 blocks
    uint W2, H2, W4, H4;
    uint BXn, BYn, nD1, d1Tiles;     // 16x16 blocks per row/col, Delta1 tile count, atlas tiles per row
    uint BX4n, BY4n, tilesX16, nBlk32;
    uint BX32, BY32, BX8, pad0;
    float4 cells[128];               // 64 grid cells x (a b c d / tx ty unc 0)
};

SamplerState sLin : register(s0);

Texture2D<float>  tY   : register(t0);   // received luma (current)
Texture2D<float2> tC   : register(t1);
Texture2D<float>  tYo  : register(t2);   // origin slot luma (full res) / generic second input
Texture2D<float2> tCo  : register(t3);
Texture2D<float>  t4Y  : register(t4);   // received B0 at 1/4
Texture2D<float2> t4C  : register(t5);
Texture2D<float>  tP4Y : register(t6);   // predicted B0
Texture2D<float2> tP4C : register(t7);
Texture2D<float4> tS0  : register(t8);
Texture2D<float4> tS1  : register(t9);
Texture2D<float>  tD0Y : register(t10);
Texture2D<float2> tD0C : register(t11);
Texture2D<float>  tAtl : register(t12);
StructuredBuffer<float4> bTrail : register(t13);
StructuredBuffer<float4> bW     : register(t14);   // x=w0 y=w1 z=delta1 slot (or -1) w=flag
StructuredBuffer<float4> bLight : register(t15);
Texture2D<float4> tAB  : register(t16);
Texture2D<float>  tO4Y : register(t17);   // origin slot B0
Texture2D<float2> tO4C : register(t18);
StructuredBuffer<float4> bZ : register(t19);
StructuredBuffer<float4> bEvPrev : register(t20);

RWTexture2D<float>  uY  : register(u0);
RWTexture2D<float2> uC  : register(u1);
RWTexture2D<float4> uS0 : register(u2);
RWTexture2D<float4> uS1 : register(u3);
RWStructuredBuffer<float4> uB0 : register(u4);
RWStructuredBuffer<float4> uB1 : register(u5);
RWTexture2D<float>  uQY : register(u6);
RWTexture2D<float2> uQC : register(u7);

// ---------------- dispatch overhead ----------------
[numthreads(8, 8, 1)] void K_nop(uint3 id : SV_DispatchThreadID)
{
    uS0[id.xy] = tS0[id.xy] * 0.999f + 0.001f;
}

// ---------------- pass 1: coding evidence + hash ----------------
// Host proxy: a typical full-res luma pass (cross filter), read 2WH write 2WH.
[numthreads(8, 8, 1)] void K_host(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    float c = tY[p];
    float l = tY[int2(max(p.x - 1, 0), p.y)];
    float r = tY[int2(min(p.x + 1, (int)W - 1), p.y)];
    float u = tY[int2(p.x, max(p.y - 1, 0))];
    float d = tY[int2(p.x, min(p.y + 1, (int)H - 1))];
    uY[p] = 0.5f * c + 0.125f * (l + r + u + d);
}

groupshared uint gsEv[8];
void Evidence(uint gi, uint2 gid, float v, float vr, float vd)
{
    uint q = (uint)(v * 1023.0f + 0.5f);
    uint qr = (uint)(vr * 1023.0f + 0.5f);
    uint qd = (uint)(vd * 1023.0f + 0.5f);
    uint grad = abs((int)q - (int)qr) + abs((int)q - (int)qd);
    uint h = (uint)(v * 65535.0f + 0.5f) * 2654435761u;
    h ^= h >> 15; h *= 2246822519u; h ^= gi * 0x9E3779B1u;
    if (gi < 8) gsEv[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint dummy;
    InterlockedXor(gsEv[0], h, dummy);
    InterlockedAdd(gsEv[1], grad, dummy);
    InterlockedAdd(gsEv[2], q, dummy);
    InterlockedAdd(gsEv[3 + (q & 3)], 1, dummy);   // coding-step residue histogram (mod 4)
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        uint idx = gid.y * BX8 + gid.x;
        float4 prev = bEvPrev[idx];
        uint exact = (asuint(prev.x) == gsEv[0]) ? 1u : 0u;
        uB0[idx] = asfloat(uint4(gsEv[0], gsEv[1] | (exact << 31), gsEv[2],
                                 gsEv[3] | (gsEv[4] << 8) | (gsEv[5] << 16) | (gsEv[6] << 24)));
    }
}

[numthreads(8, 8, 1)] void K_evid_alone(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    int2 p = int2(id.xy);
    float v = tY[p];
    float vr = tY[int2(min(p.x + 1, (int)W - 1), p.y)];
    float vd = tY[int2(p.x, min(p.y + 1, (int)H - 1))];
    Evidence(gi, gid.xy, v, vr, vd);
}

[numthreads(8, 8, 1)] void K_evid_fused(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    int2 p = int2(id.xy);
    float c = tY[p];
    float l = tY[int2(max(p.x - 1, 0), p.y)];
    float r = tY[int2(min(p.x + 1, (int)W - 1), p.y)];
    float u = tY[int2(p.x, max(p.y - 1, 0))];
    float d = tY[int2(p.x, min(p.y + 1, (int)H - 1))];
    uY[p] = 0.5f * c + 0.125f * (l + r + u + d);
    Evidence(gi, gid.xy, c, r, d);
}

// ---------------- pass 3: TrailCompose ----------------
[numthreads(64, 1, 1)] void K_trail(uint3 id : SV_DispatchThreadID)
{
    uint b = id.x;
    if (b >= nBlk) return;
    uint bx = b % BXn, by = b / BXn;
    float2 uv = (float2(bx, by) + 0.5f) / float2(BXn, BYn);
    float2 g = uv * 8.0f - 0.5f;
    int2 g0 = clamp((int2)floor(g), int2(0, 0), int2(7, 7));
    int2 g1 = min(g0 + 1, int2(7, 7));
    float2 f = saturate(g - (float2)g0);
    float4 a00 = cells[2 * (g0.y * 8 + g0.x)], b00 = cells[2 * (g0.y * 8 + g0.x) + 1];
    float4 a10 = cells[2 * (g0.y * 8 + g1.x)], b10 = cells[2 * (g0.y * 8 + g1.x) + 1];
    float4 a01 = cells[2 * (g1.y * 8 + g0.x)], b01 = cells[2 * (g1.y * 8 + g0.x) + 1];
    float4 a11 = cells[2 * (g1.y * 8 + g1.x)], b11 = cells[2 * (g1.y * 8 + g1.x) + 1];
    float4 ma = lerp(lerp(a00, a10, f.x), lerp(a01, a11, f.x), f.y);
    float4 mb = lerp(lerp(b00, b10, f.x), lerp(b01, b11, f.x), f.y);
    float4 pa = bTrail[2 * b], pb = bTrail[2 * b + 1];
    float4 na = float4(ma.x * pa.x + ma.y * pa.z, ma.x * pa.y + ma.y * pa.w,
                       ma.z * pa.x + ma.w * pa.z, ma.z * pa.y + ma.w * pa.w);
    float2 nt = float2(ma.x * pb.x + ma.y * pb.y, ma.z * pb.x + ma.w * pb.y) + mb.xy;
    uB0[2 * b] = na;
    uB0[2 * b + 1] = float4(nt, pb.z * 0.98f + mb.z, 0);
}

// Warp the origin-slot B0 (1/4 res luma + chroma) to the current frame (the PREDICT step).
[numthreads(8, 8, 1)] void K_warp4(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    uint2 p = id.xy;
    uint b = ((p.y * 4) / 16) * BXn + (p.x * 4) / 16;
    float4 A = bTrail[2 * b], T = bTrail[2 * b + 1];
    float2 pos = float2(p) + 0.5f;
    float2 src = float2(A.x * pos.x + A.y * pos.y, A.z * pos.x + A.w * pos.y) + T.xy * 0.25f;
    float2 uv = src / float2(W4, H4);
    uQY[p] = tO4Y.SampleLevel(sLin, uv, 0);
    uQC[p] = tO4C.SampleLevel(sLin, uv, 0);
}

// ---------------- pass 4: field-A verify ----------------
[numthreads(8, 8, 1)] void K_down4(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    int2 p = int2(id.xy) * 4;
    float s = 0;
    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
            s += tY[min(p + int2(x, y), int2((int)W - 1, (int)H - 1))];
    uQY[id.xy] = s * (1.0f / 16.0f);
    int2 pc = int2(id.xy) * 2;
    int2 mc = int2((int)W2 - 1, (int)H2 - 1);
    float2 c = tC[pc] + tC[min(pc + int2(1, 0), mc)] + tC[min(pc + int2(0, 1), mc)] + tC[min(pc + int2(1, 1), mc)];
    uQC[id.xy] = c * 0.25f;
}

groupshared float shz[6][64];
[numthreads(8, 8, 1)] void K_zncc(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    int2 p = min(int2(gid.xy * 8 + gt.xy), int2((int)W4 - 1, (int)H4 - 1));
    float r = t4Y[p], q = tP4Y[p];
    float2 rc = t4C[p], qc = tP4C[p];
    shz[0][gi] = r; shz[1][gi] = q; shz[2][gi] = r * r; shz[3][gi] = q * q; shz[4][gi] = r * q;
    shz[5][gi] = dot(abs(rc - qc), float2(1, 1));
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1)
    {
        if (gi < s) { [unroll] for (uint k = 0; k < 6; ++k) shz[k][gi] += shz[k][gi + s]; }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
    {
        float inv = 1.0f / 64.0f;
        float mr = shz[0][0] * inv, mq = shz[1][0] * inv;
        float vr = shz[2][0] * inv - mr * mr, vq = shz[3][0] * inv - mq * mq;
        float cv = shz[4][0] * inv - mr * mq;
        float zn = cv * rsqrt(max(vr * vq, 1e-9f));
        uB0[gid.y * BX4n + gid.x] = float4(zn, shz[5][0] * inv, mr - mq, 0);
    }
}

// P3r refine: ~14% of 32x32 blocks, +-1 px candidates at 1/2 res, SAD over a 16x16 half-res block.
groupshared uint shs[9];
[numthreads(8, 8, 1)] void K_refine(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint blk = (gid.x * 7) % nBlk32;
    uint bx = blk % BX32, by = blk / BX32;
    int2 mx = int2((int)W - 2, (int)H - 2);
    if (gi < 9) shs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    float cur[4];
    int2 hp0 = int2(bx * 16, by * 16) + int2(gt.xy) * 2;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        int2 hp = hp0 + int2(i & 1, i >> 1);
        int2 fp = min(hp * 2, mx);
        cur[i] = (tY[fp] + tY[fp + int2(1, 0)] + tY[fp + int2(0, 1)] + tY[fp + int2(1, 1)]) * 0.25f;
    }
    uint sad[9];
    [unroll] for (int c = 0; c < 9; ++c)
    {
        int2 off = int2(c % 3 - 1, c / 3 - 1);
        float s = 0;
        [unroll] for (int j = 0; j < 4; ++j)
        {
            int2 hp = hp0 + int2(j & 1, j >> 1) + off;
            int2 fp = clamp(hp * 2, int2(0, 0), mx);
            float o = (tYo[fp] + tYo[fp + int2(1, 0)] + tYo[fp + int2(0, 1)] + tYo[fp + int2(1, 1)]) * 0.25f;
            s += abs(cur[j] - o);
        }
        sad[c] = (uint)(s * 4096.0f);
    }
    uint dummy;
    [unroll] for (int k = 0; k < 9; ++k) InterlockedAdd(shs[k], sad[k], dummy);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        uint best = 0, bv = shs[0];
        [unroll] for (uint m = 1; m < 9; ++m) if (shs[m] < bv) { bv = shs[m]; best = m; }
        uB1[blk] = float4((float)((int)(best % 3) - 1), (float)((int)(best / 3) - 1), (float)bv, (float)shs[4]);
    }
}

// ---------------- pass 5: lighting fit at 1/4 ----------------
groupshared float shl[6][256];
[numthreads(16, 16, 1)] void K_light(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    int2 p = min(int2(gid.xy * 16 + gt.xy), int2((int)W4 - 1, (int)H4 - 1));
    float r = t4Y[p], q = tP4Y[p];
    float2 dc = t4C[p] - tP4C[p];
    shl[0][gi] = q; shl[1][gi] = r; shl[2][gi] = q * q; shl[3][gi] = q * r; shl[4][gi] = dc.x; shl[5][gi] = dc.y;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 128; s > 0; s >>= 1)
    {
        if (gi < s) { [unroll] for (uint k = 0; k < 6; ++k) shl[k][gi] += shl[k][gi + s]; }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
    {
        float inv = 1.0f / 256.0f;
        float mq = shl[0][0] * inv, mr = shl[1][0] * inv;
        float var = shl[2][0] * inv - mq * mq, cov = shl[3][0] * inv - mq * mr;
        float a = clamp(cov / (var + 1e-5f), 0.8f, 1.25f);
        float b = mr - a * mq;
        uint tile = gid.y * tilesX16 + gid.x;
        float4 prev = bLight[2 * tile];
        float4 nw = float4(a, b, saturate(var * 400.0f), 0);
        uB0[2 * tile] = lerp(prev, nw, 0.25f);
        uB0[2 * tile + 1] = float4(shl[4][0] * inv, shl[5][0] * inv, 0, 0);
    }
}

// ---------------- pass 8: lighting layer + DECIDE + output deltas ----------------
[numthreads(8, 8, 1)] void K_delta0(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    uint2 p = id.xy;
    uint blk = ((p.y * 4) / 16) * BXn + (p.x * 4) / 16;
    float4 w = bW[blk];
    uint tile = (p.y / 16) * tilesX16 + (p.x / 16);
    float4 L = bLight[2 * tile], L2 = bLight[2 * tile + 1];
    float4 z = bZ[(p.y / 8) * BX4n + (p.x / 8)];
    float r = t4Y[p], q = tP4Y[p];
    float res = r - (L.x * q + L.y);
    float dec = smoothstep(0.5f, 0.9f, z.x) * (1.0f - smoothstep(0.02f, 0.08f, abs(res)));
    uQY[p] = w.x * dec * res;
    float2 rc = t4C[p], qc = tP4C[p];
    float2 rcm = rc - qc - L2.xy;
    float dc = dec * (1.0f - smoothstep(0.02f, 0.08f, max(abs(rcm.x), abs(rcm.y))));
    uQC[p] = w.x * dc * rcm;
}

// Delta1: full-res luma tiles on 30% of blocks (proxy for the planner's <= 50% atlas), predicted full-res by one warped bilinear sample.
[numthreads(16, 16, 1)] void K_delta1(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID)
{
    uint slot = gid.x;
    uint blk = (slot * 10) / 3;
    uint bx = blk % BXn, by = blk / BXn;
    int2 p = min(int2(bx * 16, by * 16) + int2(gt.xy), int2((int)W - 1, (int)H - 1));
    float4 A = bTrail[2 * blk], T = bTrail[2 * blk + 1];
    float2 pos = float2(p) + 0.5f;
    float2 src = float2(A.x * pos.x + A.y * pos.y, A.z * pos.x + A.w * pos.y) + T.xy;
    float pred = tYo.SampleLevel(sLin, src / float2(W, H), 0);
    float r = tY[p];
    float w = bW[blk].y;
    float d = clamp(w * (r - pred), -0.05f, 0.05f);
    uQY[uint2((slot % d1Tiles) * 16 + gt.x, (slot / d1Tiles) * 16 + gt.y)] = d;
}

// ---------------- pass 10: render apply + grain ----------------
float grainNoise(uint2 p, uint f)
{
    uint h = p.x * 374761393u + p.y * 668265263u + f * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (float)(h & 0xffff) * (1.0f / 65535.0f) - 0.5f;
}

float DeltaY(uint2 p)
{
    uint blk = (p.y / 16) * BXn + (p.x / 16);
    float2 uv = (float2(p) + 0.5f) / float2(W, H);
    float d = tD0Y.SampleLevel(sLin, uv, 0);   // Delta0 already carries w0 (U(w0.Delta0)); Delta1 tiles carry w1 via bW
    float4 w = bW[blk];
    if (w.z >= 0)
    {
        d += w.y * tAtl[uint2((uint)w.z + (p.x & 15), (uint)w.w + (p.y & 15))];   // z,w = atlas tile origin (precomputed by the producer)
    }
    return d;
}

float2 DeltaC(uint2 p)
{
    float2 uv = (float2(p) + 0.5f) / float2(W2, H2);
    return tD0C.SampleLevel(sLin, uv, 0);
}

// host grain re-add (existing pass proxy)
[numthreads(8, 8, 1)] void K_grainY(uint3 id : SV_DispatchThreadID)
{
    float v = tY[id.xy];
    float g = grainNoise(id.xy, frame) + 0.5f * grainNoise(id.xy >> 1, frame + 1);
    uY[id.xy] = saturate(v + g * 0.006f * (1.2f - v));
}
[numthreads(8, 8, 1)] void K_grainC(uint3 id : SV_DispatchThreadID)
{
    float2 v = tC[id.xy];
    float g = grainNoise(id.xy, frame + 7);
    uC[id.xy] = saturate(v + g * 0.003f);
}
// fused apply + grain
[numthreads(8, 8, 1)] void K_grainApplyY(uint3 id : SV_DispatchThreadID)
{
    float v = tY[id.xy] + DeltaY(id.xy);
    float g = grainNoise(id.xy, frame) + 0.5f * grainNoise(id.xy >> 1, frame + 1);
    uY[id.xy] = saturate(v + g * 0.006f * (1.2f - v));
}
[numthreads(8, 8, 1)] void K_grainApplyC(uint3 id : SV_DispatchThreadID)
{
    float2 v = tC[id.xy] + DeltaC(id.xy);
    float g = grainNoise(id.xy, frame + 7);
    uC[id.xy] = saturate(v + g * 0.003f);
}
// standalone apply
[numthreads(8, 8, 1)] void K_applyY(uint3 id : SV_DispatchThreadID)
{
    uY[id.xy] = saturate(tY[id.xy] + DeltaY(id.xy));
}
[numthreads(8, 8, 1)] void K_applyC(uint3 id : SV_DispatchThreadID)
{
    uC[id.xy] = saturate(tC[id.xy] + DeltaC(id.xy));
}

// Pass-10 atlas variants (S-16a follow-up): B1 delta atlas at 1/2 res (R16F, bilinear) and R8_SNORM full res with a fixed scale.
float DeltaYHalf(uint2 p)
{
    uint blk = (p.y / 16) * BXn + (p.x / 16);
    float2 uv = (float2(p) + 0.5f) / float2(W, H);
    float d = tD0Y.SampleLevel(sLin, uv, 0);
    float4 w = bW[blk];
    if (w.z >= 0)
    {
        uint ax, ay;
        tAtl.GetDimensions(ax, ay);
        float2 q = float2(w.z * 0.5f, w.w * 0.5f) + (float2(p & 15) + 0.5f) * 0.5f;
        d += w.y * tAtl.SampleLevel(sLin, q / float2(ax, ay), 0);
    }
    return d;
}
float DeltaYSnorm(uint2 p)
{
    uint blk = (p.y / 16) * BXn + (p.x / 16);
    float2 uv = (float2(p) + 0.5f) / float2(W, H);
    float d = tD0Y.SampleLevel(sLin, uv, 0);
    float4 w = bW[blk];
    if (w.z >= 0)
        d += w.y * 0.05f * tAtl[uint2((uint)w.z + (p.x & 15), (uint)w.w + (p.y & 15))];
    return d;
}
[numthreads(8, 8, 1)] void K_grainApplyYh(uint3 id : SV_DispatchThreadID)
{
    float v = tY[id.xy] + DeltaYHalf(id.xy);
    float g = grainNoise(id.xy, frame) + 0.5f * grainNoise(id.xy >> 1, frame + 1);
    uY[id.xy] = saturate(v + g * 0.006f * (1.2f - v));
}
[numthreads(8, 8, 1)] void K_grainApplyYs(uint3 id : SV_DispatchThreadID)
{
    float v = tY[id.xy] + DeltaYSnorm(id.xy);
    float g = grainNoise(id.xy, frame) + 0.5f * grainNoise(id.xy >> 1, frame + 1);
    uY[id.xy] = saturate(v + g * 0.006f * (1.2f - v));
}
// no-atlas reference (Delta0 only): the floor the atlas variants are compared against
[numthreads(8, 8, 1)] void K_grainApplyY0(uint3 id : SV_DispatchThreadID)
{
    float v = tY[id.xy] + tD0Y.SampleLevel(sLin, (float2(id.xy) + 0.5f) / float2(W, H), 0);
    float g = grainNoise(id.xy, frame) + 0.5f * grainNoise(id.xy >> 1, frame + 1);
    uY[id.xy] = saturate(v + g * 0.006f * (1.2f - v));
}

// ---------------- pass 11: deband (filter-then-clamp), radius 8 separable ----------------
groupshared float shrowY[144];
groupshared float2 shrowC[144];
[numthreads(128, 1, 1)] void K_dbH(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int y = gid.y;
    int x0 = gid.x * 128 - 8;
    int i = gt.x;
    shrowY[i + 8] = tY[int2(clamp(x0 + 8 + i, 0, (int)W - 1), y)];
    if (i < 8) shrowY[i] = tY[int2(clamp(x0 + i, 0, (int)W - 1), y)];
    else if (i < 16) shrowY[128 + i] = tY[int2(clamp(x0 + 128 + 8 + (i - 8), 0, (int)W - 1), y)];
    GroupMemoryBarrierWithGroupSync();
    float s = 0;
    [unroll] for (int k = 0; k < 17; ++k) s += shrowY[i + k];
    if (id.x < W) uY[int2(id.x, y)] = s * (1.0f / 17.0f);
}
[numthreads(128, 1, 1)] void K_dbHC(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int y = gid.y;
    int x0 = gid.x * 128 - 8;
    int i = gt.x;
    shrowC[i + 8] = tC[int2(clamp(x0 + 8 + i, 0, (int)W2 - 1), y)];
    if (i < 8) shrowC[i] = tC[int2(clamp(x0 + i, 0, (int)W2 - 1), y)];
    else if (i < 16) shrowC[128 + i] = tC[int2(clamp(x0 + 128 + 8 + (i - 8), 0, (int)W2 - 1), y)];
    GroupMemoryBarrierWithGroupSync();
    float2 s = 0;
    [unroll] for (int k = 0; k < 17; ++k) s += shrowC[i + k];
    if (id.x < W2) uC[int2(id.x, y)] = s * (1.0f / 17.0f);
}

groupshared float shcolY[32][16];
groupshared float2 shcolC[32][16];
// V pass: tY = original (bounds), tYo = H-blurred; clamp the blur into +-2 steps (10-bit) of the original, gated at 6 steps.
[numthreads(16, 16, 1)] void K_dbV(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int x = id.x;
    int y0 = gid.y * 16 - 8;
    int xc = min(x, (int)W - 1);
    shcolY[gt.y][gt.x] = tYo[int2(xc, clamp(y0 + (int)gt.y, 0, (int)H - 1))];
    shcolY[gt.y + 16][gt.x] = tYo[int2(xc, clamp(y0 + 16 + (int)gt.y, 0, (int)H - 1))];
    GroupMemoryBarrierWithGroupSync();
    float s = 0;
    [unroll] for (int k = 0; k < 17; ++k) s += shcolY[gt.y + k][gt.x];
    float b = s * (1.0f / 17.0f);
    if (id.x < W && id.y < H)
    {
        float o = tY[id.xy];
        float dd = 2.0f / 1023.0f;
        float res = (abs(b - o) > 6.0f / 1023.0f) ? o : clamp(b, o - dd, o + dd);
        uY[id.xy] = res;
    }
}
[numthreads(16, 16, 1)] void K_dbVC(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    int x = id.x;
    int y0 = gid.y * 16 - 8;
    int xc = min(x, (int)W2 - 1);
    shcolC[gt.y][gt.x] = tCo[int2(xc, clamp(y0 + (int)gt.y, 0, (int)H2 - 1))];
    shcolC[gt.y + 16][gt.x] = tCo[int2(xc, clamp(y0 + 16 + (int)gt.y, 0, (int)H2 - 1))];
    GroupMemoryBarrierWithGroupSync();
    float2 s = 0;
    [unroll] for (int k = 0; k < 17; ++k) s += shcolC[gt.y + k][gt.x];
    float2 b = s * (1.0f / 17.0f);
    if (id.x < W2 && id.y < H2)
    {
        float2 o = tC[id.xy];
        float dd = 2.0f / 1023.0f;
        float2 df = abs(b - o);
        float2 res = (max(df.x, df.y) > 6.0f / 1023.0f) ? o : clamp(b, o - dd, o + dd);
        uC[id.xy] = res;
    }
}

// ---------------- pass 13: CfL coefficients by fast guided filter (s: grid = W/4 x H/4) ----------------
[numthreads(8, 8, 1)] void K_cfl_prep(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    int2 p = int2(id.xy) * 4;
    float s = 0;
    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
            s += tY[min(p + int2(x, y), int2((int)W - 1, (int)H - 1))];
    float I = s * (1.0f / 16.0f);
    int2 pc = int2(id.xy) * 2;
    int2 mc = int2((int)W2 - 1, (int)H2 - 1);
    float2 c = (tC[pc] + tC[min(pc + int2(1, 0), mc)] + tC[min(pc + int2(0, 1), mc)] + tC[min(pc + int2(1, 1), mc)]) * 0.25f;
    uS0[id.xy] = float4(I, c.x, c.y, I * I);
    uS1[id.xy] = float4(I * c.x, I * c.y, 0, 0);
}
[numthreads(8, 8, 1)] void K_boxH2(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    float4 a = 0, b = 0;
    [unroll] for (int k = -4; k <= 4; ++k)
    {
        int2 q = int2(clamp((int)id.x + k, 0, (int)W4 - 1), id.y);
        a += tS0[q]; b += tS1[q];
    }
    uS0[id.xy] = a * (1.0f / 9.0f);
    uS1[id.xy] = b * (1.0f / 9.0f);
}
[numthreads(8, 8, 1)] void K_boxVsolve(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    float4 a = 0, b = 0;
    [unroll] for (int k = -4; k <= 4; ++k)
    {
        int2 q = int2(id.x, clamp((int)id.y + k, 0, (int)H4 - 1));
        a += tS0[q]; b += tS1[q];
    }
    a *= (1.0f / 9.0f); b *= (1.0f / 9.0f);
    float mI = a.x, mp1 = a.y, mp2 = a.z, mII = a.w, mIp1 = b.x, mIp2 = b.y;
    float inv = 1.0f / (mII - mI * mI + 1e-4f);
    float a1 = (mIp1 - mI * mp1) * inv, a2 = (mIp2 - mI * mp2) * inv;
    uS0[id.xy] = float4(a1, mp1 - a1 * mI, a2, mp2 - a2 * mI);
}
[numthreads(8, 8, 1)] void K_boxH1(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    float4 a = 0;
    [unroll] for (int k = -4; k <= 4; ++k)
        a += tS0[int2(clamp((int)id.x + k, 0, (int)W4 - 1), id.y)];
    uS0[id.xy] = a * (1.0f / 9.0f);
}
[numthreads(8, 8, 1)] void K_boxV1(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W4 || id.y >= H4) return;
    float4 a = 0;
    [unroll] for (int k = -4; k <= 4; ++k)
        a += tS0[int2(id.x, clamp((int)id.y + k, 0, (int)H4 - 1))];
    uS0[id.xy] = a * (1.0f / 9.0f);
}

// ---------------- pass 17: CfL carry apply ----------------
[numthreads(8, 8, 1)] void K_cflapply(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W2 || id.y >= H2) return;
    int2 p = int2(id.xy);
    int2 pl = min(p * 2, int2((int)W - 2, (int)H - 2));
    float yl = (tY[pl] + tY[pl + int2(1, 0)] + tY[pl + int2(0, 1)] + tY[pl + int2(1, 1)]) * 0.25f;
    uint blk = ((id.y * 2) / 16) * BXn + (id.x * 2) / 16;
    float4 w = bW[blk];
    float2 T = bTrail[2 * blk + 1].xy * 0.5f;
    float2 uv = ((float2(p) + 0.5f) * 0.5f + T * 0.25f) / float2(W4, H4);
    float4 ab = tAB.SampleLevel(sLin, uv, 0);
    float2 pred = float2(ab.x * yl + ab.y, ab.z * yl + ab.w);
    float2 c = tC[p];
    uC[p] = lerp(c, pred, w.x * 0.5f);
}
