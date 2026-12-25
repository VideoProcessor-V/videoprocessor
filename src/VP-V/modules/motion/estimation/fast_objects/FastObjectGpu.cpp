// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Milestone 2: Native Direct3D 11 CS 5.0 implementation of Stage A (3-frame same-polarity
// symmetric residual, Sobel gradient + bilinear 2nd-order Taylor curvature bound, optional
// half-res Cb/Cr 3-DOF chi^2 residual, 4x4 groupshared cell reduction, bounded InterlockedAdd
// active-cell compaction <= 4 KB, 3-slot async staging readback ring, and sparse CPU blob
// extraction over only the <= 256 active cells).
#include "FastObjectGpu.h"
#include "FastObjectOverlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#endif

namespace FastObjects
{
	namespace
	{
		// Exact HLSL CS 5.0 compute shaders mirroring FastObjectResidualRef.cpp.
		// Strictly SM 5.0: [numthreads(8,8,1)], groupshared, InterlockedAdd, zero Vulkan/SM5.1 extensions.
		const char* const kFastObjectGpuHlslPart1 = R"HLSL(
struct GpuActiveCell
{
    uint cellXY;
    uint flagsGrow;
    float maxAbsZ;
    float zCell;
};

cbuffer FastObjectCB : register(b0)
{
    uint4 dims;       // x: width, y: height, z: chromaW, w: chromaH
    uint4 flags;      // x: hasChroma, y: hasGrainMap, z: hasGuardMap, w: bit0=dormantCoarse, bit1=writeZMap, bit2=fadePrev, bit3=fadeNext, bit4=writeCellGrid, bit5=needMadLuma, bit6=needMadChroma, bit7=reuseSteadyMad, bit8=subsampledChroma, bit9=enableDirStreak
    uint4 grids;      // x: grainGridW, y: grainGridH, z: guardGridW, w: guardGridH
    uint4 limits;     // x: maxActiveCellsCap, y: stride (1 or 2), z: outCellW, w: outCellH

    float4 picRect;   // x: picLeft, y: picTop, z: picRight, w: picBottom
    float4 picScale;  // x: picCx, y: picCy, z: sourceScale, w: invSourceScale
    float4 noiseCfg;  // x: baseDiffVarLuma, y: baseDiffVarCb, z: baseDiffVarCr, w: twoSigmaQ2
    float4 threshCfg; // x: seedSigma, y: growSigma, z: seedChi2Dof3, w: growChi2Dof3
    float4 regCfg;    // x: sigmaHInSamples, y: invGrainBlock, z: invGuardBlock, w: streakSampleSigma
    float4 fadeCfg;   // x: fadeGainPrev, y: fadeOffsetPrev, z: fadeGainNext, w: fadeOffsetNext

    float4 mapPrev0;  // h[0..3]
    float4 mapPrev1;  // h[4..7]
    float4 mapPrev2;  // h[8], invW, invH, kMadToSigma

    float4 mapNext0;  // h[0..3]
    float4 mapNext1;  // h[4..7]
    float4 mapNext2;  // h[8], sigmaQ, invChromaW, invChromaH
    float4 chromaCfg; // x: packedChromaNeutral (0 for planar chroma); y: quadSeedSigma; z: quadSeedChi2Dof3; w: quadSampleSigma
    float4 dirCfg;    // x: dirLineSeedSigma (0 when off/dormant); y: dirLineSeedChi2Dof3; z: streakChi2Dof3; w: 0
    float4 grainOriginCfg; // x: grainOriginSrcX; y: grainOriginSrcY; z: 0; w: 0
};

// D3: the chroma fade offset keeps the neutral level fixed: (v - n*(1-g)) / g. Luma uses fadeCfg.y/.w.
#define CHROMA_OFF_PREV (chromaCfg.x * (1.0 - fadeCfg.x))
#define CHROMA_OFF_NEXT (chromaCfg.x * (1.0 - fadeCfg.z))

SamplerState gPointClamp : register(s0);

#ifndef FAST_OBJ_PACKED_CHROMA
#define FAST_OBJ_PACKED_CHROMA 0
#endif

Texture2D<float> gLumaPrev : register(t0);
Texture2D<float> gLumaCur  : register(t1);
Texture2D<float> gLumaNext : register(t2);
#if FAST_OBJ_PACKED_CHROMA
Texture2D<float2> gCbCrPrev : register(t3);
Texture2D<float2> gCbCrCur  : register(t4);
Texture2D<float2> gCbCrNext : register(t5);
#else
Texture2D<float> gCbPrev   : register(t3);
Texture2D<float> gCbCur    : register(t4);
Texture2D<float> gCbNext   : register(t5);
Texture2D<float> gCrPrev   : register(t6);
Texture2D<float> gCrCur    : register(t7);
Texture2D<float> gCrNext   : register(t8);
#endif
Texture2D<float> gGrainVar : register(t9);
Texture2D<uint>  gGuardMap : register(t10);
Texture2D<float4> gCellGridSrv : register(t11);
StructuredBuffer<uint> gNoiseSrv : register(t12);
StructuredBuffer<uint4> gActiveTiles : register(t13);

RWTexture2D<float>  gZMapUav     : register(u0);
RWTexture2D<float4> gCellGridUav : register(u1);
RWStructuredBuffer<GpuActiveCell> gCompactUav : register(u2);
RWStructuredBuffer<uint> gNoiseUav : register(u3);

float SampleGrainVar(float sx, float sy)
{
    int gx = clamp((int)floor((sx - grainOriginCfg.x) * regCfg.y), 0, (int)grids.x - 1);
    int gy = clamp((int)floor((sy - grainOriginCfg.y) * regCfg.y), 0, (int)grids.y - 1);
    return max(0.0, gGrainVar.Load(int3(gx, gy, 0)));
}

void ActiveTexelBoundsAxis(float picLo, float picHi, float sc, float invSc, int dim, out float loOut, out float hiOut)
{
    float hiLim = max(0.0, (float)(dim - 1));
    loOut = clamp(ceil(picLo * invSc - 1e-4), 0.0, hiLim);
    hiOut = (picHi >= hiLim * sc + 0.5)
        ? hiLim
        : clamp(floor(picHi * invSc + 1e-4) - 1.0, loOut, hiLim);
}

float2 ApplyHomog(float4 m0, float4 m1, float4 m2, float2 p)
{
    float w = m1.z * p.x + m1.w * p.y + m2.x;
    float iw = (abs(w) > 1e-12) ? (1.0 / w) : 0.0;
    float ox = (m0.x * p.x + m0.y * p.y + m0.z) * iw;
    float oy = (m0.w * p.x + m1.x * p.y + m1.y) * iw;
    return float2(ox, oy);
}

uint4 DirChordOffsets(uint dc)
{
    if (dc < 4u)
    {
        uint r = dc * 4u;
        return uint4(r, r + 1u, r + 2u, r + 3u);
    }
    if (dc < 8u)
    {
        uint c = dc - 4u;
        return uint4(c, c + 4u, c + 8u, c + 12u);
    }
    return (dc == 8u) ? uint4(0u, 5u, 10u, 15u) : uint4(3u, 6u, 9u, 12u);
}

float SamePolarityResidual(float dm, float dp)
{
    if (dm * dp <= 0.0)
        return 0.0;
    float mag = min(abs(dm), abs(dp));
    return (dm > 0.0) ? mag : -mag;
}

float ContGradInt(Texture2D<float> tex, int w, int h, int x, int y)
{
    int xm = max(x - 1, 0);
    int xp = min(x + 1, w - 1);
    int ym = max(y - 1, 0);
    int yp = min(y + 1, h - 1);
    float gx = 0.5 * (tex.Load(int3(xp, y, 0)) - tex.Load(int3(xm, y, 0)));
    float gy = 0.5 * (tex.Load(int3(x, yp, 0)) - tex.Load(int3(x, ym, 0)));
    return sqrt(gx * gx + gy * gy);
}

float ContGradAt(Texture2D<float> tex, int w, int h, float2 coord, bool doFade, float fadeGain)
{
    float cx = clamp(coord.x, 0.0, (float)(w - 1));
    float cy = clamp(coord.y, 0.0, (float)(h - 1));
    int x0 = (int)floor(cx);
    int y0 = (int)floor(cy);
    int x1 = min(x0 + 1, w - 1);
    int y1 = min(y0 + 1, h - 1);
    int xm = max(x0 - 1, 0);
    int xp = min(x1 + 1, w - 1);
    int ym = max(y0 - 1, 0);
    int yp = min(y1 + 1, h - 1);
    float fx = cx - (float)x0;
    float fy = cy - (float)y0;

    float a  = tex.Load(int3(x0, y0, 0));
    float b  = tex.Load(int3(x1, y0, 0));
    float c  = tex.Load(int3(x0, y1, 0));
    float d  = tex.Load(int3(x1, y1, 0));
    float am = tex.Load(int3(xm, y0, 0));
    float bp = tex.Load(int3(xp, y0, 0));
    float cm = tex.Load(int3(xm, y1, 0));
    float dp = tex.Load(int3(xp, y1, 0));
    float at = tex.Load(int3(x0, ym, 0));
    float bt = tex.Load(int3(x1, ym, 0));
    float cb = tex.Load(int3(x0, yp, 0));
    float db = tex.Load(int3(x1, yp, 0));

    float rx = 2.0 * min(fx, 1.0 - fx);
    float ry = 2.0 * min(fy, 1.0 - fy);
    float gx0 = max((1.0 - fx) * abs(0.5 * (b - am)) + fx * abs(0.5 * (bp - a)), rx * abs(b - a));
    float gx1 = max((1.0 - fx) * abs(0.5 * (d - cm)) + fx * abs(0.5 * (dp - c)), rx * abs(d - c));
    float gx = (1.0 - fy) * gx0 + fy * gx1;
    float gy0 = max((1.0 - fy) * abs(0.5 * (c - at)) + fy * abs(0.5 * (cb - a)), ry * abs(c - a));
    float gy1 = max((1.0 - fy) * abs(0.5 * (d - bt)) + fy * abs(0.5 * (db - b)), ry * abs(d - b));
    float gy = (1.0 - fx) * gy0 + fx * gy1;

    float g = sqrt(gx * gx + gy * gy);
    if (doFade && abs(fadeGain) > 1e-6)
        g /= abs(fadeGain);
    return g;
}

// Fast exact float32 bilinear read via single CS 5.0 GatherRed instruction.
// Returns (a, b, c, d) in outQuad so lazy curvature evaluation reuses them with 0 extra reads.
void SampleBilinFast(
    Texture2D<float> tex, int w, int h, float2 invDims, float sx, float sy,
    bool doFade, float fadeGain, float fadeOff,
    out float outVal, out float4 outQuad, out int2 outBase, out float2 outFrac)
{
    float cx = clamp(sx, 0.0, (float)(w - 1));
    float cy = clamp(sy, 0.0, (float)(h - 1));
    int x0 = (int)floor(cx);
    int y0 = (int)floor(cy);
    float fx = cx - (float)x0;
    float fy = cy - (float)y0;

    float2 uv = (float2((float)x0, (float)y0) + 1.0) * invDims;
    float4 g = tex.GatherRed(gPointClamp, uv);
    float a = g.w;
    float b = g.z;
    float c = g.x;
    float d = g.y;
    float v = (a * (1.0 - fx) + b * fx) * (1.0 - fy) + (c * (1.0 - fx) + d * fx) * fy;
    if (doFade && abs(fadeGain) > 1e-6)
        v = (v - fadeOff) / fadeGain;
    outVal = v;
    outQuad = float4(a, b, c, d);
    outBase = int2(x0, y0);
    outFrac = float2(fx, fy);
}

// Lazy exact 2nd-order bilinear curvature Taylor truncation bound (called ONLY when r != 0.0).
float BilinearCurvFast(
    Texture2D<float> tex, int w, int h, float2 invDims,
    float4 quad, int2 baseXY, float2 fracXY,
    bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fracXY.x, 1.0 - fracXY.x);
    float wy = 0.5 * min(fracXY.y, 1.0 - fracXY.y);
    if (!(wx > 1e-9) && !(wy > 1e-9))
        return 0.0;

    float a = quad.x, b = quad.y, c = quad.z, d = quad.w;
    int x0 = baseXY.x, y0 = baseXY.y;
    int x1 = min(x0 + 1, w - 1);
    int y1 = min(y0 + 1, h - 1);

    float maxD2x = 0.0;
    float maxD2y = 0.0;
    if (wx > 1e-9)
    {
        int xm = max(x0 - 1, 0);
        float4 gL = tex.GatherRed(gPointClamp, (float2((float)xm, (float)y0) + 1.0) * invDims);
        float4 gR = tex.GatherRed(gPointClamp, (float2((float)x1, (float)y0) + 1.0) * invDims);
        float am = gL.w, cm = gL.x;
        float bp = gR.z, dp = gR.y;
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        int ym = max(y0 - 1, 0);
        float4 gT = tex.GatherRed(gPointClamp, (float2((float)x0, (float)ym) + 1.0) * invDims);
        float4 gB = tex.GatherRed(gPointClamp, (float2((float)x0, (float)y1) + 1.0) * invDims);
        float am = gT.w, bm = gT.z;
        float cp = gB.x, dp = gB.y;
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }

    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6)
        bnd /= abs(fadeGain);
    return bnd;
}
)HLSL";

		const char* const kFastObjectGpuHlslPart1b = R"HLSL(
#if FAST_OBJ_PACKED_CHROMA
float ContGradIntRG(Texture2D<float2> tex, int w, int h, int x, int y, bool useGreen)
{
    int xm = max(x - 1, 0);
    int xp = min(x + 1, w - 1);
    int ym = max(y - 1, 0);
    int yp = min(y + 1, h - 1);
    float2 vL = tex.Load(int3(xm, y, 0));
    float2 vR = tex.Load(int3(xp, y, 0));
    float2 vT = tex.Load(int3(x, ym, 0));
    float2 vB = tex.Load(int3(x, yp, 0));
    float gx = 0.5 * ((useGreen ? vR.y : vR.x) - (useGreen ? vL.y : vL.x));
    float gy = 0.5 * ((useGreen ? vB.y : vB.x) - (useGreen ? vT.y : vT.x));
    return sqrt(gx * gx + gy * gy);
}

float ContGradAtRG(Texture2D<float2> tex, int w, int h, float2 coord, bool useGreen, bool doFade, float fadeGain)
{
    float cx = clamp(coord.x, 0.0, (float)(w - 1));
    float cy = clamp(coord.y, 0.0, (float)(h - 1));
    int x0 = (int)floor(cx);
    int y0 = (int)floor(cy);
    int x1 = min(x0 + 1, w - 1);
    int y1 = min(y0 + 1, h - 1);
    int xm = max(x0 - 1, 0);
    int xp = min(x1 + 1, w - 1);
    int ym = max(y0 - 1, 0);
    int yp = min(y1 + 1, h - 1);
    float fx = cx - (float)x0;
    float fy = cy - (float)y0;

    float2 va  = tex.Load(int3(x0, y0, 0)); float a  = useGreen ? va.y  : va.x;
    float2 vb  = tex.Load(int3(x1, y0, 0)); float b  = useGreen ? vb.y  : vb.x;
    float2 vc  = tex.Load(int3(x0, y1, 0)); float c  = useGreen ? vc.y  : vc.x;
    float2 vd  = tex.Load(int3(x1, y1, 0)); float d  = useGreen ? vd.y  : vd.x;
    float2 vam = tex.Load(int3(xm, y0, 0)); float am = useGreen ? vam.y : vam.x;
    float2 vbp = tex.Load(int3(xp, y0, 0)); float bp = useGreen ? vbp.y : vbp.x;
    float2 vcm = tex.Load(int3(xm, y1, 0)); float cm = useGreen ? vcm.y : vcm.x;
    float2 vdp = tex.Load(int3(xp, y1, 0)); float dp = useGreen ? vdp.y : vdp.x;
    float2 vat = tex.Load(int3(x0, ym, 0)); float at = useGreen ? vat.y : vat.x;
    float2 vbt = tex.Load(int3(x1, ym, 0)); float bt = useGreen ? vbt.y : vbt.x;
    float2 vcb = tex.Load(int3(x0, yp, 0)); float cb = useGreen ? vcb.y : vcb.x;
    float2 vdb = tex.Load(int3(x1, yp, 0)); float db = useGreen ? vdb.y : vdb.x;

    float rx = 2.0 * min(fx, 1.0 - fx);
    float ry = 2.0 * min(fy, 1.0 - fy);
    float gx0 = max((1.0 - fx) * abs(0.5 * (b - am)) + fx * abs(0.5 * (bp - a)), rx * abs(b - a));
    float gx1 = max((1.0 - fx) * abs(0.5 * (d - cm)) + fx * abs(0.5 * (dp - c)), rx * abs(d - c));
    float gx = (1.0 - fy) * gx0 + fy * gx1;
    float gy0 = max((1.0 - fy) * abs(0.5 * (c - at)) + fy * abs(0.5 * (cb - a)), ry * abs(c - a));
    float gy1 = max((1.0 - fy) * abs(0.5 * (d - bt)) + fy * abs(0.5 * (db - b)), ry * abs(d - b));
    float gy = (1.0 - fx) * gy0 + fx * gy1;

    float g = sqrt(gx * gx + gy * gy);
    if (doFade && abs(fadeGain) > 1e-6)
        g /= abs(fadeGain);
    return g;
}

void SampleBilinFastRG(
    Texture2D<float2> tex, int w, int h, float2 invDims, float sx, float sy, bool useGreen,
    bool doFade, float fadeGain, float fadeOff,
    out float outVal, out float4 outQuad, out int2 outBase, out float2 outFrac)
{
    float cx = clamp(sx, 0.0, (float)(w - 1));
    float cy = clamp(sy, 0.0, (float)(h - 1));
    int x0 = (int)floor(cx);
    int y0 = (int)floor(cy);
    float fx = cx - (float)x0;
    float fy = cy - (float)y0;

    float2 uv = (float2((float)x0, (float)y0) + 1.0) * invDims;
    float4 g = useGreen ? tex.GatherGreen(gPointClamp, uv) : tex.GatherRed(gPointClamp, uv);
    float a = g.w;
    float b = g.z;
    float c = g.x;
    float d = g.y;
    float v = (a * (1.0 - fx) + b * fx) * (1.0 - fy) + (c * (1.0 - fx) + d * fx) * fy;
    if (doFade && abs(fadeGain) > 1e-6)
        v = (v - fadeOff) / fadeGain;
    outVal = v;
    outQuad = float4(a, b, c, d);
    outBase = int2(x0, y0);
    outFrac = float2(fx, fy);
}

float BilinearCurvFastRG(
    Texture2D<float2> tex, int w, int h, float2 invDims,
    float4 quad, int2 baseXY, float2 fracXY, bool useGreen,
    bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fracXY.x, 1.0 - fracXY.x);
    float wy = 0.5 * min(fracXY.y, 1.0 - fracXY.y);
    if (!(wx > 1e-9) && !(wy > 1e-9))
        return 0.0;

    float a = quad.x, b = quad.y, c = quad.z, d = quad.w;
    int x0 = baseXY.x, y0 = baseXY.y;
    int x1 = min(x0 + 1, w - 1);
    int y1 = min(y0 + 1, h - 1);

    float maxD2x = 0.0;
    float maxD2y = 0.0;
    if (wx > 1e-9)
    {
        int xm = max(x0 - 1, 0);
        float2 uvL = (float2((float)xm, (float)y0) + 1.0) * invDims;
        float2 uvR = (float2((float)x1, (float)y0) + 1.0) * invDims;
        float4 gL = useGreen ? tex.GatherGreen(gPointClamp, uvL) : tex.GatherRed(gPointClamp, uvL);
        float4 gR = useGreen ? tex.GatherGreen(gPointClamp, uvR) : tex.GatherRed(gPointClamp, uvR);
        float am = gL.w, cm = gL.x;
        float bp = gR.z, dp = gR.y;
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        int ym = max(y0 - 1, 0);
        float2 uvT = (float2((float)x0, (float)ym) + 1.0) * invDims;
        float2 uvB = (float2((float)x0, (float)y1) + 1.0) * invDims;
        float4 gT = useGreen ? tex.GatherGreen(gPointClamp, uvT) : tex.GatherRed(gPointClamp, uvT);
        float4 gB = useGreen ? tex.GatherGreen(gPointClamp, uvB) : tex.GatherRed(gPointClamp, uvB);
        float am = gT.w, bm = gT.z;
        float cp = gB.x, dp = gB.y;
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }

    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6)
        bnd /= abs(fadeGain);
    return bnd;
}
#endif

// Pass 0a: Clear exact active-cell atomic counter header slot 0 and publish baseline noise variances.
)HLSL";

		const char* const kFastObjectGpuHlslPart2 = R"HLSL(
[numthreads(1, 1, 1)]
void CSClearHeader(uint3 dtid : SV_DispatchThreadID)
{
    GpuActiveCell hdr;
    hdr.cellXY = 0u;
    hdr.flagsGrow = (limits.z & 0xFFFFu) | ((limits.w & 0xFFFFu) << 16);
    hdr.maxAbsZ = 0.0;
    hdr.zCell = 0.0;
    gCompactUav[0] = hdr;

    gNoiseUav[0] = asuint(noiseCfg.x);
    gNoiseUav[1] = asuint(noiseCfg.y);
    gNoiseUav[2] = asuint(noiseCfg.z);
    gNoiseUav[3] = 0u;

    // Fixed slot 1: MAD / baseline noise record (independent of compactCapacity 256 vs 2048).
    GpuActiveCell nrec;
    nrec.cellXY = asuint(noiseCfg.z);
    nrec.flagsGrow = 0u;
    nrec.maxAbsZ = noiseCfg.x;
    nrec.zCell = noiseCfg.y;
    gCompactUav[1] = nrec;
}

groupshared float sMadBuf[512];
groupshared uint  sMadCnt;

void BitonicSort512(uint tid)
{
    for (uint k = 2u; k <= 512u; k <<= 1u)
    {
        for (uint j = k >> 1u; j > 0u; j >>= 1u)
        {
            uint block = tid / j;
            uint rem = tid - block * j;
            uint i = block * (2u * j) + rem;
            uint ixj = i + j;
            bool asc = ((i & k) == 0u);
            float a = sMadBuf[i];
            float b = sMadBuf[ixj];
            if ((a > b) == asc)
            {
                sMadBuf[i] = b;
                sMadBuf[ixj] = a;
            }
            GroupMemoryBarrierWithGroupSync();
        }
    }
}

void ComputeChannelMad512(
    Texture2D<float> curTex, Texture2D<float> prevTex,
    int w, int h, float2 invDims, float2 chScale, float2 invChScale,
    bool hasGuard, bool fadePrev, float fadeOffPrev, float quantFloor, uint tid, uint outUavSlot, bool writeCountSlot)
{
    if (tid == 0u)
        sMadCnt = 0u;
    sMadBuf[tid] = 1e30;
    sMadBuf[tid + 256u] = 1e30;
    GroupMemoryBarrierWithGroupSync();

    int hxMin = clamp((int)floor(picRect.x * invChScale.x), 0, w - 1);
    int hxMax = clamp((int)ceil(picRect.z * invChScale.x), hxMin + 1, w);
    int hyMin = clamp((int)floor(picRect.y * invChScale.y), 0, h - 1);
    int hyMax = clamp((int)ceil(picRect.w * invChScale.y), hyMin + 1, h);
    int hxSpan = max(hxMax - hxMin, 1);
    int hySpan = max(hyMax - hyMin, 1);
    float minX, maxX, minY, maxY;
    ActiveTexelBoundsAxis(picRect.x, picRect.z, chScale.x, invChScale.x, w, minX, maxX);
    ActiveTexelBoundsAxis(picRect.y, picRect.w, chScale.y, invChScale.y, h, minY, maxY);

    // 64 x 16 = 1,024 stratified Camera-block probes (4 per thread) with coprime permutation
    // (997 is prime, gcd(997, 1024) == 1 -> bijection over [0..1023]) so sMadBuf[0..511] samples
    // uniformly across all rows and columns even when >512 non-P_SKIP samples saturate the buffer.
    for (uint stepIdx = 0u; stepIdx < 4u; ++stepIdx)
    {
        uint sid = ((tid + stepIdx * 256u) * 997u) & 1023u;
        uint gx = sid & 63u;
        uint gy = sid >> 6u;
        int hx = clamp(hxMin + (int)floor((((float)gx + 0.5) / 64.0) * (float)hxSpan), 0, w - 1);
        int hy = clamp(hyMin + (int)floor((((float)gy + 0.5) / 16.0) * (float)hySpan), 0, h - 1);
        float sx = ((float)hx + 0.5) * chScale.x;
        float sy = ((float)hy + 0.5) * chScale.y;
        bool ok = (sx >= picRect.x && sx < picRect.z && sy >= picRect.y && sy < picRect.w);
        if (ok && hasGuard)
        {
            int gbx = clamp((int)floor(sx * regCfg.z), 0, (int)grids.z - 1);
            int gby = clamp((int)floor(sy * regCfg.z), 0, (int)grids.w - 1);
            uint gbits = gGuardMap.Load(int3(gbx, gby, 0));
            // Exclude bars/overlays/water/large-objects (bit 0) AND non-Camera blocks (bit 4) for pure background MAD.
            if ((gbits & 17u) != 0u)
                ok = false;
        }
        if (ok)
        {
            float2 pc = float2(sx - picScale.x, sy - picScale.y);
            float2 prevC = ApplyHomog(mapPrev0, mapPrev1, mapPrev2, pc);
            float2 hPrev = (prevC + picScale.xy) * invChScale - 0.5;
            if (hPrev.x >= minX && hPrev.x <= maxX && hPrev.y >= minY && hPrev.y <= maxY)
            {
                float curV = curTex.Load(int3(hx, hy, 0));
                float prevV; float4 qP; int2 bP; float2 fP;
                SampleBilinFast(prevTex, w, h, invDims, hPrev.x, hPrev.y, fadePrev, fadeCfg.x, fadeOffPrev, prevV, qP, bP, fP);
                float d = abs(curV - prevV);
                if (d > quantFloor)
                {
                    uint slot = 0u;
                    InterlockedAdd(sMadCnt, 1u, slot);
                    if (slot < 512u)
                        sMadBuf[slot] = d;
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    BitonicSort512(tid);

    if (tid == 0u)
    {
        uint totalNz = sMadCnt;
        uint cnt = min(totalNz, 512u);
        float diffVar = noiseCfg.w;
        uint fellBack = 1u;
        if (cnt >= 16u)
        {
            float med = sMadBuf[cnt >> 1u];
            float madSig = mapPrev2.w * med;
            diffVar = max(madSig * madSig, noiseCfg.w);
            fellBack = 0u;
        }
        gNoiseUav[outUavSlot] = asuint(diffVar);
        if (writeCountSlot)
            gNoiseUav[3] = (totalNz & 0x7FFFFFFFu) | (fellBack << 31);
    }
}

#if FAST_OBJ_PACKED_CHROMA
void ComputeChannelMad512RG(
    Texture2D<float2> curTex, Texture2D<float2> prevTex, bool useGreen,
    int w, int h, float2 invDims, float2 chScale, float2 invChScale,
    bool hasGuard, bool fadePrev, float fadeOffPrev, float quantFloor, uint tid, uint outUavSlot)
{
    if (tid == 0u)
        sMadCnt = 0u;
    sMadBuf[tid] = 1e30;
    sMadBuf[tid + 256u] = 1e30;
    GroupMemoryBarrierWithGroupSync();

    int hxMin = clamp((int)floor(picRect.x * invChScale.x), 0, w - 1);
    int hxMax = clamp((int)ceil(picRect.z * invChScale.x), hxMin + 1, w);
    int hyMin = clamp((int)floor(picRect.y * invChScale.y), 0, h - 1);
    int hyMax = clamp((int)ceil(picRect.w * invChScale.y), hyMin + 1, h);
    int hxSpan = max(hxMax - hxMin, 1);
    int hySpan = max(hyMax - hyMin, 1);
    float minX, maxX, minY, maxY;
    ActiveTexelBoundsAxis(picRect.x, picRect.z, chScale.x, invChScale.x, w, minX, maxX);
    ActiveTexelBoundsAxis(picRect.y, picRect.w, chScale.y, invChScale.y, h, minY, maxY);

    for (uint stepIdx = 0u; stepIdx < 4u; ++stepIdx)
    {
        uint sid = ((tid + stepIdx * 256u) * 997u) & 1023u;
        uint gx = sid & 63u;
        uint gy = sid >> 6u;
        int hx = clamp(hxMin + (int)floor((((float)gx + 0.5) / 64.0) * (float)hxSpan), 0, w - 1);
        int hy = clamp(hyMin + (int)floor((((float)gy + 0.5) / 16.0) * (float)hySpan), 0, h - 1);
        float sx = ((float)hx + 0.5) * chScale.x;
        float sy = ((float)hy + 0.5) * chScale.y;
        bool ok = (sx >= picRect.x && sx < picRect.z && sy >= picRect.y && sy < picRect.w);
        if (ok && hasGuard)
        {
            int gbx = clamp((int)floor(sx * regCfg.z), 0, (int)grids.z - 1);
            int gby = clamp((int)floor(sy * regCfg.z), 0, (int)grids.w - 1);
            uint gbits = gGuardMap.Load(int3(gbx, gby, 0));
            if ((gbits & 17u) != 0u)
                ok = false;
        }
        if (ok)
        {
            float2 pc = float2(sx - picScale.x, sy - picScale.y);
            float2 prevC = ApplyHomog(mapPrev0, mapPrev1, mapPrev2, pc);
            float2 hPrev = (prevC + picScale.xy) * invChScale - 0.5;
            if (hPrev.x >= minX && hPrev.x <= maxX && hPrev.y >= minY && hPrev.y <= maxY)
            {
                float2 curV2 = curTex.Load(int3(hx, hy, 0));
                float curV = useGreen ? curV2.y : curV2.x;
                float prevV; float4 qP; int2 bP; float2 fP;
                SampleBilinFastRG(prevTex, w, h, invDims, hPrev.x, hPrev.y, useGreen, fadePrev, fadeCfg.x, fadeOffPrev, prevV, qP, bP, fP);
                float d = abs(curV - prevV);
                if (d > quantFloor)
                {
                    uint slot = 0u;
                    InterlockedAdd(sMadCnt, 1u, slot);
                    if (slot < 512u)
                        sMadBuf[slot] = d;
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    BitonicSort512(tid);

    if (tid == 0u)
    {
        uint totalNz = sMadCnt;
        uint cnt = min(totalNz, 512u);
        float diffVar = noiseCfg.w;
        if (cnt >= 16u)
        {
            float med = sMadBuf[cnt >> 1u];
            float madSig = mapPrev2.w * med;
            diffVar = max(madSig * madSig, noiseCfg.w);
        }
        gNoiseUav[outUavSlot] = asuint(diffVar);
    }
}
#endif

// Pass 0b: 3-SM parallel P_SKIP-immune stratified Camera-block MAD noise estimator + header clear.
// Dispatched with Dispatch(hasChroma && needMadChroma ? 3 : 1, 1, 1) so Y, Cb, Cr run concurrently across 3 SMs!
// Each group writes its own disjoint element in 16-byte gNoiseUav[0..3]; Pass 1 thread (0,0) mirrors to gCompactUav[1].
[numthreads(256, 1, 1)]
void CSComputeMadAndClear(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
    uint tid = gtid.x;
    uint chIdx = gid.x;
    int w = (int)dims.x;
    int h = (int)dims.y;
    int cw = (int)dims.z;
    int ch = (int)dims.w;
    float2 invDims = mapPrev2.yz;
    float2 invCDims = mapNext2.zw;
    float quantFloor = mapNext2.y;
    bool hasChroma = (flags.x != 0u);
    bool hasGuard = (flags.z != 0u);
    bool fadePrev = (flags.w & 4u) != 0u;
    bool needMadLuma = (flags.w & 32u) != 0u;
    bool needMadChroma = (flags.w & 64u) != 0u;

    if (chIdx == 0u)
    {
        if (tid == 0u)
        {
            GpuActiveCell hdr;
            hdr.cellXY = 0u;
            hdr.flagsGrow = (limits.z & 0xFFFFu) | ((limits.w & 0xFFFFu) << 16);
            hdr.maxAbsZ = 0.0;
            hdr.zCell = 0.0;
            gCompactUav[0] = hdr;
            if (!needMadLuma)
            {
                gNoiseUav[0] = asuint(noiseCfg.x);
                gNoiseUav[3] = 0u;
            }
            if (!(hasChroma && needMadChroma))
            {
                gNoiseUav[1] = asuint(noiseCfg.y);
                gNoiseUav[2] = asuint(noiseCfg.z);
            }
        }
        if (needMadLuma)
        {
            float2 lScale = float2(picScale.z, picScale.z);
            float2 lInvScale = float2(picScale.w, picScale.w);
            ComputeChannelMad512(gLumaCur, gLumaPrev, w, h, invDims, lScale, lInvScale, hasGuard, fadePrev, fadeCfg.y, quantFloor, tid, 0u, true);
        }
    }
    else if (chIdx == 1u && hasChroma && needMadChroma)
    {
        float2 cScale = float2(picScale.z * (float)w * invCDims.x, picScale.z * (float)h * invCDims.y);
        float2 cInvScale = 1.0 / cScale;
#if FAST_OBJ_PACKED_CHROMA
        ComputeChannelMad512RG(gCbCrCur, gCbCrPrev, false, cw, ch, invCDims, cScale, cInvScale, hasGuard, fadePrev, CHROMA_OFF_PREV, quantFloor, tid, 1u);
#else
        ComputeChannelMad512(gCbCur, gCbPrev, cw, ch, invCDims, cScale, cInvScale, hasGuard, fadePrev, CHROMA_OFF_PREV, quantFloor, tid, 1u, false);
#endif
    }
    else if (chIdx == 2u && hasChroma && needMadChroma)
    {
        float2 cScale = float2(picScale.z * (float)w * invCDims.x, picScale.z * (float)h * invCDims.y);
        float2 cInvScale = 1.0 / cScale;
#if FAST_OBJ_PACKED_CHROMA
        ComputeChannelMad512RG(gCbCrCur, gCbCrPrev, true, cw, ch, invCDims, cScale, cInvScale, hasGuard, fadePrev, CHROMA_OFF_PREV, quantFloor, tid, 2u);
#else
        ComputeChannelMad512(gCrCur, gCrPrev, cw, ch, invCDims, cScale, cInvScale, hasGuard, fadePrev, CHROMA_OFF_PREV, quantFloor, tid, 2u, false);
#endif
    }
}
)HLSL";

		const char* const kFastObjectGpuHlslPart3 = R"HLSL(
#ifndef FAST_OBJ_HAS_CHROMA
#define FAST_OBJ_HAS_CHROMA 1
#endif
#ifndef FAST_OBJ_DORMANT
#define FAST_OBJ_DORMANT 0
#endif
#ifndef FAST_OBJ_TILE_FAST
#define FAST_OBJ_TILE_FAST 0
#endif
#ifndef FAST_OBJ_TILE16
#define FAST_OBJ_TILE16 0
#endif
#ifndef FAST_OBJ_CHROMA_420
#define FAST_OBJ_CHROMA_420 0
#endif
#ifndef FAST_OBJ_ACTIVE_TILES
#define FAST_OBJ_ACTIVE_TILES 0
#endif
// Derived P8 outer-border recovery variance multiplier: (kIsolatedWakeSigma / kSeedSigma)^2 = (6/4)^2 = (3/2)^2.
#define FAST_OBJ_BORDER_SIGMA_RATIO (3.0 / 2.0)
#define FAST_OBJ_BORDER_VAR_MUL (FAST_OBJ_BORDER_SIGMA_RATIO * FAST_OBJ_BORDER_SIGMA_RATIO)

#if !FAST_OBJ_TILE16
#if FAST_OBJ_TILE_FAST
// 100%-overlapped 3-frame shared tiles with odd bank-conflict-free strides (19 and 23):
// Luma only: cur 19x10 (190) + prev 23x14 (322) + next 23x14 (322) = 3,336 B TGSM.
// 3-DOF Chroma tile fast path (Luma + Cb + Cr): 3 * 3,336 B = 10,008 B (+ 4.6 KB reduce = 14.3 KB < 32 KB!).
groupshared float sCurT[190];
groupshared float sPrevT[322];
groupshared float sNextT[322];
#if FAST_OBJ_HAS_CHROMA
groupshared float sCurCb[190];
groupshared float sPrevCb[322];
groupshared float sNextCb[322];
groupshared float sCurCr[190];
groupshared float sPrevCr[322];
groupshared float sNextCr[322];
#endif
#elif !FAST_OBJ_DORMANT
groupshared float sCurY[190];
#endif
groupshared float sMaxZ[128];
groupshared float sPosY[128];  // Stage 1: max(uY, 0); Stage 2: exact zY
groupshared float sNegY[128];  // Stage 1: max(-uY, 0)
#if FAST_OBJ_HAS_CHROMA
groupshared float sMaxChi2[128];
groupshared float sPosCb[128]; // Stage 1: max(uCb, 0); Stage 2: exact zCb
groupshared float sNegCb[128];
groupshared float sPosCr[128]; // Stage 1: max(uCr, 0); Stage 2: exact zCr
groupshared float sNegCr[128];
#endif
groupshared uint  sActGrow[128]; // Packed: (act << 16) | grow
groupshared uint  sCellPass[8];  // 1 if 4x4 cell's exact upper bound could possibly trigger
groupshared uint  sGroupAnyPass; // Threadgroup-wide OR of sCellPass[] (uniform early-out)
groupshared uint  sGroupAnyOk;   // Threadgroup-wide OR of ok after guard check (uniform early-out)

#if FAST_OBJ_TILE_FAST
float CurvFromTilePrev(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9))
        return 0.0;
    uint r1 = r0 + 23u;
    float a = sPrevT[r0], b = sPrevT[r0 + 1u], c = sPrevT[r1], d = sPrevT[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sPrevT[r0 - 1u], bp = sPrevT[r0 + 2u];
        float cm = sPrevT[r1 - 1u], dp = sPrevT[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sPrevT[rm], bm = sPrevT[rm + 1u];
        float cp = sPrevT[rp], dp = sPrevT[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6)
        bnd /= abs(fadeGain);
    return bnd;
}

float CurvFromTileNext(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9))
        return 0.0;
    uint r1 = r0 + 23u;
    float a = sNextT[r0], b = sNextT[r0 + 1u], c = sNextT[r1], d = sNextT[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sNextT[r0 - 1u], bp = sNextT[r0 + 2u];
        float cm = sNextT[r1 - 1u], dp = sNextT[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sNextT[rm], bm = sNextT[rm + 1u];
        float cp = sNextT[rp], dp = sNextT[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6)
        bnd /= abs(fadeGain);
    return bnd;
}

#if FAST_OBJ_HAS_CHROMA
float CurvFromTilePrevCb(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9)) return 0.0;
    uint r1 = r0 + 23u;
    float a = sPrevCb[r0], b = sPrevCb[r0 + 1u], c = sPrevCb[r1], d = sPrevCb[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sPrevCb[r0 - 1u], bp = sPrevCb[r0 + 2u];
        float cm = sPrevCb[r1 - 1u], dp = sPrevCb[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sPrevCb[rm], bm = sPrevCb[rm + 1u];
        float cp = sPrevCb[rp], dp = sPrevCb[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6) bnd /= abs(fadeGain);
    return bnd;
}

float CurvFromTileNextCb(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9)) return 0.0;
    uint r1 = r0 + 23u;
    float a = sNextCb[r0], b = sNextCb[r0 + 1u], c = sNextCb[r1], d = sNextCb[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sNextCb[r0 - 1u], bp = sNextCb[r0 + 2u];
        float cm = sNextCb[r1 - 1u], dp = sNextCb[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sNextCb[rm], bm = sNextCb[rm + 1u];
        float cp = sNextCb[rp], dp = sNextCb[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6) bnd /= abs(fadeGain);
    return bnd;
}

float CurvFromTilePrevCr(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9)) return 0.0;
    uint r1 = r0 + 23u;
    float a = sPrevCr[r0], b = sPrevCr[r0 + 1u], c = sPrevCr[r1], d = sPrevCr[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sPrevCr[r0 - 1u], bp = sPrevCr[r0 + 2u];
        float cm = sPrevCr[r1 - 1u], dp = sPrevCr[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sPrevCr[rm], bm = sPrevCr[rm + 1u];
        float cp = sPrevCr[rp], dp = sPrevCr[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6) bnd /= abs(fadeGain);
    return bnd;
}

float CurvFromTileNextCr(uint r0, float fx, float fy, bool doFade, float fadeGain)
{
    float wx = 0.5 * min(fx, 1.0 - fx);
    float wy = 0.5 * min(fy, 1.0 - fy);
    if (!(wx > 1e-9) && !(wy > 1e-9)) return 0.0;
    uint r1 = r0 + 23u;
    float a = sNextCr[r0], b = sNextCr[r0 + 1u], c = sNextCr[r1], d = sNextCr[r1 + 1u];
    float maxD2x = 0.0, maxD2y = 0.0;
    if (wx > 1e-9)
    {
        float am = sNextCr[r0 - 1u], bp = sNextCr[r0 + 2u];
        float cm = sNextCr[r1 - 1u], dp = sNextCr[r1 + 2u];
        maxD2x = max(max(abs(am - 2.0 * a + b), abs(a - 2.0 * b + bp)),
                     max(abs(cm - 2.0 * c + d), abs(c - 2.0 * d + dp)));
    }
    if (wy > 1e-9)
    {
        uint rm = r0 - 23u, rp = r1 + 23u;
        float am = sNextCr[rm], bm = sNextCr[rm + 1u];
        float cp = sNextCr[rp], dp = sNextCr[rp + 1u];
        maxD2y = max(max(abs(am - 2.0 * a + c), abs(a - 2.0 * c + cp)),
                     max(abs(bm - 2.0 * b + d), abs(b - 2.0 * d + dp)));
    }
    float bnd = wx * maxD2x + wy * maxD2y;
    if (doFade && abs(fadeGain) > 1e-6) bnd /= abs(fadeGain);
    return bnd;
}
#endif
#endif
)HLSL";

		const char* const kFastObjectGpuHlslPart3b = R"HLSL(
// Pass 1: Camera-compensated 3-frame same-polarity residual + exact 4x4 cell upper-bound
// curvature/Sobel gate + optional half-res Cb/Cr 3-DOF chi^2 + single-barrier 4x4 reduction
// + fused bounded InterlockedAdd active-cell compaction into <= 4 KB buffer.
[numthreads(16, 8, 1)]
void CSResidualAndReduce(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
    int w = (int)dims.x;
    int h = (int)dims.y;
    float2 invDims = mapPrev2.yz;
    uint stride = limits.y;
    bool writeZ = (flags.w & 2u) != 0u;
    bool writeCellGrid = (flags.w & 16u) != 0u;
    bool fadePrev = (flags.w & 4u) != 0u;
    bool fadeNext = (flags.w & 8u) != 0u;
#if FAST_OBJ_ACTIVE_TILES
    uint4 tileDesc = gActiveTiles[gid.z];
    uint effGidX = (tileDesc.x >> 4u) + gid.x;
    uint effGidY = (tileDesc.y >> 3u) + gid.y;
    uint effDtidX = effGidX * 16u + gtid.x;
    uint effDtidY = effGidY * 8u + gtid.y;
#else
    uint effGidX = gid.x;
    uint effGidY = gid.y;
    uint effDtidX = dtid.x;
    uint effDtidY = dtid.y;
#endif
#if FAST_OBJ_HAS_CHROMA
#if FAST_OBJ_ACTIVE_TILES
    bool hasChroma = (flags.x != 0u) && ((tileDesc.z & 1u) != 0u);
#else
    bool hasChroma = (flags.x != 0u);
#endif
#endif
    bool hasGrain = (flags.y != 0u);
    bool hasGuard = (flags.z != 0u);

    float scale = picScale.z;
    float invScale = picScale.w;

    // Mirror 3-SM parallel MAD noise from gNoiseSrv[0..3] into gCompactUav[1] (1 single thread, zero race).
    if (gid.x == 0u && gid.y == 0u && gid.z == 0u && gtid.x == 0u && gtid.y == 0u && (flags.w & 32u) != 0u)
    {
        GpuActiveCell nrec;
        nrec.maxAbsZ = asfloat(gNoiseSrv[0]);
        nrec.zCell = asfloat(gNoiseSrv[1]);
        nrec.cellXY = gNoiseSrv[2];
        nrec.flagsGrow = gNoiseSrv[3];
        gCompactUav[1] = nrec;
    }

    // Speedup #3a: Uniform zero-barrier picRect + guard-block early-out (skips bars & large P8 players with 0 barriers!).
    // Uses uniform `groupActive` guard (zero mid-shader `return;` before later barriers — strict WARP & HW safe!).
    bool fastSparseOut = (!writeZ && !writeCellGrid);
    bool groupActive = true;
    if (fastSparseOut)
    {
        float grpMinX = ((float)(effGidX * 16u * stride) + 0.5) * scale;
        float grpMaxX = ((float)((effGidX * 16u + 15u) * stride) + 0.5) * scale;
        float grpMinY = ((float)(effGidY * 8u * stride) + 0.5) * scale;
        float grpMaxY = ((float)((effGidY * 8u + 7u) * stride) + 0.5) * scale;
        if (grpMaxX < picRect.x || grpMinX >= picRect.z || grpMaxY < picRect.y || grpMinY >= picRect.w)
        {
            groupActive = false;
        }
        else if (hasGuard)
        {
            int gbx0 = clamp((int)floor(grpMinX * regCfg.z), 0, (int)grids.z - 1);
            int gbx1 = clamp((int)floor(grpMaxX * regCfg.z), 0, (int)grids.z - 1);
            int gby0 = clamp((int)floor(grpMinY * regCfg.z), 0, (int)grids.w - 1);
            int gby1 = clamp((int)floor(grpMaxY * regCfg.z), 0, (int)grids.w - 1);
            if ((gbx1 - gbx0) <= 2 && (gby1 - gby0) <= 2)
            {
                bool anyUnmasked = false;
                for (int gy = gby0; gy <= gby1; ++gy)
                {
                    for (int gx = gbx0; gx <= gbx1; ++gx)
                    {
                        if ((gGuardMap.Load(int3(gx, gy, 0)) & 1u) == 0u)
                            anyUnmasked = true;
                    }
                }
                if (!anyUnmasked)
                    groupActive = false;
            }
        }
    }

    if (groupActive)
    {
    int hx = (int)(effDtidX * stride);
    int hy = (int)(effDtidY * stride);
    bool inBounds = (hx < w && hy < h);
    float sx = ((float)hx + 0.5) * scale;
    float sy = ((float)hy + 0.5) * scale;
    bool ok = inBounds && (sx >= picRect.x && sx < picRect.z && sy >= picRect.y && sy < picRect.w);
    float borderVarMul = 1.0;

    uint tid = gtid.y * 16u + gtid.x;
    if (hasGuard && ok)
    {
        int gbx = clamp((int)floor(sx * regCfg.z), 0, (int)grids.z - 1);
        int gby = clamp((int)floor(sy * regCfg.z), 0, (int)grids.w - 1);
        uint gbits = gGuardMap.Load(int3(gbx, gby, 0));
        if ((gbits & 1u) != 0u)
            ok = false;
        else if ((gbits & 32u) != 0u)
            borderVarMul = FAST_OBJ_BORDER_VAR_MUL;
    }

    {

    float2 hPrev = float2(-1.0, -1.0);
    float2 hNext = float2(-1.0, -1.0);
    if (ok)
    {
        float2 pc = float2(sx - picScale.x, sy - picScale.y);
        float2 prevC = ApplyHomog(mapPrev0, mapPrev1, mapPrev2, pc);
        float2 nextC = ApplyHomog(mapNext0, mapNext1, mapNext2, pc);
        hPrev = (prevC + picScale.xy) * invScale - 0.5;
        hNext = (nextC + picScale.xy) * invScale - 0.5;

        float minX, maxX, minY, maxY;
        ActiveTexelBoundsAxis(picRect.x, picRect.z, scale, invScale, w, minX, maxX);
        ActiveTexelBoundsAxis(picRect.y, picRect.w, scale, invScale, h, minY, maxY);
        if (!(hPrev.x >= minX && hPrev.x <= maxX && hPrev.y >= minY && hPrev.y <= maxY &&
              hNext.x >= minX && hNext.x <= maxX && hNext.y >= minY && hNext.y <= maxY))
        {
            ok = false;
        }
    }

#if FAST_OBJ_TILE_FAST
    // Concurrent 3-frame GatherRed load before ONE single barrier (supports full 8-DOF homographies!).
    float2 t0Src = (float2((float)(effGidX * 16u), (float)(effGidY * 8u)) + 0.5) * scale;
    float2 t0Pc = t0Src - picScale.xy;
    float2 t0PrevH = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, t0Pc) + picScale.xy) * invScale - 0.5;
    float2 t0NextH = (ApplyHomog(mapNext0, mapNext1, mapNext2, t0Pc) + picScale.xy) * invScale - 0.5;
    int prevOx = (int)floor(clamp(t0PrevH.x, 0.0, (float)(w - 1))) - 2;
    int prevOy = (int)floor(clamp(t0PrevH.y, 0.0, (float)(h - 1))) - 2;
    int nextOx = (int)floor(clamp(t0NextH.x, 0.0, (float)(w - 1))) - 2;
    int nextOy = (int)floor(clamp(t0NextH.y, 0.0, (float)(h - 1))) - 2;

    if (tid < 45u)
    {
        uint qy = tid / 9u;
        uint qx = tid - qy * 9u;
        float2 uv = (float2((float)((int)(effGidX * 16u) - 1 + (int)(qx * 2u)),
                            (float)((int)(effGidY * 8u)  - 1 + (int)(qy * 2u))) + 1.0) * invDims;
        float4 g = gLumaCur.GatherRed(gPointClamp, uv);
        uint r0 = (qy * 2u) * 19u + (qx * 2u);
        sCurT[r0] = g.w; sCurT[r0 + 1u] = g.z;
        sCurT[r0 + 19u] = g.x; sCurT[r0 + 20u] = g.y;
#if FAST_OBJ_HAS_CHROMA
        if (hasChroma)
        {
#if FAST_OBJ_PACKED_CHROMA
            float4 gc = gCbCrCur.GatherRed(gPointClamp, uv);
            float4 gr = gCbCrCur.GatherGreen(gPointClamp, uv);
#else
            float4 gc = gCbCur.GatherRed(gPointClamp, uv);
            float4 gr = gCrCur.GatherRed(gPointClamp, uv);
#endif
            sCurCb[r0] = gc.w; sCurCb[r0 + 1u] = gc.z;
            sCurCb[r0 + 19u] = gc.x; sCurCb[r0 + 20u] = gc.y;
            sCurCr[r0] = gr.w; sCurCr[r0 + 1u] = gr.z;
            sCurCr[r0 + 19u] = gr.x; sCurCr[r0 + 20u] = gr.y;
        }
#endif
    }
    if (tid < 77u)
    {
        uint qy = tid / 11u;
        uint qx = tid - qy * 11u;
        float2 uv = (float2((float)(prevOx + (int)(qx * 2u)), (float)(prevOy + (int)(qy * 2u))) + 1.0) * invDims;
        float4 g = gLumaPrev.GatherRed(gPointClamp, uv);
        uint r0 = (qy * 2u) * 23u + (qx * 2u);
        sPrevT[r0] = g.w; sPrevT[r0 + 1u] = g.z;
        sPrevT[r0 + 23u] = g.x; sPrevT[r0 + 24u] = g.y;
#if FAST_OBJ_HAS_CHROMA
        if (hasChroma)
        {
#if FAST_OBJ_PACKED_CHROMA
            float4 gc = gCbCrPrev.GatherRed(gPointClamp, uv);
            float4 gr = gCbCrPrev.GatherGreen(gPointClamp, uv);
#else
            float4 gc = gCbPrev.GatherRed(gPointClamp, uv);
            float4 gr = gCrPrev.GatherRed(gPointClamp, uv);
#endif
            sPrevCb[r0] = gc.w; sPrevCb[r0 + 1u] = gc.z;
            sPrevCb[r0 + 23u] = gc.x; sPrevCb[r0 + 24u] = gc.y;
            sPrevCr[r0] = gr.w; sPrevCr[r0 + 1u] = gr.z;
            sPrevCr[r0 + 23u] = gr.x; sPrevCr[r0 + 24u] = gr.y;
        }
#endif
    }
    if (tid >= 51u)
    {
        uint tN = tid - 51u;
        uint qy = tN / 11u;
        uint qx = tN - qy * 11u;
        float2 uv = (float2((float)(nextOx + (int)(qx * 2u)), (float)(nextOy + (int)(qy * 2u))) + 1.0) * invDims;
        float4 g = gLumaNext.GatherRed(gPointClamp, uv);
        uint r0 = (qy * 2u) * 23u + (qx * 2u);
        sNextT[r0] = g.w; sNextT[r0 + 1u] = g.z;
        sNextT[r0 + 23u] = g.x; sNextT[r0 + 24u] = g.y;
#if FAST_OBJ_HAS_CHROMA
        if (hasChroma)
        {
#if FAST_OBJ_PACKED_CHROMA
            float4 gc = gCbCrNext.GatherRed(gPointClamp, uv);
            float4 gr = gCbCrNext.GatherGreen(gPointClamp, uv);
#else
            float4 gc = gCbNext.GatherRed(gPointClamp, uv);
            float4 gr = gCrNext.GatherRed(gPointClamp, uv);
#endif
            sNextCb[r0] = gc.w; sNextCb[r0 + 1u] = gc.z;
            sNextCb[r0 + 23u] = gc.x; sNextCb[r0 + 24u] = gc.y;
            sNextCr[r0] = gr.w; sNextCr[r0 + 1u] = gr.z;
            sNextCr[r0 + 23u] = gr.x; sNextCr[r0 + 24u] = gr.y;
        }
#endif
    }
    GroupMemoryBarrierWithGroupSync();
#elif !FAST_OBJ_DORMANT
    if (tid < 45u)
    {
        uint qy = tid / 9u;
        uint qx = tid - qy * 9u;
        float2 uv = (float2((float)((int)(effGidX * 16u) - 1 + (int)(qx * 2u)),
                            (float)((int)(effGidY * 8u)  - 1 + (int)(qy * 2u))) + 1.0) * invDims;
        float4 g = gLumaCur.GatherRed(gPointClamp, uv);
        uint r0 = (qy * 2u) * 19u + (qx * 2u);
        sCurY[r0] = g.w; sCurY[r0 + 1u] = g.z;
        sCurY[r0 + 19u] = g.x; sCurY[r0 + 20u] = g.y;
    }
    GroupMemoryBarrierWithGroupSync();
#endif
)HLSL";

		const char* const kFastObjectGpuHlslPart3c = R"HLSL(
    // Stage 1: Exact raw residuals rY (and rCb, rCr) + variance-only upper bounds u = r / sqrt(diffVar).
    bool useCbNoise = ((flags.w & 128u) != 0u) || ((flags.w & 32u) == 0u);
    float3 baseNoise = useCbNoise ? noiseCfg.xyz : float3(asfloat(gNoiseSrv[0]), asfloat(gNoiseSrv[1]), asfloat(gNoiseSrv[2]));
    float diffVar = baseNoise.x;
    float rY = 0.0;
    float uY = 0.0;
    uint isValid = ok ? 1u : 0u;

#if FAST_OBJ_TILE_FAST
    // Keep ONLY pr0/nr0/pfx/pfy/nfx/nfy live across Stage 1 barriers (frees 24 float4 quad registers!).
    uint pr0 = 0u, nr0 = 0u;
    float pfx = 0.0, pfy = 0.0, nfx = 0.0, nfy = 0.0;
#else
    float4 qPrevY = float4(0.0, 0.0, 0.0, 0.0), qNextY = float4(0.0, 0.0, 0.0, 0.0);
    int2 bPrevXY = int2(0, 0), bNextXY = int2(0, 0);
    float2 fPrevXY = float2(0.0, 0.0), fNextXY = float2(0.0, 0.0);
#endif
#if FAST_OBJ_HAS_CHROMA
    float rCb = 0.0, rCr = 0.0, uCb = 0.0, uCr = 0.0, uChi2 = 0.0;
#if !FAST_OBJ_TILE_FAST
    float4 qPrevCb = float4(0.0, 0.0, 0.0, 0.0), qNextCb = float4(0.0, 0.0, 0.0, 0.0);
    int2 bPrevCb = int2(0, 0), bNextCb = int2(0, 0);
    float2 fPrevCb = float2(0.0, 0.0), fNextCb = float2(0.0, 0.0);
    float4 qPrevCr = float4(0.0, 0.0, 0.0, 0.0), qNextCr = float4(0.0, 0.0, 0.0, 0.0);
    int2 bPrevCr = int2(0, 0), bNextCr = int2(0, 0);
    float2 fPrevCr = float2(0.0, 0.0), fNextCr = float2(0.0, 0.0);
#endif
#endif

    if (ok)
    {
        if (hasGrain)
        {
            float gv = SampleGrainVar(sx, sy);
            diffVar = 2.0 * gv + noiseCfg.w;
        }

#if FAST_OBJ_TILE_FAST
        float curY = sCurT[(gtid.y + 1u) * 19u + (gtid.x + 1u)];
        float cpx = clamp(hPrev.x, 0.0, (float)(w - 1));
        float cpy = clamp(hPrev.y, 0.0, (float)(h - 1));
        int px0 = (int)floor(cpx), py0 = (int)floor(cpy);
        pfx = cpx - (float)px0; pfy = cpy - (float)py0;
        pr0 = (uint)(py0 - prevOy) * 23u + (uint)(px0 - prevOx);
        float4 pQuad = float4(sPrevT[pr0], sPrevT[pr0 + 1u], sPrevT[pr0 + 23u], sPrevT[pr0 + 24u]);
        float prevY = (pQuad.x * (1.0 - pfx) + pQuad.y * pfx) * (1.0 - pfy) +
                      (pQuad.z * (1.0 - pfx) + pQuad.w * pfx) * pfy;
        if (fadePrev && abs(fadeCfg.x) > 1e-6) prevY = (prevY - fadeCfg.y) / fadeCfg.x;

        float cnx = clamp(hNext.x, 0.0, (float)(w - 1));
        float cny = clamp(hNext.y, 0.0, (float)(h - 1));
        int nx0 = (int)floor(cnx), ny0 = (int)floor(cny);
        nfx = cnx - (float)nx0; nfy = cny - (float)ny0;
        nr0 = (uint)(ny0 - nextOy) * 23u + (uint)(nx0 - nextOx);
        float4 nQuad = float4(sNextT[nr0], sNextT[nr0 + 1u], sNextT[nr0 + 23u], sNextT[nr0 + 24u]);
        float nextY = (nQuad.x * (1.0 - nfx) + nQuad.y * nfx) * (1.0 - nfy) +
                      (nQuad.z * (1.0 - nfx) + nQuad.w * nfx) * nfy;
        if (fadeNext && abs(fadeCfg.z) > 1e-6) nextY = (nextY - fadeCfg.w) / fadeCfg.z;
#else
#if !FAST_OBJ_DORMANT
        float curY = sCurY[(gtid.y + 1u) * 19u + (gtid.x + 1u)];
#else
        float curY = gLumaCur.Load(int3(hx, hy, 0));
#endif
        float prevY, nextY;
        SampleBilinFast(gLumaPrev, w, h, invDims, hPrev.x, hPrev.y, fadePrev, fadeCfg.x, fadeCfg.y, prevY, qPrevY, bPrevXY, fPrevXY);
        SampleBilinFast(gLumaNext, w, h, invDims, hNext.x, hNext.y, fadeNext, fadeCfg.z, fadeCfg.w, nextY, qNextY, bNextXY, fNextXY);
#endif
        rY = SamePolarityResidual(curY - prevY, curY - nextY);
        uY = (rY != 0.0) ? (rY * rsqrt(max(diffVar * borderVarMul, 1e-24))) : 0.0;

#if FAST_OBJ_HAS_CHROMA
        if (hasChroma)
        {
#if FAST_OBJ_TILE_FAST
            // Shared-tile 3-DOF Chroma fast path: reuse pr0/nr0/pfx/pfy/nfx/nfy with ZERO extra texture fetches
            // and ZERO float4 quads kept live across Stage 1 barriers (re-read from TGSM in Stage 2 only).
            float curCb = sCurCb[(gtid.y + 1u) * 19u + (gtid.x + 1u)];
            float4 pQuadCb = float4(sPrevCb[pr0], sPrevCb[pr0 + 1u], sPrevCb[pr0 + 23u], sPrevCb[pr0 + 24u]);
            float prevCb = (pQuadCb.x * (1.0 - pfx) + pQuadCb.y * pfx) * (1.0 - pfy) +
                           (pQuadCb.z * (1.0 - pfx) + pQuadCb.w * pfx) * pfy;
            if (fadePrev && abs(fadeCfg.x) > 1e-6) prevCb = (prevCb - CHROMA_OFF_PREV) / fadeCfg.x;
            float4 nQuadCb = float4(sNextCb[nr0], sNextCb[nr0 + 1u], sNextCb[nr0 + 23u], sNextCb[nr0 + 24u]);
            float nextCb = (nQuadCb.x * (1.0 - nfx) + nQuadCb.y * nfx) * (1.0 - nfy) +
                           (nQuadCb.z * (1.0 - nfx) + nQuadCb.w * nfx) * nfy;
            if (fadeNext && abs(fadeCfg.z) > 1e-6) nextCb = (nextCb - CHROMA_OFF_NEXT) / fadeCfg.z;

            float curCr = sCurCr[(gtid.y + 1u) * 19u + (gtid.x + 1u)];
            float4 pQuadCr = float4(sPrevCr[pr0], sPrevCr[pr0 + 1u], sPrevCr[pr0 + 23u], sPrevCr[pr0 + 24u]);
            float prevCr = (pQuadCr.x * (1.0 - pfx) + pQuadCr.y * pfx) * (1.0 - pfy) +
                           (pQuadCr.z * (1.0 - pfx) + pQuadCr.w * pfx) * pfy;
            if (fadePrev && abs(fadeCfg.x) > 1e-6) prevCr = (prevCr - CHROMA_OFF_PREV) / fadeCfg.x;
            float4 nQuadCr = float4(sNextCr[nr0], sNextCr[nr0 + 1u], sNextCr[nr0 + 23u], sNextCr[nr0 + 24u]);
            float nextCr = (nQuadCr.x * (1.0 - nfx) + nQuadCr.y * nfx) * (1.0 - nfy) +
                           (nQuadCr.z * (1.0 - nfx) + nQuadCr.w * nfx) * nfy;
            if (fadeNext && abs(fadeCfg.z) > 1e-6) nextCr = (nextCr - CHROMA_OFF_NEXT) / fadeCfg.z;
#else
            int cw = (int)dims.z;
            int ch = (int)dims.w;
            float2 invCDims = mapNext2.zw;
            int chx = hx;
            int chy = hy;
            float2 chPrev = hPrev;
            float2 chNext = hNext;
            bool chromaBoundsOk = true;
            if ((flags.w & 256u) != 0u)
            {
                float2 cScale = float2(scale * (float)w * invCDims.x, scale * (float)h * invCDims.y);
                float2 invCScale = 1.0 / cScale;
                chx = clamp((int)floor(sx * invCScale.x), 0, cw - 1);
                chy = clamp((int)floor(sy * invCScale.y), 0, ch - 1);
                float2 cpc = float2(((float)chx + 0.5) * cScale.x - picScale.x, ((float)chy + 0.5) * cScale.y - picScale.y);
                chPrev = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, cpc) + picScale.xy) * invCScale - 0.5;
                chNext = (ApplyHomog(mapNext0, mapNext1, mapNext2, cpc) + picScale.xy) * invCScale - 0.5;
                float cMinX, cMaxX, cMinY, cMaxY;
                ActiveTexelBoundsAxis(picRect.x, picRect.z, cScale.x, invCScale.x, cw, cMinX, cMaxX);
                ActiveTexelBoundsAxis(picRect.y, picRect.w, cScale.y, invCScale.y, ch, cMinY, cMaxY);
                chromaBoundsOk = (chPrev.x >= cMinX && chPrev.x <= cMaxX && chPrev.y >= cMinY && chPrev.y <= cMaxY &&
                                  chNext.x >= cMinX && chNext.x <= cMaxX && chNext.y >= cMinY && chNext.y <= cMaxY);
            }
            if (chromaBoundsOk)
            {
#if FAST_OBJ_PACKED_CHROMA
                float2 curCbCr = gCbCrCur.Load(int3(chx, chy, 0));
                float curCb = curCbCr.x;
                float curCr = curCbCr.y;
                float prevCb, nextCb, prevCr, nextCr;
                SampleBilinFastRG(gCbCrPrev, cw, ch, invCDims, chPrev.x, chPrev.y, false, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, prevCb, qPrevCb, bPrevCb, fPrevCb);
                SampleBilinFastRG(gCbCrNext, cw, ch, invCDims, chNext.x, chNext.y, false, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nextCb, qNextCb, bNextCb, fNextCb);
                SampleBilinFastRG(gCbCrPrev, cw, ch, invCDims, chPrev.x, chPrev.y, true,  fadePrev, fadeCfg.x, CHROMA_OFF_PREV, prevCr, qPrevCr, bPrevCr, fPrevCr);
                SampleBilinFastRG(gCbCrNext, cw, ch, invCDims, chNext.x, chNext.y, true,  fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nextCr, qNextCr, bNextCr, fNextCr);
#else
                float curCb = gCbCur.Load(int3(chx, chy, 0));
                float prevCb, nextCb;
                SampleBilinFast(gCbPrev, cw, ch, invCDims, chPrev.x, chPrev.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, prevCb, qPrevCb, bPrevCb, fPrevCb);
                SampleBilinFast(gCbNext, cw, ch, invCDims, chNext.x, chNext.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nextCb, qNextCb, bNextCb, fNextCb);

                float curCr = gCrCur.Load(int3(chx, chy, 0));
                float prevCr, nextCr;
                SampleBilinFast(gCrPrev, cw, ch, invCDims, chPrev.x, chPrev.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, prevCr, qPrevCr, bPrevCr, fPrevCr);
                SampleBilinFast(gCrNext, cw, ch, invCDims, chNext.x, chNext.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nextCr, qNextCr, bNextCr, fNextCr);
#endif
                rCb = SamePolarityResidual(curCb - prevCb, curCb - nextCb);
                rCr = SamePolarityResidual(curCr - prevCr, curCr - nextCr);
            }
#endif
#if FAST_OBJ_TILE_FAST
            rCb = SamePolarityResidual(curCb - prevCb, curCb - nextCb);
            rCr = SamePolarityResidual(curCr - prevCr, curCr - nextCr);
#endif
            float varCb = hasGrain ? diffVar : baseNoise.y;
            uCb = (rCb != 0.0) ? (rCb * rsqrt(max(varCb * borderVarMul, 1e-24))) : 0.0;

            float varCr = hasGrain ? diffVar : baseNoise.z;
            uCr = (rCr != 0.0) ? (rCr * rsqrt(max(varCr * borderVarMul, 1e-24))) : 0.0;

            uChi2 = uY * uY + uCb * uCb + uCr * uCr;
        }
#endif
    }
)HLSL";

		const char* const kFastObjectGpuHlslPart4 = R"HLSL(
    uint subX = gtid.x >> 2u;
    uint subY = gtid.y >> 2u;
    uint subId = subY * 4u + subX;
    uint lane = (gtid.y & 3u) * 4u + (gtid.x & 3u);
    uint subBase = subId * 16u;
    uint idx = subBase + lane;

    // Speedup #2: Exact mathematical 4x4 cell upper-bound gate before BilinearCurvFast & SobelGrad!
    // Since sigma >= sqrt(diffVar), |z| <= |u| and |sum(z)| <= max(sum(max(u,0)), sum(max(-u,0))).
    // Skipping curvature + Sobel whenever no cell in the 16x8 group can trigger is 100% bit-exact.
    bool needExact = true;
    if (fastSparseOut)
    {
        sMaxZ[idx] = abs(uY);
        sPosY[idx] = max(uY, 0.0);
        sNegY[idx] = max(-uY, 0.0);
#if FAST_OBJ_HAS_CHROMA
        sMaxChi2[idx] = uChi2;
        sPosCb[idx] = max(uCb, 0.0);
        sNegCb[idx] = max(-uCb, 0.0);
        sPosCr[idx] = max(uCr, 0.0);
        sNegCr[idx] = max(-uCr, 0.0);
#endif
        uint isBorderU = (ok && borderVarMul > 1.0) ? 1u : 0u;
        sActGrow[idx] = isValid | (isBorderU << 8);
        if (tid == 0u) sGroupAnyPass = 0u;
        GroupMemoryBarrierWithGroupSync();

        if (lane == 0u)
        {
            float cMaxU = 0.0;
            float posY = 0.0, negY = 0.0;
#if FAST_OBJ_HAS_CHROMA
            float cMaxChi2 = 0.0;
            float posCb = 0.0, negCb = 0.0;
            float posCr = 0.0, negCr = 0.0;
#endif
            uint act = 0u;
            bool passCell = false;
            [unroll]
            for (uint qy = 0u; qy < 2u; ++qy)
            {
                [unroll]
                for (uint qx = 0u; qx < 2u; ++qx)
                {
                    float qPosY = 0.0, qNegY = 0.0;
#if FAST_OBJ_HAS_CHROMA
                    float qPosCb = 0.0, qNegCb = 0.0;
                    float qPosCr = 0.0, qNegCr = 0.0;
#endif
                    uint qAg = 0u;
                    [unroll]
                    for (uint py = 0u; py < 2u; ++py)
                    {
                        [unroll]
                        for (uint px = 0u; px < 2u; ++px)
                        {
                            uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                            cMaxU = max(cMaxU, sMaxZ[o]);
                            qPosY += sPosY[o];
                            qNegY += sNegY[o];
#if FAST_OBJ_HAS_CHROMA
                            cMaxChi2 = max(cMaxChi2, sMaxChi2[o]);
                            qPosCb += sPosCb[o]; qNegCb += sNegCb[o];
                            qPosCr += sPosCr[o]; qNegCr += sNegCr[o];
#endif
                            qAg += sActGrow[o];
                        }
                    }
                    uint qAct = qAg & 0xFFu;
                    uint qBorder = qAg >> 8;
                    posY += qPosY; negY += qNegY;
#if FAST_OBJ_HAS_CHROMA
                    posCb += qPosCb; negCb += qNegCb;
                    posCr += qPosCr; negCr += qNegCr;
#endif
                    act += qAct;
                    if (!passCell && qAct > 0u && qBorder == 0u)
                    {
                        float qInvSqrt = rsqrt((float)qAct);
                        float qMaxZ = max(qPosY, qNegY) * qInvSqrt;
                        if (qMaxZ >= chromaCfg.y)
                            passCell = true;
#if FAST_OBJ_HAS_CHROMA
                        if (!passCell && hasChroma)
                        {
                            float qMaxCb = max(qPosCb, qNegCb) * qInvSqrt;
                            float qMaxCr = max(qPosCr, qNegCr) * qInvSqrt;
                            if (qMaxZ * qMaxZ + qMaxCb * qMaxCb + qMaxCr * qMaxCr >= chromaCfg.z)
                                passCell = true;
                        }
#endif
                    }
                }
            }
            if (!passCell && ((flags.w & 512u) != 0u))
            {
                [unroll]
                for (uint dc = 0u; dc < 10u; ++dc)
                {
                    uint4 co = subBase + DirChordOffsets(dc);
                    uint dAg = sActGrow[co.x] + sActGrow[co.y] + sActGrow[co.z] + sActGrow[co.w];
                    if (dAg == 4u)
                    {
                        float dPosY = sPosY[co.x] + sPosY[co.y] + sPosY[co.z] + sPosY[co.w];
                        float dNegY = sNegY[co.x] + sNegY[co.y] + sNegY[co.z] + sNegY[co.w];
                        float dMaxZ = 0.5 * max(dPosY, dNegY);
                        if (dMaxZ >= dirCfg.x)
                            passCell = true;
#if FAST_OBJ_HAS_CHROMA
                        if (!passCell && hasChroma)
                        {
                            float dPosCb = sPosCb[co.x] + sPosCb[co.y] + sPosCb[co.z] + sPosCb[co.w];
                            float dNegCb = sNegCb[co.x] + sNegCb[co.y] + sNegCb[co.z] + sNegCb[co.w];
                            float dPosCr = sPosCr[co.x] + sPosCr[co.y] + sPosCr[co.z] + sPosCr[co.w];
                            float dNegCr = sNegCr[co.x] + sNegCr[co.y] + sNegCr[co.z] + sNegCr[co.w];
                            float dMaxCb = 0.5 * max(dPosCb, dNegCb);
                            float dMaxCr = 0.5 * max(dPosCr, dNegCr);
                            if (dMaxZ * dMaxZ + dMaxCb * dMaxCb + dMaxCr * dMaxCr >= dirCfg.y)
                                passCell = true;
                        }
#endif
                    }
                }
            }
            if (!passCell && act > 0u)
            {
                float invSqrtN = rsqrt((float)act);
                float maxAbsZCell = max(posY, negY) * invSqrtN;
                passCell = (cMaxU >= threshCfg.x) || (maxAbsZCell >= threshCfg.x);
#if FAST_OBJ_HAS_CHROMA
                if (!passCell && hasChroma)
                {
                    float maxCbCell = max(posCb, negCb) * invSqrtN;
                    float maxCrCell = max(posCr, negCr) * invSqrtN;
                    float maxChi2Cell = maxAbsZCell * maxAbsZCell + maxCbCell * maxCbCell + maxCrCell * maxCrCell;
                    passCell = (cMaxChi2 >= threshCfg.z) || (maxChi2Cell >= threshCfg.z);
                }
#endif
            }
            sCellPass[subId] = passCell ? 1u : 0u;
            if (passCell) InterlockedOr(sGroupAnyPass, 1u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (sGroupAnyPass == 0u)
            groupActive = false;
        needExact = (sCellPass[subId] != 0u);
    }

    if (groupActive)
    {
    // Stage 2: Exact curvature + Sobel normalization ONLY for candidate cells (or when zMap/cellGrid requested).
    float zY = 0.0;
    float absZY = 0.0;
#if FAST_OBJ_HAS_CHROMA
    float zCb = 0.0;
    float zCr = 0.0;
    float chi2Val = 0.0;
#endif
    uint isGrow = 0u;
    uint isSysEdge = 0u;

    if (ok && needExact)
    {
        if (rY != 0.0)
        {
#if FAST_OBJ_TILE_FAST
            float bPrevY = CurvFromTilePrev(pr0, pfx, pfy, fadePrev, fadeCfg.x);
            float bilinY = 0.0;
            if (bPrevY > 0.0)
            {
                float bNextY = CurvFromTileNext(nr0, nfx, nfy, fadeNext, fadeCfg.z);
                bilinY = min(bPrevY, bNextY);
            }
            float regY = 0.0;
            if (regCfg.x > 0.0)
            {
                float gCurY = ContGradInt(gLumaCur, w, h, hx, hy);
                float gMinY = 0.0;
                if (gCurY > 0.0)
                {
                    float gPrevY = ContGradAt(gLumaPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                    if (gPrevY > 0.0)
                        gMinY = min(gCurY, min(gPrevY, ContGradAt(gLumaNext, w, h, hNext, fadeNext, fadeCfg.z)));
                }
                regY = regCfg.x * gMinY;
            }
#else
            float bPrevY = BilinearCurvFast(gLumaPrev, w, h, invDims, qPrevY, bPrevXY, fPrevXY, fadePrev, fadeCfg.x);
            float bilinY = 0.0;
            if (bPrevY > 0.0)
            {
                float bNextY = BilinearCurvFast(gLumaNext, w, h, invDims, qNextY, bNextXY, fNextXY, fadeNext, fadeCfg.z);
                bilinY = min(bPrevY, bNextY);
            }
            float regY = 0.0;
            if (regCfg.x > 0.0)
            {
                float gCurY = ContGradInt(gLumaCur, w, h, hx, hy);
                float gMinY = 0.0;
                if (gCurY > 0.0)
                {
                    float gPrevY = ContGradAt(gLumaPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                    if (gPrevY > 0.0)
                        gMinY = min(gCurY, min(gPrevY, ContGradAt(gLumaNext, w, h, hNext, fadeNext, fadeCfg.z)));
                }
                regY = regCfg.x * gMinY;
            }
#endif
            float sysVarY = regY * regY + bilinY * bilinY;
            if (sysVarY >= diffVar) isSysEdge = 1u;
            float sigmaY = sqrt(max((diffVar + sysVarY) * borderVarMul, 1e-24));
            zY = rY / sigmaY;
            absZY = abs(zY);
            isGrow = (absZY >= threshCfg.y) ? 1u : 0u;
        }
)HLSL";

		const char* const kFastObjectGpuHlslPart4b = R"HLSL(
#if FAST_OBJ_HAS_CHROMA
        if (hasChroma)
        {
            if (rCb != 0.0)
            {
#if FAST_OBJ_TILE_FAST
                float bPrevC = CurvFromTilePrevCb(pr0, pfx, pfy, fadePrev, fadeCfg.x);
                float bilinCb = 0.0;
                if (bPrevC > 0.0)
                {
                    float bNextC = CurvFromTileNextCb(nr0, nfx, nfy, fadeNext, fadeCfg.z);
                    bilinCb = min(bPrevC, bNextC);
                }
                float regCb = 0.0;
                if (regCfg.x > 0.0)
                {
#if FAST_OBJ_PACKED_CHROMA
                    float gCurC = ContGradIntRG(gCbCrCur, w, h, hx, hy, false);
                    float gMinC = 0.0;
                    if (gCurC > 0.0)
                    {
                        float gPrevC = ContGradAtRG(gCbCrPrev, w, h, hPrev, false, fadePrev, fadeCfg.x);
                        if (gPrevC > 0.0)
                            gMinC = min(gCurC, min(gPrevC, ContGradAtRG(gCbCrNext, w, h, hNext, false, fadeNext, fadeCfg.z)));
                    }
#else
                    float gCurC = ContGradInt(gCbCur, w, h, hx, hy);
                    float gMinC = 0.0;
                    if (gCurC > 0.0)
                    {
                        float gPrevC = ContGradAt(gCbPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                        if (gPrevC > 0.0)
                            gMinC = min(gCurC, min(gPrevC, ContGradAt(gCbNext, w, h, hNext, fadeNext, fadeCfg.z)));
                    }
#endif
                    regCb = regCfg.x * gMinC;
                }
#else
                int cw = (int)dims.z;
                int ch = (int)dims.w;
                float2 invCDims = mapNext2.zw;
                int chx = ((flags.w & 256u) != 0u) ? clamp((int)floor(sx * (float)cw * invDims.x * invScale), 0, cw - 1) : hx;
                int chy = ((flags.w & 256u) != 0u) ? clamp((int)floor(sy * (float)ch * invDims.y * invScale), 0, ch - 1) : hy;
                float regScaleC = ((flags.w & 256u) != 0u) ? (regCfg.x * sqrt(((float)cw * (float)ch) * (invDims.x * invDims.y))) : regCfg.x;
                float2 cbPrevCoord = float2(bPrevCb) + fPrevCb;
                float2 cbNextCoord = float2(bNextCb) + fNextCb;
#if FAST_OBJ_PACKED_CHROMA
                float bPrevC = BilinearCurvFastRG(gCbCrPrev, cw, ch, invCDims, qPrevCb, bPrevCb, fPrevCb, false, fadePrev, fadeCfg.x);
                float bilinCb = 0.0;
                if (bPrevC > 0.0)
                {
                    float bNextC = BilinearCurvFastRG(gCbCrNext, cw, ch, invCDims, qNextCb, bNextCb, fNextCb, false, fadeNext, fadeCfg.z);
                    bilinCb = min(bPrevC, bNextC);
                }
                float gradCb = 0.0;
                if (regScaleC > 0.0)
                {
                    float gCurC = ContGradIntRG(gCbCrCur, cw, ch, chx, chy, false);
                    if (gCurC > 0.0)
                    {
                        float gPrevC = ContGradAtRG(gCbCrPrev, cw, ch, cbPrevCoord, false, fadePrev, fadeCfg.x);
                        if (gPrevC > 0.0)
                            gradCb = min(gCurC, min(gPrevC, ContGradAtRG(gCbCrNext, cw, ch, cbNextCoord, false, fadeNext, fadeCfg.z)));
                    }
                }
#else
                float bPrevC = BilinearCurvFast(gCbPrev, cw, ch, invCDims, qPrevCb, bPrevCb, fPrevCb, fadePrev, fadeCfg.x);
                float bilinCb = 0.0;
                if (bPrevC > 0.0)
                {
                    float bNextC = BilinearCurvFast(gCbNext, cw, ch, invCDims, qNextCb, bNextCb, fNextCb, fadeNext, fadeCfg.z);
                    bilinCb = min(bPrevC, bNextC);
                }
                float gradCb = 0.0;
                if (regScaleC > 0.0)
                {
                    float gCurC = ContGradInt(gCbCur, cw, ch, chx, chy);
                    if (gCurC > 0.0)
                    {
                        float gPrevC = ContGradAt(gCbPrev, cw, ch, cbPrevCoord, fadePrev, fadeCfg.x);
                        if (gPrevC > 0.0)
                            gradCb = min(gCurC, min(gPrevC, ContGradAt(gCbNext, cw, ch, cbNextCoord, fadeNext, fadeCfg.z)));
                    }
                }
#endif
                float regCb = regScaleC * gradCb;
#endif
                float varCb = hasGrain ? diffVar : baseNoise.y;
                float sigmaCb = sqrt(max((varCb + regCb * regCb + bilinCb * bilinCb) * borderVarMul, 1e-24));
                zCb = rCb / sigmaCb;
            }
            if (rCr != 0.0)
            {
#if FAST_OBJ_TILE_FAST
                float bPrevR = CurvFromTilePrevCr(pr0, pfx, pfy, fadePrev, fadeCfg.x);
                float bilinCr = 0.0;
                if (bPrevR > 0.0)
                {
                    float bNextR = CurvFromTileNextCr(nr0, nfx, nfy, fadeNext, fadeCfg.z);
                    bilinCr = min(bPrevR, bNextR);
                }
                float regCr = 0.0;
                if (regCfg.x > 0.0)
                {
#if FAST_OBJ_PACKED_CHROMA
                    float gCurR = ContGradIntRG(gCbCrCur, w, h, hx, hy, true);
                    float gMinR = 0.0;
                    if (gCurR > 0.0)
                    {
                        float gPrevR = ContGradAtRG(gCbCrPrev, w, h, hPrev, true, fadePrev, fadeCfg.x);
                        if (gPrevR > 0.0)
                            gMinR = min(gCurR, min(gPrevR, ContGradAtRG(gCbCrNext, w, h, hNext, true, fadeNext, fadeCfg.z)));
                    }
#else
                    float gCurR = ContGradInt(gCrCur, w, h, hx, hy);
                    float gMinR = 0.0;
                    if (gCurR > 0.0)
                    {
                        float gPrevR = ContGradAt(gCrPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                        if (gPrevR > 0.0)
                            gMinR = min(gCurR, min(gPrevR, ContGradAt(gCrNext, w, h, hNext, fadeNext, fadeCfg.z)));
                    }
#endif
                    regCr = regCfg.x * gMinR;
                }
#else
                int cw = (int)dims.z;
                int ch = (int)dims.w;
                float2 invCDims = mapNext2.zw;
                int chx = ((flags.w & 256u) != 0u) ? clamp((int)floor(sx * (float)cw * invDims.x * invScale), 0, cw - 1) : hx;
                int chy = ((flags.w & 256u) != 0u) ? clamp((int)floor(sy * (float)ch * invDims.y * invScale), 0, ch - 1) : hy;
                float regScaleC = ((flags.w & 256u) != 0u) ? (regCfg.x * sqrt(((float)cw * (float)ch) * (invDims.x * invDims.y))) : regCfg.x;
                float2 crPrevCoord = float2(bPrevCr) + fPrevCr;
                float2 crNextCoord = float2(bNextCr) + fNextCr;
#if FAST_OBJ_PACKED_CHROMA
                float bPrevR = BilinearCurvFastRG(gCbCrPrev, cw, ch, invCDims, qPrevCr, bPrevCr, fPrevCr, true, fadePrev, fadeCfg.x);
                float bilinCr = 0.0;
                if (bPrevR > 0.0)
                {
                    float bNextR = BilinearCurvFastRG(gCbCrNext, cw, ch, invCDims, qNextCr, bNextCr, fNextCr, true, fadeNext, fadeCfg.z);
                    bilinCr = min(bPrevR, bNextR);
                }
                float gradCr = 0.0;
                if (regScaleC > 0.0)
                {
                    float gCurR = ContGradIntRG(gCbCrCur, cw, ch, chx, chy, true);
                    if (gCurR > 0.0)
                    {
                        float gPrevR = ContGradAtRG(gCbCrPrev, cw, ch, crPrevCoord, true, fadePrev, fadeCfg.x);
                        if (gPrevR > 0.0)
                            gradCr = min(gCurR, min(gPrevR, ContGradAtRG(gCbCrNext, cw, ch, crNextCoord, true, fadeNext, fadeCfg.z)));
                    }
                }
#else
                float bPrevR = BilinearCurvFast(gCrPrev, cw, ch, invCDims, qPrevCr, bPrevCr, fPrevCr, fadePrev, fadeCfg.x);
                float bilinCr = 0.0;
                if (bPrevR > 0.0)
                {
                    float bNextR = BilinearCurvFast(gCrNext, cw, ch, invCDims, qNextCr, bNextCr, fNextCr, fadeNext, fadeCfg.z);
                    bilinCr = min(bPrevR, bNextR);
                }
                float gradCr = 0.0;
                if (regScaleC > 0.0)
                {
                    float gCurR = ContGradInt(gCrCur, cw, ch, chx, chy);
                    if (gCurR > 0.0)
                    {
                        float gPrevR = ContGradAt(gCrPrev, cw, ch, crPrevCoord, fadePrev, fadeCfg.x);
                        if (gPrevR > 0.0)
                            gradCr = min(gCurR, min(gPrevR, ContGradAt(gCrNext, cw, ch, crNextCoord, fadeNext, fadeCfg.z)));
                    }
                }
#endif
                float regCr = regScaleC * gradCr;
#endif
                float varCr = hasGrain ? diffVar : baseNoise.z;
                float sigmaCr = sqrt(max((varCr + regCr * regCr + bilinCr * bilinCr) * borderVarMul, 1e-24));
                zCr = rCr / sigmaCr;
            }
            chi2Val = zY * zY + zCb * zCb + zCr * zCr;
            if (chi2Val >= threshCfg.w)
                isGrow = 1u;
        }
#endif
    }

#if !FAST_OBJ_DORMANT
    if (inBounds && writeZ)
    {
        gZMapUav[int2(hx, hy)] = zY;
    }
#endif

    // Speedup #3b: Single-barrier 4x4 cell reduction + optional cellGrid write + fused compaction.
)HLSL";

		const char* const kFastObjectGpuHlslPart4c = R"HLSL(
    sMaxZ[idx] = absZY;
    sPosY[idx] = zY;
#if FAST_OBJ_HAS_CHROMA
    sMaxChi2[idx] = chi2Val;
    sPosCb[idx] = zCb;
    sPosCr[idx] = zCr;
#endif
    uint isBorder2 = (ok && borderVarMul > 1.0) ? 1u : 0u;
    sActGrow[idx] = (isValid << 16) | (isBorder2 << 24) | (isSysEdge << 8) | isGrow;
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0u && needExact)
    {
        uint outCellX = effGidX * 4u + subX;
        uint outCellY = effGidY * 2u + subY;
        if (outCellX < limits.z && outCellY < limits.w)
        {
            float cellMaxZ = 0.0;
            float sumZ = 0.0;
#if FAST_OBJ_HAS_CHROMA
            float cellMaxChi2 = 0.0;
            float sumZCb = 0.0;
            float sumZCr = 0.0;
            float qSumZCbA[4];
            float qSumZCrA[4];
#endif
            float qSumZA[4];
            uint qActA[4];
            uint qBorderA[4];
            uint ag = 0u;
            [unroll]
            for (uint qy = 0u; qy < 2u; ++qy)
            {
                [unroll]
                for (uint qx = 0u; qx < 2u; ++qx)
                {
                    uint qi = qy * 2u + qx;
                    float qSumZ = 0.0;
#if FAST_OBJ_HAS_CHROMA
                    float qSumZCb = 0.0;
                    float qSumZCr = 0.0;
#endif
                    uint qAg = 0u;
                    [unroll]
                    for (uint py = 0u; py < 2u; ++py)
                    {
                        [unroll]
                        for (uint px = 0u; px < 2u; ++px)
                        {
                            uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                            cellMaxZ = max(cellMaxZ, sMaxZ[o]);
                            qSumZ += sPosY[o];
#if FAST_OBJ_HAS_CHROMA
                            cellMaxChi2 = max(cellMaxChi2, sMaxChi2[o]);
                            qSumZCb += sPosCb[o];
                            qSumZCr += sPosCr[o];
#endif
                            qAg += sActGrow[o];
                        }
                    }
                    qSumZA[qi] = qSumZ;
                    sumZ += qSumZ;
#if FAST_OBJ_HAS_CHROMA
                    qSumZCbA[qi] = qSumZCb;
                    qSumZCrA[qi] = qSumZCr;
                    sumZCb += qSumZCb;
                    sumZCr += qSumZCr;
#endif
                    qActA[qi] = (qAg >> 16) & 0xFFu;
                    qBorderA[qi] = qAg >> 24;
                    ag += qAg;
                }
            }
            bool anyQuadTrig = false;
            [unroll]
            for (uint qi = 0u; qi < 4u; ++qi)
            {
                uint qAct = qActA[qi];
                if (qAct > 0u && qBorderA[qi] == 0u)
                {
                    float qInvSqrt = rsqrt((float)qAct);
                    float qSz = qSumZA[qi];
                    float zQ = qSz * qInvSqrt;
                    if (abs(zQ) >= chromaCfg.y && (qSz * sumZ >= 0.5 * qSz * qSz))
                        anyQuadTrig = true;
#if FAST_OBJ_HAS_CHROMA
                    if (!anyQuadTrig && hasChroma)
                    {
                        float qSb = qSumZCbA[qi];
                        float qSr = qSumZCrA[qi];
                        float zQCb = qSb * qInvSqrt;
                        float zQCr = qSr * qInvSqrt;
                        float dot3 = qSz * sumZ + qSb * sumZCb + qSr * sumZCr;
                        float norm2 = qSz * qSz + qSb * qSb + qSr * qSr;
                        if ((zQ * zQ + zQCb * zQCb + zQCr * zQCr >= chromaCfg.z) && (dot3 >= 0.5 * norm2))
                            anyQuadTrig = true;
                    }
#endif
                }
            }
            uint act = (ag >> 16) & 0xFFu;
            uint grow = ag & 0xFFu;

            float zCell = 0.0;
            uint cellFlags = 0u;
            if (act > 0u)
            {
                float invSqrtN = rsqrt((float)act);
                zCell = sumZ * invSqrtN;
#if FAST_OBJ_HAS_CHROMA
                float cellChi2 = zCell * zCell;
                if (hasChroma)
                {
                    float zCellCb = sumZCb * invSqrtN;
                    float zCellCr = sumZCr * invSqrtN;
                    cellChi2 += zCellCb * zCellCb + zCellCr * zCellCr;
                }
                bool peakTrig = (cellMaxZ >= threshCfg.x) || (hasChroma && cellMaxChi2 >= threshCfg.z);
                bool cellStreakTrig = (abs(zCell) >= threshCfg.x) || (hasChroma && cellChi2 >= threshCfg.z);
#else
                bool peakTrig = (cellMaxZ >= threshCfg.x);
                bool cellStreakTrig = (abs(zCell) >= threshCfg.x);
#endif
                bool anyDirTrig = false;
                if ((flags.w & 512u) != 0u)
                {
                    float strkSampFloor = dirCfg.w;
#if FAST_OBJ_HAS_CHROMA
                    float strkChi2Floor = dirCfg.z;
#endif
                    [unroll]
                    for (uint dc = 0u; dc < 10u; ++dc)
                    {
                        uint4 co = subBase + DirChordOffsets(dc);
                        uint cAg = (sActGrow[co.x] & 0xFFFFFF00u) + (sActGrow[co.y] & 0xFFFFFF00u) +
                                   (sActGrow[co.z] & 0xFFFFFF00u) + (sActGrow[co.w] & 0xFFFFFF00u);
                        if (cAg == 0x00040000u)
                        {
                            float z0 = sPosY[co.x], z1 = sPosY[co.y], z2 = sPosY[co.z], z3 = sPosY[co.w];
                            float dSz = z0 + z1 + z2 + z3;
                            uint posSup = (z0 >= strkSampFloor ? 1u : 0u) + (z1 >= strkSampFloor ? 1u : 0u) +
                                          (z2 >= strkSampFloor ? 1u : 0u) + (z3 >= strkSampFloor ? 1u : 0u);
                            uint negSup = (z0 <= -strkSampFloor ? 1u : 0u) + (z1 <= -strkSampFloor ? 1u : 0u) +
                                          (z2 <= -strkSampFloor ? 1u : 0u) + (z3 <= -strkSampFloor ? 1u : 0u);
                            uint sameSup = (dSz >= 0.0) ? posSup : negSup;
                            if (sameSup >= 3u && (0.5 * abs(dSz) >= dirCfg.x) && (dSz * sumZ >= 0.5 * dSz * dSz))
                                anyDirTrig = true;
#if FAST_OBJ_HAS_CHROMA
                            if (!anyDirTrig && hasChroma)
                            {
                                float b0 = sPosCb[co.x], b1 = sPosCb[co.y], b2 = sPosCb[co.z], b3 = sPosCb[co.w];
                                float r0 = sPosCr[co.x], r1 = sPosCr[co.y], r2 = sPosCr[co.z], r3 = sPosCr[co.w];
                                uint chrSup = ((z0*z0 + b0*b0 + r0*r0) >= strkChi2Floor ? 1u : 0u) +
                                              ((z1*z1 + b1*b1 + r1*r1) >= strkChi2Floor ? 1u : 0u) +
                                              ((z2*z2 + b2*b2 + r2*r2) >= strkChi2Floor ? 1u : 0u) +
                                              ((z3*z3 + b3*b3 + r3*r3) >= strkChi2Floor ? 1u : 0u);
                                if (chrSup >= 3u)
                                {
                                    float dSb = b0 + b1 + b2 + b3;
                                    float dSr = r0 + r1 + r2 + r3;
                                    float dot3 = dSz * sumZ + dSb * sumZCb + dSr * sumZCr;
                                    float norm2 = dSz * dSz + dSb * dSb + dSr * dSr;
                                    if ((0.25 * norm2 >= dirCfg.y) && (dot3 >= 0.5 * norm2))
                                        anyDirTrig = true;
                                }
                            }
#endif
                        }
                    }
                }
                bool streakTrig = cellStreakTrig || anyQuadTrig || anyDirTrig;
                cellFlags = 4u; // kCellGuardOk
                if (peakTrig || streakTrig)
                {
                    cellFlags |= 1u; // kCellActive
                    if (streakTrig)
                        cellFlags |= 2u; // kCellStreakTrigger
                    if (anyQuadTrig)
                        cellFlags |= 8u; // kCellQuadTrigger
                    if (cellStreakTrig)
                        cellFlags |= 16u; // kCellFullStreakTrigger
                    if (anyDirTrig)
                        cellFlags |= 32u; // kCellDirLineTrigger
                }
            }
#if FAST_OBJ_HAS_CHROMA
            float outMaxZ = hasChroma ? max(cellMaxZ, sqrt(max(cellMaxChi2, 0.0))) : cellMaxZ;
#else
            float outMaxZ = cellMaxZ;
#endif
            if (writeCellGrid)
            {
                gCellGridUav[int2(outCellX, outCellY)] = float4(outMaxZ, zCell, (float)grow, (float)cellFlags);
            }

            if ((cellFlags & 1u) != 0u)
            {
                uint slot = 0u;
                InterlockedAdd(gCompactUav[0].cellXY, 1u, slot);
                if (slot < limits.x)
                {
                    GpuActiveCell rec;
                    rec.cellXY = (outCellX & 0xFFFFu) | ((outCellY & 0xFFFFu) << 16);
                    rec.flagsGrow = (grow & 0xFFFFu) | ((cellFlags & 0xFFFFu) << 16);
                    rec.maxAbsZ = outMaxZ;
                    rec.zCell = zCell;
                    gCompactUav[2u + slot] = rec;
                }
            }
        }
    }
    } // if (groupActive) Stage 2
    } // if (groupActive) Stage 1
    } // if (groupActive) picRect
}

// Pass 2: Compact active cells from coarse 4x4 cell grid via InterlockedAdd into bounded buffer (slots 2..compactCap+1).
[numthreads(8, 8, 1)]
void CSCompactActiveCells(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= limits.z || dtid.y >= limits.w)
        return;

    float4 c = gCellGridSrv.Load(int3(dtid.x, dtid.y, 0));
    uint cellFlags = (uint)(c.w + 0.5);
    if ((cellFlags & 1u) == 0u)
        return;

    uint slot = 0u;
    InterlockedAdd(gCompactUav[0].cellXY, 1u, slot);
    if (slot < limits.x)
    {
        GpuActiveCell rec;
        rec.cellXY = (dtid.x & 0xFFFFu) | ((dtid.y & 0xFFFFu) << 16);
        rec.flagsGrow = (((uint)(c.z + 0.5)) & 0xFFFFu) | ((cellFlags & 0xFFFFu) << 16);
        rec.maxAbsZ = c.x;
        rec.zCell = c.y;
        gCompactUav[2u + slot] = rec;
    }
}
#endif // !FAST_OBJ_TILE16
)HLSL";

		// M5-A: [numthreads(16, 16, 1)] Stage-1-ONLY Shared-Tile CS 5.0 Kernel (zero curvature apron on 99.9% quiet tiles,
		// zero-barrier guard early-out, and dedicated 64-thread 4:2:0 half-res Chroma evaluation).
		// Strictly WARP-safe (uniform groupActive blocks, zero mid-shader return before barriers) & < 16 KB literal.
		const char* const kFastObjectGpuHlslPart5a = R"HLSL(
#if FAST_OBJ_TILE16
groupshared float s16PrevY[420]; // 21 x 20 (10x10 GatherRed covers 20x20 Stage-1 bilinear region; stride 21 bank-free)
groupshared float s16NextY[420];
#if FAST_OBJ_HAS_CHROMA
#if FAST_OBJ_CHROMA_420
groupshared float s16PrevCb[156]; // 13 x 12 (6x6 GatherRed covers 12x12 half-res chroma tile)
groupshared float s16NextCb[156];
groupshared float s16PrevCr[156];
groupshared float s16NextCr[156];
groupshared float s16UCb[64];     // Raw Stage-1 4:2:0 chroma residual cRCb per 2x2 sample (normalized per luma pixel)
groupshared float s16UCr[64];     // Raw Stage-1 4:2:0 chroma residual cRCr per 2x2 sample
groupshared float s16ZCb[64];     // Stage-2 systematic chroma variance (regCb^2 + bilinCb^2) per 2x2 sample
groupshared float s16ZCr[64];     // Stage-2 systematic chroma variance (regCr^2 + bilinCr^2) per 2x2 sample
groupshared float s16DiffVar[256];// Per-luma-pixel grain/noise variance diffVar for exact 4:2:0 chroma normalization
#else
groupshared float s16PrevCb[420];
groupshared float s16NextCb[420];
groupshared float s16PrevCr[420];
groupshared float s16NextCr[420];
groupshared float s16ValCb[256];  // Stage 1: uCb; Stage 2: exact zCb (eliminates s16PosCb/NegCb/MaxChi2 -> -3 KB TGSM!)
groupshared float s16ValCr[256];  // Stage 1: uCr; Stage 2: exact zCr (eliminates s16PosCr/NegCr -> -1 KB TGSM!)
#endif
#endif
groupshared float s16ValY[256];   // Stage 1: uY; Stage 2: exact zY (eliminates s16MaxZ/PosY/NegY -> -2 KB TGSM!)
groupshared uint  s16ActGrow[256];
groupshared uint  s16CellPass[16];
groupshared uint  s16GroupAnyPass;

float SampleTile16(float a, float b, float c, float d, float fx, float fy, bool doFade, float gain, float off)
{
    float v = (a * (1.0 - fx) + b * fx) * (1.0 - fy) + (c * (1.0 - fx) + d * fx) * fy;
    if (doFade && abs(gain) > 1e-6)
        v = (v - off) / gain;
    return v;
}

[numthreads(16, 16, 1)]
void CSResidualTile16(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
    int w = (int)dims.x;
    int h = (int)dims.y;
    float2 invDims = mapPrev2.yz;
    bool fadePrev = (flags.w & 4u) != 0u;
    bool fadeNext = (flags.w & 8u) != 0u;
    bool hasGrain = (flags.y != 0u);
    bool hasGuard = (flags.z != 0u);
    float scale = picScale.z;
    float invScale = picScale.w;
#if FAST_OBJ_ACTIVE_TILES
    uint4 tileDesc = gActiveTiles[gid.z];
    uint effGidX = (tileDesc.x >> 4u) + gid.x;
    uint effGidY = (tileDesc.y >> 4u) + gid.y;
    uint effDtidX = effGidX * 16u + gtid.x;
    uint effDtidY = effGidY * 16u + gtid.y;
#if FAST_OBJ_HAS_CHROMA
    bool tileChromaOn = ((tileDesc.z & 1u) != 0u);
#endif
#else
    uint effGidX = gid.x;
    uint effGidY = gid.y;
    uint effDtidX = dtid.x;
    uint effDtidY = dtid.y;
#if FAST_OBJ_HAS_CHROMA
    bool tileChromaOn = true;
#endif
#endif

    if (gid.x == 0u && gid.y == 0u && gid.z == 0u && gtid.x == 0u && gtid.y == 0u && (flags.w & 32u) != 0u)
    {
        GpuActiveCell nrec;
        nrec.maxAbsZ = asfloat(gNoiseSrv[0]);
        nrec.zCell = asfloat(gNoiseSrv[1]);
        nrec.cellXY = gNoiseSrv[2];
        nrec.flagsGrow = gNoiseSrv[3];
        gCompactUav[1] = nrec;
    }

    // Uniform zero-barrier picRect + guard-block early-out (0 barriers on bars & large P8 players!).
    float grpMinX = ((float)(effGidX * 16u) + 0.5) * scale;
    float grpMaxX = ((float)(effGidX * 16u + 15u) + 0.5) * scale;
    float grpMinY = ((float)(effGidY * 16u) + 0.5) * scale;
    float grpMaxY = ((float)(effGidY * 16u + 15u) + 0.5) * scale;
    bool groupActive = !(grpMaxX < picRect.x || grpMinX >= picRect.z || grpMaxY < picRect.y || grpMinY >= picRect.w);
    if (groupActive && hasGuard)
    {
        int gbx0 = clamp((int)floor(grpMinX * regCfg.z), 0, (int)grids.z - 1);
        int gbx1 = clamp((int)floor(grpMaxX * regCfg.z), 0, (int)grids.z - 1);
        int gby0 = clamp((int)floor(grpMinY * regCfg.z), 0, (int)grids.w - 1);
        int gby1 = clamp((int)floor(grpMaxY * regCfg.z), 0, (int)grids.w - 1);
        if ((gbx1 - gbx0) <= 2 && (gby1 - gby0) <= 2)
        {
            bool anyUnmasked = false;
            for (int gy = gby0; gy <= gby1; ++gy)
            {
                for (int gx = gbx0; gx <= gbx1; ++gx)
                {
                    if ((gGuardMap.Load(int3(gx, gy, 0)) & 1u) == 0u)
                        anyUnmasked = true;
                }
            }
            if (!anyUnmasked)
                groupActive = false;
        }
    }

    if (groupActive)
    {
        uint tid = gtid.y * 16u + gtid.x;
        float2 t0Pc = float2(grpMinX, grpMinY) - picScale.xy;
        float2 t0PrevH = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, t0Pc) + picScale.xy) * invScale - 0.5;
        float2 t0NextH = (ApplyHomog(mapNext0, mapNext1, mapNext2, t0Pc) + picScale.xy) * invScale - 0.5;
        int prevOx = (int)floor(clamp(t0PrevH.x, -64.0, (float)(w + 64))) - 1;
        int prevOy = (int)floor(clamp(t0PrevH.y, -64.0, (float)(h + 64))) - 1;
        int nextOx = (int)floor(clamp(t0NextH.x, -64.0, (float)(w + 64))) - 1;
        int nextOy = (int)floor(clamp(t0NextH.y, -64.0, (float)(h + 64))) - 1;

        // Cooperative Stage-1-only GatherRed tile preload (100 prev + 100 next = 0.78 Gather ops/px;
        // cur is loaded directly per-thread via coalesced Load, saving 3 KB TGSM and doubling SM occupancy!).
        if (tid < 100u)
        {
            uint qy = tid / 10u;
            uint qx = tid - qy * 10u;
            float2 uv = (float2((float)(prevOx + (int)(qx * 2u)), (float)(prevOy + (int)(qy * 2u))) + 1.0) * invDims;
            float4 g = gLumaPrev.GatherRed(gPointClamp, uv);
            uint r0 = (qy * 2u) * 21u + (qx * 2u);
            s16PrevY[r0] = g.w; s16PrevY[r0 + 1u] = g.z;
            s16PrevY[r0 + 21u] = g.x; s16PrevY[r0 + 22u] = g.y;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            if (tileChromaOn)
            {
#if FAST_OBJ_PACKED_CHROMA
                float4 gb = gCbCrPrev.GatherRed(gPointClamp, uv);
                float4 gr = gCbCrPrev.GatherGreen(gPointClamp, uv);
#else
                float4 gb = gCbPrev.GatherRed(gPointClamp, uv);
                float4 gr = gCrPrev.GatherRed(gPointClamp, uv);
#endif
                s16PrevCb[r0] = gb.w; s16PrevCb[r0 + 1u] = gb.z; s16PrevCb[r0 + 21u] = gb.x; s16PrevCb[r0 + 22u] = gb.y;
                s16PrevCr[r0] = gr.w; s16PrevCr[r0 + 1u] = gr.z; s16PrevCr[r0 + 21u] = gr.x; s16PrevCr[r0 + 22u] = gr.y;
            }
#endif
        }
        else if (tid < 200u)
        {
            uint tN = tid - 100u;
            uint qy = tN / 10u;
            uint qx = tN - qy * 10u;
            float2 uv = (float2((float)(nextOx + (int)(qx * 2u)), (float)(nextOy + (int)(qy * 2u))) + 1.0) * invDims;
            float4 g = gLumaNext.GatherRed(gPointClamp, uv);
            uint r0 = (qy * 2u) * 21u + (qx * 2u);
            s16NextY[r0] = g.w; s16NextY[r0 + 1u] = g.z;
            s16NextY[r0 + 21u] = g.x; s16NextY[r0 + 22u] = g.y;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            if (tileChromaOn)
            {
#if FAST_OBJ_PACKED_CHROMA
                float4 gb = gCbCrNext.GatherRed(gPointClamp, uv);
                float4 gr = gCbCrNext.GatherGreen(gPointClamp, uv);
#else
                float4 gb = gCbNext.GatherRed(gPointClamp, uv);
                float4 gr = gCrNext.GatherRed(gPointClamp, uv);
#endif
                s16NextCb[r0] = gb.w; s16NextCb[r0 + 1u] = gb.z; s16NextCb[r0 + 21u] = gb.x; s16NextCb[r0 + 22u] = gb.y;
                s16NextCr[r0] = gr.w; s16NextCr[r0 + 1u] = gr.z; s16NextCr[r0 + 21u] = gr.x; s16NextCr[r0 + 22u] = gr.y;
            }
#endif
        }
#if FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
        int cw = (int)dims.z;
        int ch = (int)dims.w;
        float2 invCDims = mapNext2.zw;
        float cScale = scale * 2.0;
        float invCScale = invScale * 0.5;
        int cpOx = 0, cpOy = 0, cnOx = 0, cnOy = 0;
        if (tileChromaOn)
        {
            float2 ct0Pc = float2(((float)(effGidX * 8u) + 0.5) * cScale, ((float)(effGidY * 8u) + 0.5) * cScale) - picScale.xy;
            float2 ct0P = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, ct0Pc) + picScale.xy) * invCScale - 0.5;
            float2 ct0N = (ApplyHomog(mapNext0, mapNext1, mapNext2, ct0Pc) + picScale.xy) * invCScale - 0.5;
            cpOx = (int)floor(clamp(ct0P.x, -64.0, (float)(cw + 64))) - 1;
            cpOy = (int)floor(clamp(ct0P.y, -64.0, (float)(ch + 64))) - 1;
            cnOx = (int)floor(clamp(ct0N.x, -64.0, (float)(cw + 64))) - 1;
            cnOy = (int)floor(clamp(ct0N.y, -64.0, (float)(ch + 64))) - 1;
            if (tid >= 200u && tid < 236u)
            {
                uint tP = tid - 200u; uint qy = tP / 6u; uint qx = tP - qy * 6u;
                float2 uv = (float2((float)(cpOx + (int)(qx * 2u)), (float)(cpOy + (int)(qy * 2u))) + 1.0) * invCDims;
#if FAST_OBJ_PACKED_CHROMA
                float4 gb = gCbCrPrev.GatherRed(gPointClamp, uv); float4 gr = gCbCrPrev.GatherGreen(gPointClamp, uv);
#else
                float4 gb = gCbPrev.GatherRed(gPointClamp, uv); float4 gr = gCrPrev.GatherRed(gPointClamp, uv);
#endif
                uint r0 = (qy * 2u) * 13u + (qx * 2u);
                s16PrevCb[r0] = gb.w; s16PrevCb[r0 + 1u] = gb.z; s16PrevCb[r0 + 13u] = gb.x; s16PrevCb[r0 + 14u] = gb.y;
                s16PrevCr[r0] = gr.w; s16PrevCr[r0 + 1u] = gr.z; s16PrevCr[r0 + 13u] = gr.x; s16PrevCr[r0 + 14u] = gr.y;
            }
            else if (tid >= 236u)
            {
                uint tN = tid - 236u; uint qy = tN / 6u; uint qx = tN - qy * 6u;
                float2 uv = (float2((float)(cnOx + (int)(qx * 2u)), (float)(cnOy + (int)(qy * 2u))) + 1.0) * invCDims;
#if FAST_OBJ_PACKED_CHROMA
                float4 gb = gCbCrNext.GatherRed(gPointClamp, uv); float4 gr = gCbCrNext.GatherGreen(gPointClamp, uv);
#else
                float4 gb = gCbNext.GatherRed(gPointClamp, uv); float4 gr = gCrNext.GatherRed(gPointClamp, uv);
#endif
                uint r0 = (qy * 2u) * 13u + (qx * 2u);
                s16NextCb[r0] = gb.w; s16NextCb[r0 + 1u] = gb.z; s16NextCb[r0 + 13u] = gb.x; s16NextCb[r0 + 14u] = gb.y;
                s16NextCr[r0] = gr.w; s16NextCr[r0 + 1u] = gr.z; s16NextCr[r0 + 13u] = gr.x; s16NextCr[r0 + 14u] = gr.y;
            }
            if (tid < 16u)
            {
                uint tN = 20u + tid; uint qy = tN / 6u; uint qx = tN - qy * 6u;
                float2 uv = (float2((float)(cnOx + (int)(qx * 2u)), (float)(cnOy + (int)(qy * 2u))) + 1.0) * invCDims;
#if FAST_OBJ_PACKED_CHROMA
                float4 gb = gCbCrNext.GatherRed(gPointClamp, uv); float4 gr = gCbCrNext.GatherGreen(gPointClamp, uv);
#else
                float4 gb = gCbNext.GatherRed(gPointClamp, uv); float4 gr = gCrNext.GatherRed(gPointClamp, uv);
#endif
                uint r0 = (qy * 2u) * 13u + (qx * 2u);
                s16NextCb[r0] = gb.w; s16NextCb[r0 + 1u] = gb.z; s16NextCb[r0 + 13u] = gb.x; s16NextCb[r0 + 14u] = gb.y;
                s16NextCr[r0] = gr.w; s16NextCr[r0 + 1u] = gr.z; s16NextCr[r0 + 13u] = gr.x; s16NextCr[r0 + 14u] = gr.y;
            }
        }
#endif
        GroupMemoryBarrierWithGroupSync();
)HLSL";

		const char* const kFastObjectGpuHlslPart5b = R"HLSL(
        bool useCbNoise = ((flags.w & 128u) != 0u) || ((flags.w & 32u) == 0u);
        float3 baseNoise = useCbNoise ? noiseCfg.xyz : float3(asfloat(gNoiseSrv[0]), asfloat(gNoiseSrv[1]), asfloat(gNoiseSrv[2]));
        float diffVar = baseNoise.x;

        int hx = (int)effDtidX;
        int hy = (int)effDtidY;
        float sx = ((float)hx + 0.5) * scale;
        float sy = ((float)hy + 0.5) * scale;
        bool ok = (hx < w && hy < h && sx >= picRect.x && sx < picRect.z && sy >= picRect.y && sy < picRect.w);
        float borderVarMul = 1.0;
        if (ok && hasGuard)
        {
            int gbx = clamp((int)floor(sx * regCfg.z), 0, (int)grids.z - 1);
            int gby = clamp((int)floor(sy * regCfg.z), 0, (int)grids.w - 1);
            uint gbits = gGuardMap.Load(int3(gbx, gby, 0));
            if ((gbits & 1u) != 0u)
                ok = false;
            else if ((gbits & 32u) != 0u)
                borderVarMul = FAST_OBJ_BORDER_VAR_MUL;
        }

        float2 hPrev = float2(-1.0, -1.0);
        float2 hNext = float2(-1.0, -1.0);
        float rY = 0.0;
        float uY = 0.0;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
        float rCb = 0.0, rCr = 0.0, uCb = 0.0, uCr = 0.0;
#endif
        if (ok)
        {
            float2 pc = float2(sx - picScale.x, sy - picScale.y);
            hPrev = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, pc) + picScale.xy) * invScale - 0.5;
            hNext = (ApplyHomog(mapNext0, mapNext1, mapNext2, pc) + picScale.xy) * invScale - 0.5;
            float minX, maxX, minY, maxY;
            ActiveTexelBoundsAxis(picRect.x, picRect.z, scale, invScale, w, minX, maxX);
            ActiveTexelBoundsAxis(picRect.y, picRect.w, scale, invScale, h, minY, maxY);
            if (!(hPrev.x >= minX && hPrev.x <= maxX && hPrev.y >= minY && hPrev.y <= maxY &&
                  hNext.x >= minX && hNext.x <= maxX && hNext.y >= minY && hNext.y <= maxY))
            {
                ok = false;
            }
        }
        if (ok)
        {
            if (hasGrain)
            {
                float gv = SampleGrainVar(sx, sy);
                diffVar = 2.0 * gv + noiseCfg.w;
            }
            float curY = gLumaCur.Load(int3(hx, hy, 0));
            int px0 = (int)floor(hPrev.x), py0 = (int)floor(hPrev.y);
            float pfx = hPrev.x - (float)px0, pfy = hPrev.y - (float)py0;
            uint pr0 = (uint)clamp(py0 - prevOy, 0, 18) * 21u + (uint)clamp(px0 - prevOx, 0, 18);
            float prevY = SampleTile16(s16PrevY[pr0], s16PrevY[pr0 + 1u], s16PrevY[pr0 + 21u], s16PrevY[pr0 + 22u], pfx, pfy, fadePrev, fadeCfg.x, fadeCfg.y);

            int nx0 = (int)floor(hNext.x), ny0 = (int)floor(hNext.y);
            float nfx = hNext.x - (float)nx0, nfy = hNext.y - (float)ny0;
            uint nr0 = (uint)clamp(ny0 - nextOy, 0, 18) * 21u + (uint)clamp(nx0 - nextOx, 0, 18);
            float nextY = SampleTile16(s16NextY[nr0], s16NextY[nr0 + 1u], s16NextY[nr0 + 21u], s16NextY[nr0 + 22u], nfx, nfy, fadeNext, fadeCfg.z, fadeCfg.w);

            rY = SamePolarityResidual(curY - prevY, curY - nextY);
            uY = (rY != 0.0) ? (rY * rsqrt(max(diffVar * borderVarMul, 1e-24))) : 0.0;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            if (tileChromaOn)
            {
#if FAST_OBJ_PACKED_CHROMA
                float2 curCbCr = gCbCrCur.Load(int3(hx, hy, 0));
                float curCb = curCbCr.x;
                float curCr = curCbCr.y;
#else
                float curCb = gCbCur.Load(int3(hx, hy, 0));
                float curCr = gCrCur.Load(int3(hx, hy, 0));
#endif
                float prevCb = SampleTile16(s16PrevCb[pr0], s16PrevCb[pr0 + 1u], s16PrevCb[pr0 + 21u], s16PrevCb[pr0 + 22u], pfx, pfy, fadePrev, fadeCfg.x, CHROMA_OFF_PREV);
                float nextCb = SampleTile16(s16NextCb[nr0], s16NextCb[nr0 + 1u], s16NextCb[nr0 + 21u], s16NextCb[nr0 + 22u], nfx, nfy, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT);
                rCb = SamePolarityResidual(curCb - prevCb, curCb - nextCb);
                float varCb = hasGrain ? diffVar : baseNoise.y;
                uCb = (rCb != 0.0) ? (rCb * rsqrt(max(varCb * borderVarMul, 1e-24))) : 0.0;

                float prevCr = SampleTile16(s16PrevCr[pr0], s16PrevCr[pr0 + 1u], s16PrevCr[pr0 + 21u], s16PrevCr[pr0 + 22u], pfx, pfy, fadePrev, fadeCfg.x, CHROMA_OFF_PREV);
                float nextCr = SampleTile16(s16NextCr[nr0], s16NextCr[nr0 + 1u], s16NextCr[nr0 + 21u], s16NextCr[nr0 + 22u], nfx, nfy, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT);
                rCr = SamePolarityResidual(curCr - prevCr, curCr - nextCr);
                float varCr = hasGrain ? diffVar : baseNoise.z;
                uCr = (rCr != 0.0) ? (rCr * rsqrt(max(varCr * borderVarMul, 1e-24))) : 0.0;
            }
#endif
        }

#if FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
        // 64-thread 4:2:0 Chroma Stage 1: evaluates raw Cb & Cr residual ONCE per 2x2 chroma sample,
        // then normalizes per luma pixel with each pixel's exact grain diffVar & borderVarMul (FO-23).
        float cRCb = 0.0, cRCr = 0.0;
        float2 chPrev420 = float2(-1.0, -1.0), chNext420 = float2(-1.0, -1.0);
        int chx420 = 0, chy420 = 0;
        bool cOk420 = false;
        if (tid < 64u)
        {
            uint cly = tid >> 3u;
            uint clx = tid & 7u;
            chx420 = (int)(effGidX * 8u + clx);
            chy420 = (int)(effGidY * 8u + cly);
            if (tileChromaOn && chx420 < cw && chy420 < ch)
            {
                float csx = ((float)chx420 + 0.5) * cScale;
                float csy = ((float)chy420 + 0.5) * cScale;
                float2 cpc = float2(csx - picScale.x, csy - picScale.y);
                chPrev420 = (ApplyHomog(mapPrev0, mapPrev1, mapPrev2, cpc) + picScale.xy) * invCScale - 0.5;
                chNext420 = (ApplyHomog(mapNext0, mapNext1, mapNext2, cpc) + picScale.xy) * invCScale - 0.5;
                float cMinX, cMaxX, cMinY, cMaxY;
                ActiveTexelBoundsAxis(picRect.x, picRect.z, cScale, invCScale, cw, cMinX, cMaxX);
                ActiveTexelBoundsAxis(picRect.y, picRect.w, cScale, invCScale, ch, cMinY, cMaxY);
                if (chPrev420.x >= cMinX && chPrev420.x <= cMaxX && chPrev420.y >= cMinY && chPrev420.y <= cMaxY &&
                    chNext420.x >= cMinX && chNext420.x <= cMaxX && chNext420.y >= cMinY && chNext420.y <= cMaxY)
                {
                    cOk420 = true;
                    int cpx0 = (int)floor(chPrev420.x), cpy0 = (int)floor(chPrev420.y);
                    float cpfx = chPrev420.x - (float)cpx0, cpfy = chPrev420.y - (float)cpy0;
                    uint cpr0 = (uint)clamp(cpy0 - cpOy, 0, 10) * 13u + (uint)clamp(cpx0 - cpOx, 0, 10);
                    int cnx0 = (int)floor(chNext420.x), cny0 = (int)floor(chNext420.y);
                    float cnfx = chNext420.x - (float)cnx0, cnfy = chNext420.y - (float)cny0;
                    uint cnr0 = (uint)clamp(cny0 - cnOy, 0, 10) * 13u + (uint)clamp(cnx0 - cnOx, 0, 10);

#if FAST_OBJ_PACKED_CHROMA
                    float2 curCbCr4 = gCbCrCur.Load(int3(chx420, chy420, 0));
                    float curCb = curCbCr4.x;
                    float curCr = curCbCr4.y;
#else
                    float curCb = gCbCur.Load(int3(chx420, chy420, 0));
                    float curCr = gCrCur.Load(int3(chx420, chy420, 0));
#endif
                    float prevCb = SampleTile16(s16PrevCb[cpr0], s16PrevCb[cpr0 + 1u], s16PrevCb[cpr0 + 13u], s16PrevCb[cpr0 + 14u], cpfx, cpfy, fadePrev, fadeCfg.x, CHROMA_OFF_PREV);
                    float nextCb = SampleTile16(s16NextCb[cnr0], s16NextCb[cnr0 + 1u], s16NextCb[cnr0 + 13u], s16NextCb[cnr0 + 14u], cnfx, cnfy, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT);
                    cRCb = SamePolarityResidual(curCb - prevCb, curCb - nextCb);

                    float prevCr = SampleTile16(s16PrevCr[cpr0], s16PrevCr[cpr0 + 1u], s16PrevCr[cpr0 + 13u], s16PrevCr[cpr0 + 14u], cpfx, cpfy, fadePrev, fadeCfg.x, CHROMA_OFF_PREV);
                    float nextCr = SampleTile16(s16NextCr[cnr0], s16NextCr[cnr0 + 1u], s16NextCr[cnr0 + 13u], s16NextCr[cnr0 + 14u], cnfx, cnfy, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT);
                    cRCr = SamePolarityResidual(curCr - prevCr, curCr - nextCr);
                }
            }
            s16UCb[tid] = cRCb;
            s16UCr[tid] = cRCr;
        }
#endif

        uint subX = gtid.x >> 2u;
        uint subY = gtid.y >> 2u;
        uint subId = subY * 4u + subX;
        uint lane = (gtid.y & 3u) * 4u + (gtid.x & 3u);
        uint subBase = subId * 16u;
        uint idx = subBase + lane;

        s16ValY[idx] = uY;
#if FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
        s16DiffVar[idx] = diffVar;
#elif FAST_OBJ_HAS_CHROMA
        s16ValCb[idx] = uCb;
        s16ValCr[idx] = uCr;
#endif
        uint isBorder16 = (ok && borderVarMul > 1.0) ? 1u : 0u;
        s16ActGrow[idx] = (ok ? 1u : 0u) | (isBorder16 << 8);
        if (tid == 0u) s16GroupAnyPass = 0u;
        GroupMemoryBarrierWithGroupSync();
)HLSL";

		const char* const kFastObjectGpuHlslPart5b2 = R"HLSL(
        if (lane == 0u)
        {
            float cMaxU = 0.0, posY = 0.0, negY = 0.0;
#if FAST_OBJ_HAS_CHROMA
            float cMaxChi2 = 0.0, posCb = 0.0, negCb = 0.0, posCr = 0.0, negCr = 0.0;
#endif
            uint act = 0u;
            bool passCell = false;
#if FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
            // Exact 4x4 & 2x2 sub-quad reduction over 4 2x2 chroma quads using per-luma diffVar & borderVarMul.
            [unroll]
            for (uint qy = 0u; qy < 2u; ++qy)
            {
                [unroll]
                for (uint qx = 0u; qx < 2u; ++qx)
                {
                    uint cid = (subY * 2u + qy) * 8u + (subX * 2u + qx);
                    float rawCb = s16UCb[cid];
                    float rawCr = s16UCr[cid];
                    float qPosY = 0.0, qNegY = 0.0;
                    float qPosCb = 0.0, qNegCb = 0.0, qPosCr = 0.0, qNegCr = 0.0;
                    uint qAg = 0u;
                    [unroll]
                    for (uint py = 0u; py < 2u; ++py)
                    {
                        [unroll]
                        for (uint px = 0u; px < 2u; ++px)
                        {
                            uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                            float vy = s16ValY[o];
                            cMaxU = max(cMaxU, abs(vy));
                            qPosY += max(vy, 0.0);
                            qNegY += max(-vy, 0.0);
                            uint ag = s16ActGrow[o];
                            qAg += ag;
                            if ((ag & 1u) != 0u && tileChromaOn)
                            {
                                float bMul = ((ag & 256u) != 0u) ? FAST_OBJ_BORDER_VAR_MUL : 1.0;
                                float dv = s16DiffVar[o];
                                float vb = (rawCb != 0.0) ? (rawCb * rsqrt(max((hasGrain ? dv : baseNoise.y) * bMul, 1e-24))) : 0.0;
                                float vr = (rawCr != 0.0) ? (rawCr * rsqrt(max((hasGrain ? dv : baseNoise.z) * bMul, 1e-24))) : 0.0;
                                cMaxChi2 = max(cMaxChi2, vy * vy + vb * vb + vr * vr);
                                qPosCb += max(vb, 0.0); qNegCb += max(-vb, 0.0);
                                qPosCr += max(vr, 0.0); qNegCr += max(-vr, 0.0);
                            }
                        }
                    }
                    uint qAct = qAg & 0xFFu;
                    uint qBorder = qAg >> 8;
                    posY += qPosY;
                    negY += qNegY;
                    if (qAct > 0u)
                    {
                        posCb += qPosCb; negCb += qNegCb;
                        posCr += qPosCr; negCr += qNegCr;
                        act += qAct;
                        if (!passCell && qBorder == 0u)
                        {
                            float qInv = rsqrt((float)qAct);
                            float qMaxZ = max(qPosY, qNegY) * qInv;
                            if (qMaxZ >= chromaCfg.y)
                                passCell = true;
                            if (!passCell && tileChromaOn)
                            {
                                float qMaxCb = max(qPosCb, qNegCb) * qInv;
                                float qMaxCr = max(qPosCr, qNegCr) * qInv;
                                if (qMaxZ * qMaxZ + qMaxCb * qMaxCb + qMaxCr * qMaxCr >= chromaCfg.z)
                                    passCell = true;
                            }
                        }
                    }
                }
            }
#else
            [unroll]
            for (uint qy = 0u; qy < 2u; ++qy)
            {
                [unroll]
                for (uint qx = 0u; qx < 2u; ++qx)
                {
                    float qPosY = 0.0, qNegY = 0.0;
#if FAST_OBJ_HAS_CHROMA
                    float qPosCb = 0.0, qNegCb = 0.0, qPosCr = 0.0, qNegCr = 0.0;
#endif
                    uint qAg = 0u;
                    [unroll]
                    for (uint py = 0u; py < 2u; ++py)
                    {
                        [unroll]
                        for (uint px = 0u; px < 2u; ++px)
                        {
                            uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                            float vy = s16ValY[o];
                            cMaxU = max(cMaxU, abs(vy));
                            qPosY += max(vy, 0.0);
                            qNegY += max(-vy, 0.0);
#if FAST_OBJ_HAS_CHROMA
                            float vb = s16ValCb[o];
                            float vr = s16ValCr[o];
                            cMaxChi2 = max(cMaxChi2, vy * vy + vb * vb + vr * vr);
                            qPosCb += max(vb, 0.0); qNegCb += max(-vb, 0.0);
                            qPosCr += max(vr, 0.0); qNegCr += max(-vr, 0.0);
#endif
                            qAg += s16ActGrow[o];
                        }
                    }
                    uint qAct = qAg & 0xFFu;
                    uint qBorder = qAg >> 8;
                    posY += qPosY; negY += qNegY;
#if FAST_OBJ_HAS_CHROMA
                    posCb += qPosCb; negCb += qNegCb;
                    posCr += qPosCr; negCr += qNegCr;
#endif
                    act += qAct;
                    if (!passCell && qAct > 0u && qBorder == 0u)
                    {
                        float qInv = rsqrt((float)qAct);
                        float qMaxZ = max(qPosY, qNegY) * qInv;
                        if (qMaxZ >= chromaCfg.y)
                            passCell = true;
#if FAST_OBJ_HAS_CHROMA
                        if (!passCell && tileChromaOn)
                        {
                            float qMaxCb = max(qPosCb, qNegCb) * qInv;
                            float qMaxCr = max(qPosCr, qNegCr) * qInv;
                            if (qMaxZ * qMaxZ + qMaxCb * qMaxCb + qMaxCr * qMaxCr >= chromaCfg.z)
                                passCell = true;
                        }
#endif
                    }
                }
            }
#endif
            if (!passCell && ((flags.w & 512u) != 0u))
            {
                [unroll]
                for (uint dc = 0u; dc < 10u; ++dc)
                {
                    uint4 lo = DirChordOffsets(dc);
                    uint4 co = subBase + lo;
                    uint dAg = s16ActGrow[co.x] + s16ActGrow[co.y] + s16ActGrow[co.z] + s16ActGrow[co.w];
                    if (dAg == 4u)
                    {
                        float v0 = s16ValY[co.x], v1 = s16ValY[co.y], v2 = s16ValY[co.z], v3 = s16ValY[co.w];
                        float dPosY = max(v0, 0.0) + max(v1, 0.0) + max(v2, 0.0) + max(v3, 0.0);
                        float dNegY = max(-v0, 0.0) + max(-v1, 0.0) + max(-v2, 0.0) + max(-v3, 0.0);
                        float dMaxZ = 0.5 * max(dPosY, dNegY);
                        if (dMaxZ >= dirCfg.x)
                            passCell = true;
#if FAST_OBJ_HAS_CHROMA
                        if (!passCell && tileChromaOn)
                        {
#if FAST_OBJ_CHROMA_420
                            uint c0 = (subY * 2u + ((lo.x >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.x & 3u) >> 1u));
                            uint c1 = (subY * 2u + ((lo.y >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.y & 3u) >> 1u));
                            uint c2 = (subY * 2u + ((lo.z >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.z & 3u) >> 1u));
                            uint c3 = (subY * 2u + ((lo.w >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.w & 3u) >> 1u));
                            float dv0 = s16DiffVar[co.x], dv1 = s16DiffVar[co.y], dv2 = s16DiffVar[co.z], dv3 = s16DiffVar[co.w];
                            float b0 = (s16UCb[c0] != 0.0) ? (s16UCb[c0] * rsqrt(max(hasGrain ? dv0 : baseNoise.y, 1e-24))) : 0.0;
                            float b1 = (s16UCb[c1] != 0.0) ? (s16UCb[c1] * rsqrt(max(hasGrain ? dv1 : baseNoise.y, 1e-24))) : 0.0;
                            float b2 = (s16UCb[c2] != 0.0) ? (s16UCb[c2] * rsqrt(max(hasGrain ? dv2 : baseNoise.y, 1e-24))) : 0.0;
                            float b3 = (s16UCb[c3] != 0.0) ? (s16UCb[c3] * rsqrt(max(hasGrain ? dv3 : baseNoise.y, 1e-24))) : 0.0;
                            float r0 = (s16UCr[c0] != 0.0) ? (s16UCr[c0] * rsqrt(max(hasGrain ? dv0 : baseNoise.z, 1e-24))) : 0.0;
                            float r1 = (s16UCr[c1] != 0.0) ? (s16UCr[c1] * rsqrt(max(hasGrain ? dv1 : baseNoise.z, 1e-24))) : 0.0;
                            float r2 = (s16UCr[c2] != 0.0) ? (s16UCr[c2] * rsqrt(max(hasGrain ? dv2 : baseNoise.z, 1e-24))) : 0.0;
                            float r3 = (s16UCr[c3] != 0.0) ? (s16UCr[c3] * rsqrt(max(hasGrain ? dv3 : baseNoise.z, 1e-24))) : 0.0;
#else
                            float b0 = s16ValCb[co.x], b1 = s16ValCb[co.y], b2 = s16ValCb[co.z], b3 = s16ValCb[co.w];
                            float r0 = s16ValCr[co.x], r1 = s16ValCr[co.y], r2 = s16ValCr[co.z], r3 = s16ValCr[co.w];
#endif
                            float dPosCb = max(b0, 0.0) + max(b1, 0.0) + max(b2, 0.0) + max(b3, 0.0);
                            float dNegCb = max(-b0, 0.0) + max(-b1, 0.0) + max(-b2, 0.0) + max(-b3, 0.0);
                            float dPosCr = max(r0, 0.0) + max(r1, 0.0) + max(r2, 0.0) + max(r3, 0.0);
                            float dNegCr = max(-r0, 0.0) + max(-r1, 0.0) + max(-r2, 0.0) + max(-r3, 0.0);
                            float dMaxCb = 0.5 * max(dPosCb, dNegCb);
                            float dMaxCr = 0.5 * max(dPosCr, dNegCr);
                            if (dMaxZ * dMaxZ + dMaxCb * dMaxCb + dMaxCr * dMaxCr >= dirCfg.y)
                                passCell = true;
                        }
#endif
                    }
                }
            }
            if (!passCell && act > 0u)
            {
                float invSqrtN = rsqrt((float)act);
                float maxAbsZCell = max(posY, negY) * invSqrtN;
                passCell = (cMaxU >= threshCfg.x) || (maxAbsZCell >= threshCfg.x);
#if FAST_OBJ_HAS_CHROMA
                if (!passCell && tileChromaOn)
                {
                    float maxCbCell = max(posCb, negCb) * invSqrtN;
                    float maxCrCell = max(posCr, negCr) * invSqrtN;
                    float maxChi2Cell = maxAbsZCell * maxAbsZCell + maxCbCell * maxCbCell + maxCrCell * maxCrCell;
                    passCell = (cMaxChi2 >= threshCfg.z) || (maxChi2Cell >= threshCfg.z);
                }
#endif
            }
            s16CellPass[subId] = passCell ? 1u : 0u;
            if (passCell) InterlockedOr(s16GroupAnyPass, 1u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (s16GroupAnyPass == 0u)
            groupActive = false;
)HLSL";

		const char* const kFastObjectGpuHlslPart5c1 = R"HLSL(
        if (groupActive)
        {
            // Stage 2: Exact curvature + Sobel normalization ONLY for <0.1% active cells (reads L1-hot textures!).
            bool needExact = (s16CellPass[subId] != 0u);
            float zY = 0.0;
            float absZY = 0.0;
            uint isGrow = 0u;
            uint isSysEdge16 = 0u;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            float zCb = 0.0, zCr = 0.0, chi2Val = 0.0;
#endif
            if (ok && needExact && rY != 0.0)
            {
                float pvTmp; float4 qP; int2 bP; float2 fP;
                SampleBilinFast(gLumaPrev, w, h, invDims, hPrev.x, hPrev.y, fadePrev, fadeCfg.x, fadeCfg.y, pvTmp, qP, bP, fP);
                float bPrevY = BilinearCurvFast(gLumaPrev, w, h, invDims, qP, bP, fP, fadePrev, fadeCfg.x);
                float bilinY = 0.0;
                if (bPrevY > 0.0)
                {
                    float nvTmp; float4 qN; int2 bN; float2 fN;
                    SampleBilinFast(gLumaNext, w, h, invDims, hNext.x, hNext.y, fadeNext, fadeCfg.z, fadeCfg.w, nvTmp, qN, bN, fN);
                    float bNextY = BilinearCurvFast(gLumaNext, w, h, invDims, qN, bN, fN, fadeNext, fadeCfg.z);
                    bilinY = min(bPrevY, bNextY);
                }
                float regY = 0.0;
                if (regCfg.x > 0.0)
                {
                    float gCurY = ContGradInt(gLumaCur, w, h, hx, hy);
                    float gMinY = 0.0;
                    if (gCurY > 0.0)
                    {
                        float gPrevY = ContGradAt(gLumaPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                        if (gPrevY > 0.0)
                            gMinY = min(gCurY, min(gPrevY, ContGradAt(gLumaNext, w, h, hNext, fadeNext, fadeCfg.z)));
                    }
                    regY = regCfg.x * gMinY;
                }
                float sysVarY = regY * regY + bilinY * bilinY;
                if (sysVarY >= diffVar) isSysEdge16 = 1u;
                float sigmaY = sqrt(max((diffVar + sysVarY) * borderVarMul, 1e-24));
                zY = rY / sigmaY;
                absZY = abs(zY);
                if (absZY >= threshCfg.y) isGrow = 1u;
            }
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            if (ok && needExact && tileChromaOn)
            {
                if (rCb != 0.0)
                {
                    float pvTmp; float4 qP; int2 bP; float2 fP;
#if FAST_OBJ_PACKED_CHROMA
                    SampleBilinFastRG(gCbCrPrev, w, h, invDims, hPrev.x, hPrev.y, false, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                    float bP1 = BilinearCurvFastRG(gCbCrPrev, w, h, invDims, qP, bP, fP, false, fadePrev, fadeCfg.x);
                    float bilinCb = 0.0;
                    if (bP1 > 0.0)
                    {
                        float nvTmp; float4 qN; int2 bN; float2 fN;
                        SampleBilinFastRG(gCbCrNext, w, h, invDims, hNext.x, hNext.y, false, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                        bilinCb = min(bP1, BilinearCurvFastRG(gCbCrNext, w, h, invDims, qN, bN, fN, false, fadeNext, fadeCfg.z));
                    }
                    float regCb = 0.0;
                    if (regCfg.x > 0.0)
                    {
                        float gC = ContGradIntRG(gCbCrCur, w, h, hx, hy, false);
                        if (gC > 0.0)
                        {
                            float gP = ContGradAtRG(gCbCrPrev, w, h, hPrev, false, fadePrev, fadeCfg.x);
                            if (gP > 0.0)
                                regCb = regCfg.x * min(gC, min(gP, ContGradAtRG(gCbCrNext, w, h, hNext, false, fadeNext, fadeCfg.z)));
                        }
                    }
#else
                    SampleBilinFast(gCbPrev, w, h, invDims, hPrev.x, hPrev.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                    float bP1 = BilinearCurvFast(gCbPrev, w, h, invDims, qP, bP, fP, fadePrev, fadeCfg.x);
                    float bilinCb = 0.0;
                    if (bP1 > 0.0)
                    {
                        float nvTmp; float4 qN; int2 bN; float2 fN;
                        SampleBilinFast(gCbNext, w, h, invDims, hNext.x, hNext.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                        bilinCb = min(bP1, BilinearCurvFast(gCbNext, w, h, invDims, qN, bN, fN, fadeNext, fadeCfg.z));
                    }
                    float regCb = 0.0;
                    if (regCfg.x > 0.0)
                    {
                        float gC = ContGradInt(gCbCur, w, h, hx, hy);
                        if (gC > 0.0)
                        {
                            float gP = ContGradAt(gCbPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                            if (gP > 0.0)
                                regCb = regCfg.x * min(gC, min(gP, ContGradAt(gCbNext, w, h, hNext, fadeNext, fadeCfg.z)));
                        }
                    }
#endif
                    float varCb = hasGrain ? diffVar : baseNoise.y;
                    zCb = rCb / sqrt(max((varCb + regCb * regCb + bilinCb * bilinCb) * borderVarMul, 1e-24));
                }
                if (rCr != 0.0)
                {
                    float pvTmp; float4 qP; int2 bP; float2 fP;
#if FAST_OBJ_PACKED_CHROMA
                    SampleBilinFastRG(gCbCrPrev, w, h, invDims, hPrev.x, hPrev.y, true, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                    float bP1 = BilinearCurvFastRG(gCbCrPrev, w, h, invDims, qP, bP, fP, true, fadePrev, fadeCfg.x);
                    float bilinCr = 0.0;
                    if (bP1 > 0.0)
                    {
                        float nvTmp; float4 qN; int2 bN; float2 fN;
                        SampleBilinFastRG(gCbCrNext, w, h, invDims, hNext.x, hNext.y, true, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                        bilinCr = min(bP1, BilinearCurvFastRG(gCbCrNext, w, h, invDims, qN, bN, fN, true, fadeNext, fadeCfg.z));
                    }
                    float regCr = 0.0;
                    if (regCfg.x > 0.0)
                    {
                        float gC = ContGradIntRG(gCbCrCur, w, h, hx, hy, true);
                        if (gC > 0.0)
                        {
                            float gP = ContGradAtRG(gCbCrPrev, w, h, hPrev, true, fadePrev, fadeCfg.x);
                            if (gP > 0.0)
                                regCr = regCfg.x * min(gC, min(gP, ContGradAtRG(gCbCrNext, w, h, hNext, true, fadeNext, fadeCfg.z)));
                        }
                    }
#else
                    SampleBilinFast(gCrPrev, w, h, invDims, hPrev.x, hPrev.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                    float bP1 = BilinearCurvFast(gCrPrev, w, h, invDims, qP, bP, fP, fadePrev, fadeCfg.x);
                    float bilinCr = 0.0;
                    if (bP1 > 0.0)
                    {
                        float nvTmp; float4 qN; int2 bN; float2 fN;
                        SampleBilinFast(gCrNext, w, h, invDims, hNext.x, hNext.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                        bilinCr = min(bP1, BilinearCurvFast(gCrNext, w, h, invDims, qN, bN, fN, fadeNext, fadeCfg.z));
                    }
                    float regCr = 0.0;
                    if (regCfg.x > 0.0)
                    {
                        float gC = ContGradInt(gCrCur, w, h, hx, hy);
                        if (gC > 0.0)
                        {
                            float gP = ContGradAt(gCrPrev, w, h, hPrev, fadePrev, fadeCfg.x);
                            if (gP > 0.0)
                                regCr = regCfg.x * min(gC, min(gP, ContGradAt(gCrNext, w, h, hNext, fadeNext, fadeCfg.z)));
                        }
                    }
#endif
                    float varCr = hasGrain ? diffVar : baseNoise.z;
                    zCr = rCr / sqrt(max((varCr + regCr * regCr + bilinCr * bilinCr) * borderVarMul, 1e-24));
                }
                chi2Val = zY * zY + zCb * zCb + zCr * zCr;
                if (chi2Val >= threshCfg.w) isGrow = 1u;
            }
)HLSL";

		const char* const kFastObjectGpuHlslPart5c2 = R"HLSL(
#elif FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
            if (tid < 64u)
            {
                uint cSubId = ((tid >> 3u) >> 1u) * 4u + ((tid & 7u) >> 1u);
                float sysVarCb = 0.0, sysVarCr = 0.0;
                if (cOk420 && tileChromaOn && s16CellPass[cSubId] != 0u)
                {
                    float regScaleC = regCfg.x * 0.5;
                    if (cRCb != 0.0)
                    {
                        float pvTmp; float4 qP; int2 bP; float2 fP;
#if FAST_OBJ_PACKED_CHROMA
                        SampleBilinFastRG(gCbCrPrev, cw, ch, invCDims, chPrev420.x, chPrev420.y, false, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                        float bP1 = BilinearCurvFastRG(gCbCrPrev, cw, ch, invCDims, qP, bP, fP, false, fadePrev, fadeCfg.x);
                        float bilinCb = 0.0;
                        if (bP1 > 0.0)
                        {
                            float nvTmp; float4 qN; int2 bN; float2 fN;
                            SampleBilinFastRG(gCbCrNext, cw, ch, invCDims, chNext420.x, chNext420.y, false, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                            bilinCb = min(bP1, BilinearCurvFastRG(gCbCrNext, cw, ch, invCDims, qN, bN, fN, false, fadeNext, fadeCfg.z));
                        }
                        float regCb = 0.0;
                        if (regScaleC > 0.0)
                        {
                            float gC = ContGradIntRG(gCbCrCur, cw, ch, chx420, chy420, false);
                            if (gC > 0.0)
                            {
                                float gP = ContGradAtRG(gCbCrPrev, cw, ch, chPrev420, false, fadePrev, fadeCfg.x);
                                if (gP > 0.0)
                                    regCb = regScaleC * min(gC, min(gP, ContGradAtRG(gCbCrNext, cw, ch, chNext420, false, fadeNext, fadeCfg.z)));
                            }
                        }
#else
                        SampleBilinFast(gCbPrev, cw, ch, invCDims, chPrev420.x, chPrev420.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                        float bP1 = BilinearCurvFast(gCbPrev, cw, ch, invCDims, qP, bP, fP, fadePrev, fadeCfg.x);
                        float bilinCb = 0.0;
                        if (bP1 > 0.0)
                        {
                            float nvTmp; float4 qN; int2 bN; float2 fN;
                            SampleBilinFast(gCbNext, cw, ch, invCDims, chNext420.x, chNext420.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                            bilinCb = min(bP1, BilinearCurvFast(gCbNext, cw, ch, invCDims, qN, bN, fN, fadeNext, fadeCfg.z));
                        }
                        float regCb = 0.0;
                        if (regScaleC > 0.0)
                        {
                            float gC = ContGradInt(gCbCur, cw, ch, chx420, chy420);
                            if (gC > 0.0)
                            {
                                float gP = ContGradAt(gCbPrev, cw, ch, chPrev420, fadePrev, fadeCfg.x);
                                if (gP > 0.0)
                                    regCb = regScaleC * min(gC, min(gP, ContGradAt(gCbNext, cw, ch, chNext420, fadeNext, fadeCfg.z)));
                            }
                        }
#endif
                        sysVarCb = regCb * regCb + bilinCb * bilinCb;
                    }
                    if (cRCr != 0.0)
                    {
                        float pvTmp; float4 qP; int2 bP; float2 fP;
#if FAST_OBJ_PACKED_CHROMA
                        SampleBilinFastRG(gCbCrPrev, cw, ch, invCDims, chPrev420.x, chPrev420.y, true, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                        float bP1 = BilinearCurvFastRG(gCbCrPrev, cw, ch, invCDims, qP, bP, fP, true, fadePrev, fadeCfg.x);
                        float bilinCr = 0.0;
                        if (bP1 > 0.0)
                        {
                            float nvTmp; float4 qN; int2 bN; float2 fN;
                            SampleBilinFastRG(gCbCrNext, cw, ch, invCDims, chNext420.x, chNext420.y, true, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                            bilinCr = min(bP1, BilinearCurvFastRG(gCbCrNext, cw, ch, invCDims, qN, bN, fN, true, fadeNext, fadeCfg.z));
                        }
                        float regCr = 0.0;
                        if (regScaleC > 0.0)
                        {
                            float gC = ContGradIntRG(gCbCrCur, cw, ch, chx420, chy420, true);
                            if (gC > 0.0)
                            {
                                float gP = ContGradAtRG(gCbCrPrev, cw, ch, chPrev420, true, fadePrev, fadeCfg.x);
                                if (gP > 0.0)
                                    regCr = regScaleC * min(gC, min(gP, ContGradAtRG(gCbCrNext, cw, ch, chNext420, true, fadeNext, fadeCfg.z)));
                            }
                        }
#else
                        SampleBilinFast(gCrPrev, cw, ch, invCDims, chPrev420.x, chPrev420.y, fadePrev, fadeCfg.x, CHROMA_OFF_PREV, pvTmp, qP, bP, fP);
                        float bP1 = BilinearCurvFast(gCrPrev, cw, ch, invCDims, qP, bP, fP, fadePrev, fadeCfg.x);
                        float bilinCr = 0.0;
                        if (bP1 > 0.0)
                        {
                            float nvTmp; float4 qN; int2 bN; float2 fN;
                            SampleBilinFast(gCrNext, cw, ch, invCDims, chNext420.x, chNext420.y, fadeNext, fadeCfg.z, CHROMA_OFF_NEXT, nvTmp, qN, bN, fN);
                            bilinCr = min(bP1, BilinearCurvFast(gCrNext, cw, ch, invCDims, qN, bN, fN, fadeNext, fadeCfg.z));
                        }
                        float regCr = 0.0;
                        if (regScaleC > 0.0)
                        {
                            float gC = ContGradInt(gCrCur, cw, ch, chx420, chy420);
                            if (gC > 0.0)
                            {
                                float gP = ContGradAt(gCrPrev, cw, ch, chPrev420, fadePrev, fadeCfg.x);
                                if (gP > 0.0)
                                    regCr = regScaleC * min(gC, min(gP, ContGradAt(gCrNext, cw, ch, chNext420, fadeNext, fadeCfg.z)));
                            }
                        }
#endif
                        sysVarCr = regCr * regCr + bilinCr * bilinCr;
                    }
                }
                s16ZCb[tid] = sysVarCb;
                s16ZCr[tid] = sysVarCr;
            }
#endif
)HLSL";

		const char* const kFastObjectGpuHlslPart5d = R"HLSL(
            s16ValY[idx] = zY;
#if FAST_OBJ_HAS_CHROMA && !FAST_OBJ_CHROMA_420
            s16ValCb[idx] = zCb;
            s16ValCr[idx] = zCr;
#endif
            uint isBorder16b = (ok && borderVarMul > 1.0) ? 1u : 0u;
            s16ActGrow[idx] = ((ok ? 1u : 0u) << 16) | (isBorder16b << 24) | (isSysEdge16 << 8) | isGrow;
            GroupMemoryBarrierWithGroupSync();

            if (lane == 0u && needExact)
            {
                uint outCellX = effGidX * 4u + subX;
                uint outCellY = effGidY * 4u + subY;
                if (outCellX < limits.z && outCellY < limits.w)
                {
                    float cellMaxZ = 0.0, sumZ = 0.0;
#if FAST_OBJ_HAS_CHROMA
                    float cellMaxChi2 = 0.0, sumZCb = 0.0, sumZCr = 0.0;
                    float qSumZCbA[4];
                    float qSumZCrA[4];
#endif
                    float qSumZA[4];
                    uint qActA[4];
                    uint qBorderA[4];
                    uint act = 0u, grow = 0u;
#if FAST_OBJ_HAS_CHROMA && FAST_OBJ_CHROMA_420
                    [unroll]
                    for (uint qy = 0u; qy < 2u; ++qy)
                    {
                        [unroll]
                        for (uint qx = 0u; qx < 2u; ++qx)
                        {
                            uint qi = qy * 2u + qx;
                            uint cid = (subY * 2u + qy) * 8u + (subX * 2u + qx);
                            float rawCb = s16UCb[cid];
                            float rawCr = s16UCr[cid];
                            float sysCb = s16ZCb[cid];
                            float sysCr = s16ZCr[cid];
                            float qSumZ = 0.0, qSumZCb = 0.0, qSumZCr = 0.0;
                            uint qAct = 0u;
                            uint qBorder = 0u;
                            [unroll]
                            for (uint py = 0u; py < 2u; ++py)
                            {
                                [unroll]
                                for (uint px = 0u; px < 2u; ++px)
                                {
                                    uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                                    uint ag = s16ActGrow[o];
                                    if (((ag >> 16) & 0xFFu) != 0u)
                                    {
                                        float zy = s16ValY[o];
                                        float az = abs(zy);
                                        float zb = 0.0, zr = 0.0;
                                        if (tileChromaOn)
                                        {
                                            float bMul = ((ag >> 24) != 0u) ? FAST_OBJ_BORDER_VAR_MUL : 1.0;
                                            float dv = s16DiffVar[o];
                                            if (rawCb != 0.0)
                                                zb = rawCb / sqrt(max(((hasGrain ? dv : baseNoise.y) + sysCb) * bMul, 1e-24));
                                            if (rawCr != 0.0)
                                                zr = rawCr / sqrt(max(((hasGrain ? dv : baseNoise.z) + sysCr) * bMul, 1e-24));
                                        }
                                        float c2 = zy * zy + zb * zb + zr * zr;
                                        cellMaxZ = max(cellMaxZ, az);
                                        qSumZ += zy;
                                        qSumZCb += zb;
                                        qSumZCr += zr;
                                        cellMaxChi2 = max(cellMaxChi2, c2);
                                        qAct += 1u;
                                        qBorder += (ag >> 24);
                                        if ((ag & 1u) != 0u || (tileChromaOn && c2 >= threshCfg.w))
                                            grow += 1u;
                                    }
                                }
                            }
                            qSumZA[qi] = qSumZ;
                            qSumZCbA[qi] = qSumZCb;
                            qSumZCrA[qi] = qSumZCr;
                            qActA[qi] = qAct;
                            qBorderA[qi] = qBorder;
                            sumZ += qSumZ;
                            sumZCb += qSumZCbA[qi];
                            sumZCr += qSumZCrA[qi];
                            act += qAct;
                        }
                    }
#else
                    uint agSum = 0u;
                    [unroll]
                    for (uint qy = 0u; qy < 2u; ++qy)
                    {
                        [unroll]
                        for (uint qx = 0u; qx < 2u; ++qx)
                        {
                            uint qi = qy * 2u + qx;
                            float qSumZ = 0.0;
#if FAST_OBJ_HAS_CHROMA
                            float qSumZCb = 0.0, qSumZCr = 0.0;
#endif
                            uint qAg = 0u;
                            [unroll]
                            for (uint py = 0u; py < 2u; ++py)
                            {
                                [unroll]
                                for (uint px = 0u; px < 2u; ++px)
                                {
                                    uint o = subBase + (qy * 2u + py) * 4u + (qx * 2u + px);
                                    float zy = s16ValY[o];
                                    cellMaxZ = max(cellMaxZ, abs(zy));
                                    qSumZ += zy;
#if FAST_OBJ_HAS_CHROMA
                                    float zb = s16ValCb[o];
                                    float zr = s16ValCr[o];
                                    cellMaxChi2 = max(cellMaxChi2, zy * zy + zb * zb + zr * zr);
                                    qSumZCb += zb;
                                    qSumZCr += zr;
#endif
                                    qAg += s16ActGrow[o];
                                }
                            }
                            qSumZA[qi] = qSumZ;
                            sumZ += qSumZ;
#if FAST_OBJ_HAS_CHROMA
                            qSumZCbA[qi] = qSumZCb;
                            qSumZCrA[qi] = qSumZCr;
                            sumZCb += qSumZCb;
                            sumZCr += qSumZCr;
#endif
                            qActA[qi] = (qAg >> 16) & 0xFFu;
                            qBorderA[qi] = qAg >> 24;
                            agSum += qAg;
                        }
                    }
                    act = (agSum >> 16) & 0xFFu;
                    grow = agSum & 0xFFu;
#endif
                    bool anyQuadTrig = false;
                    [unroll]
                    for (uint qi = 0u; qi < 4u; ++qi)
                    {
                        uint qAct = qActA[qi];
                        if (qAct > 0u && qBorderA[qi] == 0u)
                        {
                            float qInv = rsqrt((float)qAct);
                            float qSz = qSumZA[qi];
                            float zQ = qSz * qInv;
                            if (abs(zQ) >= chromaCfg.y && (qSz * sumZ >= 0.5 * qSz * qSz))
                                anyQuadTrig = true;
#if FAST_OBJ_HAS_CHROMA
                            if (!anyQuadTrig && tileChromaOn)
                            {
                                float qSb = qSumZCbA[qi];
                                float qSr = qSumZCrA[qi];
                                float zQCb = qSb * qInv;
                                float zQCr = qSr * qInv;
                                float dot3 = qSz * sumZ + qSb * sumZCb + qSr * sumZCr;
                                float norm2 = qSz * qSz + qSb * qSb + qSr * qSr;
                                if ((zQ * zQ + zQCb * zQCb + zQCr * zQCr >= chromaCfg.z) && (dot3 >= 0.5 * norm2))
                                    anyQuadTrig = true;
                            }
#endif
                        }
                    }
                    float zCell = 0.0;
                    uint cellFlags = 0u;
                    if (act > 0u)
                    {
                        float invSqrtN = rsqrt((float)act);
                        zCell = sumZ * invSqrtN;
#if FAST_OBJ_HAS_CHROMA
                        float zCellCb = sumZCb * invSqrtN;
                        float zCellCr = sumZCr * invSqrtN;
                        float cellChi2 = zCell * zCell + zCellCb * zCellCb + zCellCr * zCellCr;
                        bool peakTrig = (cellMaxZ >= threshCfg.x) || (tileChromaOn && cellMaxChi2 >= threshCfg.z);
                        bool cellStreakTrig = (abs(zCell) >= threshCfg.x) || (tileChromaOn && cellChi2 >= threshCfg.z);
#else
                        bool peakTrig = (cellMaxZ >= threshCfg.x);
                        bool cellStreakTrig = (abs(zCell) >= threshCfg.x);
#endif
                        bool anyDirTrig = false;
                        if ((flags.w & 512u) != 0u)
                        {
                            float strkSampFloor = dirCfg.w;
#if FAST_OBJ_HAS_CHROMA
                            float strkChi2Floor = dirCfg.z;
#endif
                            [unroll]
                            for (uint dc = 0u; dc < 10u; ++dc)
                            {
                                uint4 lo = DirChordOffsets(dc);
                                uint4 co = subBase + lo;
                                uint cAg = (s16ActGrow[co.x] & 0xFFFFFF00u) + (s16ActGrow[co.y] & 0xFFFFFF00u) +
                                           (s16ActGrow[co.z] & 0xFFFFFF00u) + (s16ActGrow[co.w] & 0xFFFFFF00u);
                                if (cAg == 0x00040000u)
                                {
                                    float z0 = s16ValY[co.x], z1 = s16ValY[co.y], z2 = s16ValY[co.z], z3 = s16ValY[co.w];
                                    float dSz = z0 + z1 + z2 + z3;
                                    uint posSup = (z0 >= strkSampFloor ? 1u : 0u) + (z1 >= strkSampFloor ? 1u : 0u) +
                                                  (z2 >= strkSampFloor ? 1u : 0u) + (z3 >= strkSampFloor ? 1u : 0u);
                                    uint negSup = (z0 <= -strkSampFloor ? 1u : 0u) + (z1 <= -strkSampFloor ? 1u : 0u) +
                                                  (z2 <= -strkSampFloor ? 1u : 0u) + (z3 <= -strkSampFloor ? 1u : 0u);
                                    uint sameSup = (dSz >= 0.0) ? posSup : negSup;
                                    if (sameSup >= 3u && (0.5 * abs(dSz) >= dirCfg.x) && (dSz * sumZ >= 0.5 * dSz * dSz))
                                        anyDirTrig = true;
#if FAST_OBJ_HAS_CHROMA
                                    if (!anyDirTrig && tileChromaOn)
                                    {
#if FAST_OBJ_CHROMA_420
                                        uint c0 = (subY * 2u + ((lo.x >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.x & 3u) >> 1u));
                                        uint c1 = (subY * 2u + ((lo.y >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.y & 3u) >> 1u));
                                        uint c2 = (subY * 2u + ((lo.z >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.z & 3u) >> 1u));
                                        uint c3 = (subY * 2u + ((lo.w >> 2u) >> 1u)) * 8u + (subX * 2u + ((lo.w & 3u) >> 1u));
                                        float dv0 = s16DiffVar[co.x], dv1 = s16DiffVar[co.y], dv2 = s16DiffVar[co.z], dv3 = s16DiffVar[co.w];
                                        float b0 = (s16UCb[c0] != 0.0) ? (s16UCb[c0] / sqrt(max((hasGrain ? dv0 : baseNoise.y) + s16ZCb[c0], 1e-24))) : 0.0;
                                        float b1 = (s16UCb[c1] != 0.0) ? (s16UCb[c1] / sqrt(max((hasGrain ? dv1 : baseNoise.y) + s16ZCb[c1], 1e-24))) : 0.0;
                                        float b2 = (s16UCb[c2] != 0.0) ? (s16UCb[c2] / sqrt(max((hasGrain ? dv2 : baseNoise.y) + s16ZCb[c2], 1e-24))) : 0.0;
                                        float b3 = (s16UCb[c3] != 0.0) ? (s16UCb[c3] / sqrt(max((hasGrain ? dv3 : baseNoise.y) + s16ZCb[c3], 1e-24))) : 0.0;
                                        float r0 = (s16UCr[c0] != 0.0) ? (s16UCr[c0] / sqrt(max((hasGrain ? dv0 : baseNoise.z) + s16ZCr[c0], 1e-24))) : 0.0;
                                        float r1 = (s16UCr[c1] != 0.0) ? (s16UCr[c1] / sqrt(max((hasGrain ? dv1 : baseNoise.z) + s16ZCr[c1], 1e-24))) : 0.0;
                                        float r2 = (s16UCr[c2] != 0.0) ? (s16UCr[c2] / sqrt(max((hasGrain ? dv2 : baseNoise.z) + s16ZCr[c2], 1e-24))) : 0.0;
                                        float r3 = (s16UCr[c3] != 0.0) ? (s16UCr[c3] / sqrt(max((hasGrain ? dv3 : baseNoise.z) + s16ZCr[c3], 1e-24))) : 0.0;
#else
                                        float b0 = s16ValCb[co.x], b1 = s16ValCb[co.y], b2 = s16ValCb[co.z], b3 = s16ValCb[co.w];
                                        float r0 = s16ValCr[co.x], r1 = s16ValCr[co.y], r2 = s16ValCr[co.z], r3 = s16ValCr[co.w];
#endif
                                        uint chrSup = ((z0*z0 + b0*b0 + r0*r0) >= strkChi2Floor ? 1u : 0u) +
                                                      ((z1*z1 + b1*b1 + r1*r1) >= strkChi2Floor ? 1u : 0u) +
                                                      ((z2*z2 + b2*b2 + r2*r2) >= strkChi2Floor ? 1u : 0u) +
                                                      ((z3*z3 + b3*b3 + r3*r3) >= strkChi2Floor ? 1u : 0u);
                                        if (chrSup >= 3u)
                                        {
                                            float dSb = b0 + b1 + b2 + b3;
                                            float dSr = r0 + r1 + r2 + r3;
                                            float dot3 = dSz * sumZ + dSb * sumZCb + dSr * sumZCr;
                                            float norm2 = dSz * dSz + dSb * dSb + dSr * dSr;
                                            if ((0.25 * norm2 >= dirCfg.y) && (dot3 >= 0.5 * norm2))
                                                anyDirTrig = true;
                                        }
                                    }
#endif
                                }
                            }
                        }
                        bool streakTrig = cellStreakTrig || anyQuadTrig || anyDirTrig;
                        cellFlags = 4u;
                        if (peakTrig || streakTrig)
                        {
                            cellFlags |= 1u;
                            if (streakTrig) cellFlags |= 2u;
                            if (anyQuadTrig) cellFlags |= 8u;
                            if (cellStreakTrig) cellFlags |= 16u;
                            if (anyDirTrig) cellFlags |= 32u;
                        }
                    }
                    if ((cellFlags & 1u) != 0u)
                    {
#if FAST_OBJ_HAS_CHROMA
                        float outMaxZ = tileChromaOn ? max(cellMaxZ, sqrt(max(cellMaxChi2, 0.0))) : cellMaxZ;
#else
                        float outMaxZ = cellMaxZ;
#endif
                        uint slot = 0u;
                        InterlockedAdd(gCompactUav[0].cellXY, 1u, slot);
                        if (slot < limits.x)
                        {
                            GpuActiveCell rec;
                            rec.cellXY = (outCellX & 0xFFFFu) | ((outCellY & 0xFFFFu) << 16);
                            rec.flagsGrow = (grow & 0xFFFFu) | ((cellFlags & 0xFFFFu) << 16);
                            rec.maxAbsZ = outMaxZ;
                            rec.zCell = zCell;
                            gCompactUav[2u + slot] = rec;
                        }
                    }
                }
            }
        } // if (groupActive) Stage 2
    } // if (groupActive) Stage 1
}
#endif // FAST_OBJ_TILE16
)HLSL";

		struct GpuParamsCB
		{
			uint32_t dims[4];
			uint32_t flags[4];
			uint32_t grids[4];
			uint32_t limits[4];

			float picRect[4];
			float picScale[4];
			float noiseCfg[4];
			float threshCfg[4];
			float regCfg[4];
			float fadeCfg[4];

			float mapPrev0[4];
			float mapPrev1[4];
			float mapPrev2[4];

			float mapNext0[4];
			float mapNext1[4];
			float mapNext2[4];

			float chromaCfg[4];
			float dirCfg[4];
			float grainOriginCfg[4];
		};
		static_assert(sizeof(GpuParamsCB) == 304, "FastObjectCB must be 304 bytes (19 x 16B, 16-byte aligned)");
		static_assert(sizeof(GpuParamsCB) % 16 == 0, "FastObjectCB must be 16-byte aligned");

#ifdef _WIN32
		// Per-SRV private tag carrying cropped P10g lattice origin (source px) from FastObjectGpuUploader -> FastObjectGpu::Submit
		// with zero global/static mutable state and zero changes to GpuResidualInput ABI.
		constexpr GUID kGrainOriginPrivateGuid =
			{ 0x6f43b7a1u, 0x9c2eu, 0x4b18u, { 0x8du, 0x35u, 0x19u, 0x4au, 0x72u, 0xc6u, 0xe0u, 0x5bu } };
		struct GrainOriginPrivateTag
		{
			double originSrcX = 0.0;
			double originSrcY = 0.0;
		};

		enum class PackedChromaEncoding : uint8_t
		{
			None = 0,
			Rg8Unorm,
			Rg16Unorm,
			Rg16Float,
			Rg32Float,
			Rg8Snorm,
			Rg16Snorm
		};

		float DecodeBinary16ToFloat(uint16_t h)
		{
			const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
			const uint32_t exp = static_cast<uint32_t>(h >> 10) & 0x1Fu;
			uint32_t mant = static_cast<uint32_t>(h & 0x03FFu);
			uint32_t bits = 0u;
			if (exp == 0u)
			{
				if (mant == 0u)
					bits = sign;
				else
				{
					int e = -14;
					while ((mant & 0x0400u) == 0u)
					{
						mant <<= 1;
						--e;
					}
					mant &= 0x03FFu;
					bits = sign | (static_cast<uint32_t>(e + 127) << 23) | (mant << 13);
				}
			}
			else if (exp == 31u)
			{
				bits = sign | 0x7F800000u | (mant ? (0x00400000u | (mant << 13)) : 0u);
			}
			else
			{
				bits = sign | ((exp + 112u) << 23) | (mant << 13);
			}
			float out = 0.0f;
			std::memcpy(&out, &bits, sizeof(out));
			return out;
		}

		bool InspectPackedChromaSrv(
			ID3D11ShaderResourceView* srv,
			DXGI_FORMAT& outFmt,
			PackedChromaEncoding& outEnc,
			float& outNeutral,
			size_t& outTexelBytes,
			UINT& outMostDetailedMip)
		{
			outFmt = DXGI_FORMAT_UNKNOWN;
			outEnc = PackedChromaEncoding::None;
			outNeutral = 0.5f;
			outTexelBytes = 0u;
			outMostDetailedMip = 0u;
			if (srv == nullptr)
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
			srv->GetDesc(&d);
			if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
				return false;
			outFmt = d.Format;
			outMostDetailedMip = d.Texture2D.MostDetailedMip;
			switch (d.Format)
			{
			case DXGI_FORMAT_R8G8_UNORM: // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector NV12 input validation (never modifies video pixels)
				outEnc = PackedChromaEncoding::Rg8Unorm;
				outNeutral = 128.0f / 255.0f;
				outTexelBytes = 2u;
				return true;
			case DXGI_FORMAT_R16G16_UNORM:
				outEnc = PackedChromaEncoding::Rg16Unorm;
				outNeutral = 32768.0f / 65535.0f;
				outTexelBytes = 4u;
				return true;
			case DXGI_FORMAT_R16G16_FLOAT: // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector RG16F input validation (never modifies video pixels)
				outEnc = PackedChromaEncoding::Rg16Float;
				outNeutral = 0.0f;
				outTexelBytes = 4u;
				return true;
			case DXGI_FORMAT_R32G32_FLOAT:
				outEnc = PackedChromaEncoding::Rg32Float;
				outNeutral = 0.0f;
				outTexelBytes = 8u;
				return true;
			case DXGI_FORMAT_R8G8_SNORM: // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector RG8S input validation (never modifies video pixels)
				outEnc = PackedChromaEncoding::Rg8Snorm;
				outNeutral = 0.0f;
				outTexelBytes = 2u;
				return true;
			case DXGI_FORMAT_R16G16_SNORM:
				outEnc = PackedChromaEncoding::Rg16Snorm;
				outNeutral = 0.0f;
				outTexelBytes = 4u;
				return true;
			default:
				return false;
			}
		}
#endif

		const char* const kFastObjectSweptMaskHlsl = R"HLSL(
cbuffer SweptMaskCB : register(b0)
{
    uint4 smDims;            // x: cellsW, y: cellsH, z: trackCount, w: reserved
    float4 smGeom;           // x: cropOriginX, y: cropOriginY, z: cellPx, w: baseDilationPx + cellHalfDiag
    float4 smPosRad[32];     // x: cx, y: cy, z: rBase, w: 3 * max(posSigmaPx, 0)
    float4 smFwdEnd[32];     // x: capX0, y: capY0, z: capX1, w: capY1
    float4 smImpBack[32];    // x: impulseX, y: impulseY, z: backVx, w: backVy
    float4 smShutter[32];    // x: halfChord * cos(angle), y: halfChord * sin(angle), z: capRadiusPx, w: flagsBits
    float4 smMaskBox[32];    // x: left, y: top, z: right, w: bottom
    float4 smNextShutter[32];// x: cx + vx, y: cy + vy, z: halfNext * cos(nextAngle), w: halfNext * sin(nextAngle)
};

RWTexture2D<unorm float> u_fo_mask : register(u0);

float SmDist2Seg(float2 p, float2 a, float2 b)
{
    float2 ab = b - a;
    float l2 = dot(ab, ab);
    float u = (l2 > 1e-12) ? clamp(dot(p - a, ab) / l2, 0.0, 1.0) : 0.0;
    float2 d = p - (a + u * ab);
    return dot(d, d);
}

[numthreads(8, 8, 1)]
void CSBuildFastObjectSweptMask(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= smDims.x || dtid.y >= smDims.y)
        return;
    float2 p = smGeom.xy + (float2((float)dtid.x, (float)dtid.y) + 0.5) * smGeom.z;
    float hit = 0.0;
    uint n = min(smDims.z, 32u);
    for (uint i = 0u; i < n; ++i)
    {
        float4 pr = smPosRad[i];
        float4 fe = smFwdEnd[i];
        float4 ib = smImpBack[i];
        float4 sh = smShutter[i];
        float4 mb = smMaskBox[i];
        uint fbits = asuint(sh.w);
        float d = smGeom.w + pr.w;
        float rBase = pr.z;

        // 1. Forward swept hull (1-leg capsule or 2-leg Impulse bounce hull).
        if ((fbits & 1u) != 0u)
        {
            float rFwd = sh.z + d;
            float rFwd2 = rFwd * rFwd;
            if ((fbits & 2u) != 0u)
            {
                if (SmDist2Seg(p, pr.xy, ib.xy) <= rFwd2 ||
                    SmDist2Seg(p, ib.xy, pr.xy + (fe.zw - fe.xy)) <= rFwd2)
                {
                    hit = 1.0;
                    break;
                }
            }
            else if (SmDist2Seg(p, fe.xy, fe.zw) <= rFwd2)
            {
                hit = 1.0;
                break;
            }
        }

        // 2. Measured backward [t-1 -> t] swept capsule (active in all protectable states).
        float rTot = rBase + d;
        float rTot2 = rTot * rTot;
        if ((fbits & 4u) != 0u)
        {
            if (SmDist2Seg(p, pr.xy - ib.zw, pr.xy) <= rTot2)
            {
                hit = 1.0;
                break;
            }
        }

        // 3. Oriented frame-t shutter-blur capsule (or circular disc when streakLen <= rBase).
        if ((fbits & 8u) != 0u)
        {
            if (SmDist2Seg(p, pr.xy - sh.xy, pr.xy + sh.xy) <= rTot2)
            {
                hit = 1.0;
                break;
            }
        }
        else
        {
            float2 dp = p - pr.xy;
            if (dot(dp, dp) <= rTot2)
            {
                hit = 1.0;
                break;
            }
        }

        // 3b. Endpoint t+1 oriented shutter-blur capsule (or circular disc when nextStreakLen <= rBase).
        if ((fbits & 32u) != 0u)
        {
            float4 ns = smNextShutter[i];
            if (SmDist2Seg(p, ns.xy - ns.zw, ns.xy + ns.zw) <= rTot2)
            {
                hit = 1.0;
                break;
            }
        }

        // 4. Optional dilated maskBox enclosure parity with IsProtectedForTemporalDetail.
        if ((fbits & 16u) != 0u)
        {
            if (p.x >= mb.x - d && p.x < mb.z + d && p.y >= mb.y - d && p.y < mb.w + d)
            {
                hit = 1.0;
                break;
            }
        }
    }
    u_fo_mask[int2(dtid.xy)] = hit;
}
)HLSL";

		struct SweptMaskCB
		{
			uint32_t smDims[4];
			float smGeom[4];
			float smPosRad[kMaxTracksHardCap][4];
			float smFwdEnd[kMaxTracksHardCap][4];
			float smImpBack[kMaxTracksHardCap][4];
			float smShutter[kMaxTracksHardCap][4];
			float smMaskBox[kMaxTracksHardCap][4];
			float smNextShutter[kMaxTracksHardCap][4];
		};
		static_assert(sizeof(SweptMaskCB) == 3104, "SweptMaskCB 16-byte aligned single-slot b0 CBV");
		static_assert(sizeof(SweptMaskCB) % 16 == 0, "SweptMaskCB 16-byte aligned");

		bool CompareGpuActiveCell(const GpuActiveCell& a, const GpuActiveCell& b)
		{
			const uint32_t ay = a.CellY(), by = b.CellY();
			if (ay != by)
				return ay < by;
			return a.CellX() < b.CellX();
		}

		// Fast FP32 CPU math helpers for ExtractBlobsFromGpuCells (M5-B: shared BilinCoordF32, integer-shift fast path,
		// zero BilinearCurv/Sobel on r == 0 pixels, and zero workspace DRAM writes on non-candidate halo pixels).
		struct BilinCoordF32
		{
			int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
			int nearX = 0, nearY = 0;
			size_t r0 = 0, r1 = 0;
			float fx = 0.0f, fy = 0.0f;
			float wx = 0.0f, wy = 0.0f;
			size_t exactIdx = 0;
			bool exactInt = false;
		};

		inline BilinCoordF32 MakeBilinCoordF32(int w, int h, float sx, float sy)
		{
			BilinCoordF32 c;
			if (sx < 0.0f) sx = 0.0f;
			else if (sx > static_cast<float>(w - 1)) sx = static_cast<float>(w - 1);
			if (sy < 0.0f) sy = 0.0f;
			else if (sy > static_cast<float>(h - 1)) sy = static_cast<float>(h - 1);
			c.nearX = std::min(std::max(static_cast<int>(std::floor(sx + 0.5f)), 0), w - 1);
			c.nearY = std::min(std::max(static_cast<int>(std::floor(sy + 0.5f)), 0), h - 1);
			const int x0 = static_cast<int>(std::floor(sx));
			const int y0 = static_cast<int>(std::floor(sy));
			const float fx = sx - static_cast<float>(x0);
			const float fy = sy - static_cast<float>(y0);
			c.x0 = x0; c.y0 = y0;
			c.fx = fx; c.fy = fy;
			const size_t r0 = static_cast<size_t>(y0) * static_cast<size_t>(w);
			c.r0 = r0;
			if (fx < 1e-4f && fy < 1e-4f)
			{
				c.exactInt = true;
				c.exactIdx = r0 + static_cast<size_t>(x0);
				return c;
			}
			const int x1 = (x0 + 1 < w) ? (x0 + 1) : (w - 1);
			const int y1 = (y0 + 1 < h) ? (y0 + 1) : (h - 1);
			const size_t r1 = static_cast<size_t>(y1) * static_cast<size_t>(w);
			c.x1 = x1; c.y1 = y1; c.r1 = r1;
			if (fx > 0.9999f && fy < 1e-4f)
			{
				c.exactInt = true;
				c.exactIdx = r0 + static_cast<size_t>(x1);
				return c;
			}
			if (fx < 1e-4f && fy > 0.9999f)
			{
				c.exactInt = true;
				c.exactIdx = r1 + static_cast<size_t>(x0);
				return c;
			}
			if (fx > 0.9999f && fy > 0.9999f)
			{
				c.exactInt = true;
				c.exactIdx = r1 + static_cast<size_t>(x1);
				return c;
			}
			c.wx = 0.5f * std::fmin(fx, 1.0f - fx);
			c.wy = 0.5f * std::fmin(fy, 1.0f - fy);
			return c;
		}

		inline float SamplePlaneToF32(const float* img, size_t idx)
		{
			return img[idx];
		}

		inline float SamplePlaneToF32(const uint16_t* img, size_t idx)
		{
			constexpr float kInvU16 = 1.0f / 65535.0f;
			return static_cast<float>(img[idx]) * kInvU16;
		}

		template <typename SampleT>
		inline float EvalBilinF32(const SampleT* img, const BilinCoordF32& c, bool fade, float gain, float offset)
		{
			float v = 0.0f;
			if (c.exactInt)
			{
				v = SamplePlaneToF32(img, c.exactIdx);
			}
			else
			{
				const float a = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x0));
				const float b = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x1));
				const float p = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x0));
				const float d = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x1));
				v = (a * (1.0f - c.fx) + b * c.fx) * (1.0f - c.fy) + (p * (1.0f - c.fx) + d * c.fx) * c.fy;
			}
			if (fade && std::fabs(gain) > 1e-6f)
				v = (v - offset) / gain;
			return v;
		}

		template <typename SampleT>
		inline float BilinearCurvCoordF32(const SampleT* img, int w, int h, const BilinCoordF32& c, bool fade, float gain)
		{
			if (c.exactInt || (!(c.wx > 1e-9f) && !(c.wy > 1e-9f)))
				return 0.0f;
			const float a = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x0));
			const float b = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x1));
			const float p = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x0));
			const float d = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x1));
			float maxD2x = 0.0f, maxD2y = 0.0f;
			if (c.wx > 1e-9f)
			{
				const int xm = (c.x0 > 0) ? (c.x0 - 1) : 0;
				const int xp = (c.x1 + 1 < w) ? (c.x1 + 1) : (w - 1);
				const float am = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(xm));
				const float bp = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(xp));
				const float cm = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(xm));
				const float dp = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(xp));
				maxD2x = std::fmax(
					std::fmax(std::fabs(am - 2.0f * a + b), std::fabs(a - 2.0f * b + bp)),
					std::fmax(std::fabs(cm - 2.0f * p + d), std::fabs(p - 2.0f * d + dp)));
			}
			if (c.wy > 1e-9f)
			{
				const int ym = (c.y0 > 0) ? (c.y0 - 1) : 0;
				const int yp = (c.y1 + 1 < h) ? (c.y1 + 1) : (h - 1);
				const size_t rm = static_cast<size_t>(ym) * static_cast<size_t>(w);
				const size_t rp = static_cast<size_t>(yp) * static_cast<size_t>(w);
				const float am = SamplePlaneToF32(img, rm + static_cast<size_t>(c.x0));
				const float bm = SamplePlaneToF32(img, rm + static_cast<size_t>(c.x1));
				const float cp = SamplePlaneToF32(img, rp + static_cast<size_t>(c.x0));
				const float dp = SamplePlaneToF32(img, rp + static_cast<size_t>(c.x1));
				maxD2y = std::fmax(
					std::fmax(std::fabs(am - 2.0f * a + p), std::fabs(a - 2.0f * p + cp)),
					std::fmax(std::fabs(bm - 2.0f * b + d), std::fabs(b - 2.0f * d + dp)));
			}
			float bnd = c.wx * maxD2x + c.wy * maxD2y;
			if (fade && std::fabs(gain) > 1e-6f)
				bnd /= std::fabs(gain);
			return bnd;
		}

		template <typename SampleT>
		inline float ContGradIntF32(const SampleT* img, int w, int h, int x, int y)
		{
			const int xm = (x > 0) ? (x - 1) : 0;
			const int xp = (x + 1 < w) ? (x + 1) : (w - 1);
			const int ym = (y > 0) ? (y - 1) : 0;
			const int yp = (y + 1 < h) ? (y + 1) : (h - 1);
			const size_t r0 = static_cast<size_t>(y) * static_cast<size_t>(w);
			const float gx = 0.5f * (SamplePlaneToF32(img, r0 + static_cast<size_t>(xp)) - SamplePlaneToF32(img, r0 + static_cast<size_t>(xm)));
			const float gy = 0.5f * (SamplePlaneToF32(img, static_cast<size_t>(yp) * static_cast<size_t>(w) + static_cast<size_t>(x)) -
				SamplePlaneToF32(img, static_cast<size_t>(ym) * static_cast<size_t>(w) + static_cast<size_t>(x)));
			return std::sqrt(gx * gx + gy * gy);
		}

		template <typename SampleT>
		inline float ContGradAtF32(const SampleT* img, int w, int h, const BilinCoordF32& c, bool fade, float fadeGain)
		{
			float g = 0.0f;
			if (c.exactInt)
			{
				g = ContGradIntF32(img, w, h, c.nearX, c.nearY);
			}
			else
			{
				const int xm = (c.x0 > 0) ? (c.x0 - 1) : 0;
				const int xp = (c.x1 + 1 < w) ? (c.x1 + 1) : (w - 1);
				const int ym = (c.y0 > 0) ? (c.y0 - 1) : 0;
				const int yp = (c.y1 + 1 < h) ? (c.y1 + 1) : (h - 1);
				const size_t rm = static_cast<size_t>(ym) * static_cast<size_t>(w);
				const size_t rp = static_cast<size_t>(yp) * static_cast<size_t>(w);

				const float a = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x0));
				const float b = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(c.x1));
				const float p = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x0));
				const float d = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(c.x1));

				const float am = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(xm));
				const float bp = SamplePlaneToF32(img, c.r0 + static_cast<size_t>(xp));
				const float cm = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(xm));
				const float dp = SamplePlaneToF32(img, c.r1 + static_cast<size_t>(xp));

				const float at = SamplePlaneToF32(img, rm + static_cast<size_t>(c.x0));
				const float bt = SamplePlaneToF32(img, rm + static_cast<size_t>(c.x1));
				const float cb = SamplePlaneToF32(img, rp + static_cast<size_t>(c.x0));
				const float db = SamplePlaneToF32(img, rp + static_cast<size_t>(c.x1));

				const float rx = 2.0f * std::fmin(c.fx, 1.0f - c.fx);
				const float ry = 2.0f * std::fmin(c.fy, 1.0f - c.fy);
				const float gx0 = std::fmax((1.0f - c.fx) * std::fabs(0.5f * (b - am)) + c.fx * std::fabs(0.5f * (bp - a)), rx * std::fabs(b - a));
				const float gx1 = std::fmax((1.0f - c.fx) * std::fabs(0.5f * (d - cm)) + c.fx * std::fabs(0.5f * (dp - p)), rx * std::fabs(d - p));
				const float gx = (1.0f - c.fy) * gx0 + c.fy * gx1;

				const float gy0 = std::fmax((1.0f - c.fy) * std::fabs(0.5f * (p - at)) + c.fy * std::fabs(0.5f * (cb - a)), ry * std::fabs(p - a));
				const float gy1 = std::fmax((1.0f - c.fy) * std::fabs(0.5f * (d - bt)) + c.fy * std::fabs(0.5f * (db - b)), ry * std::fabs(d - b));
				const float gy = (1.0f - c.fx) * gy0 + c.fx * gy1;
				g = std::sqrt(gx * gx + gy * gy);
			}
			if (fade && std::fabs(fadeGain) > 1e-6f)
				g /= std::fabs(fadeGain);
			return g;
		}

		inline float SamePolarityF32(float dm, float dp)
		{
			if (dm * dp <= 0.0f)
				return 0.0f;
			const float m = std::fmin(std::fabs(dm), std::fabs(dp));
			return (dm > 0.0f) ? m : -m;
		}

		void BuildGpuGuardGridIntoScratch(
			const ResidualInput& in,
			double maxMinorAxisFrac,
			std::vector<uint32_t>& outGuardGrid,
			std::vector<uint8_t>& visited,
			std::vector<uint8_t>& largeObj,
			std::vector<int>& queue,
			std::vector<int>& comp,
			bool enableP8NvofSplit = true)
		{
			const int gw = in.guardGridW;
			const int gh = in.guardGridH;
			const size_t gcount = (gw > 0 && gh > 0) ? static_cast<size_t>(gw) * static_cast<size_t>(gh) : 0;
			outGuardGrid.assign(gcount, 0u);
			if (gcount == 0 || !(in.guardBlockSrcPx > 0.0))
				return;

			CameraModel::Rect pic = in.picture;
			if (pic.Empty() && in.width > 0 && in.height > 0 && in.sourceScale > 0.0f)
			{
				pic.left = 0;
				pic.top = 0;
				pic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * static_cast<double>(in.sourceScale)));
				pic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * static_cast<double>(in.sourceScale)));
			}
			const double picH = pic.Empty() ? 1080.0 : static_cast<double>(pic.Height());
			const double maxMinorDiam = maxMinorAxisFrac * picH;
			const double maxLargeObjArea = (0.25 * kPi) * maxMinorDiam * maxMinorDiam;

			for (size_t i = 0; i < gcount; ++i)
			{
				uint32_t bits = 0u;
				if (in.blockExcluded && in.blockExcluded[i] != 0)
					bits |= GpuGuardBits::kExcluded;
				if (in.blockLabels)
				{
					if (in.blockLabels[i] == static_cast<uint8_t>(CameraModel::Label::Overlay))
						bits |= (GpuGuardBits::kExcluded | GpuGuardBits::kOverlay);
					if (in.blockLabels[i] != static_cast<uint8_t>(CameraModel::Label::Camera))
						bits |= GpuGuardBits::kNonCamera;
				}
				if (in.waterProb && static_cast<double>(in.waterProb[i]) >= kWaterProbThreshold)
					bits |= (GpuGuardBits::kExcluded | GpuGuardBits::kWater);
				outGuardGrid[i] = bits;
			}

			if (!in.blockLabels)
				return;

			const bool hasP7Flow = enableP8NvofSplit && (in.p7BlockResX != nullptr && in.p7BlockResY != nullptr &&
				in.p7GridW > 0 && in.p7GridH > 0 && in.p7BlockSrcPx > 0.0);

			visited.assign(gcount, 0u);
			largeObj.assign(gcount, 0u);
			const double blockArea = in.guardBlockSrcPx * in.guardBlockSrcPx;
			const int dx4[4] = { -1, 1, 0, 0 };
			const int dy4[4] = { 0, 0, -1, 1 };

			for (int by = 0; by < gh; ++by)
			{
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t start = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					if (visited[start] != 0 || in.blockLabels[start] != static_cast<uint8_t>(CameraModel::Label::Object))
						continue;
					queue.clear();
					comp.clear();
					visited[start] = 1;
					queue.push_back(static_cast<int>(start));
					bool hadNvofSplitEdge = false;
					size_t head = 0;
					while (head < queue.size())
					{
						const int cur = queue[head++];
						comp.push_back(cur);
						const int cx = cur % gw;
						const int cy = cur / gw;
						for (int k = 0; k < 4; ++k)
						{
							const int nx = cx + dx4[k];
							const int ny = cy + dy4[k];
							if (nx < 0 || nx >= gw || ny < 0 || ny >= gh)
								continue;
							const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx);
							if (in.blockLabels[nidx] != static_cast<uint8_t>(CameraModel::Label::Object))
								continue;
							if (hasP7Flow && P8NvofEdgeDiscontinuous(in, cx, cy, nx, ny))
							{
								hadNvofSplitEdge = true;
								continue;
							}
							if (visited[nidx] != 0)
								continue;
							visited[nidx] = 1;
							queue.push_back(static_cast<int>(nidx));
						}
					}
					if (static_cast<double>(comp.size()) * blockArea > maxLargeObjArea)
					{
						for (int idx : comp)
							largeObj[static_cast<size_t>(idx)] = 1;

						int interiorCount = 0;
						if (enableP8NvofSplit)
						{
							for (int idx : comp)
							{
								const int cx = idx % gw;
								const int cy = idx / gw;
								bool allIn = (cx > 0 && cx + 1 < gw && cy > 0 && cy + 1 < gh);
								if (allIn)
								{
									for (int k = 0; k < 4; ++k)
									{
										const size_t nidx = static_cast<size_t>(cy + dy4[k]) * static_cast<size_t>(gw) + static_cast<size_t>(cx + dx4[k]);
										if (largeObj[nidx] == 0)
										{
											allIn = false;
											break;
										}
									}
								}
								if (allIn)
									++interiorCount;
							}
						}

						for (int idx : comp)
						{
							const size_t uidx = static_cast<size_t>(idx);
							bool isBorder = false;
							if (enableP8NvofSplit && interiorCount > 0)
							{
								const int cx = idx % gw;
								const int cy = idx / gw;
								for (int k = 0; k < 4; ++k)
								{
									const int nx = cx + dx4[k];
									const int ny = cy + dy4[k];
									if (nx < 0 || nx >= gw || ny < 0 || ny >= gh ||
										largeObj[static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx)] == 0)
									{
										isBorder = true;
										break;
									}
								}
							}
							if (isBorder && (outGuardGrid[uidx] & GpuGuardBits::kExcluded) == 0u)
								outGuardGrid[uidx] |= GpuGuardBits::kLargeObjBorder | GpuGuardBits::kNearLargeObj;
							else
								outGuardGrid[uidx] |= GpuGuardBits::kExcluded | GpuGuardBits::kLargeObjInterior;
						}
					}
					else if (hadNvofSplitEdge)
					{
						for (int idx : comp)
							outGuardGrid[static_cast<size_t>(idx)] |= GpuGuardBits::kP8Split;
					}
				}
			}

			for (int by = 0; by < gh; ++by)
			{
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t bidx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					const bool isLarge = (largeObj[bidx] != 0);
					const bool isAnyObj = (in.blockLabels != nullptr &&
						in.blockLabels[bidx] == static_cast<uint8_t>(CameraModel::Label::Object));
					if (!isLarge && !isAnyObj)
						continue;
					const uint32_t dilateBits = (isLarge ? GpuGuardBits::kNearLargeObj : 0u) |
						(isAnyObj ? GpuGuardBits::kNearObjContact : 0u);
					for (int oy = -1; oy <= 1; ++oy)
					{
						const int ny = by + oy;
						if (ny < 0 || ny >= gh) continue;
						for (int ox = -1; ox <= 1; ++ox)
						{
							const int nx = bx + ox;
							if (nx < 0 || nx >= gw) continue;
							outGuardGrid[static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx)] |= dilateBits;
						}
					}
				}
			}
		}

		// Returns pointer to up-to-date guard grid: O(1) when caller supplies prebuiltGuardGrid,
		// O(memcmp) (~1 us @ 4K) when unchanged from previous frame, or zero-alloc workspace BFS on change!
		const uint32_t* AcquireCachedGuardGrid(
			const ResidualInput& in,
			double picH,
			double maxMinorAxisFrac,
			bool enableP8NvofSplit,
			ResidualWorkspace& ws)
		{
			if (in.prebuiltGuardGrid != nullptr)
				return in.prebuiltGuardGrid;
			const int gw = in.guardGridW;
			const int gh = in.guardGridH;
			const size_t gcount = (gw > 0 && gh > 0) ? static_cast<size_t>(gw) * static_cast<size_t>(gh) : 0;
			if (gcount == 0 || !(in.guardBlockSrcPx > 0.0))
				return nullptr;

			const bool hasL = (in.blockLabels != nullptr);
			const bool hasE = (in.blockExcluded != nullptr);
			const bool hasW = (in.waterProb != nullptr);
			const bool hasP7 = enableP8NvofSplit && (in.p7BlockResX != nullptr && in.p7BlockResY != nullptr &&
				in.p7GridW > 0 && in.p7GridH > 0);
			const size_t p7Count = hasP7 ? (static_cast<size_t>(in.p7GridW) * static_cast<size_t>(in.p7GridH)) : 0u;

			bool cacheHit = ws.cachedGuardValid &&
				ws.cachedGuardGrid.size() == gcount &&
				ws.cachedGuardW == gw &&
				ws.cachedGuardH == gh &&
				ws.cachedGuardBlockSrcPx == in.guardBlockSrcPx &&
				ws.cachedGuardPicH == picH &&
				ws.cachedGuardMaxMinorFrac == maxMinorAxisFrac &&
				ws.cachedGuardHasLabels == hasL &&
				ws.cachedGuardHasExcluded == hasE &&
				ws.cachedGuardHasWater == hasW &&
				ws.cachedGuardHasP7Flow == hasP7 &&
				ws.cachedGuardP8Split == enableP8NvofSplit;
			if (cacheHit && hasL)
				cacheHit = (ws.cachedGuardLabels.size() == gcount && std::memcmp(ws.cachedGuardLabels.data(), in.blockLabels, gcount) == 0);
			if (cacheHit && hasE)
				cacheHit = (ws.cachedGuardExcluded.size() == gcount && std::memcmp(ws.cachedGuardExcluded.data(), in.blockExcluded, gcount) == 0);
			if (cacheHit && hasW)
				cacheHit = (ws.cachedGuardWater.size() == gcount && std::memcmp(ws.cachedGuardWater.data(), in.waterProb, gcount * sizeof(float)) == 0);
			if (cacheHit && hasP7)
			{
				cacheHit = (ws.cachedGuardP7W == in.p7GridW &&
					ws.cachedGuardP7H == in.p7GridH &&
					ws.cachedGuardP7BlockSrcPx == in.p7BlockSrcPx &&
					ws.cachedGuardP7AbsThresholdPx == in.p7AbsThresholdPx &&
					ws.cachedGuardCamSigmaPx == in.camSigmaPx &&
					ws.cachedGuardP7ResX.size() == p7Count &&
					ws.cachedGuardP7ResY.size() == p7Count &&
					std::memcmp(ws.cachedGuardP7ResX.data(), in.p7BlockResX, p7Count * sizeof(float)) == 0 &&
					std::memcmp(ws.cachedGuardP7ResY.data(), in.p7BlockResY, p7Count * sizeof(float)) == 0);
			}

			if (!cacheHit)
			{
				BuildGpuGuardGridIntoScratch(in, maxMinorAxisFrac, ws.cachedGuardGrid,
					ws.guardVisited, ws.guardLargeObj, ws.guardBfsQueue, ws.guardCompIndices, enableP8NvofSplit);
				ws.cachedGuardW = gw;
				ws.cachedGuardH = gh;
				ws.cachedGuardBlockSrcPx = in.guardBlockSrcPx;
				ws.cachedGuardPicH = picH;
				ws.cachedGuardMaxMinorFrac = maxMinorAxisFrac;
				ws.cachedGuardP7W = hasP7 ? in.p7GridW : 0;
				ws.cachedGuardP7H = hasP7 ? in.p7GridH : 0;
				ws.cachedGuardP7BlockSrcPx = hasP7 ? in.p7BlockSrcPx : 0.0;
				ws.cachedGuardP7AbsThresholdPx = hasP7 ? in.p7AbsThresholdPx : 0.0f;
				ws.cachedGuardCamSigmaPx = hasP7 ? in.camSigmaPx : 0.0;
				ws.cachedGuardHasLabels = hasL;
				ws.cachedGuardHasExcluded = hasE;
				ws.cachedGuardHasWater = hasW;
				ws.cachedGuardHasP7Flow = hasP7;
				ws.cachedGuardP8Split = enableP8NvofSplit;
				if (hasL)
				{
					ws.cachedGuardLabels.resize(gcount);
					std::memcpy(ws.cachedGuardLabels.data(), in.blockLabels, gcount);
				}
				if (hasE)
				{
					ws.cachedGuardExcluded.resize(gcount);
					std::memcpy(ws.cachedGuardExcluded.data(), in.blockExcluded, gcount);
				}
				if (hasW)
				{
					ws.cachedGuardWater.resize(gcount);
					std::memcpy(ws.cachedGuardWater.data(), in.waterProb, gcount * sizeof(float));
				}
				if (hasP7)
				{
					ws.cachedGuardP7ResX.resize(p7Count);
					ws.cachedGuardP7ResY.resize(p7Count);
					std::memcpy(ws.cachedGuardP7ResX.data(), in.p7BlockResX, p7Count * sizeof(float));
					std::memcpy(ws.cachedGuardP7ResY.data(), in.p7BlockResY, p7Count * sizeof(float));
				}
				ws.cachedGuardValid = true;
			}
			return ws.cachedGuardGrid.data();
		}

		bool CompareBlobBySnr(const BlobCandidate& a, const BlobCandidate& b)
		{
			if (a.intSnr != b.intSnr)
				return a.intSnr > b.intSnr;
			if (a.cy != b.cy)
				return a.cy < b.cy;
			return a.cx < b.cx;
		}
	}

	std::string FastObjectGpuHlslSource()
	{
		std::string s(kFastObjectGpuHlslPart1);
		s += kFastObjectGpuHlslPart1b;
		s += kFastObjectGpuHlslPart2;
		s += kFastObjectGpuHlslPart3;
		s += kFastObjectGpuHlslPart3b;
		s += kFastObjectGpuHlslPart3c;
		s += kFastObjectGpuHlslPart4;
		s += kFastObjectGpuHlslPart4b;
		s += kFastObjectGpuHlslPart4c;
		s += kFastObjectGpuHlslPart5a;
		s += kFastObjectGpuHlslPart5b;
		s += kFastObjectGpuHlslPart5b2;
		s += kFastObjectGpuHlslPart5c1;
		s += kFastObjectGpuHlslPart5c2;
		s += kFastObjectGpuHlslPart5d;
		return s;
	}

	void BuildGpuGuardGrid(
		const ResidualInput& in,
		double maxMinorAxisFrac,
		std::vector<uint32_t>& outGuardGrid,
		bool enableP8NvofSplit)
	{
		std::vector<uint8_t> visited;
		std::vector<uint8_t> largeObj;
		std::vector<int> queue;
		std::vector<int> comp;
		queue.reserve(64);
		comp.reserve(64);
		BuildGpuGuardGridIntoScratch(in, maxMinorAxisFrac, outGuardGrid, visited, largeObj, queue, comp, enableP8NvofSplit);
	}

	bool ExtractBlobsFromGpuCells(
		const Config& cfg,
		const ResidualInput& in,
		const GpuReadbackResult& gpuRes,
		ResidualWorkspace& ws,
		ResidualOutput& out)
	{
		out.Clear();
		out.activeCells = gpuRes.totalActiveCells;
		out.chromaUsed = gpuRes.chromaUsed;
		out.causalMode = gpuRes.causalMode;
		out.noiseSigmaEst = gpuRes.noiseSigmaEst;
		out.madNonZeroSamples = gpuRes.madNonZeroSamples;
		out.madFellBackToQuant = gpuRes.madFellBackToQuant;
		out.usedNoiseStandIn = gpuRes.usedNoiseStandIn || gpuRes.madNonZeroSamples > 0u || gpuRes.madFellBackToQuant || gpuRes.madReusedFromPrev;
		out.abstainReason = gpuRes.abstainReason;

		CameraModel::Rect effPic = in.picture;
		if (effPic.Empty() && in.width > 0 && in.height > 0 && in.sourceScale > 0.0f)
		{
			effPic.left = 0;
			effPic.top = 0;
			effPic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * static_cast<double>(in.sourceScale)));
			effPic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * static_cast<double>(in.sourceScale)));
		}
		const uint32_t effectiveCap = (in.width > 0 && in.height > 0 && in.sourceScale > 0.0f)
			? EffectiveMaxActiveCells(cfg, ActivePictureCellCount(effPic, static_cast<double>(in.sourceScale)))
			: gpuRes.effectiveMaxActiveCells;
		out.effectiveMaxActiveCells = effectiveCap;

		if (gpuRes.clutterOverflow || gpuRes.totalActiveCells > effectiveCap)
		{
			out.clutterOverflow = true;
			out.abstainReason |= AbstainReason::ClutterOverflow;
			return false;
		}
		if ((gpuRes.abstainReason & (AbstainReason::SceneDiscontinuity | AbstainReason::NoUsableCamera)) != 0u)
			return false;
		if (gpuRes.cellCount == 0 || gpuRes.totalActiveCells == 0)
			return true;

		const bool hasFloatLuma = (in.lumaPrev != nullptr && in.lumaCur != nullptr && in.lumaNext != nullptr);
		const bool hasU16Luma = (!hasFloatLuma && in.lumaPrevU16 != nullptr && in.lumaCurU16 != nullptr && in.lumaNextU16 != nullptr);
		if (in.width <= 0 || in.height <= 0 || !(in.sourceScale > 0.0f))
		{
			out.abstainReason |= AbstainReason::NoUsableCamera;
			return false;
		}
		if (!hasFloatLuma && !hasU16Luma)
		{
			// Zero-copy GPU-only SRV mode: cluster compacted active 4x4 GPU cells in O(cellCount) with zero CPU frame planes.
			const double scale = static_cast<double>(in.sourceScale);
			const double cellScale = gpuRes.dormantCoarse ? 2.0 : 1.0;
			const double effSampleSrcPx = scale * cellScale;
			const double cellSrcPx = static_cast<double>(kCellSizeHalfPx) * effSampleSrcPx;
			const double areaToHalfScale = (0.5 * effSampleSrcPx) * (0.5 * effSampleSrcPx);
			const double maxMinorDiamSrcPx = cfg.maxMinorAxisFrac * static_cast<double>(effPic.Height());
			const uint32_t* guardGridPtr = (in.guardGridW > 0 && in.guardGridH > 0 && in.guardBlockSrcPx > 0.0)
				? AcquireCachedGuardGrid(in, static_cast<double>(effPic.Height()), cfg.maxMinorAxisFrac, cfg.enableP8NvofSplit, ws)
				: nullptr;
			const bool hasGuardGrid = (guardGridPtr != nullptr);
			const double invGuardBlock = hasGuardGrid ? (1.0 / in.guardBlockSrcPx) : 0.0;
			const uint32_t nCells = (std::min)(gpuRes.cellCount, static_cast<uint32_t>(std::size(gpuRes.cells)));	// VPV-FALLBACK none: fixed array bound of GpuReadbackResult::cells
			std::vector<uint8_t> cellVis(nCells, 0u);
			ws.candidateScratch.clear();
			for (uint32_t i = 0; i < nCells; ++i)
			{
				if (cellVis[i] != 0u)
					continue;
				std::vector<uint32_t> q;
				q.push_back(i);
				cellVis[i] = 1u;
				double sumW = 0.0, sumWX = 0.0, sumWY = 0.0, peakSnr = 0.0, sumZ = 0.0;
				uint32_t rawGrowSamples = 0u;
				bool anyStreakTrig = false;
				bool nearLarge = false;
				bool nearAnyObj = false;
				bool touchedLargeBorder = false;
				bool touchedP8Split = false;
				uint32_t minCx = gpuRes.cells[i].CellX(), maxCx = minCx;
				uint32_t minCy = gpuRes.cells[i].CellY(), maxCy = minCy;
				size_t head = 0;
				while (head < q.size())
				{
					const GpuActiveCell& c = gpuRes.cells[q[head++]];
					const uint32_t cx = c.CellX(), cy = c.CellY();
					if ((c.Flags() & 2u) != 0u) anyStreakTrig = true;
					if ((c.Flags() & 8u) != 0u) ++out.subQuadTriggeredCells;
					if ((c.Flags() & 32u) != 0u) ++out.dirStreakTriggeredCells;
					rawGrowSamples += (std::max)(1u, (std::min)(c.GrowCount(), 16u));
					minCx = (std::min)(minCx, cx); maxCx = (std::max)(maxCx, cx);
					minCy = (std::min)(minCy, cy); maxCy = (std::max)(maxCy, cy);
					const double wgt = (std::max)(static_cast<double>(c.maxAbsZ), 1e-3);
					const double px = (static_cast<double>(cx) + 0.5) * cellSrcPx;
					const double py = (static_cast<double>(cy) + 0.5) * cellSrcPx;
					sumW += wgt;
					sumWX += wgt * px;
					sumWY += wgt * py;
					peakSnr = (std::max)(peakSnr, static_cast<double>(c.maxAbsZ));
					sumZ += static_cast<double>(c.zCell);
					if (hasGuardGrid)
					{
						const int gbx = (std::min)((std::max)(static_cast<int>(std::floor(px * invGuardBlock)), 0), in.guardGridW - 1);
						const int gby = (std::min)((std::max)(static_cast<int>(std::floor(py * invGuardBlock)), 0), in.guardGridH - 1);
						const uint32_t gbits = guardGridPtr[static_cast<size_t>(gby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gbx)];
						if ((gbits & GpuGuardBits::kNearLargeObj) != 0u) nearLarge = true;
						if ((gbits & GpuGuardBits::kNearObjContact) != 0u) nearAnyObj = true;
						if ((gbits & GpuGuardBits::kLargeObjBorder) != 0u) touchedLargeBorder = true;
						if ((gbits & GpuGuardBits::kP8Split) != 0u) touchedP8Split = true;
					}
					for (uint32_t j = 0; j < nCells; ++j)
					{
						if (cellVis[j] != 0u) continue;
						const int dx = std::abs(static_cast<int>(gpuRes.cells[j].CellX()) - static_cast<int>(cx));
						const int dy = std::abs(static_cast<int>(gpuRes.cells[j].CellY()) - static_cast<int>(cy));
						if (dx <= 1 && dy <= 1)
						{
							cellVis[j] = 1u;
							q.push_back(j);
						}
					}
				}
				const double lumaIntSnr = std::fabs(sumZ) / std::sqrt(static_cast<double>(q.size()));
				const double effIntSnr = anyStreakTrig
					? (std::max)(lumaIntSnr, (std::max)(peakSnr, cfg.seedSigma))
					: (std::max)(peakSnr, lumaIntSnr);
				if (!(sumW > 0.0) || (peakSnr < cfg.seedSigma && effIntSnr < cfg.seedSigma && !anyStreakTrig))
					continue;
				const double centX = sumWX / sumW;
				const double centY = sumWY / sumW;
				const double meanSamples = (std::min)((std::max)(static_cast<double>(rawGrowSamples) / static_cast<double>(q.size()), 1.0), 16.0);
				const double baseVar = meanSamples * (effSampleSrcPx * effSampleSrcPx) / 12.0;
				double mxx = baseVar, myy = baseVar, mxy = 0.0;
				for (uint32_t idxC : q)
				{
					const GpuActiveCell& c = gpuRes.cells[idxC];
					const double wgt = (std::max)(static_cast<double>(c.maxAbsZ), 1e-3);
					const double dx = (static_cast<double>(c.CellX()) + 0.5) * cellSrcPx - centX;
					const double dy = (static_cast<double>(c.CellY()) + 0.5) * cellSrcPx - centY;
					mxx += (wgt * dx * dx) / sumW;
					myy += (wgt * dy * dy) / sumW;
					mxy += (wgt * dx * dy) / sumW;
				}
				const double tr = mxx + myy;
				const double diff = mxx - myy;
				const double disc = std::sqrt(diff * diff + 4.0 * mxy * mxy);
				const double lambda1 = 0.5 * (tr + disc);
				const double lambda2 = std::fmax(0.0, 0.5 * (tr - disc));
				const double rEst = 2.0 * std::sqrt(lambda2);
				const double lEst = std::sqrt(12.0 * std::fmax(0.0, lambda1 - lambda2));
				const double areaSrcPx2 = static_cast<double>(rawGrowSamples) * effSampleSrcPx * effSampleSrcPx;
				const double circularity = ComputeBlobCircularity(areaSrcPx2, lambda1, lambda2, rEst, lEst);
				CameraModel::Rect bbox;
				bbox.left = static_cast<int>(std::floor(static_cast<double>(minCx) * cellSrcPx));
				bbox.top = static_cast<int>(std::floor(static_cast<double>(minCy) * cellSrcPx));
				bbox.right = static_cast<int>(std::ceil(static_cast<double>(maxCx + 1u) * cellSrcPx));
				bbox.bottom = static_cast<int>(std::ceil(static_cast<double>(maxCy + 1u) * cellSrcPx));
				float nvofDx = 0.0f, nvofDy = 0.0f, nvofResSpd = 0.0f;
				const bool hasNvof = SampleSharedP7FlowAt(in, centX, centY, bbox, nvofDx, nvofDy, nvofResSpd);
				bool largeNearGated = false;
				const double minorDiamGateSrcPx = maxMinorDiamSrcPx + 0.5 * effSampleSrcPx;
				if (2.0 * rEst > minorDiamGateSrcPx)
				{
					const double largeMaxDiam = 2.0 * maxMinorDiamSrcPx;
					const double nvofFloor = LargeBallNvofSpeedFloorPx(in);
					if (!cfg.enableLargeBallNvofGate ||
						2.0 * rEst > largeMaxDiam ||
						circularity < kLargeBallMinCircularity ||
						!hasNvof ||
						static_cast<double>(nvofResSpd) < nvofFloor)
					{
						continue;
					}
					largeNearGated = true;
				}
				BlobCandidate blob{};
				blob.cx = static_cast<float>(centX);
				blob.cy = static_cast<float>(centY);
				blob.areaHalfPx = static_cast<float>(static_cast<double>(rawGrowSamples) * areaToHalfScale);
				blob.radiusPx = static_cast<float>((std::max)(rEst, 1.0));
				blob.streakLenPx = static_cast<float>(lEst);
				blob.streakAngleRad = static_cast<float>(0.5 * std::atan2(2.0 * mxy, diff));
				blob.peakSnr = static_cast<float>(peakSnr);
				blob.intSnr = static_cast<float>(effIntSnr);
				blob.lumaIntSnr = static_cast<float>(lumaIntSnr);
				blob.polarity = (lumaIntSnr >= cfg.growSigma) ? ((sumZ >= 0.0) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1)) : static_cast<int8_t>(0);
				blob.hasChroma = gpuRes.chromaUsed;
				blob.nearLargeObject = nearLarge;
				blob.nearObjectContact = nearLarge || nearAnyObj;
				blob.samplePitchPx = static_cast<float>(effSampleSrcPx);
				blob.circularity = static_cast<float>(circularity);
				blob.nvofDispX = nvofDx;
				blob.nvofDispY = nvofDy;
				blob.nvofResSpeedPx = nvofResSpd;
				blob.hasNvofVector = hasNvof;
				blob.largeNearBallGated = largeNearGated;
				blob.recoveredFromP8Split = touchedP8Split || touchedLargeBorder;
				if (blob.recoveredFromP8Split)
					++out.p8SplitRecoveries;
				if (largeNearGated)
					++out.largeBallNvofAccepted;
				if (hasGuardGrid)
				{
					const int cgbx = (std::min)((std::max)(static_cast<int>(std::floor(centX * invGuardBlock)), 0), in.guardGridW - 1);
					const int cgby = (std::min)((std::max)(static_cast<int>(std::floor(centY * invGuardBlock)), 0), in.guardGridH - 1);
					const uint32_t cgbits = guardGridPtr[static_cast<size_t>(cgby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(cgbx)];
					blob.overlapsOverlay = (cgbits & GpuGuardBits::kOverlay) != 0u;
					blob.overlapsWater = (cgbits & GpuGuardBits::kWater) != 0u;
				}
				blob.maskBox = bbox;
				ws.candidateScratch.push_back(blob);
			}
			std::sort(ws.candidateScratch.begin(), ws.candidateScratch.end(), CompareBlobBySnr);
			const uint32_t keep = static_cast<uint32_t>((std::min<size_t>)(ws.candidateScratch.size(), kMaxBlobs));
			out.blobCount = keep;
			out.droppedBlobs = static_cast<uint32_t>(ws.candidateScratch.size()) - keep;
			for (uint32_t i = 0; i < keep; ++i)
				out.blobs[i] = ws.candidateScratch[i];
			return true;
		}

		bool invPrevOk = false;
		const CameraModel::Params mapToPrev = InvertHomography(in.camPrevToCur, &invPrevOk);
		if (!invPrevOk)
		{
			out.abstainReason |= AbstainReason::NoUsableCamera;
			return false;
		}
		CameraModel::Params mapToNext = in.camCurToNext;
		if (in.causalTwoBack)
		{
			bool compOk = false;
			const CameraModel::Params hPrev2ToCur = ComposeHomography(in.camPrevToCur, in.camCurToNext, &compOk);
			bool inv2Ok = false;
			if (compOk)
				mapToNext = InvertHomography(hPrev2ToCur, &inv2Ok);
			if (!compOk || !inv2Ok)
			{
				out.abstainReason |= AbstainReason::NoUsableCamera;
				return false;
			}
		}

		const int w = in.width;
		const int h = in.height;
		const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
		const double scale = static_cast<double>(in.sourceScale);
		CameraModel::Rect pic = in.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(w) * scale));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(h) * scale));
		}
		const double picCx = pic.CentreX();
		const double picCy = pic.CentreY();
		const double maxMinorDiamSrcPx = cfg.maxMinorAxisFrac * static_cast<double>(pic.Height());

		const bool hasChroma = cfg.enableChromaResidual && gpuRes.chromaUsed &&
			in.cbPrev != nullptr && in.cbCur != nullptr && in.cbNext != nullptr &&
			in.crPrev != nullptr && in.crCur != nullptr && in.crNext != nullptr;
		const int chromaW = (hasChroma && in.chromaWidth > 0) ? in.chromaWidth : w;
		const int chromaH = (hasChroma && in.chromaHeight > 0) ? in.chromaHeight : h;
		const bool subsampledChroma = hasChroma && (chromaW != w || chromaH != h);
		const double cScaleX = subsampledChroma ? (scale * static_cast<double>(w) / static_cast<double>(chromaW)) : scale;
		const double cScaleY = subsampledChroma ? (scale * static_cast<double>(h) / static_cast<double>(chromaH)) : scale;
		const double invCScaleX = 1.0 / cScaleX;
		const double invCScaleY = 1.0 / cScaleY;
		auto activeBoundsAxisF = [](double picLo, double picHi, double sc, double invSc, int dim, float& loOut, float& hiOut)
		{
			const double hiLim = (std::max)(0.0, static_cast<double>(dim - 1));
			const double lo = (std::max)(0.0, (std::min)(hiLim, std::ceil(picLo * invSc - 1e-4)));
			const double hi = (picHi >= hiLim * sc + 0.5)
				? hiLim
				: (std::max)(lo, (std::min)(hiLim, std::floor(picHi * invSc + 1e-4) - 1.0));
			loOut = static_cast<float>(lo);
			hiOut = static_cast<float>(hi);
		};
		float minValidCXf = 0.0f, maxValidCXf = static_cast<float>(chromaW - 1);
		float minValidCYf = 0.0f, maxValidCYf = static_cast<float>(chromaH - 1);
		activeBoundsAxisF(static_cast<double>(pic.left), static_cast<double>(pic.right), cScaleX, invCScaleX, chromaW, minValidCXf, maxValidCXf);
		activeBoundsAxisF(static_cast<double>(pic.top), static_cast<double>(pic.bottom), cScaleY, invCScaleY, chromaH, minValidCYf, maxValidCYf);

		const double sigmaQ = cfg.QuantizationSigma();
		const double twoSigmaQ2 = 2.0 * sigmaQ * sigmaQ;
		double baseDiffVarLuma = twoSigmaQ2;
		if (in.uniformGrainSigma >= 0.0)
			baseDiffVarLuma = 2.0 * in.uniformGrainSigma * in.uniformGrainSigma + twoSigmaQ2;
		else if (gpuRes.noiseSigmaEst > 0.0f)
			baseDiffVarLuma = std::fmax(static_cast<double>(gpuRes.noiseSigmaEst) * static_cast<double>(gpuRes.noiseSigmaEst), twoSigmaQ2);
		double baseDiffVarCb = baseDiffVarLuma;
		if (in.uniformChromaGrainSigma >= 0.0)
			baseDiffVarCb = 2.0 * in.uniformChromaGrainSigma * in.uniformChromaGrainSigma + twoSigmaQ2;
		else if (gpuRes.noiseSigmaCbEst > 0.0f)
			baseDiffVarCb = std::fmax(static_cast<double>(gpuRes.noiseSigmaCbEst) * static_cast<double>(gpuRes.noiseSigmaCbEst), twoSigmaQ2);
		double baseDiffVarCr = baseDiffVarCb;
		if (in.uniformChromaGrainSigma >= 0.0)
			baseDiffVarCr = 2.0 * in.uniformChromaGrainSigma * in.uniformChromaGrainSigma + twoSigmaQ2;
		else if (gpuRes.noiseSigmaCrEst > 0.0f)
			baseDiffVarCr = std::fmax(static_cast<double>(gpuRes.noiseSigmaCrEst) * static_cast<double>(gpuRes.noiseSigmaCrEst), twoSigmaQ2);

		const double seedSigma = cfg.seedSigma;
		const double growSigma = cfg.growSigma;
		const double streakSampleSigma = seedSigma / static_cast<double>(kCellSizeHalfPx);
		const bool enableDirStreak = cfg.enableDirectionalStreakFilter && !gpuRes.dormantCoarse;
		const double quadSeedSigma = BonferroniSigmaForTrials(seedSigma, kSubQuadCount);
		const double quadSampleSigma = quadSeedSigma / static_cast<double>(kSubQuadSizeHalfPx);
		const double dirLineSeedSigma = enableDirStreak
			? BonferroniSigmaForTrials(seedSigma, kCombinedSubCellFilterTrials) : 0.0;
		const double seedChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(seedSigma) : 0.0;
		const double growChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(growSigma) : 0.0;
		const double streakChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(streakSampleSigma) : 0.0;
		const double quadSeedChi2Dof3 = hasChroma
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(seedSigma) / static_cast<double>(kSubQuadCount))
			: 0.0;
		// Uniform 2x2 sub-quad chi2 scales by N_q = 4 (chi2_quad = 4 * chi2_sample), so per-sample floor is quadSeedChi2Dof3 / 4.
		const double quadSampleChi2Dof3 = hasChroma
			? (quadSeedChi2Dof3 / static_cast<double>(kSubQuadSizeHalfPx * kSubQuadSizeHalfPx))
			: 0.0;
		const float sigmaHInSamplesF = static_cast<float>(std::fmax(0.0, in.camSigmaPx) / scale);
		const float sigmaHInChromaSamplesF = subsampledChroma
			? static_cast<float>(std::fmax(0.0, in.camSigmaPx) / std::sqrt(cScaleX * cScaleY))
			: sigmaHInSamplesF;

		const bool hasGrainGrid = (in.grainVarMap != nullptr && in.grainGridW > 0 && in.grainGridH > 0 && in.grainBlockSrcPx > 0.0);
		const double invGrainBlock = hasGrainGrid ? (1.0 / in.grainBlockSrcPx) : 0.0;
		const uint32_t* guardGridPtr = (in.guardGridW > 0 && in.guardGridH > 0 && in.guardBlockSrcPx > 0.0)
			? AcquireCachedGuardGrid(in, static_cast<double>(pic.Height()), cfg.maxMinorAxisFrac, cfg.enableP8NvofSplit, ws)
			: nullptr;
		const bool hasGuardGrid = (guardGridPtr != nullptr);
		const double invGuardBlock = hasGuardGrid ? (1.0 / in.guardBlockSrcPx) : 0.0;

		const int cellW = (w + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		const int cellH = (h + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		const size_t cellCountTotal = static_cast<size_t>(cellW) * static_cast<size_t>(cellH);

		// Ensure every workspace vector is independently sized (a prior CPU BuildLargeObjectMasks
		// call can shrink ws.visited to gcount << n before an early return) and uphold the strict
		// invariant: when ws.gpuSparseClean == true, the entire span [0, size()) of sampleMask,
		// visited, and cellPopulated is zero across arbitrary resolution transitions.
		if (ws.signedResY.size() < n)
			ws.signedResY.resize(n, 0.0f);
		if (ws.zMapY.size() < n)
			ws.zMapY.resize(n, 0.0f);
		if (ws.sigmaDiffY.size() < n)
			ws.sigmaDiffY.resize(n, 0.0f);
		if (ws.bgLuma.size() < n)
			ws.bgLuma.resize(n, 0.0f);
		if (ws.sampleMask.size() < n)
			ws.sampleMask.resize(n, static_cast<uint8_t>(0));
		if (ws.visited.size() < n)
			ws.visited.resize(n, static_cast<uint8_t>(0));
		if (hasChroma)
		{
			if (ws.signedResCb.size() < n)
				ws.signedResCb.resize(n, 0.0f);
			if (ws.signedResCr.size() < n)
				ws.signedResCr.resize(n, 0.0f);
			if (ws.chi2Map.size() < n)
				ws.chi2Map.resize(n, 0.0f);
		}
		if (ws.cells.size() < cellCountTotal)
			ws.cells.resize(cellCountTotal);
		if (ws.cellPopulated.size() < cellCountTotal)
			ws.cellPopulated.resize(cellCountTotal, static_cast<uint8_t>(0));
		if (!ws.gpuSparseClean)
		{
			std::fill(ws.sampleMask.begin(), ws.sampleMask.end(), static_cast<uint8_t>(0));
			std::fill(ws.visited.begin(), ws.visited.end(), static_cast<uint8_t>(0));
			std::fill(ws.cellPopulated.begin(), ws.cellPopulated.end(), static_cast<uint8_t>(0));
		}
		ws.gpuSparseClean = false;
		ws.populatedCells.clear();

		constexpr uint8_t kValid = 1u << 0;
		constexpr uint8_t kSeed = 1u << 1;
		constexpr uint8_t kGrow = 1u << 2;
		constexpr uint8_t kStreak = 1u << 3;
		constexpr uint8_t kNearLarge = 1u << 4;
		constexpr uint8_t kP8SplitMask = 1u << 5;
		constexpr uint8_t kBorderMask = 1u << 6;
		constexpr uint8_t kQuadEligible = 1u << 7;
		float minValidXf = 0.0f, maxValidXf = static_cast<float>(w - 1);
		float minValidYf = 0.0f, maxValidYf = static_cast<float>(h - 1);
		activeBoundsAxisF(static_cast<double>(pic.left), static_cast<double>(pic.right), scale, 1.0 / scale, w, minValidXf, maxValidXf);
		activeBoundsAxisF(static_cast<double>(pic.top), static_cast<double>(pic.bottom), scale, 1.0 / scale, h, minValidYf, maxValidYf);
		const float fadeGainPrevF = static_cast<float>(in.fadeGainPrev);
		const float fadeOffPrevF = static_cast<float>(in.fadeOffsetPrev);
		const float fadeGainNextF = static_cast<float>(in.fadeGainNext);
		const float fadeOffNextF = static_cast<float>(in.fadeOffsetNext);
		// D3: planar CPU chroma has neutral n = 0, so its fade offset n * (1 - gain) is 0 (luma offsets never apply to chroma).
		const float chromaNeutralF = 0.0f;
		const float chromaOffPrevF = chromaNeutralF * (1.0f - fadeGainPrevF);
		const float chromaOffNextF = chromaNeutralF * (1.0f - fadeGainNextF);
		const float baseDiffVarLumaF = static_cast<float>(baseDiffVarLuma);
		const float baseSigmaLumaF = std::sqrt(std::fmax(baseDiffVarLumaF, 1e-24f));
		const float invBaseSigmaLumaF = 1.0f / baseSigmaLumaF;
		const float baseDiffVarCbF = static_cast<float>(baseDiffVarCb);
		const float invBaseSigmaCbF = 1.0f / std::sqrt(std::fmax(baseDiffVarCbF, 1e-24f));
		const float baseDiffVarCrF = static_cast<float>(baseDiffVarCr);
		const float invBaseSigmaCrF = 1.0f / std::sqrt(std::fmax(baseDiffVarCrF, 1e-24f));
		const float twoSigmaQ2F = static_cast<float>(twoSigmaQ2);
		const float seedSigmaF = static_cast<float>(seedSigma);
		const float growSigmaF = static_cast<float>(growSigma);
		const float streakSampleSigmaF = static_cast<float>(streakSampleSigma);
		const float quadSeedSigmaF = static_cast<float>(quadSeedSigma);
		const float quadSampleSigmaF = static_cast<float>(quadSampleSigma);
		const float seedChi2F = static_cast<float>(seedChi2Dof3);
		const float growChi2F = static_cast<float>(growChi2Dof3);
		const float streakChi2F = static_cast<float>(streakChi2Dof3);
		const double dirLineSeedChi2Dof3 = (enableDirStreak && hasChroma)
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(seedSigma) / static_cast<double>(kCombinedSubCellFilterTrials))
			: 0.0;
		const float quadSeedChi2F = static_cast<float>(quadSeedChi2Dof3);
		const float quadSampleChi2F = static_cast<float>(quadSampleChi2Dof3);
		const float dirLineSeedSigmaF = static_cast<float>(dirLineSeedSigma);
		const float dirLineSeedChi2F = static_cast<float>(dirLineSeedChi2Dof3);
		const float dirSampleSigmaF = static_cast<float>(dirLineSeedSigma / static_cast<double>(kSubQuadSizeHalfPx));
		const float dirSampleChi2F = static_cast<float>(hasChroma ? (dirLineSeedChi2Dof3 / static_cast<double>(kSubQuadSizeHalfPx * kSubQuadSizeHalfPx)) : 0.0);
		const double invScaleD = 1.0 / scale;
		const bool affineMap = (std::fabs(mapToPrev.h[6]) < 1e-12 && std::fabs(mapToPrev.h[7]) < 1e-12 &&
			std::fabs(mapToNext.h[6]) < 1e-12 && std::fabs(mapToNext.h[7]) < 1e-12 &&
			std::fabs(mapToPrev.h[8]) > 1e-12 && std::fabs(mapToNext.h[8]) > 1e-12);
		const double pInv8 = affineMap ? (1.0 / mapToPrev.h[8]) : 1.0;
		const double nInv8 = affineMap ? (1.0 / mapToNext.h[8]) : 1.0;

		struct CellPixStage1
		{
			size_t idx;
			int hx, hy;
			int chx, chy;
			uint8_t sflags;
			uint8_t cBoundsOk;
			uint8_t quadIdx;
			float prevY, nextY, rY, diffVar, borderVarMul;
			float rCb, rCr;
			float uY, uChi2;
			BilinCoordF32 prevCoord, nextCoord;
			BilinCoordF32 cPrevCoord, cNextCoord;
		};

		// Fast 2-stage lossless FP32 lazy 4x4 cell populator (M5-B):
		// Stage 1 evaluates noise-only upper bounds (|u| >= |z| for every pixel, 4x4 cell, and 2x2 sub-quad);
		// Stage 2 skips BilinearCurv + SobelGrad + sqrt on all quiet pixels (~90% of halo work)
		// and skips all 9 frame-sized workspace writes for non-candidate pixels. 100% lossless!
		auto populateCell = [&](uint32_t cidx)
		{
			if (ws.cellPopulated[cidx] != 0)
				return;
			ws.cellPopulated[cidx] = 1;
			ws.populatedCells.push_back(cidx);

			const int cy = static_cast<int>(cidx) / cellW;
			const int cx = static_cast<int>(cidx) % cellW;
			const int y0 = cy * kCellSizeHalfPx;
			const int y1 = std::min(y0 + kCellSizeHalfPx, h);
			const int x0 = cx * kCellSizeHalfPx;
			const int x1 = std::min(x0 + kCellSizeHalfPx, w);

			CellPixStage1 pix[16];
			int pixCount = 0;
			float maxAbsUY = 0.0f, posUY = 0.0f, negUY = 0.0f;
			float maxUChi2 = 0.0f, posUCb = 0.0f, negUCb = 0.0f, posUCr = 0.0f, negUCr = 0.0f;
			float qPosUY[kSubQuadCount] = {}, qNegUY[kSubQuadCount] = {};
			float qPosUCb[kSubQuadCount] = {}, qNegUCb[kSubQuadCount] = {};
			float qPosUCr[kSubQuadCount] = {}, qNegUCr[kSubQuadCount] = {};
			uint16_t qActU[kSubQuadCount] = {};
			uint8_t qHasBorderU[kSubQuadCount] = {};
			float dirPosUY[kDirLineChordCount] = {}, dirNegUY[kDirLineChordCount] = {};
			float dirPosUCb[kDirLineChordCount] = {}, dirNegUCb[kDirLineChordCount] = {};
			float dirPosUCr[kDirLineChordCount] = {}, dirNegUCr[kDirLineChordCount] = {};
			uint8_t dirActU[kDirLineChordCount] = {}, dirHasBorderU[kDirLineChordCount] = {};

			for (int hy = y0; hy < y1; ++hy)
			{
				const double sy = (static_cast<double>(hy) + 0.5) * scale;
				if (sy < static_cast<double>(pic.top) || sy >= static_cast<double>(pic.bottom))
					continue;
				const int gby = hasGuardGrid ? (std::min)((std::max)(static_cast<int>(std::floor(sy * invGuardBlock)), 0), in.guardGridH - 1) : 0;
				const int grby = hasGrainGrid ? (std::min)((std::max)(static_cast<int>(std::floor((sy - in.grainOriginSrcY) * invGrainBlock)), 0), in.grainGridH - 1) : 0;
				const size_t rowBase = static_cast<size_t>(hy) * static_cast<size_t>(w);
				const double yc = sy - picCy;

				for (int hx = x0; hx < x1; ++hx)
				{
					const double sx = (static_cast<double>(hx) + 0.5) * scale;
					if (sx < static_cast<double>(pic.left) || sx >= static_cast<double>(pic.right))
						continue;

					uint8_t sflags = 0;
					float borderVarMul = 1.0f;
					if (hasGuardGrid)
					{
						const int gbx = std::min(std::max(static_cast<int>(std::floor(sx * invGuardBlock)), 0), in.guardGridW - 1);
						const uint32_t gbits = guardGridPtr[static_cast<size_t>(gby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gbx)];
						if ((gbits & GpuGuardBits::kExcluded) != 0u)
							continue;
						if ((gbits & GpuGuardBits::kNearLargeObj) != 0u)
							sflags |= kNearLarge;
						if ((gbits & GpuGuardBits::kLargeObjBorder) != 0u)
						{
							borderVarMul = static_cast<float>(kLargeObjBorderVarMul);
							sflags |= kBorderMask | kNearLarge;
						}
						if ((gbits & GpuGuardBits::kP8Split) != 0u)
							sflags |= kP8SplitMask;
					}

					const double xc = sx - picCx;
					double pxC = 0.0, pyC = 0.0, nxC = 0.0, nyC = 0.0;
					if (affineMap)
					{
						pxC = (mapToPrev.h[0] * xc + mapToPrev.h[1] * yc + mapToPrev.h[2]) * pInv8;
						pyC = (mapToPrev.h[3] * xc + mapToPrev.h[4] * yc + mapToPrev.h[5]) * pInv8;
						nxC = (mapToNext.h[0] * xc + mapToNext.h[1] * yc + mapToNext.h[2]) * nInv8;
						nyC = (mapToNext.h[3] * xc + mapToNext.h[4] * yc + mapToNext.h[5]) * nInv8;
					}
					else
					{
						CameraModel::Apply(mapToPrev, xc, yc, &pxC, &pyC);
						CameraModel::Apply(mapToNext, xc, yc, &nxC, &nyC);
					}
					const float hPrevX = static_cast<float>((pxC + picCx) * invScaleD - 0.5);
					const float hPrevY = static_cast<float>((pyC + picCy) * invScaleD - 0.5);
					const float hNextX = static_cast<float>((nxC + picCx) * invScaleD - 0.5);
					const float hNextY = static_cast<float>((nyC + picCy) * invScaleD - 0.5);
					if (!CameraModel::IsFiniteBits(hPrevX) || !CameraModel::IsFiniteBits(hPrevY) ||
						!CameraModel::IsFiniteBits(hNextX) || !CameraModel::IsFiniteBits(hNextY) ||
						hPrevX < minValidXf || hPrevX > maxValidXf || hPrevY < minValidYf || hPrevY > maxValidYf ||
						hNextX < minValidXf || hNextX > maxValidXf || hNextY < minValidYf || hNextY > maxValidYf)
						continue;

					CellPixStage1& p = pix[pixCount++];
					p.idx = rowBase + static_cast<size_t>(hx);
					p.hx = hx;
					p.hy = hy;
					p.sflags = sflags;
					const uint8_t qIdx = static_cast<uint8_t>((((hy - y0) >> 1) << 1) | ((hx - x0) >> 1));
					p.quadIdx = qIdx;
					p.prevCoord = MakeBilinCoordF32(w, h, hPrevX, hPrevY);
					p.nextCoord = MakeBilinCoordF32(w, h, hNextX, hNextY);
					const float curY = hasFloatLuma
						? SamplePlaneToF32(in.lumaCur, p.idx)
						: SamplePlaneToF32(in.lumaCurU16, p.idx);
					p.prevY = hasFloatLuma
						? EvalBilinF32(in.lumaPrev, p.prevCoord, in.fadePrev, fadeGainPrevF, fadeOffPrevF)
						: EvalBilinF32(in.lumaPrevU16, p.prevCoord, in.fadePrev, fadeGainPrevF, fadeOffPrevF);
					p.nextY = hasFloatLuma
						? EvalBilinF32(in.lumaNext, p.nextCoord, in.fadeNext, fadeGainNextF, fadeOffNextF)
						: EvalBilinF32(in.lumaNextU16, p.nextCoord, in.fadeNext, fadeGainNextF, fadeOffNextF);
					p.rY = SamePolarityF32(curY - p.prevY, curY - p.nextY);

					float diffVar = baseDiffVarLumaF;
					float invBaseY = invBaseSigmaLumaF;
					if (hasGrainGrid)
					{
						const int grbx = (std::min)((std::max)(static_cast<int>(std::floor((sx - in.grainOriginSrcX) * invGrainBlock)), 0), in.grainGridW - 1);
						const float gv = std::fmax(0.0f, in.grainVarMap[static_cast<size_t>(grby) * static_cast<size_t>(in.grainGridW) + static_cast<size_t>(grbx)]);
						diffVar = 2.0f * gv + twoSigmaQ2F;
						invBaseY = 1.0f / std::sqrt(std::fmax(diffVar, 1e-24f));
					}
					p.diffVar = diffVar;
					p.borderVarMul = borderVarMul;
					const float invBorderSigma = (borderVarMul > 1.0f) ? static_cast<float>(1.0 / kLargeObjBorderSigmaRatio) : 1.0f;
					p.uY = p.rY * invBaseY * invBorderSigma;
					const float absUY = std::fabs(p.uY);
					if (absUY > maxAbsUY) maxAbsUY = absUY;
					if (p.uY > 0.0f) { posUY += p.uY; qPosUY[qIdx] += p.uY; }
					else { negUY -= p.uY; qNegUY[qIdx] -= p.uY; }
					++qActU[qIdx];
					if ((sflags & kBorderMask) != 0)
						qHasBorderU[qIdx] = 1;
					const uint16_t chordMask = enableDirStreak ? DirChordsForLocalXY(hx - x0, hy - y0) : 0u;
					if (chordMask != 0u)
					{
						for (int dc = 0; dc < kDirLineChordCount; ++dc)
						{
							if ((chordMask & (1u << dc)) == 0u) continue;
							if (p.uY > 0.0f) dirPosUY[dc] += p.uY; else dirNegUY[dc] -= p.uY;
							++dirActU[dc];
							if ((sflags & kBorderMask) != 0) dirHasBorderU[dc] = 1u;
						}
					}

					p.rCb = 0.0f;
					p.rCr = 0.0f;
					p.uChi2 = 0.0f;
					p.chx = hx;
					p.chy = hy;
					p.cBoundsOk = 0;
					if (hasChroma)
					{
						bool cOk = true;
						p.cPrevCoord = p.prevCoord;
						p.cNextCoord = p.nextCoord;
						if (subsampledChroma)
						{
							p.chx = std::min(std::max(static_cast<int>(std::floor(sx * invCScaleX)), 0), chromaW - 1);
							p.chy = std::min(std::max(static_cast<int>(std::floor(sy * invCScaleY)), 0), chromaH - 1);
							const double csx = (static_cast<double>(p.chx) + 0.5) * cScaleX;
							const double csy = (static_cast<double>(p.chy) + 0.5) * cScaleY;
							double cpxC = 0.0, cpyC = 0.0, cnxC = 0.0, cnyC = 0.0;
							if (affineMap)
							{
								const double cxc = csx - picCx, cyc = csy - picCy;
								cpxC = (mapToPrev.h[0] * cxc + mapToPrev.h[1] * cyc + mapToPrev.h[2]) * pInv8;
								cpyC = (mapToPrev.h[3] * cxc + mapToPrev.h[4] * cyc + mapToPrev.h[5]) * pInv8;
								cnxC = (mapToNext.h[0] * cxc + mapToNext.h[1] * cyc + mapToNext.h[2]) * nInv8;
								cnyC = (mapToNext.h[3] * cxc + mapToNext.h[4] * cyc + mapToNext.h[5]) * nInv8;
							}
							else
							{
								CameraModel::Apply(mapToPrev, csx - picCx, csy - picCy, &cpxC, &cpyC);
								CameraModel::Apply(mapToNext, csx - picCx, csy - picCy, &cnxC, &cnyC);
							}
							const float cPrevX = static_cast<float>((cpxC + picCx) * invCScaleX - 0.5);
							const float cPrevY = static_cast<float>((cpyC + picCy) * invCScaleY - 0.5);
							const float cNextX = static_cast<float>((cnxC + picCx) * invCScaleX - 0.5);
							const float cNextY = static_cast<float>((cnyC + picCy) * invCScaleY - 0.5);
							cOk = CameraModel::IsFiniteBits(cPrevX) && CameraModel::IsFiniteBits(cPrevY) &&
								CameraModel::IsFiniteBits(cNextX) && CameraModel::IsFiniteBits(cNextY) &&
								cPrevX >= minValidCXf && cPrevX <= maxValidCXf && cPrevY >= minValidCYf && cPrevY <= maxValidCYf &&
								cNextX >= minValidCXf && cNextX <= maxValidCXf && cNextY >= minValidCYf && cNextY <= maxValidCYf;
							if (cOk)
							{
								p.cPrevCoord = MakeBilinCoordF32(chromaW, chromaH, cPrevX, cPrevY);
								p.cNextCoord = MakeBilinCoordF32(chromaW, chromaH, cNextX, cNextY);
							}
						}
						p.cBoundsOk = cOk ? 1 : 0;
						float uCb = 0.0f, uCr = 0.0f;
						if (cOk)
						{
							const size_t cidxC = static_cast<size_t>(p.chy) * static_cast<size_t>(chromaW) + static_cast<size_t>(p.chx);
							const float curCb = in.cbCur[cidxC];
							const float prevCb = EvalBilinF32(in.cbPrev, p.cPrevCoord, in.fadePrev, fadeGainPrevF, chromaOffPrevF);
							const float nextCb = EvalBilinF32(in.cbNext, p.cNextCoord, in.fadeNext, fadeGainNextF, chromaOffNextF);
							p.rCb = SamePolarityF32(curCb - prevCb, curCb - nextCb);
							uCb = p.rCb * (hasGrainGrid ? invBaseY : invBaseSigmaCbF) * invBorderSigma;

							const float curCr = in.crCur[cidxC];
							const float prevCr = EvalBilinF32(in.crPrev, p.cPrevCoord, in.fadePrev, fadeGainPrevF, chromaOffPrevF);
							const float nextCr = EvalBilinF32(in.crNext, p.cNextCoord, in.fadeNext, fadeGainNextF, chromaOffNextF);
							p.rCr = SamePolarityF32(curCr - prevCr, curCr - nextCr);
							uCr = p.rCr * (hasGrainGrid ? invBaseY : invBaseSigmaCrF) * invBorderSigma;
						}
						p.uChi2 = p.uY * p.uY + uCb * uCb + uCr * uCr;
						if (p.uChi2 > maxUChi2) maxUChi2 = p.uChi2;
						if (uCb > 0.0f) { posUCb += uCb; qPosUCb[qIdx] += uCb; }
						else { negUCb -= uCb; qNegUCb[qIdx] -= uCb; }
						if (uCr > 0.0f) { posUCr += uCr; qPosUCr[qIdx] += uCr; }
						else { negUCr -= uCr; qNegUCr[qIdx] -= uCr; }
						if (chordMask != 0u)
						{
							for (int dc = 0; dc < kDirLineChordCount; ++dc)
							{
								if ((chordMask & (1u << dc)) == 0u) continue;
								if (uCb > 0.0f) dirPosUCb[dc] += uCb; else dirNegUCb[dc] -= uCb;
								if (uCr > 0.0f) dirPosUCr[dc] += uCr; else dirNegUCr[dc] -= uCr;
							}
						}
					}
				}
			}

			CellDescriptor desc{};
			desc.activeCount = static_cast<uint16_t>(pixCount);
			if (pixCount == 0)
			{
				ws.cells[cidx] = desc;
				return;
			}

			// Exact mathematical upper bound for 4x4 cell & 2x2 sub-quad streak triggers (|z| <= |u| pixelwise).
			const float invSqrtN = 1.0f / std::sqrt(static_cast<float>(pixCount));
			const float maxAbsUYCell = std::fmax(posUY, negUY) * invSqrtN;
			bool upperCellStreakTrig = (maxAbsUYCell >= seedSigmaF);
			if (hasChroma && !upperCellStreakTrig)
			{
				const float maxCbCell = std::fmax(posUCb, negUCb) * invSqrtN;
				const float maxCrCell = std::fmax(posUCr, negUCr) * invSqrtN;
				const float maxChi2Cell = maxAbsUYCell * maxAbsUYCell + maxCbCell * maxCbCell + maxCrCell * maxCrCell;
				upperCellStreakTrig = (maxChi2Cell >= seedChi2F);
			}
			bool upperQuadTrig = false;
			for (int q = 0; q < kSubQuadCount; ++q)
			{
				if (qActU[q] > 0u && qHasBorderU[q] == 0u)
				{
					const float qInv = 1.0f / std::sqrt(static_cast<float>(qActU[q]));
					const float qMaxY = std::fmax(qPosUY[q], qNegUY[q]) * qInv;
					if (qMaxY >= quadSeedSigmaF)
						upperQuadTrig = true;
					if (hasChroma && !upperQuadTrig)
					{
						const float qMaxCb = std::fmax(qPosUCb[q], qNegUCb[q]) * qInv;
						const float qMaxCr = std::fmax(qPosUCr[q], qNegUCr[q]) * qInv;
						if (qMaxY * qMaxY + qMaxCb * qMaxCb + qMaxCr * qMaxCr >= quadSeedChi2F)
							upperQuadTrig = true;
					}
				}
			}
			bool upperDirTrig = false;
			if (enableDirStreak)
			{
				for (int dc = 0; dc < kDirLineChordCount; ++dc)
				{
					if (dirActU[dc] == 4u && dirHasBorderU[dc] == 0u)
					{
						const float dMaxY = 0.5f * std::fmax(dirPosUY[dc], dirNegUY[dc]);
						if (dMaxY >= dirLineSeedSigmaF)
							upperDirTrig = true;
						if (hasChroma && !upperDirTrig)
						{
							const float dMaxCb = 0.5f * std::fmax(dirPosUCb[dc], dirNegUCb[dc]);
							const float dMaxCr = 0.5f * std::fmax(dirPosUCr[dc], dirNegUCr[dc]);
							if (dMaxY * dMaxY + dMaxCb * dMaxCb + dMaxCr * dMaxCr >= dirLineSeedChi2F)
								upperDirTrig = true;
						}
					}
				}
			}
			const bool upperStreakTrig = upperCellStreakTrig || upperQuadTrig || upperDirTrig;
			const bool upperAnyGrow = (maxAbsUY >= growSigmaF) || (hasChroma && maxUChi2 >= growChi2F);
			if (!upperStreakTrig && !upperAnyGrow)
			{
				desc.flags = 4u;
				ws.cells[cidx] = desc;
				return;
			}

			// Stage 2: Exact curvature + Sobel normalization ONLY for pixels that can affect streak or BFS!
			float cellMaxAbsZY = 0.0f;
			float cellSumZY = 0.0f;
			float cellMaxChi2 = 0.0f;
			float cellSumZCb = 0.0f;
			float cellSumZCr = 0.0f;
			float quadSumZ[kSubQuadCount] = {};
			float quadSumZCb[kSubQuadCount] = {};
			float quadSumZCr[kSubQuadCount] = {};
			uint16_t quadAct[kSubQuadCount] = {};
			float dirSumZ[kDirLineChordCount] = {}, dirSumZCb[kDirLineChordCount] = {}, dirSumZCr[kDirLineChordCount] = {};
			uint8_t dirPosSup[kDirLineChordCount] = {}, dirNegSup[kDirLineChordCount] = {}, dirChrSup[kDirLineChordCount] = {};
			uint8_t dirAct[kDirLineChordCount] = {};
			uint8_t dirHasSysEdgeU[kDirLineChordCount] = {};
			uint16_t growCnt = 0;

			for (int pi = 0; pi < pixCount; ++pi)
			{
				const CellPixStage1& p = pix[pi];
				if (!upperStreakTrig && std::fabs(p.uY) < growSigmaF && (!hasChroma || p.uChi2 < growChi2F))
					continue;

				float sigmaY = std::sqrt(std::fmax((hasGrainGrid ? p.diffVar : baseDiffVarLumaF) * p.borderVarMul, 1e-24f));
				float zY = 0.0f;
				float absZY = 0.0f;
				bool isSysEdge = false;
				if (p.rY != 0.0f)
				{
					float bY = 0.0f;
					if (!p.prevCoord.exactInt && !p.nextCoord.exactInt)
					{
						const float bPrevY = hasFloatLuma
							? BilinearCurvCoordF32(in.lumaPrev, w, h, p.prevCoord, in.fadePrev, fadeGainPrevF)
							: BilinearCurvCoordF32(in.lumaPrevU16, w, h, p.prevCoord, in.fadePrev, fadeGainPrevF);
						if (bPrevY > 0.0f)
						{
							const float bNextY = hasFloatLuma
								? BilinearCurvCoordF32(in.lumaNext, w, h, p.nextCoord, in.fadeNext, fadeGainNextF)
								: BilinearCurvCoordF32(in.lumaNextU16, w, h, p.nextCoord, in.fadeNext, fadeGainNextF);
							bY = std::fmin(bPrevY, bNextY);
						}
					}
					float regY = 0.0f;
					if (sigmaHInSamplesF > 0.0f)
					{
						float gradY = 0.0f;
						if (in.edgeMagMap)
						{
							gradY = in.edgeMagMap[p.idx];
						}
						else
						{
							const float gCurY = hasFloatLuma
								? ContGradIntF32(in.lumaCur, w, h, p.hx, p.hy)
								: ContGradIntF32(in.lumaCurU16, w, h, p.hx, p.hy);
							if (gCurY > 0.0f)
							{
								const float gPrevY = hasFloatLuma
									? ContGradAtF32(in.lumaPrev, w, h, p.prevCoord, in.fadePrev, fadeGainPrevF)
									: ContGradAtF32(in.lumaPrevU16, w, h, p.prevCoord, in.fadePrev, fadeGainPrevF);
								if (gPrevY > 0.0f)
								{
									const float gNextY = hasFloatLuma
										? ContGradAtF32(in.lumaNext, w, h, p.nextCoord, in.fadeNext, fadeGainNextF)
										: ContGradAtF32(in.lumaNextU16, w, h, p.nextCoord, in.fadeNext, fadeGainNextF);
									gradY = std::fmin(gCurY, std::fmin(gPrevY, gNextY));
								}
							}
						}
						regY = sigmaHInSamplesF * gradY;
					}
					const float sysVarY = regY * regY + bY * bY;
					if (sysVarY >= p.diffVar)
						isSysEdge = true;
					sigmaY = std::sqrt(std::fmax((p.diffVar + sysVarY) * p.borderVarMul, 1e-24f));
					zY = p.rY / sigmaY;
					absZY = std::fabs(zY);
				}

				if (absZY > cellMaxAbsZY) cellMaxAbsZY = absZY;
				cellSumZY += zY;
				quadSumZ[p.quadIdx] += zY;
				++quadAct[p.quadIdx];

				bool isSeed = (absZY >= seedSigmaF);
				bool isGrow = (absZY >= growSigmaF);
				bool isStreakPx = (absZY >= streakSampleSigmaF);
				bool isQuadPx = (absZY >= quadSampleSigmaF);

				float chi2 = 0.0f;
				if (hasChroma)
				{
					float zCb = 0.0f, zCr = 0.0f;
					if (p.cBoundsOk != 0)
					{
						if (p.rCb != 0.0f)
						{
							float bCb = 0.0f;
							if (!p.cPrevCoord.exactInt && !p.cNextCoord.exactInt)
							{
								const float bP = BilinearCurvCoordF32(in.cbPrev, chromaW, chromaH, p.cPrevCoord, in.fadePrev, fadeGainPrevF);
								if (bP > 0.0f)
									bCb = std::fmin(bP, BilinearCurvCoordF32(in.cbNext, chromaW, chromaH, p.cNextCoord, in.fadeNext, fadeGainNextF));
							}
							float regCb = 0.0f;
							if (sigmaHInChromaSamplesF > 0.0f)
							{
								const float gC = ContGradIntF32(in.cbCur, chromaW, chromaH, p.chx, p.chy);
								if (gC > 0.0f)
								{
									const float gP = ContGradAtF32(in.cbPrev, chromaW, chromaH, p.cPrevCoord, in.fadePrev, fadeGainPrevF);
									if (gP > 0.0f)
									{
										const float gN = ContGradAtF32(in.cbNext, chromaW, chromaH, p.cNextCoord, in.fadeNext, fadeGainNextF);
										regCb = sigmaHInChromaSamplesF * std::fmin(gC, std::fmin(gP, gN));
									}
								}
							}
							const float varCb = hasGrainGrid ? p.diffVar : baseDiffVarCbF;
							zCb = p.rCb / std::sqrt(std::fmax((varCb + regCb * regCb + bCb * bCb) * p.borderVarMul, 1e-24f));
						}
						if (p.rCr != 0.0f)
						{
							float bCr = 0.0f;
							if (!p.cPrevCoord.exactInt && !p.cNextCoord.exactInt)
							{
								const float bP = BilinearCurvCoordF32(in.crPrev, chromaW, chromaH, p.cPrevCoord, in.fadePrev, fadeGainPrevF);
								if (bP > 0.0f)
									bCr = std::fmin(bP, BilinearCurvCoordF32(in.crNext, chromaW, chromaH, p.cNextCoord, in.fadeNext, fadeGainNextF));
							}
							float regCr = 0.0f;
							if (sigmaHInChromaSamplesF > 0.0f)
							{
								const float gC = ContGradIntF32(in.crCur, chromaW, chromaH, p.chx, p.chy);
								if (gC > 0.0f)
								{
									const float gP = ContGradAtF32(in.crPrev, chromaW, chromaH, p.cPrevCoord, in.fadePrev, fadeGainPrevF);
									if (gP > 0.0f)
									{
										const float gN = ContGradAtF32(in.crNext, chromaW, chromaH, p.cNextCoord, in.fadeNext, fadeGainNextF);
										regCr = sigmaHInChromaSamplesF * std::fmin(gC, std::fmin(gP, gN));
									}
								}
							}
							const float varCr = hasGrainGrid ? p.diffVar : baseDiffVarCrF;
							zCr = p.rCr / std::sqrt(std::fmax((varCr + regCr * regCr + bCr * bCr) * p.borderVarMul, 1e-24f));
						}
					}

					chi2 = zY * zY + zCb * zCb + zCr * zCr;
					if (chi2 > cellMaxChi2) cellMaxChi2 = chi2;
					cellSumZCb += zCb;
					cellSumZCr += zCr;
					quadSumZCb[p.quadIdx] += zCb;
					quadSumZCr[p.quadIdx] += zCr;
					if (upperDirTrig)
					{
						const uint16_t cm = DirChordsForLocalXY(p.hx - x0, p.hy - y0);
						for (int dc = 0; dc < kDirLineChordCount; ++dc)
						{
							if ((cm & (1u << dc)) == 0u) continue;
							dirSumZCb[dc] += zCb;
							dirSumZCr[dc] += zCr;
						}
					}
					if (chi2 >= seedChi2F) isSeed = true;
					if (chi2 >= growChi2F) isGrow = true;
					if (chi2 >= streakChi2F) isStreakPx = true;
					if (chi2 >= quadSampleChi2F) isQuadPx = true;
				}

				if (upperDirTrig)
				{
					const uint16_t cm = DirChordsForLocalXY(p.hx - x0, p.hy - y0);
					for (int dc = 0; dc < kDirLineChordCount; ++dc)
					{
						if ((cm & (1u << dc)) == 0u) continue;
						dirSumZ[dc] += zY;
						++dirAct[dc];
						if (isSysEdge) dirHasSysEdgeU[dc] = 1u;
						if (zY >= dirSampleSigmaF) ++dirPosSup[dc];
						if (zY <= -dirSampleSigmaF) ++dirNegSup[dc];
						if (hasChroma)
						{
							if (chi2 >= dirSampleChi2F) ++dirChrSup[dc];
						}
					}
				}
				if (isGrow) ++growCnt;
				if (isSeed || isGrow || ((upperCellStreakTrig || upperDirTrig) && isStreakPx) || (upperQuadTrig && isQuadPx))
				{
					ws.signedResY[p.idx] = p.rY;
					ws.zMapY[p.idx] = zY;
					ws.sigmaDiffY[p.idx] = sigmaY;
					ws.bgLuma[p.idx] = 0.5f * (p.prevY + p.nextY);
					if (hasChroma)
					{
						ws.signedResCb[p.idx] = p.rCb;
						ws.signedResCr[p.idx] = p.rCr;
						ws.chi2Map[p.idx] = chi2;
					}
					uint8_t mask = static_cast<uint8_t>(p.sflags | kValid);
					if (isSeed) mask |= kSeed;
					if (isGrow) mask |= kGrow;
					if (isStreakPx) mask |= kStreak;
					if (isQuadPx) mask |= kQuadEligible;
					ws.sampleMask[p.idx] = mask;
				}
			}

			desc.maxAbsZ = cellMaxAbsZY;
			desc.growCount = growCnt;
			const float zCell = cellSumZY * invSqrtN;
			desc.zCell = zCell;
			float cellChi2 = zCell * zCell;
			if (hasChroma)
			{
				const float zCellCb = cellSumZCb * invSqrtN;
				const float zCellCr = cellSumZCr * invSqrtN;
				cellChi2 += zCellCb * zCellCb + zCellCr * zCellCr;
			}
			desc.maxChi2 = cellMaxChi2;
			desc.cellChi2 = cellChi2;

			uint8_t quadMask = 0u;
			if (upperQuadTrig)
			{
				for (int q = 0; q < kSubQuadCount; ++q)
				{
					if (quadAct[q] > 0u && qHasBorderU[q] == 0u)
					{
						const float qInv = 1.0f / std::sqrt(static_cast<float>(quadAct[q]));
						const float zQ = quadSumZ[q] * qInv;
						desc.quadZ[q] = zQ;
						const bool lumaMonopole = (quadSumZ[q] * cellSumZY >= 0.5f * quadSumZ[q] * quadSumZ[q]);
						bool qTrig = lumaMonopole && (std::fabs(zQ) >= quadSeedSigmaF);
						if (hasChroma && !qTrig)
						{
							const float zQCb = quadSumZCb[q] * qInv;
							const float zQCr = quadSumZCr[q] * qInv;
							const float qChi2 = zQ * zQ + zQCb * zQCb + zQCr * zQCr;
							const float qDot3 = quadSumZ[q] * cellSumZY + quadSumZCb[q] * cellSumZCb + quadSumZCr[q] * cellSumZCr;
							const float qNorm2 = quadSumZ[q] * quadSumZ[q] + quadSumZCb[q] * quadSumZCb[q] + quadSumZCr[q] * quadSumZCr[q];
							if (qDot3 >= 0.5f * qNorm2 && qChi2 >= quadSeedChi2F)
								qTrig = true;
						}
						if (qTrig)
							quadMask |= static_cast<uint8_t>(1u << q);
					}
				}
			}
			desc.quadTrigMask = quadMask;
			uint16_t dirMask = 0u;
			if (upperDirTrig)
			{
				for (int dc = 0; dc < kDirLineChordCount; ++dc)
				{
					if (dirAct[dc] == 4u && dirHasBorderU[dc] == 0u && dirHasSysEdgeU[dc] == 0u)
					{
						const float zD = 0.5f * dirSumZ[dc];
						desc.dirLineZ[dc] = zD;
						const uint8_t sameSup = (zD >= 0.0f) ? dirPosSup[dc] : dirNegSup[dc];
						const bool lumaMono = (dirSumZ[dc] * cellSumZY >= 0.5f * dirSumZ[dc] * dirSumZ[dc]);
						bool dTrig = (sameSup >= 3u && std::fabs(zD) >= dirLineSeedSigmaF && lumaMono);
						if (!dTrig && hasChroma && dirChrSup[dc] >= 3u)
						{
							const float zDCb = 0.5f * dirSumZCb[dc];
							const float zDCr = 0.5f * dirSumZCr[dc];
							const float dChi2 = zD * zD + zDCb * zDCb + zDCr * zDCr;
							const float dot3 = dirSumZ[dc] * cellSumZY + dirSumZCb[dc] * cellSumZCb + dirSumZCr[dc] * cellSumZCr;
							const float norm2 = dirSumZ[dc] * dirSumZ[dc] + dirSumZCb[dc] * dirSumZCb[dc] + dirSumZCr[dc] * dirSumZCr[dc];
							if (dChi2 >= dirLineSeedChi2F && dot3 >= 0.5f * norm2)
								dTrig = true;
						}
						if (dTrig)
							dirMask |= static_cast<uint16_t>(1u << dc);
					}
				}
			}
			desc.dirLineTrigMask = dirMask;
			const bool anyQuadTrig = (quadMask != 0u);
			const bool anyDirTrig = (dirMask != 0u);
			const bool peakTrig = (cellMaxAbsZY >= seedSigmaF) || (hasChroma && cellMaxChi2 >= seedChi2F);
			const bool cellStreakTrig = upperCellStreakTrig && ((std::fabs(zCell) >= seedSigmaF) || (hasChroma && cellChi2 >= seedChi2F));
			const bool streakTrig = cellStreakTrig || anyQuadTrig || anyDirTrig;
			desc.flags = 4u;
			if (peakTrig || streakTrig)
			{
				desc.flags |= 1u;
				if (streakTrig)
					desc.flags |= 2u;
				if (anyQuadTrig)
					desc.flags |= 8u;
				if (cellStreakTrig)
					desc.flags |= 16u;
				if (anyDirTrig)
					desc.flags |= 32u;
			}
			ws.cells[cidx] = desc;
		};

		// Populate active GPU cells (and dedupe activeCellIndices in raster order).
		ws.activeCellIndices.clear();
		const uint32_t cellScale = gpuRes.dormantCoarse ? 2u : 1u;
		for (uint32_t i = 0; i < gpuRes.cellCount; ++i)
		{
			const GpuActiveCell& gc = gpuRes.cells[i];
			const int baseCx = static_cast<int>(gc.CellX() * cellScale);
			const int baseCy = static_cast<int>(gc.CellY() * cellScale);
			for (int dy = 0; dy < static_cast<int>(cellScale); ++dy)
			{
				for (int dx = 0; dx < static_cast<int>(cellScale); ++dx)
				{
					const int acx = baseCx + dx;
					const int acy = baseCy + dy;
					if (acx < 0 || acx >= cellW || acy < 0 || acy >= cellH)
						continue;
					const uint32_t acIdx = static_cast<uint32_t>(acy * cellW + acx);
					ws.activeCellIndices.push_back(acIdx);
					populateCell(acIdx);
				}
			}
		}

		// Sparse 8-connected hysteresis BFS with lazy on-demand halo cell population (zero >1-cell truncation!).
		ws.candidateScratch.clear();
		const int dx8[8] = { -1, 0, 1, -1, 1, -1, 0, 1 };
		const int dy8[8] = { -1, -1, -1, 0, 0, 1, 1, 1 };
		const double sheppardVar = (scale * scale) / 12.0;

		for (uint32_t cidx : ws.activeCellIndices)
		{
			const CellDescriptor& cell = ws.cells[cidx];
			if ((cell.flags & 8u) != 0u)
				++out.subQuadTriggeredCells;
			if ((cell.flags & 32u) != 0u)
				++out.dirStreakTriggeredCells;
			const int cy = static_cast<int>(cidx) / cellW;
			const int cx = static_cast<int>(cidx) % cellW;
			const int y0 = cy * kCellSizeHalfPx;
			const int y1 = std::min(y0 + kCellSizeHalfPx, h);
			const int x0 = cx * kCellSizeHalfPx;
			const int x1 = std::min(x0 + kCellSizeHalfPx, w);
			const bool isFullStreakCell = (cell.flags & 16u) != 0u;

			for (int sy = y0; sy < y1; ++sy)
			{
				const int sqy = (sy - y0) >> 1;
				for (int sx = x0; sx < x1; ++sx)
				{
					const size_t seedIdx = static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx);
					if (ws.visited[seedIdx] != 0)
						continue;
					const uint8_t sm = ws.sampleMask[seedIdx];
					bool canSeed = ((sm & kSeed) != 0) || (isFullStreakCell && ((sm & kStreak) != 0));
					if (!canSeed && ((sm & kQuadEligible) != 0))
					{
						const int sq = (sqy << 1) | ((sx - x0) >> 1);
						if ((cell.quadTrigMask & (1u << sq)) != 0u)
						{
							const bool pureLumaQuad =
								(cell.maxAbsZ < seedSigmaF) &&
								(std::fabs(cell.quadZ[sq]) >= quadSeedSigmaF);
							if (!pureLumaQuad || (ws.zMapY[seedIdx] * cell.quadZ[sq] > 0.0f))
								canSeed = true;
						}
					}
					if (!canSeed && cell.dirLineTrigMask != 0u && ((sm & kQuadEligible) != 0) &&
						(std::fabs(ws.zMapY[seedIdx]) >= dirSampleSigmaF || (hasChroma && ws.chi2Map[seedIdx] >= dirSampleChi2F)))
					{
						const uint16_t activeChords = static_cast<uint16_t>(cell.dirLineTrigMask & DirChordsForLocalXY(sx - x0, sy - y0));
						if (activeChords != 0u)
						{
							for (int dc = 0; dc < kDirLineChordCount; ++dc)
							{
								if ((activeChords & (1u << dc)) == 0u)
									continue;
								const bool pureLumaDir =
									(cell.maxAbsZ < seedSigmaF) &&
									(std::fabs(cell.dirLineZ[dc]) >= dirLineSeedSigmaF);
								if (!pureLumaDir || (ws.zMapY[seedIdx] * cell.dirLineZ[dc] > 0.0f))
								{
									canSeed = true;
									break;
								}
							}
						}
					}
					if (!canSeed)
						continue;

					ws.bfsQueue.clear();
					ws.componentIndices.clear();
					ws.visited[seedIdx] = 1;
					ws.bfsQueue.push_back(static_cast<int>(seedIdx));

					size_t head = 0;
					while (head < ws.bfsQueue.size())
					{
						const int cur = ws.bfsQueue[head++];
						ws.componentIndices.push_back(cur);
						const int px = cur % w;
						const int py = cur / w;
						for (int k = 0; k < 8; ++k)
						{
							const int nx = px + dx8[k];
							const int ny = py + dy8[k];
							if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
							const uint32_t ncidx = static_cast<uint32_t>((ny / kCellSizeHalfPx) * cellW + (nx / kCellSizeHalfPx));
							populateCell(ncidx);
							const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx);
							if (ws.visited[nidx] != 0) continue;
							const uint8_t nm = ws.sampleMask[nidx];
							if ((nm & kValid) == 0) continue;
							const CellDescriptor& nc = ws.cells[ncidx];
							const bool nInFullStreak = (nc.flags & 16u) != 0u;
							bool accept = ((nm & kGrow) != 0);
							if (!accept && nInFullStreak && ((nm & kStreak) != 0))
							{
								const bool pureLumaStreak =
									(nc.maxAbsZ < seedSigmaF) &&
									(std::fabs(nc.zCell) >= seedSigmaF);
								if (!pureLumaStreak || (ws.zMapY[nidx] * nc.zCell > 0.0f))
									accept = true;
							}
							if (!accept && ((nm & kQuadEligible) != 0))
							{
								const int nq = (((ny & 3) >> 1) << 1) | ((nx & 3) >> 1);
								if ((nc.quadTrigMask & (1u << nq)) != 0u)
								{
									const bool pureLumaQuad =
										(nc.maxAbsZ < seedSigmaF) &&
										(std::fabs(nc.quadZ[nq]) >= quadSeedSigmaF);
									if (!pureLumaQuad || (ws.zMapY[nidx] * nc.quadZ[nq] > 0.0f))
										accept = true;
								}
							}
							if (!accept && nc.dirLineTrigMask != 0u && ((nm & kQuadEligible) != 0) &&
								(std::fabs(ws.zMapY[nidx]) >= dirSampleSigmaF || (hasChroma && ws.chi2Map[nidx] >= dirSampleChi2F)))
							{
								const uint16_t activeChords = static_cast<uint16_t>(nc.dirLineTrigMask & DirChordsForLocalXY(nx & 3, ny & 3));
								if (activeChords != 0u)
								{
									for (int dc = 0; dc < kDirLineChordCount; ++dc)
									{
										if ((activeChords & (1u << dc)) == 0u)
											continue;
										const bool pureLumaDir =
											(nc.maxAbsZ < seedSigmaF) &&
											(std::fabs(nc.dirLineZ[dc]) >= dirLineSeedSigmaF);
										if (!pureLumaDir || (ws.zMapY[nidx] * nc.dirLineZ[dc] > 0.0f))
										{
											accept = true;
											break;
										}
									}
								}
							}
							if (!accept) continue;
							ws.visited[nidx] = 1;
							ws.bfsQueue.push_back(static_cast<int>(nidx));
						}
					}

					const size_t area = ws.componentIndices.size();
					const double minBlobSamples = EffectiveMinBlobAreaSamples(cfg, scale);
					if (static_cast<double>(area) < minBlobSamples)
					{
						// M9 parity with DetectFastObjectBlobs: sub-Nyquist 2-4 px puck support (>= 2 connected samples & >= 6 sigma peak).
						bool allowSubNyquistPuck = false;
						if (area >= 2u && cfg.minBlobAreaHalfPx <= kMinBlobAreaHalfPx)
						{
							double compPeakSnr = 0.0;
							for (int idxInt : ws.componentIndices)
							{
								const size_t idx = static_cast<size_t>(idxInt);
								const double s = hasChroma
									? std::sqrt(std::fmax(static_cast<double>(ws.chi2Map[idx]), 0.0))
									: std::fabs(static_cast<double>(ws.zMapY[idx]));
								if (s > compPeakSnr)
									compPeakSnr = s;
							}
							allowSubNyquistPuck = (compPeakSnr >= kIsolatedWakeSigma);
						}
						if (!allowSubNyquistPuck)
							continue;
					}

					double sumW = 0.0, sumWX = 0.0, sumWY = 0.0, sumFluxY = 0.0, sumSigma2Y = 0.0;
					double sumCb = 0.0, sumCr = 0.0, sumBg = 0.0, peakSnr = 0.0, minCompSnr = 1e30;
					bool nearLarge = false;
					bool nearAnyObj = false;
					bool touchedP8Split = false;
					bool touchedLargeBorder = false;
					int minHx = w, maxHx = -1, minHy = h, maxHy = -1;

					auto samplePhotometricWeight = [&](size_t idx, int hx, int hy) -> double
					{
						double dVar = baseDiffVarLuma;
						if (hasGrainGrid)
						{
							const double gsX = (static_cast<double>(hx) + 0.5) * scale;
							const double gsY = (static_cast<double>(hy) + 0.5) * scale;
							const int gbx = (std::min)((std::max)(static_cast<int>(std::floor((gsX - in.grainOriginSrcX) * invGrainBlock)), 0), in.grainGridW - 1);
							const int gby = (std::min)((std::max)(static_cast<int>(std::floor((gsY - in.grainOriginSrcY) * invGrainBlock)), 0), in.grainGridH - 1);
							const double gv = std::fmax(0.0, static_cast<double>(in.grainVarMap[static_cast<size_t>(gby) * static_cast<size_t>(in.grainGridW) + static_cast<size_t>(gbx)]));
							dVar = 2.0 * gv + twoSigmaQ2;
						}
						const double bMul = ((ws.sampleMask[idx] & kBorderMask) != 0) ? kLargeObjBorderVarMul : 1.0;
						const double rYVal = static_cast<double>(ws.signedResY[idx]);
						double snr2 = (rYVal * rYVal) / std::fmax(dVar * bMul, 1e-24);
						if (hasChroma)
						{
							const double cVarCb = hasGrainGrid ? dVar : baseDiffVarCb;
							const double cVarCr = hasGrainGrid ? dVar : baseDiffVarCr;
							const double rCbVal = static_cast<double>(ws.signedResCb[idx]);
							const double rCrVal = static_cast<double>(ws.signedResCr[idx]);
							snr2 += (rCbVal * rCbVal) / std::fmax(cVarCb * bMul, 1e-24) +
								(rCrVal * rCrVal) / std::fmax(cVarCr * bMul, 1e-24);
						}
						return std::fmax(std::sqrt(snr2), 1e-6);
					};

					for (int idxInt : ws.componentIndices)
					{
						const size_t idx = static_cast<size_t>(idxInt);
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						if (hx < minHx) minHx = hx;
						if (hx > maxHx) maxHx = hx;
						if (hy < minHy) minHy = hy;
						if (hy > maxHy) maxHy = hy;

						const double sampleSnr = hasChroma
							? std::sqrt(std::fmax(static_cast<double>(ws.chi2Map[idx]), 0.0))
							: std::fabs(static_cast<double>(ws.zMapY[idx]));
						if (sampleSnr > peakSnr) peakSnr = sampleSnr;
						if (sampleSnr > 0.0 && sampleSnr < minCompSnr) minCompSnr = sampleSnr;
						const double spx = (static_cast<double>(hx) + 0.5) * scale;
						const double spy = (static_cast<double>(hy) + 0.5) * scale;
						const double weight = samplePhotometricWeight(idx, hx, hy);
						sumW += weight;
						sumWX += weight * spx;
						sumWY += weight * spy;
						sumFluxY += static_cast<double>(ws.signedResY[idx]);
						const double sY = static_cast<double>(ws.sigmaDiffY[idx]);
						sumSigma2Y += sY * sY;
						sumBg += static_cast<double>(ws.bgLuma[idx]);
						if (hasChroma)
						{
							sumCb += static_cast<double>(ws.signedResCb[idx]);
							sumCr += static_cast<double>(ws.signedResCr[idx]);
						}
						const uint8_t smask = ws.sampleMask[idx];
						if ((smask & kNearLarge) != 0)
							nearLarge = true;
						if (!nearAnyObj && hasGuardGrid)
						{
							const int gbx = (std::min)((std::max)(static_cast<int>(std::floor(spx * invGuardBlock)), 0), in.guardGridW - 1);
							const int gby = (std::min)((std::max)(static_cast<int>(std::floor(spy * invGuardBlock)), 0), in.guardGridH - 1);
							if ((guardGridPtr[static_cast<size_t>(gby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gbx)] &
								GpuGuardBits::kNearObjContact) != 0u)
							{
								nearAnyObj = true;
							}
							else if (in.prebuiltGuardGrid != nullptr && in.blockLabels != nullptr)
							{
								for (int dy = -1; dy <= 1 && !nearAnyObj; ++dy)
								{
									const int ny = gby + dy;
									if (ny < 0 || ny >= in.guardGridH) continue;
									for (int dx = -1; dx <= 1; ++dx)
									{
										const int nx = gbx + dx;
										if (nx < 0 || nx >= in.guardGridW) continue;
										if (in.blockLabels[static_cast<size_t>(ny) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(nx)] ==
											static_cast<uint8_t>(CameraModel::Label::Object))
										{
											nearAnyObj = true;
											break;
										}
									}
								}
							}
						}
						if ((smask & kP8SplitMask) != 0)
							touchedP8Split = true;
						if ((smask & kBorderMask) != 0)
							touchedLargeBorder = true;
					}
					if (!(sumW > 0.0)) continue;

					const double centX = sumWX / sumW;
					const double centY = sumWY / sumW;
					double mxx = 0.0, myy = 0.0, mxy = 0.0;
					for (int idxInt : ws.componentIndices)
					{
						const size_t idx = static_cast<size_t>(idxInt);
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						const double weight = samplePhotometricWeight(idx, hx, hy);
						const double dx = (static_cast<double>(hx) + 0.5) * scale - centX;
						const double dy = (static_cast<double>(hy) + 0.5) * scale - centY;
						mxx += weight * dx * dx;
						myy += weight * dy * dy;
						mxy += weight * dx * dy;
					}
					mxx = mxx / sumW + sheppardVar;
					myy = myy / sumW + sheppardVar;
					mxy = mxy / sumW;
					const double tr = mxx + myy;
					const double diff = mxx - myy;
					const double disc = std::sqrt(diff * diff + 4.0 * mxy * mxy);
					const double lambda1 = 0.5 * (tr + disc);
					const double lambda2 = std::fmax(0.0, 0.5 * (tr - disc));
					double rEst = 2.0 * std::sqrt(lambda2);
					const double lEst = std::sqrt(12.0 * std::fmax(0.0, lambda1 - lambda2));
					double capsuleFluxRestore = 1.0;
					if (lEst > rEst * kElongationRatioMin && peakSnr > 1e-6 && minCompSnr > 0.0 && minCompSnr < peakSnr)
					{
						const double effThr = (std::min)(minCompSnr, growSigma);
						const double tauRel = effThr / peakSnr;
						if (tauRel > 0.35)
						{
							double varRatio = 1.0, fluxRatio = 1.0;
							CapsuleTruncationMoments(tauRel, varRatio, fluxRatio);
							rEst /= std::sqrt(varRatio);
							capsuleFluxRestore = 1.0 / fluxRatio;
						}
					}
					const double areaSrcPx2 = static_cast<double>(area) * scale * scale;
					const double circularity = ComputeBlobCircularity(areaSrcPx2, lambda1, lambda2, rEst, lEst);

					CameraModel::Rect bbox;
					bbox.left = static_cast<int>(std::floor(static_cast<double>(minHx) * scale));
					bbox.top = static_cast<int>(std::floor(static_cast<double>(minHy) * scale));
					bbox.right = static_cast<int>(std::ceil(static_cast<double>(maxHx + 1) * scale));
					bbox.bottom = static_cast<int>(std::ceil(static_cast<double>(maxHy + 1) * scale));

					float nvofDx = 0.0f, nvofDy = 0.0f, nvofResSpd = 0.0f;
					const bool hasNvof = SampleSharedP7FlowAt(in, centX, centY, bbox, nvofDx, nvofDy, nvofResSpd);

					bool largeNearGated = false;
					const double minorDiamGateSrcPx = maxMinorDiamSrcPx + 0.5 * scale;
					if (2.0 * rEst > minorDiamGateSrcPx)
					{
						const double largeMaxDiam = 2.0 * maxMinorDiamSrcPx;
						const double nvofFloor = LargeBallNvofSpeedFloorPx(in);
						if (!cfg.enableLargeBallNvofGate ||
							2.0 * rEst > largeMaxDiam ||
							circularity < kLargeBallMinCircularity ||
							!hasNvof ||
							static_cast<double>(nvofResSpd) < nvofFloor)
						{
							continue;
						}
						largeNearGated = true;
					}
					// High-SNR 1-block P8 border erosion (without P7 velocity split): reject non-compact moving player
					// silhouettes and any player body/jersey fragment continuously truncated against the hard-masked interior.
					if (touchedLargeBorder && !touchedP8Split)
					{
						if (circularity < kLargeBallMinCircularity)
							continue;
						bool touchesHardLargeInterior = false;
						if (hasGuardGrid)
						{
							for (int idxInt : ws.componentIndices)
							{
								const int hx = idxInt % w;
								const int hy = idxInt / w;
								for (int k = 0; k < 8; ++k)
								{
									const int nx = hx + dx8[k];
									const int ny = hy + dy8[k];
									if (nx < 0 || nx >= w || ny < 0 || ny >= h)
										continue;
									const double nsx = (static_cast<double>(nx) + 0.5) * scale;
									const double nsy = (static_cast<double>(ny) + 0.5) * scale;
									const int ngbx = std::min(std::max(static_cast<int>(std::floor(nsx * invGuardBlock)), 0), in.guardGridW - 1);
									const int ngby = std::min(std::max(static_cast<int>(std::floor(nsy * invGuardBlock)), 0), in.guardGridH - 1);
									const uint32_t ngbits = guardGridPtr[static_cast<size_t>(ngby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(ngbx)];
									if ((ngbits & GpuGuardBits::kLargeObjInterior) != 0u)
									{
										touchesHardLargeInterior = true;
										break;
									}
								}
								if (touchesHardLargeInterior)
									break;
							}
						}
						if (touchesHardLargeInterior)
							continue;
					}

					const double rmsSigmaY = std::sqrt(std::fmax(sumSigma2Y / static_cast<double>(area), 1e-24));
					const double lumaIntSnr = std::fabs(sumFluxY) / (rmsSigmaY * std::sqrt(static_cast<double>(area)));
					double intSnr = lumaIntSnr;
					if (hasChroma)
					{
						// F150: mirror FastObjectResidualRef.cpp CPU parity (include local luma noise variance floor).
						const double localNoiseVarFloor = rmsSigmaY * rmsSigmaY;
						const double cbSnr = std::fabs(sumCb) / (std::sqrt(std::fmax(std::fmax(baseDiffVarCb, localNoiseVarFloor), 1e-24)) * std::sqrt(static_cast<double>(area)));
						const double crSnr = std::fabs(sumCr) / (std::sqrt(std::fmax(std::fmax(baseDiffVarCr, localNoiseVarFloor), 1e-24)) * std::sqrt(static_cast<double>(area)));
						intSnr = std::sqrt(lumaIntSnr * lumaIntSnr + cbSnr * cbSnr + crSnr * crSnr);
					}
					if (peakSnr < seedSigma && intSnr < seedSigma) continue;

					BlobCandidate blob;
					blob.cx = static_cast<float>(centX);
					blob.cy = static_cast<float>(centY);
					const double areaToHalfScale = (scale != 2.0) ? ((scale * 0.5) * (scale * 0.5)) : 1.0;
					blob.areaHalfPx = static_cast<float>(static_cast<double>(area) * areaToHalfScale);
					blob.radiusPx = static_cast<float>(rEst);
					blob.streakLenPx = static_cast<float>(lEst);
					blob.streakAngleRad = static_cast<float>(0.5 * std::atan2(2.0 * mxy, diff));
					// Scale integrated flux by (scale/2)^2 to match areaHalfPx (1:1 CPU parity, M5-AUD-L3).
					blob.flux = static_cast<float>(sumFluxY * capsuleFluxRestore * areaToHalfScale);
					blob.polarity = (lumaIntSnr >= growSigma) ? ((sumFluxY >= 0.0) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1)) : static_cast<int8_t>(0);
					blob.peakSnr = static_cast<float>(peakSnr);
					blob.intSnr = static_cast<float>(intSnr);
					blob.lumaIntSnr = static_cast<float>(lumaIntSnr);
					blob.hasChroma = hasChroma;
					if (hasChroma)
					{
						blob.cbContrast = static_cast<float>(sumCb / static_cast<double>(area));
						blob.crContrast = static_cast<float>(sumCr / static_cast<double>(area));
						blob.chromaFlux = static_cast<float>(std::hypot(sumCb, sumCr) * capsuleFluxRestore * areaToHalfScale);
						blob.chromaSigma = static_cast<float>(std::sqrt(0.5 * (baseDiffVarCb + baseDiffVarCr)));
					}
					blob.meanBgLuma = static_cast<float>(sumBg / static_cast<double>(area));
					blob.nearLargeObject = nearLarge;
					blob.nearObjectContact = nearLarge || nearAnyObj;
					blob.samplePitchPx = in.sourceScale;
					blob.circularity = static_cast<float>(circularity);
					blob.nvofDispX = nvofDx;
					blob.nvofDispY = nvofDy;
					blob.nvofResSpeedPx = nvofResSpd;
					blob.hasNvofVector = hasNvof;
					blob.largeNearBallGated = largeNearGated;
					blob.recoveredFromP8Split = touchedP8Split || touchedLargeBorder;
					if (blob.recoveredFromP8Split)
						++out.p8SplitRecoveries;
					if (largeNearGated)
						++out.largeBallNvofAccepted;
					if (hasGuardGrid)
					{
						const int cgbx = std::min(std::max(static_cast<int>(std::floor(centX * invGuardBlock)), 0), in.guardGridW - 1);
						const int cgby = std::min(std::max(static_cast<int>(std::floor(centY * invGuardBlock)), 0), in.guardGridH - 1);
						const uint32_t cgbits = guardGridPtr[static_cast<size_t>(cgby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(cgbx)];
						blob.overlapsOverlay = (cgbits & GpuGuardBits::kOverlay) != 0u;
						blob.overlapsWater = (cgbits & GpuGuardBits::kWater) != 0u;
					}
					blob.maskBox = bbox;
					MaskClear(blob.maskBits);
					const int spanX = std::max(1, maxHx - minHx + 1);
					const int spanY = std::max(1, maxHy - minHy + 1);
					for (int idxInt : ws.componentIndices)
					{
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						const int mx0 = ((hx - minHx) * kMaskDim) / spanX;
						const int mx1 = std::max(mx0 + 1, ((hx - minHx + 1) * kMaskDim) / spanX);
						const int my0 = ((hy - minHy) * kMaskDim) / spanY;
						const int my1 = std::max(my0 + 1, ((hy - minHy + 1) * kMaskDim) / spanY);
						for (int my = my0; my < my1 && my < kMaskDim; ++my)
							for (int mx = mx0; mx < mx1 && mx < kMaskDim; ++mx)
								MaskSetBit(blob.maskBits, mx, my);
					}
					blob.hasMaskBits = true;
					ws.candidateScratch.push_back(blob);
				}
			}
		}

		// Clean ALL populated sparse cells (including dynamically expanded BFS halo cells) in O(populated)!
		for (uint32_t cidx : ws.populatedCells)
		{
			ws.cellPopulated[cidx] = 0;
			ws.cells[cidx] = CellDescriptor{};
			const int cy = static_cast<int>(cidx) / cellW;
			const int cx = static_cast<int>(cidx) % cellW;
			const int y0 = cy * kCellSizeHalfPx;
			const int y1 = std::min(y0 + kCellSizeHalfPx, h);
			const int x0 = cx * kCellSizeHalfPx;
			const int x1 = std::min(x0 + kCellSizeHalfPx, w);
			for (int hy = y0; hy < y1; ++hy)
			{
				const size_t row = static_cast<size_t>(hy) * static_cast<size_t>(w);
				for (int hx = x0; hx < x1; ++hx)
				{
					ws.sampleMask[row + static_cast<size_t>(hx)] = 0;
					ws.visited[row + static_cast<size_t>(hx)] = 0;
				}
			}
		}
		ws.populatedCells.clear();
		ws.gpuSparseClean = true;

		std::sort(ws.candidateScratch.begin(), ws.candidateScratch.end(), CompareBlobBySnr);
		const uint32_t keep = static_cast<uint32_t>(std::min<size_t>(ws.candidateScratch.size(), kMaxBlobs));
		out.blobCount = keep;
		out.droppedBlobs = static_cast<uint32_t>(ws.candidateScratch.size()) - keep;
		for (uint32_t i = 0; i < keep; ++i)
			out.blobs[i] = ws.candidateScratch[i];
		return true;
	}

	size_t FastObjectGpu::EstimatedVramBytes(
		int width,
		int height,
		bool writeZMap,
		bool enabled,
		bool writeCellGrid,
		uint32_t compactCapacity,
		uint32_t activeTileBufCap,
		int sweptMaskActiveWidth,
		int sweptMaskActiveHeight,
		int sweptMaskCellPx)
	{
		if (!enabled || width <= 0 || height <= 0)
			return 0;
		const size_t w = static_cast<size_t>(width);
		const size_t h = static_cast<size_t>(height);
		const size_t cellW = (w + static_cast<size_t>(kCellSizeHalfPx) - 1u) / static_cast<size_t>(kCellSizeHalfPx);
		const size_t cellH = (h + static_cast<size_t>(kCellSizeHalfPx) - 1u) / static_cast<size_t>(kCellSizeHalfPx);
		const uint32_t clampedCap = std::max<uint32_t>(1u, std::min<uint32_t>(compactCapacity, kMaxActiveCellsCeiling));
		const size_t zMapBytes = writeZMap ? (w * h * 4u) : 0u;           // DXGI_FORMAT_R32_FLOAT
		const size_t cellGridBytes = writeCellGrid ? (cellW * cellH * 16u) : 0u; // DXGI_FORMAT_R32G32B32A32_FLOAT
		const size_t compactBytes = static_cast<size_t>(clampedCap + 2u) * sizeof(GpuActiveCell); // 4,128 B base / 32,800 B ceiling
		const size_t stagingBytes = compactBytes * static_cast<size_t>(kStagingRingSlots);
		const size_t noiseBufBytes = 16u;                                 // 1x float4 MAD noise buffer
		const size_t cbBytes = sizeof(GpuParamsCB);
		const size_t tileBufBytes = (activeTileBufCap > 0u)
			? (static_cast<size_t>(std::min<uint32_t>(activeTileBufCap, kMaxActiveTilesHardCap)) * sizeof(GpuActiveTile))
			: 0u;
		size_t sweptMaskBytes = 0u;
		if (sweptMaskActiveWidth > 0 && sweptMaskActiveHeight > 0)
		{
			const int effCellPx = (sweptMaskCellPx > 0) ? sweptMaskCellPx : 16;
			const size_t smW = static_cast<size_t>((sweptMaskActiveWidth + effCellPx - 1) / effCellPx);
			const size_t smH = static_cast<size_t>((sweptMaskActiveHeight + effCellPx - 1) / effCellPx);
			sweptMaskBytes = smW * smH + sizeof(SweptMaskCB);
		}
		return zMapBytes + cellGridBytes + compactBytes + stagingBytes + noiseBufBytes + cbBytes + tileBufBytes + sweptMaskBytes;
	}

#ifdef _WIN32
	using Microsoft::WRL::ComPtr;

	struct FastObjectGpu::Impl
	{
		struct RingSlot
		{
			ComPtr<ID3D11Buffer> staging;
			ComPtr<ID3D11Query> eventQuery;
			ComPtr<ID3D11Query> tsDisjoint;
			ComPtr<ID3D11Query> tsStart;
			ComPtr<ID3D11Query> tsAfterClearMad;
			ComPtr<ID3D11Query> tsAfterWarpResidual;
			ComPtr<ID3D11Query> tsEnd;
			bool inFlight = false;
			bool timingQueried = false;
			uint64_t frameIndex = 0;
			uint64_t submissionToken = 0;
			uint32_t cellW = 0;
			uint32_t cellH = 0;
			uint32_t maxActiveCells = kMaxActiveCells;
			uint32_t submittedCompactCap = kMaxActiveCells;
			uint32_t stagingCap = kMaxActiveCells;
			uint32_t abstainReason = AbstainReason::None;
			bool chromaUsed = false;
			bool packedChromaUsed = false;
			bool causalMode = false;
			bool dormantCoarse = false;
			uint32_t dispatchedTileCount = 0;
			uint32_t activeTileCap = 0;
			uint32_t tilesDroppedCap = 0;
			bool tileOnlyActive = false;
			bool activeTilesCapped = false;
			bool madReused = false;
			bool madWasComputed = false;
			bool usedNoiseStandIn = false;
			uint32_t evaluatedCells = 0u;
			uint64_t madEpoch = 0;
			uint32_t madNonZeroUsed = 0u;
			bool madHadChroma = false;
			bool madPackedChroma = false;
			bool madFadePrev = false;
			double madFadeGainPrev = 1.0;
			double madFadeOffPrev = 0.0;
			double madSigmaQ = 0.0;
			CameraModel::Rect madPic{};
			bool madHasGuard = false;
			int madW = 0;
			int madH = 0;
			int madCw = 0;
			int madCh = 0;
			int madBitDepth = 10;
			float madScale = 2.0f;
			float noiseSigmaEst = 0.0f;
			float noiseSigmaCbEst = 0.0f;
			float noiseSigmaCrEst = 0.0f;
		};

		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11ComputeShader> csClear;
		ComPtr<ID3D11ComputeShader> csComputeMad;
		ComPtr<ID3D11ComputeShader> csComputeMadPacked;
		ComPtr<ID3D11ComputeShader> csResidualLuma;
		ComPtr<ID3D11ComputeShader> csResidualLumaTile;
		ComPtr<ID3D11ComputeShader> csResidualChroma;
		ComPtr<ID3D11ComputeShader> csResidualChromaPacked;
		ComPtr<ID3D11ComputeShader> csResidualChromaTile;
		ComPtr<ID3D11ComputeShader> csResidualChromaTilePacked;
		ComPtr<ID3D11ComputeShader> csResidualChromaTile16;
		ComPtr<ID3D11ComputeShader> csResidualChromaTile16Packed;
		ComPtr<ID3D11ComputeShader> csResidualChroma420Tile16;
		ComPtr<ID3D11ComputeShader> csResidualChroma420Tile16Packed;
		ComPtr<ID3D11ComputeShader> csResidualLumaTile16ActiveTiles;
		ComPtr<ID3D11ComputeShader> csResidualChromaTile16ActiveTiles;
		ComPtr<ID3D11ComputeShader> csResidualChromaTile16ActiveTilesPacked;
		ComPtr<ID3D11ComputeShader> csResidualChroma420Tile16ActiveTiles;
		ComPtr<ID3D11ComputeShader> csResidualChroma420Tile16ActiveTilesPacked;
		ComPtr<ID3D11ComputeShader> csResidualLumaActiveTiles;
		ComPtr<ID3D11ComputeShader> csResidualChromaActiveTiles;
		ComPtr<ID3D11ComputeShader> csResidualChromaActiveTilesPacked;
		ComPtr<ID3D11ComputeShader> csResidualDormant;
		ComPtr<ID3D11ComputeShader> csResidualDormantChroma;
		ComPtr<ID3D11ComputeShader> csResidualDormantChromaPacked;
		ComPtr<ID3D11ComputeShader> csCompact;
		bool packedShadersReady = false;
		ComPtr<ID3D11SamplerState> pointClampSampler;
		ComPtr<ID3D11Buffer> cbParams;
		ComPtr<ID3D11Buffer> compactBuf;
		ComPtr<ID3D11UnorderedAccessView> compactUav;
		ComPtr<ID3D11Buffer> noiseBuf;
		ComPtr<ID3D11UnorderedAccessView> noiseUav;
		ComPtr<ID3D11ShaderResourceView> noiseSrv;
		ComPtr<ID3D11Buffer> activeTileBuf;
		ComPtr<ID3D11ShaderResourceView> activeTileSrv;
		uint32_t activeTileBufCap = 0u;
		std::vector<GpuActiveTile> tileDedupScratch;

		ComPtr<ID3D11Texture2D> zMapTex;
		ComPtr<ID3D11UnorderedAccessView> zMapUav;
		ComPtr<ID3D11ShaderResourceView> zMapSrv;

		ComPtr<ID3D11Texture2D> cellGridTex;
		ComPtr<ID3D11UnorderedAccessView> cellGridUav;
		ComPtr<ID3D11ShaderResourceView> cellGridSrv;

		ComPtr<ID3D11ComputeShader> csSweptMask;
		ComPtr<ID3D11Buffer> cbSweptMask;
		ComPtr<ID3D11Texture2D> sweptMaskTex;
		ComPtr<ID3D11UnorderedAccessView> sweptMaskUav;
		ComPtr<ID3D11ShaderResourceView> sweptMaskSrv;
		int sweptMaskW = 0;
		int sweptMaskH = 0;
		bool sweptMaskActive = false;

		int allocW = 0;
		int allocH = 0;
		bool allocZMap = false;
		bool allocCellGrid = false;
		uint32_t compactCapacity = kMaxActiveCells;
		bool pendingCapacityUpgrade = false;
		uint32_t capacityUpgrades = 0;

		// Steady-frame MAD elision state (M5-A: refreshed on frame 0 / cut / config change / every kWindowAheadMax frames).
		bool madWarm = false;
		float madDiffVarY = 0.0f;
		float madDiffVarCb = 0.0f;
		float madDiffVarCr = 0.0f;
		uint32_t madNonZero = 0u;
		int madW = 0;
		int madH = 0;
		int madCw = 0;
		int madCh = 0;
		int madBitDepth = 10;
		float madScale = 2.0f;
		bool madHasChroma = false;
		bool madPackedChroma = false;
		bool madFadePrev = false;
		double madFadeGainPrev = 1.0;
		double madFadeOffPrev = 0.0;
		double madSigmaQ = 0.0;
		CameraModel::Rect madPic{};
		bool madHasGuard = false;
		uint64_t madLastFrameIndex = 0;
		uint64_t madLastSubmittedFrameIndex = 0;
		bool madHasSubmittedFrame = false;
		uint32_t madLastActiveCells = 0u;
		uint32_t madLastEvalCells = 0u;
		uint64_t madEpoch = 0;
		uint32_t framesSinceMad = 0u;
		uint32_t madReuseCount = 0u;

		void ResetMadState()
		{
			++madEpoch;
			madWarm = false;
			madDiffVarY = madDiffVarCb = madDiffVarCr = 0.0f;
			madNonZero = 0u;
			madW = madH = madCw = madCh = 0;
			madHasChroma = false;
			madPackedChroma = false;
			madFadeGainPrev = 1.0;
			madFadeOffPrev = 0.0;
			madSigmaQ = 0.0;
			madPic = CameraModel::Rect{};
			madHasSubmittedFrame = false;
			madLastActiveCells = 0u;
			madLastEvalCells = 0u;
			framesSinceMad = 0u;
		}

		RingSlot ring[kStagingRingSlots];
		int writeHead = 0;
		int readHead = 0;
		int pending = 0;
		uint32_t stagingDrops = 0u;
		uint32_t stagingDropsSinceLast = 0u;

		bool CreateCompactBuffer(ID3D11Device* dev, uint32_t newCap)
		{
			const UINT elemCount = newCap + 2u; // Slot 0 header + slot 1 MAD noise + [2..newCap+1] cells
			D3D11_BUFFER_DESC sbd = {};
			sbd.ByteWidth = elemCount * sizeof(GpuActiveCell);
			sbd.Usage = D3D11_USAGE_DEFAULT;
			sbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			sbd.StructureByteStride = sizeof(GpuActiveCell);
			ComPtr<ID3D11Buffer> newBuf;
			if (FAILED(dev->CreateBuffer(&sbd, nullptr, &newBuf)))
				return false;

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
			uavd.Format = DXGI_FORMAT_UNKNOWN;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavd.Buffer.FirstElement = 0;
			uavd.Buffer.NumElements = elemCount;
			ComPtr<ID3D11UnorderedAccessView> newUav;
			if (FAILED(dev->CreateUnorderedAccessView(newBuf.Get(), &uavd, &newUav)))
				return false;

			// D3D11 ref-counts old compactBuf for any in-flight CopyResource still reading it.
			compactBuf = newBuf;
			compactUav = newUav;
			compactCapacity = newCap;
			return true;
		}

		bool CreateStagingBuffer(ID3D11Device* dev, uint32_t newCap, ComPtr<ID3D11Buffer>& outStaging)
		{
			const UINT elemCount = newCap + 2u;
			D3D11_BUFFER_DESC stgDesc = {};
			stgDesc.ByteWidth = elemCount * sizeof(GpuActiveCell);
			stgDesc.Usage = D3D11_USAGE_STAGING;
			stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			stgDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			stgDesc.StructureByteStride = sizeof(GpuActiveCell);
			return SUCCEEDED(dev->CreateBuffer(&stgDesc, nullptr, &outStaging));
		}

		bool CreateCompactAndStaging(ID3D11Device* dev, uint32_t newCap)
		{
			ComPtr<ID3D11Buffer> newStaging[kStagingRingSlots];
			for (int i = 0; i < kStagingRingSlots; ++i)
			{
				if (!CreateStagingBuffer(dev, newCap, newStaging[i]))
					return false;
			}
			if (!CreateCompactBuffer(dev, newCap))
				return false;
			for (int i = 0; i < kStagingRingSlots; ++i)
			{
				ring[i].staging = newStaging[i];
				ring[i].stagingCap = newCap;
			}
			return true;
		}

		bool UpgradeIdleStagingSlots(ID3D11Device* dev)
		{
			for (int i = 0; i < kStagingRingSlots; ++i)
			{
				if (!ring[i].inFlight && ring[i].stagingCap < compactCapacity)
				{
					ComPtr<ID3D11Buffer> newStg;
					if (!CreateStagingBuffer(dev, compactCapacity, newStg))
						return false;
					ring[i].staging = newStg;
					ring[i].stagingCap = compactCapacity;
				}
			}
			return true;
		}

		bool EnsureActiveTileBuffer(ID3D11Device* dev)
		{
			if (activeTileBuf && activeTileSrv)
				return true;
			D3D11_BUFFER_DESC tbd = {};
			tbd.ByteWidth = kMaxActiveTilesHardCap * sizeof(GpuActiveTile);
			tbd.Usage = D3D11_USAGE_DYNAMIC;
			tbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			tbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			tbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			tbd.StructureByteStride = sizeof(GpuActiveTile);
			ComPtr<ID3D11Buffer> newBuf;
			if (FAILED(dev->CreateBuffer(&tbd, nullptr, &newBuf)))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC tsrvd = {};
			tsrvd.Format = DXGI_FORMAT_UNKNOWN;
			tsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			tsrvd.Buffer.FirstElement = 0;
			tsrvd.Buffer.NumElements = kMaxActiveTilesHardCap;
			ComPtr<ID3D11ShaderResourceView> newSrv;
			if (FAILED(dev->CreateShaderResourceView(newBuf.Get(), &tsrvd, &newSrv)))
				return false;
			activeTileBuf = newBuf;
			activeTileSrv = newSrv;
			activeTileBufCap = kMaxActiveTilesHardCap;
			return true;
		}

		size_t SweptMaskBytes() const
		{
			const size_t texBytes = (sweptMaskTex && sweptMaskW > 0 && sweptMaskH > 0)
				? (static_cast<size_t>(sweptMaskW) * static_cast<size_t>(sweptMaskH)) : 0u;
			const size_t cbBytes = cbSweptMask ? sizeof(SweptMaskCB) : 0u;
			return texBytes + cbBytes;
		}

		size_t ComputeActualVramBytes() const
		{
			const size_t sweptBytes = SweptMaskBytes();
			if (!cbParams)
				return sweptBytes;
			const size_t w = static_cast<size_t>(std::max(0, allocW));
			const size_t h = static_cast<size_t>(std::max(0, allocH));
			const size_t cellW = (w + static_cast<size_t>(kCellSizeHalfPx) - 1u) / static_cast<size_t>(kCellSizeHalfPx);
			const size_t cellH = (h + static_cast<size_t>(kCellSizeHalfPx) - 1u) / static_cast<size_t>(kCellSizeHalfPx);
			const size_t zMapBytes = allocZMap ? (w * h * 4u) : 0u;
			const size_t cellGridBytes = allocCellGrid ? (cellW * cellH * 16u) : 0u;
			const size_t compactBytes = static_cast<size_t>(compactCapacity + 2u) * sizeof(GpuActiveCell);
			size_t stagingBytes = 0;
			for (int i = 0; i < kStagingRingSlots; ++i)
				stagingBytes += static_cast<size_t>(ring[i].stagingCap + 2u) * sizeof(GpuActiveCell);
			const size_t tileBufBytes = activeTileBuf ? (static_cast<size_t>(activeTileBufCap) * sizeof(GpuActiveTile)) : 0u;
			return zMapBytes + cellGridBytes + compactBytes + stagingBytes + 16u + sizeof(GpuParamsCB) + tileBufBytes + sweptBytes;
		}

		void ReleaseFrameResources()
		{
			zMapSrv.Reset();
			zMapUav.Reset();
			zMapTex.Reset();
			cellGridSrv.Reset();
			cellGridUav.Reset();
			cellGridTex.Reset();
			allocW = 0;
			allocH = 0;
			allocZMap = false;
			allocCellGrid = false;
		}

		void ReleasePersistentBuffers()
		{
			for (int i = 0; i < kStagingRingSlots; ++i)
			{
				ring[i].staging.Reset();
				ring[i].eventQuery.Reset();
				ring[i].tsDisjoint.Reset();
				ring[i].tsStart.Reset();
				ring[i].tsAfterClearMad.Reset();
				ring[i].tsAfterWarpResidual.Reset();
				ring[i].tsEnd.Reset();
				ring[i].inFlight = false;
				ring[i].timingQueried = false;
				ring[i].stagingCap = kMaxActiveCells;
			}
			activeTileSrv.Reset();
			activeTileBuf.Reset();
			activeTileBufCap = 0u;
			tileDedupScratch.clear();
			noiseSrv.Reset();
			noiseUav.Reset();
			noiseBuf.Reset();
			compactUav.Reset();
			compactBuf.Reset();
			cbParams.Reset();
			writeHead = 0;
			readHead = 0;
			pending = 0;
			stagingDrops = 0u;
			stagingDropsSinceLast = 0u;
			compactCapacity = kMaxActiveCells;
			pendingCapacityUpgrade = false;
			capacityUpgrades = 0;
			ResetMadState();
			madReuseCount = 0u;
		}

		void ResetPackedShaders()
		{
			csResidualDormantChromaPacked.Reset();
			csResidualChromaActiveTilesPacked.Reset();
			csResidualChroma420Tile16ActiveTilesPacked.Reset();
			csResidualChromaTile16ActiveTilesPacked.Reset();
			csResidualChroma420Tile16Packed.Reset();
			csResidualChromaTile16Packed.Reset();
			csResidualChromaTilePacked.Reset();
			csResidualChromaPacked.Reset();
			csComputeMadPacked.Reset();
			packedShadersReady = false;
		}

		static bool CompileOrGetCachedCsBytecode(
			const char* sourceName,
			const char* src,
			size_t srcLen,
			const char* entry,
			const D3D_SHADER_MACRO* macros,
			std::vector<uint8_t>& outBytecode,
			std::string& outErr)
		{
			std::string key;
			key.reserve(128);
			key += sourceName;
			key += '|';
			key += entry;
			if (macros)
			{
				for (const D3D_SHADER_MACRO* m = macros; m->Name != nullptr; ++m)
				{
					key += '|';
					key += m->Name;
					key += '=';
					if (m->Definition)
						key += m->Definition;
				}
			}
			static std::mutex sCacheMu;
			static std::unordered_map<std::string, std::vector<uint8_t>> sCache;
			{
				std::lock_guard<std::mutex> lock(sCacheMu);
				auto it = sCache.find(key);
				if (it != sCache.end())
				{
					outBytecode = it->second;
					return true;
				}
			}
			ComPtr<ID3DBlob> code;
			ComPtr<ID3DBlob> err;
			const UINT compileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
			const HRESULT hr = D3DCompile(
				src,
				srcLen,
				sourceName,
				macros,
				nullptr,
				entry,
				"cs_5_0",
				compileFlags,
				0,
				&code,
				&err);
			if (FAILED(hr) || !code)
			{
				outErr = std::string("CS 5.0 compile failed for ") + entry;
				if (err && err->GetBufferPointer() && err->GetBufferSize() > 0)
				{
					outErr += ": ";
					outErr.append(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize());
				}
				return false;
			}
			const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
			outBytecode.assign(bytes, bytes + code->GetBufferSize());
			{
				std::lock_guard<std::mutex> lock(sCacheMu);
				sCache.emplace(std::move(key), outBytecode);
			}
			return true;
		}

		bool EnsurePackedChromaShaders(GpuFailure& outFail, std::string& outErr)
		{
			if (packedShadersReady)
				return true;
			if (!device)
			{
				outFail = GpuFailure::Unavailable;
				outErr = "null ID3D11Device for packed chroma shaders";
				return false;
			}
			const std::string hlslSrc = FastObjectGpuHlslSource();
			auto compileKernel = [&](const char* entry, const D3D_SHADER_MACRO* macros, ComPtr<ID3D11ComputeShader>& outShader) -> bool
			{
				std::vector<uint8_t> bytecode;
				std::string compileErr;
				if (!CompileOrGetCachedCsBytecode(
					"FastObjectGpu.hlsl",
					hlslSrc.c_str(),
					hlslSrc.size(),
					entry,
					macros,
					bytecode,
					compileErr))
				{
					outFail = GpuFailure::ShaderCompile;
					outErr = compileErr + " (packed chroma)";
					return false;
				}
				const HRESULT shr = device->CreateComputeShader(
					bytecode.data(),
					bytecode.size(),
					nullptr,
					&outShader);
				if (FAILED(shr) || !outShader)
				{
					outFail = GpuFailure::ResourceCreate;
					outErr = std::string("CreateComputeShader failed for ") + entry + " (packed chroma)";
					return false;
				}
				return true;
			};

			const D3D_SHADER_MACRO macrosMadPacked[] = {
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChromaPacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_DORMANT", "0" },
				{ "FAST_OBJ_TILE_FAST", "0" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChromaTilePacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_DORMANT", "0" },
				{ "FAST_OBJ_TILE_FAST", "1" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosDormantChromaPacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_DORMANT", "1" },
				{ "FAST_OBJ_TILE_FAST", "0" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChromaTile16Packed[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_TILE16", "1" },
				{ "FAST_OBJ_CHROMA_420", "0" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChroma420Tile16Packed[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_TILE16", "1" },
				{ "FAST_OBJ_CHROMA_420", "1" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChromaTile16ActiveTilesPacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_TILE16", "1" },
				{ "FAST_OBJ_CHROMA_420", "0" },
				{ "FAST_OBJ_ACTIVE_TILES", "1" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChroma420Tile16ActiveTilesPacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_TILE16", "1" },
				{ "FAST_OBJ_CHROMA_420", "1" },
				{ "FAST_OBJ_ACTIVE_TILES", "1" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};
			const D3D_SHADER_MACRO macrosChromaActiveTilesPacked[] = {
				{ "FAST_OBJ_HAS_CHROMA", "1" },
				{ "FAST_OBJ_DORMANT", "0" },
				{ "FAST_OBJ_TILE_FAST", "0" },
				{ "FAST_OBJ_ACTIVE_TILES", "1" },
				{ "FAST_OBJ_PACKED_CHROMA", "1" },
				{ nullptr, nullptr }
			};

			if (!compileKernel("CSComputeMadAndClear", macrosMadPacked, csComputeMadPacked) ||
				!compileKernel("CSResidualAndReduce", macrosChromaPacked, csResidualChromaPacked) ||
				!compileKernel("CSResidualAndReduce", macrosChromaTilePacked, csResidualChromaTilePacked) ||
				!compileKernel("CSResidualTile16", macrosChromaTile16Packed, csResidualChromaTile16Packed) ||
				!compileKernel("CSResidualTile16", macrosChroma420Tile16Packed, csResidualChroma420Tile16Packed) ||
				!compileKernel("CSResidualTile16", macrosChromaTile16ActiveTilesPacked, csResidualChromaTile16ActiveTilesPacked) ||
				!compileKernel("CSResidualTile16", macrosChroma420Tile16ActiveTilesPacked, csResidualChroma420Tile16ActiveTilesPacked) ||
				!compileKernel("CSResidualAndReduce", macrosChromaActiveTilesPacked, csResidualChromaActiveTilesPacked) ||
				!compileKernel("CSResidualAndReduce", macrosDormantChromaPacked, csResidualDormantChromaPacked))
			{
				ResetPackedShaders();
				return false;
			}
			packedShadersReady = true;
			return true;
		}

		void ReleaseSweptMask()
		{
			sweptMaskSrv.Reset();
			sweptMaskUav.Reset();
			sweptMaskTex.Reset();
			cbSweptMask.Reset();
			sweptMaskW = 0;
			sweptMaskH = 0;
			sweptMaskActive = false;
		}

		void ReleaseAll()
		{
			ReleaseFrameResources();
			ReleasePersistentBuffers();
			ReleaseSweptMask();
			csSweptMask.Reset();
			pointClampSampler.Reset();
			csCompact.Reset();
			ResetPackedShaders();
			csResidualDormantChroma.Reset();
			csResidualDormant.Reset();
			csResidualChromaActiveTiles.Reset();
			csResidualLumaActiveTiles.Reset();
			csResidualChroma420Tile16ActiveTiles.Reset();
			csResidualChromaTile16ActiveTiles.Reset();
			csResidualLumaTile16ActiveTiles.Reset();
			csResidualChroma420Tile16.Reset();
			csResidualChromaTile16.Reset();
			csResidualChromaTile.Reset();
			csResidualChroma.Reset();
			csResidualLumaTile.Reset();
			csResidualLuma.Reset();
			csComputeMad.Reset();
			csClear.Reset();
			device.Reset();
		}
	};

	FastObjectGpu::FastObjectGpu() : impl_(new Impl()) {}
	FastObjectGpu::~FastObjectGpu()
	{
		Release();
		delete impl_;
		impl_ = nullptr;
	}

	void FastObjectGpu::SetFailure(GpuFailure f, const std::string& msg)
	{
		lastFailure_ = f;
		lastError_ = msg;
	}

	void FastObjectGpu::Release()
	{
		if (impl_)
			impl_->ReleaseAll();
		ready_ = false;
		allocatedVramBytes_ = 0;
	}

	void FastObjectGpu::AbandonDevice()
	{
		Release();
	}

	bool FastObjectGpu::Init(ID3D11Device* device, std::string* why)
	{
		Release();
		lastFailure_ = GpuFailure::None;
		lastError_.clear();

		if (!device)
		{
			SetFailure(GpuFailure::Unavailable, "null ID3D11Device");
			if (why) *why = lastError_;
			return false;
		}
		if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
		{
			SetFailure(GpuFailure::Unavailable, "device below D3D_FEATURE_LEVEL_11_0 (CS 5.0 required)");
			if (why) *why = lastError_;
			return false;
		}

		impl_->device = device;

		const std::string hlslSrc = FastObjectGpuHlslSource();
		auto compileKernel = [&](const char* entry, const D3D_SHADER_MACRO* macros, ComPtr<ID3D11ComputeShader>& outShader) -> bool
		{
			std::vector<uint8_t> bytecode;
			std::string compileErr;
			if (!Impl::CompileOrGetCachedCsBytecode(
				"FastObjectGpu.hlsl",
				hlslSrc.c_str(),
				hlslSrc.size(),
				entry,
				macros,
				bytecode,
				compileErr))
			{
				SetFailure(GpuFailure::ShaderCompile, compileErr);
				return false;
			}
			const HRESULT shr = device->CreateComputeShader(
				bytecode.data(),
				bytecode.size(),
				nullptr,
				&outShader);
			if (FAILED(shr) || !outShader)
			{
				SetFailure(GpuFailure::ResourceCreate, std::string("CreateComputeShader failed for ") + entry);
				return false;
			}
			return true;
		};

		const D3D_SHADER_MACRO macrosLuma[] = {
			{ "FAST_OBJ_HAS_CHROMA", "0" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosLumaTile[] = {
			{ "FAST_OBJ_HAS_CHROMA", "0" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChroma[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChromaTile[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosDormant[] = {
			{ "FAST_OBJ_HAS_CHROMA", "0" },
			{ "FAST_OBJ_DORMANT", "1" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosDormantChroma[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_DORMANT", "1" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChromaTile16[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_TILE16", "1" },
			{ "FAST_OBJ_CHROMA_420", "0" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChroma420Tile16[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_TILE16", "1" },
			{ "FAST_OBJ_CHROMA_420", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosLumaTile16ActiveTiles[] = {
			{ "FAST_OBJ_HAS_CHROMA", "0" },
			{ "FAST_OBJ_TILE16", "1" },
			{ "FAST_OBJ_CHROMA_420", "0" },
			{ "FAST_OBJ_ACTIVE_TILES", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChromaTile16ActiveTiles[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_TILE16", "1" },
			{ "FAST_OBJ_CHROMA_420", "0" },
			{ "FAST_OBJ_ACTIVE_TILES", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChroma420Tile16ActiveTiles[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_TILE16", "1" },
			{ "FAST_OBJ_CHROMA_420", "1" },
			{ "FAST_OBJ_ACTIVE_TILES", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosLumaActiveTiles[] = {
			{ "FAST_OBJ_HAS_CHROMA", "0" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ "FAST_OBJ_ACTIVE_TILES", "1" },
			{ nullptr, nullptr }
		};
		const D3D_SHADER_MACRO macrosChromaActiveTiles[] = {
			{ "FAST_OBJ_HAS_CHROMA", "1" },
			{ "FAST_OBJ_DORMANT", "0" },
			{ "FAST_OBJ_TILE_FAST", "0" },
			{ "FAST_OBJ_ACTIVE_TILES", "1" },
			{ nullptr, nullptr }
		};

		// Note: the 9 packed semi-planar RG chroma (FAST_OBJ_PACKED_CHROMA=1) permutations are compiled lazily on first
		// packed-chroma Submit() via EnsurePackedChromaShaders() so Init() stays fast for planar/luma-only callers.
		if (!compileKernel("CSClearHeader", nullptr, impl_->csClear) ||
			!compileKernel("CSComputeMadAndClear", nullptr, impl_->csComputeMad) ||
			!compileKernel("CSResidualAndReduce", macrosLuma, impl_->csResidualLuma) ||
			!compileKernel("CSResidualAndReduce", macrosLumaTile, impl_->csResidualLumaTile) ||
			!compileKernel("CSResidualAndReduce", macrosChroma, impl_->csResidualChroma) ||
			!compileKernel("CSResidualAndReduce", macrosChromaTile, impl_->csResidualChromaTile) ||
			!compileKernel("CSResidualTile16", macrosChromaTile16, impl_->csResidualChromaTile16) ||
			!compileKernel("CSResidualTile16", macrosChroma420Tile16, impl_->csResidualChroma420Tile16) ||
			!compileKernel("CSResidualTile16", macrosLumaTile16ActiveTiles, impl_->csResidualLumaTile16ActiveTiles) ||
			!compileKernel("CSResidualTile16", macrosChromaTile16ActiveTiles, impl_->csResidualChromaTile16ActiveTiles) ||
			!compileKernel("CSResidualTile16", macrosChroma420Tile16ActiveTiles, impl_->csResidualChroma420Tile16ActiveTiles) ||
			!compileKernel("CSResidualAndReduce", macrosLumaActiveTiles, impl_->csResidualLumaActiveTiles) ||
			!compileKernel("CSResidualAndReduce", macrosChromaActiveTiles, impl_->csResidualChromaActiveTiles) ||
			!compileKernel("CSResidualAndReduce", macrosDormant, impl_->csResidualDormant) ||
			!compileKernel("CSResidualAndReduce", macrosDormantChroma, impl_->csResidualDormantChroma) ||
			!compileKernel("CSCompactActiveCells", nullptr, impl_->csCompact))
		{
			Release();
			if (why) *why = lastError_;
			return false;
		}

		{
			std::vector<uint8_t> smBytecode;
			std::string smErr;
			if (!Impl::CompileOrGetCachedCsBytecode(
				"FastObjectSweptMask.hlsl",
				kFastObjectSweptMaskHlsl,
				std::strlen(kFastObjectSweptMaskHlsl),
				"CSBuildFastObjectSweptMask",
				nullptr,
				smBytecode,
				smErr))
			{
				SetFailure(GpuFailure::ShaderCompile, smErr);
				Release();
				if (why) *why = lastError_;
				return false;
			}
			if (FAILED(device->CreateComputeShader(
				smBytecode.data(), smBytecode.size(), nullptr, &impl_->csSweptMask)) || !impl_->csSweptMask)
			{
				SetFailure(GpuFailure::ResourceCreate, "CreateComputeShader failed for CSBuildFastObjectSweptMask");
				Release();
				if (why) *why = lastError_;
				return false;
			}
		}

		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, &impl_->pointClampSampler)))
		{
			SetFailure(GpuFailure::ResourceCreate, "CreateSamplerState(pointClamp) failed");
			Release();
			if (why) *why = lastError_;
			return false;
		}

		// Note: frame-sized UAVs and staging buffers are deferred until first enabled Submit (0 VRAM when OFF!).
		ready_ = true;
		return true;
	}

	bool FastObjectGpu::EnsureFrameResources(int width, int height, bool writeZMap, bool writeCellGrid)
	{
		if (!ready_ || !impl_->device || width <= 0 || height <= 0)
			return false;

		ID3D11Device* dev = impl_->device.Get();

		// Allocate constant buffer, 4,128-byte compact RWStructuredBuffer, 16-byte MAD noise buffer, and 3-slot staging ring once.
		// Atomic cleanup on any partial creation failure (HIGH-3).
		if (!impl_->cbParams)
		{
			auto failPersistent = [&](const char* msg) -> bool
			{
				impl_->ReleaseFrameResources();
				impl_->ReleasePersistentBuffers();
				allocatedVramBytes_ = 0;
				SetFailure(GpuFailure::ResourceCreate, msg);
				return false;
			};

			D3D11_BUFFER_DESC cbd = {};
			cbd.ByteWidth = sizeof(GpuParamsCB);
			cbd.Usage = D3D11_USAGE_DYNAMIC;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(dev->CreateBuffer(&cbd, nullptr, &impl_->cbParams)))
				return failPersistent("CreateBuffer(cbParams) failed");

			if (!impl_->CreateCompactAndStaging(dev, impl_->compactCapacity))
				return failPersistent("CreateCompactAndStaging failed");

			D3D11_BUFFER_DESC nbd = {};
			nbd.ByteWidth = 16u;
			nbd.Usage = D3D11_USAGE_DEFAULT;
			nbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			nbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			nbd.StructureByteStride = 4u;
			D3D11_UNORDERED_ACCESS_VIEW_DESC nuavd = {};
			nuavd.Format = DXGI_FORMAT_UNKNOWN;
			nuavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			nuavd.Buffer.FirstElement = 0;
			nuavd.Buffer.NumElements = 4u;
			D3D11_SHADER_RESOURCE_VIEW_DESC nsrvd = {};
			nsrvd.Format = DXGI_FORMAT_UNKNOWN;
			nsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			nsrvd.Buffer.FirstElement = 0;
			nsrvd.Buffer.NumElements = 4u;
			if (FAILED(dev->CreateBuffer(&nbd, nullptr, &impl_->noiseBuf)) ||
				FAILED(dev->CreateUnorderedAccessView(impl_->noiseBuf.Get(), &nuavd, &impl_->noiseUav)) ||
				FAILED(dev->CreateShaderResourceView(impl_->noiseBuf.Get(), &nsrvd, &impl_->noiseSrv)))
			{
				return failPersistent("CreateBuffer/Views(noiseBuf) failed");
			}

			D3D11_QUERY_DESC evDesc = {};
			evDesc.Query = D3D11_QUERY_EVENT;
			D3D11_QUERY_DESC disjDesc = {};
			disjDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
			D3D11_QUERY_DESC tsDesc = {};
			tsDesc.Query = D3D11_QUERY_TIMESTAMP;

			for (int i = 0; i < kStagingRingSlots; ++i)
			{
				if (FAILED(dev->CreateQuery(&evDesc, &impl_->ring[i].eventQuery)) ||
					FAILED(dev->CreateQuery(&disjDesc, &impl_->ring[i].tsDisjoint)) ||
					FAILED(dev->CreateQuery(&tsDesc, &impl_->ring[i].tsStart)) ||
					FAILED(dev->CreateQuery(&tsDesc, &impl_->ring[i].tsAfterClearMad)) ||
					FAILED(dev->CreateQuery(&tsDesc, &impl_->ring[i].tsAfterWarpResidual)) ||
					FAILED(dev->CreateQuery(&tsDesc, &impl_->ring[i].tsEnd)))
				{
					return failPersistent("CreateQuery(stagingRing) failed");
				}
			}
		}

		// Lazily upgrade compactBuf immediately (never gated on pending == 0 so steady-state 3-slot async
		// pipelining never deadlocks; D3D11 ref-counts old compactBuf for in-flight CopyResource sources).
		// CapacityUpgradeCount increments ONCE when the actual upgrade executes (PROD-H1).
		if (impl_->pendingCapacityUpgrade && impl_->compactCapacity < kMaxActiveCellsCeiling)
		{
			if (!impl_->CreateCompactBuffer(dev, kMaxActiveCellsCeiling))
			{
				SetFailure(GpuFailure::ResourceCreate, "CreateCompactBuffer(expanded 2048) failed");
				return false;
			}
			impl_->pendingCapacityUpgrade = false;
			++impl_->capacityUpgrades;
		}
		if (!impl_->UpgradeIdleStagingSlots(dev))
		{
			allocatedVramBytes_ = impl_->ComputeActualVramBytes();
			SetFailure(GpuFailure::ResourceCreate, "UpgradeIdleStagingSlots(expanded 2048) failed");
			return false;
		}

		if (impl_->allocW == width && impl_->allocH == height &&
			impl_->allocZMap == writeZMap && impl_->allocCellGrid == writeCellGrid)
		{
			allocatedVramBytes_ = impl_->ComputeActualVramBytes();
			return true;
		}

		impl_->ReleaseFrameResources();

		const int cellW = (width + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		const int cellH = (height + kCellSizeHalfPx - 1) / kCellSizeHalfPx;

		if (writeZMap)
		{
			D3D11_TEXTURE2D_DESC zd = {};
			zd.Width = static_cast<UINT>(width);
			zd.Height = static_cast<UINT>(height);
			zd.MipLevels = 1;
			zd.ArraySize = 1;
			zd.Format = DXGI_FORMAT_R32_FLOAT;
			zd.SampleDesc.Count = 1;
			zd.Usage = D3D11_USAGE_DEFAULT;
			zd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(dev->CreateTexture2D(&zd, nullptr, &impl_->zMapTex)) ||
				FAILED(dev->CreateUnorderedAccessView(impl_->zMapTex.Get(), nullptr, &impl_->zMapUav)) ||
				FAILED(dev->CreateShaderResourceView(impl_->zMapTex.Get(), nullptr, &impl_->zMapSrv)))
			{
				impl_->ReleaseFrameResources();
				allocatedVramBytes_ = impl_->ComputeActualVramBytes();
				SetFailure(GpuFailure::ResourceCreate, "CreateTexture2D(zMap) failed");
				return false;
			}
		}

		if (writeCellGrid)
		{
			D3D11_TEXTURE2D_DESC cd = {};
			cd.Width = static_cast<UINT>(cellW);
			cd.Height = static_cast<UINT>(cellH);
			cd.MipLevels = 1;
			cd.ArraySize = 1;
			cd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			cd.SampleDesc.Count = 1;
			cd.Usage = D3D11_USAGE_DEFAULT;
			cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(dev->CreateTexture2D(&cd, nullptr, &impl_->cellGridTex)) ||
				FAILED(dev->CreateUnorderedAccessView(impl_->cellGridTex.Get(), nullptr, &impl_->cellGridUav)) ||
				FAILED(dev->CreateShaderResourceView(impl_->cellGridTex.Get(), nullptr, &impl_->cellGridSrv)))
			{
				impl_->ReleaseFrameResources();
				allocatedVramBytes_ = impl_->ComputeActualVramBytes();
				SetFailure(GpuFailure::ResourceCreate, "CreateTexture2D(cellGrid) failed");
				return false;
			}
		}

		impl_->allocW = width;
		impl_->allocH = height;
		impl_->allocZMap = writeZMap;
		impl_->allocCellGrid = writeCellGrid;
		allocatedVramBytes_ = impl_->ComputeActualVramBytes();
		return true;
	}

	bool FastObjectGpu::Submit(
		ID3D11DeviceContext* context,
		const Config& cfg,
		const GpuResidualInput& in,
		uint64_t frameIndex,
		uint64_t submissionToken)
	{
		// Zero-cost OFF / OriginalPathway invariant: 0 allocations, 0 dispatches, 0 VRAM.
		if (!cfg.enabled || cfg.originalPathway)
			return false;

		if (!ready_ || !context)
		{
			SetFailure(GpuFailure::Unavailable, "FastObjectGpu not initialized or null context");
			return false;
		}
		// Normal operational abstentions (scene cut/flash or unusable camera) are NOT GPU failures (LOW-1).
		if (in.sceneDiscontinuity)
			impl_->ResetMadState();
		if (in.sceneDiscontinuity || !in.camPrevUsable || !in.camNextUsable)
		{
			lastFailure_ = GpuFailure::None;
			lastError_.clear();
			return false;
		}
		if (!in.lumaPrevSrv || !in.lumaCurSrv || !in.lumaNextSrv ||
			in.width <= 0 || in.height <= 0 || !(in.sourceScale > 0.0f))
		{
			SetFailure(GpuFailure::InvalidInput, "missing luma SRVs or non-positive dimensions");
			return false;
		}
		if (!in.dormantCoarseMode && in.activeTileCount > 0u && in.activeTiles == nullptr)
		{
			SetFailure(GpuFailure::InvalidInput, "activeTileCount > 0 with null activeTiles pointer");
			return false;
		}

		const bool anyPlanarChroma =
			in.cbPrevSrv != nullptr || in.cbCurSrv != nullptr || in.cbNextSrv != nullptr ||
			in.crPrevSrv != nullptr || in.crCurSrv != nullptr || in.crNextSrv != nullptr;
		const bool allPlanarChroma =
			in.cbPrevSrv != nullptr && in.cbCurSrv != nullptr && in.cbNextSrv != nullptr &&
			in.crPrevSrv != nullptr && in.crCurSrv != nullptr && in.crNextSrv != nullptr;
		const bool anyPackedChroma =
			in.cbCrPrevSrv != nullptr || in.cbCrCurSrv != nullptr || in.cbCrNextSrv != nullptr;
		const bool allPackedChroma =
			in.cbCrPrevSrv != nullptr && in.cbCrCurSrv != nullptr && in.cbCrNextSrv != nullptr;

		if (!std::isfinite(in.packedChromaNeutral) || in.packedChromaNeutral < 0.0f || in.packedChromaNeutral > 1.0f)
		{
			SetFailure(GpuFailure::InvalidInput, "packedChromaNeutral must be finite and within [0, 1]");
			return false;
		}

		if (!in.forceLumaOnly && cfg.enableChromaResidual)
		{
			if (anyPackedChroma && !allPackedChroma)
			{
				SetFailure(GpuFailure::InvalidInput, "incomplete packed cbCr SRV triplet (all 3 prev/cur/next required)");
				return false;
			}
			if (anyPackedChroma && anyPlanarChroma)
			{
				SetFailure(GpuFailure::InvalidInput, "ambiguous chroma SRVs: supply either packed cbCr or planar cb/cr, not both");
				return false;
			}
			if (allPackedChroma)
			{
				auto isTwoChannelChromaSrv = [](ID3D11ShaderResourceView* srv) -> bool
				{
					DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
					PackedChromaEncoding enc = PackedChromaEncoding::None;
					float neutral = 0.5f;
					size_t texelBytes = 0u;
					UINT mip = 0u;
					return InspectPackedChromaSrv(srv, fmt, enc, neutral, texelBytes, mip);
				};
				if (!isTwoChannelChromaSrv(in.cbCrPrevSrv) ||
					!isTwoChannelChromaSrv(in.cbCrCurSrv) ||
					!isTwoChannelChromaSrv(in.cbCrNextSrv))
				{
					SetFailure(GpuFailure::InvalidInput, "packed cbCr SRV must be a 2-channel Texture2D format (R8G8/R16G16 UNORM/SNORM/FLOAT or R32G32_FLOAT)");
					return false;
				}
			}
		}

		bool invPrevOk = false;
		const CameraModel::Params mapToPrev = InvertHomography(in.camPrevToCur, &invPrevOk);
		if (!invPrevOk)
		{
			SetFailure(GpuFailure::InvalidInput, "singular camPrevToCur homography");
			return false;
		}

		CameraModel::Params mapToNext = in.camCurToNext;
		uint32_t abstain = AbstainReason::None;
		if (in.causalTwoBack)
		{
			bool compOk = false;
			const CameraModel::Params hPrev2ToCur = ComposeHomography(in.camPrevToCur, in.camCurToNext, &compOk);
			bool inv2Ok = false;
			if (compOk)
				mapToNext = InvertHomography(hPrev2ToCur, &inv2Ok);
			if (!compOk || !inv2Ok)
			{
				SetFailure(GpuFailure::InvalidInput, "singular causal two-back homography");
				return false;
			}
			abstain |= AbstainReason::CausalNoLookAhead;
		}

		const bool wantZMap = in.writeZMap && !in.dormantCoarseMode;
		const bool wantCellGrid = in.writeCellGrid;
		if (!EnsureFrameResources(in.width, in.height, wantZMap, wantCellGrid))
			return false;

		// Refuse cleanly when all 3 staging slots are still in flight rather than silently dropping/overwriting
		// an unretired slot (Rule 4: visible counter + GpuReadbackResult flag + explicit failure).
		if (impl_->pending >= kStagingRingSlots)
		{
			++impl_->stagingDrops;
			++impl_->stagingDropsSinceLast;
			SetFailure(GpuFailure::StagingFull, "3-slot staging ring full; collect in-flight readbacks before submitting");
			return false;
		}

		const uint32_t stride = in.dormantCoarseMode ? 2u : 1u;
		const uint32_t effW = (static_cast<uint32_t>(in.width) + stride - 1u) / stride;
		const uint32_t effH = (static_cast<uint32_t>(in.height) + stride - 1u) / stride;
		const uint32_t outCellW = (effW + static_cast<uint32_t>(kCellSizeHalfPx) - 1u) / static_cast<uint32_t>(kCellSizeHalfPx);
		const uint32_t outCellH = (effH + static_cast<uint32_t>(kCellSizeHalfPx) - 1u) / static_cast<uint32_t>(kCellSizeHalfPx);

		bool hasChroma = !in.forceLumaOnly && cfg.enableChromaResidual && (allPlanarChroma || allPackedChroma);
		bool packedChroma = hasChroma && allPackedChroma;

		// M9: Tile-only ACTIVE dispatch (non-overlapping 64x64 tiles snapped to 64, locked balls prioritized first).
		// Deduplicate and cap BEFORE MAD & shader selection so luma-only active tile sets skip chroma MAD & chroma shaders!
		const bool wantTileOnlyActive = !in.dormantCoarseMode && in.activeTiles != nullptr && in.activeTileCount > 0u;
		uint32_t dispatchedTileCount = 0u;
		uint32_t effTileCap = 0u;
		uint32_t tilesDroppedCap = 0u;
		bool activeTilesCapped = false;
		if (wantTileOnlyActive)
		{
			effTileCap = std::max<uint32_t>(1u, std::min<uint32_t>(
				(in.activeTileCap > 0u ? in.activeTileCap : cfg.activeTileCap), kMaxActiveTilesHardCap));
			impl_->tileDedupScratch.clear();
			for (uint32_t ti = 0u; ti < in.activeTileCount; ++ti)
			{
				const GpuActiveTile& src = in.activeTiles[ti];
				if (src.originX >= static_cast<uint32_t>(in.width) || src.originY >= static_cast<uint32_t>(in.height))
					continue;
				const uint32_t tx = (src.originX / static_cast<uint32_t>(kActiveTileSamples)) * static_cast<uint32_t>(kActiveTileSamples);
				const uint32_t ty = (src.originY / static_cast<uint32_t>(kActiveTileSamples)) * static_cast<uint32_t>(kActiveTileSamples);
				bool merged = false;
				for (GpuActiveTile& existing : impl_->tileDedupScratch)
				{
					if (existing.originX == tx && existing.originY == ty)
					{
						if (src.priority < existing.priority)
							existing.priority = src.priority;
						if (hasChroma)
							existing.flags |= (src.flags & 1u);
						merged = true;
						break;
					}
				}
				if (!merged)
				{
					GpuActiveTile t;
					t.originX = tx;
					t.originY = ty;
					t.flags = hasChroma ? (src.flags & 1u) : 0u;
					t.priority = src.priority;
					impl_->tileDedupScratch.push_back(t);
				}
			}
			std::stable_sort(impl_->tileDedupScratch.begin(), impl_->tileDedupScratch.end(),
				[](const GpuActiveTile& a, const GpuActiveTile& b) { return a.priority < b.priority; });
			const uint32_t uniqueCount = static_cast<uint32_t>(impl_->tileDedupScratch.size());
			const uint32_t callerPreDropped = (in.totalRequestedTiles > in.activeTileCount)
				? (in.totalRequestedTiles - in.activeTileCount) : 0u;
			const uint32_t requested = uniqueCount + callerPreDropped;
			dispatchedTileCount = std::min<uint32_t>(uniqueCount, effTileCap);
			tilesDroppedCap = (requested > dispatchedTileCount) ? (requested - dispatchedTileCount) : 0u;
			activeTilesCapped = (tilesDroppedCap > 0u);
			if (dispatchedTileCount > 0u)
			{
				bool anyTileChroma = false;
				for (uint32_t ti = 0u; ti < dispatchedTileCount; ++ti)
				{
					if ((impl_->tileDedupScratch[ti].flags & 1u) != 0u)
					{
						anyTileChroma = true;
						break;
					}
				}
				if (!anyTileChroma)
				{
					hasChroma = false;
					packedChroma = false;
				}
				if (!impl_->EnsureActiveTileBuffer(impl_->device.Get()))
				{
					SetFailure(GpuFailure::ResourceCreate, "CreateBuffer/SRV(activeTileBuf) failed");
					return false;
				}
				allocatedVramBytes_ = impl_->ComputeActualVramBytes();
				D3D11_MAPPED_SUBRESOURCE tmapped = {};
				const HRESULT tileMapHr = context->Map(impl_->activeTileBuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &tmapped);
				if (FAILED(tileMapHr) || !tmapped.pData)
				{
					if (SUCCEEDED(tileMapHr))
						context->Unmap(impl_->activeTileBuf.Get(), 0);
					SetFailure(GpuFailure::ResourceCreate, "Map(activeTileBuf) failed");
					return false;
				}
				std::memcpy(tmapped.pData, impl_->tileDedupScratch.data(), static_cast<size_t>(dispatchedTileCount) * sizeof(GpuActiveTile));
				context->Unmap(impl_->activeTileBuf.Get(), 0);
			}
			else
			{
				hasChroma = false;
				packedChroma = false;
			}
		}

		if (packedChroma && !impl_->packedShadersReady)
		{
			GpuFailure pFail = GpuFailure::None;
			std::string pErr;
			if (!impl_->EnsurePackedChromaShaders(pFail, pErr))
			{
				SetFailure(pFail, pErr);
				return false;
			}
		}

		const int chromaW = (hasChroma && in.chromaWidth > 0) ? in.chromaWidth : in.width;
		const int chromaH = (hasChroma && in.chromaHeight > 0) ? in.chromaHeight : in.height;
		const bool subsampledChroma = hasChroma && (chromaW != in.width || chromaH != in.height);
		const bool exactHalfChroma420 = hasChroma && (chromaW * 2 == in.width && chromaH * 2 == in.height);
		const bool hasGrain = (in.grainVarSrv != nullptr && in.grainGridW > 0 && in.grainGridH > 0 && in.grainBlockSrcPx > 0.0);
		const bool hasGuard = (in.guardMapSrv != nullptr && in.guardGridW > 0 && in.guardGridH > 0 && in.guardBlockSrcPx > 0.0);

		const double scale = static_cast<double>(in.sourceScale);
		CameraModel::Rect pic = in.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * scale));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * scale));
		}

		const double sigmaQ = cfg.QuantizationSigma();
		const double twoSigmaQ2 = 2.0 * sigmaQ * sigmaQ;
		const bool wantMadLuma = (!hasGrain && in.uniformGrainSigma < 0.0);
		const bool wantMadChroma = (hasChroma && !hasGrain && in.uniformChromaGrainSigma < 0.0 && in.uniformGrainSigma < 0.0);

		// M5-A steady-frame MAD elision (Rule 4 visible): elides CSComputeMadAndClear on steady non-cut frames
		// when opted in via cfg.enableSteadyMadReuse || in.allowSteadyMadReuse, refreshing every kSteadyMadRefreshSec of measured
		// time (audit M4; ring-capped at kWindowAheadMax frames; unknown dt -> never reused)
		// (or immediately on any dim/fade/quant/pic/monotonicity change [M5-AUD-L1] or active-cell spike [M6-1]).
		const bool allowSteadyReuse = (cfg.enableSteadyMadReuse || in.allowSteadyMadReuse);
		const bool sameFadeRamp = (!in.fadePrev) ||
			(impl_->madFadeGainPrev == in.fadeGainPrev && impl_->madFadeOffPrev == in.fadeOffsetPrev);
		const bool samePic = (impl_->madPic.left == pic.left && impl_->madPic.top == pic.top &&
			impl_->madPic.right == pic.right && impl_->madPic.bottom == pic.bottom);
		const bool monotonicSubmit = !impl_->madHasSubmittedFrame || (frameIndex > impl_->madLastSubmittedFrameIndex);
		const bool reuseSteadyMad = wantMadLuma && allowSteadyReuse && impl_->madWarm &&
			impl_->madW == in.width && impl_->madH == in.height &&
			impl_->madCw == chromaW && impl_->madCh == chromaH &&
			impl_->madHasChroma == wantMadChroma &&
			impl_->madPackedChroma == (wantMadChroma && packedChroma) &&
			impl_->madFadePrev == in.fadePrev && sameFadeRamp &&
			impl_->madHasGuard == hasGuard &&
			impl_->madBitDepth == cfg.lumaBitDepth &&
			impl_->madSigmaQ == sigmaQ &&
			impl_->madScale == in.sourceScale &&
			samePic &&
			frameIndex > impl_->madLastFrameIndex &&
			monotonicSubmit &&
			impl_->framesSinceMad < FramesForSeconds(kSteadyMadRefreshSec, in.dtFromPrevSec, 1u, static_cast<uint32_t>(kWindowAheadMax));
		const bool needMadLuma = wantMadLuma && !reuseSteadyMad;
		const bool needMadChroma = wantMadChroma && !reuseSteadyMad;

		const double grainSig = std::fmax(0.0, in.uniformGrainSigma);
		double baseDiffVarLuma = 2.0 * grainSig * grainSig + twoSigmaQ2;
		const double cGrainSig = (in.uniformChromaGrainSigma >= 0.0) ? in.uniformChromaGrainSigma : grainSig;
		double baseDiffVarCb = 2.0 * cGrainSig * cGrainSig + twoSigmaQ2;
		double baseDiffVarCr = baseDiffVarCb;
		if (reuseSteadyMad)
		{
			baseDiffVarLuma = std::fmax(static_cast<double>(impl_->madDiffVarY), twoSigmaQ2);
			baseDiffVarCb = wantMadChroma ? std::fmax(static_cast<double>(impl_->madDiffVarCb), twoSigmaQ2) : baseDiffVarCb;
			baseDiffVarCr = wantMadChroma ? std::fmax(static_cast<double>(impl_->madDiffVarCr), twoSigmaQ2) : baseDiffVarCr;
		}

		const bool enableDirStreak = cfg.enableDirectionalStreakFilter && !in.dormantCoarseMode;
		const double streakSampleSigma = cfg.seedSigma / static_cast<double>(kCellSizeHalfPx);
		const double streakChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(streakSampleSigma) : 0.0;
		const double quadSeedSigma = BonferroniSigmaForTrials(cfg.seedSigma, kSubQuadCount);
		const double quadSampleSigma = quadSeedSigma / static_cast<double>(kSubQuadSizeHalfPx);
		const double seedChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(cfg.seedSigma) : 0.0;
		const double growChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(cfg.growSigma) : 0.0;
		const double quadSeedChi2Dof3 = hasChroma
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(cfg.seedSigma) / static_cast<double>(kSubQuadCount))
			: 0.0;
		const double dirLineSeedSigma = enableDirStreak
			? BonferroniSigmaForTrials(cfg.seedSigma, kCombinedSubCellFilterTrials)
			: 0.0;
		const double dirLineSeedChi2Dof3 = (enableDirStreak && hasChroma)
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(cfg.seedSigma) / static_cast<double>(kCombinedSubCellFilterTrials))
			: 0.0;
		const uint32_t effectiveCap = EffectiveMaxActiveCells(cfg, ActivePictureCellCount(pic, scale));
		const uint32_t maxCap = (std::min)(effectiveCap, impl_->compactCapacity);

		float grainOriginXf = 0.0f;
		float grainOriginYf = 0.0f;
		if (hasGrain)
		{
			GrainOriginPrivateTag tag{};
			UINT tagBytes = static_cast<UINT>(sizeof(tag));
			if (SUCCEEDED(in.grainVarSrv->GetPrivateData(kGrainOriginPrivateGuid, &tagBytes, &tag)) &&
				tagBytes == static_cast<UINT>(sizeof(tag)) &&
				std::isfinite(tag.originSrcX) && std::isfinite(tag.originSrcY))
			{
				grainOriginXf = static_cast<float>(tag.originSrcX);
				grainOriginYf = static_cast<float>(tag.originSrcY);
			}
			else if (!in.picture.Empty())
			{
				const int fullSrcW = static_cast<int>(std::lround(static_cast<double>(in.width) * scale));
				const int fullSrcH = static_cast<int>(std::lround(static_cast<double>(in.height) * scale));
				const int blockInt = (std::max)(1, static_cast<int>(std::lround(in.grainBlockSrcPx)));
				const int fullGw = (fullSrcW + blockInt - 1) / blockInt;
				const int fullGh = (fullSrcH + blockInt - 1) / blockInt;
				const int cropGw = (pic.Width() + blockInt - 1) / blockInt;
				const int cropGh = (pic.Height() + blockInt - 1) / blockInt;
				if (in.grainGridW == cropGw && in.grainGridH == cropGh &&
					(in.grainGridW != fullGw || in.grainGridH != fullGh))
				{
					grainOriginXf = static_cast<float>((std::max)(0, pic.left));
					grainOriginYf = static_cast<float>((std::max)(0, pic.top));
				}
			}
		}

		GpuParamsCB cb = {};
		cb.dims[0] = static_cast<uint32_t>(in.width);
		cb.dims[1] = static_cast<uint32_t>(in.height);
		cb.dims[2] = static_cast<uint32_t>(chromaW);
		cb.dims[3] = static_cast<uint32_t>(chromaH);
		cb.flags[0] = hasChroma ? 1u : 0u;
		cb.flags[1] = hasGrain ? 1u : 0u;
		cb.flags[2] = hasGuard ? 1u : 0u;
		cb.flags[3] = (in.dormantCoarseMode ? 1u : 0u) |
			(wantZMap ? 2u : 0u) |
			(in.fadePrev ? 4u : 0u) |
			(in.fadeNext ? 8u : 0u) |
			(wantCellGrid ? 16u : 0u) |
			(needMadLuma ? 32u : 0u) |
			(needMadChroma ? 64u : 0u) |
			(reuseSteadyMad ? 128u : 0u) |
			(subsampledChroma ? 256u : 0u) |
			(enableDirStreak ? 512u : 0u);
		cb.grids[0] = hasGrain ? static_cast<uint32_t>(in.grainGridW) : 1u;
		cb.grids[1] = hasGrain ? static_cast<uint32_t>(in.grainGridH) : 1u;
		cb.grids[2] = hasGuard ? static_cast<uint32_t>(in.guardGridW) : 1u;
		cb.grids[3] = hasGuard ? static_cast<uint32_t>(in.guardGridH) : 1u;
		cb.limits[0] = maxCap;
		cb.limits[1] = stride;
		cb.limits[2] = outCellW;
		cb.limits[3] = outCellH;

		cb.picRect[0] = static_cast<float>(pic.left);
		cb.picRect[1] = static_cast<float>(pic.top);
		cb.picRect[2] = static_cast<float>(pic.right);
		cb.picRect[3] = static_cast<float>(pic.bottom);

		cb.picScale[0] = static_cast<float>(pic.CentreX());
		cb.picScale[1] = static_cast<float>(pic.CentreY());
		cb.picScale[2] = static_cast<float>(scale);
		cb.picScale[3] = static_cast<float>(1.0 / scale);

		cb.noiseCfg[0] = static_cast<float>(baseDiffVarLuma);
		cb.noiseCfg[1] = static_cast<float>(baseDiffVarCb);
		cb.noiseCfg[2] = static_cast<float>(baseDiffVarCr);
		cb.noiseCfg[3] = static_cast<float>(twoSigmaQ2);

		cb.threshCfg[0] = static_cast<float>(cfg.seedSigma);
		cb.threshCfg[1] = static_cast<float>(cfg.growSigma);
		cb.threshCfg[2] = static_cast<float>(seedChi2Dof3);
		cb.threshCfg[3] = static_cast<float>(growChi2Dof3);

		cb.regCfg[0] = static_cast<float>(std::fmax(0.0, in.camSigmaPx) / scale);
		cb.regCfg[1] = hasGrain ? static_cast<float>(1.0 / in.grainBlockSrcPx) : 0.0f;
		cb.regCfg[2] = hasGuard ? static_cast<float>(1.0 / in.guardBlockSrcPx) : 0.0f;
		cb.regCfg[3] = static_cast<float>(streakSampleSigma);

		cb.fadeCfg[0] = static_cast<float>(in.fadeGainPrev);
		cb.fadeCfg[1] = static_cast<float>(in.fadeOffsetPrev);
		cb.fadeCfg[2] = static_cast<float>(in.fadeGainNext);
		cb.fadeCfg[3] = static_cast<float>(in.fadeOffsetNext);
		cb.chromaCfg[0] = packedChroma ? in.packedChromaNeutral : 0.0f;
		cb.chromaCfg[1] = static_cast<float>(quadSeedSigma);
		cb.chromaCfg[2] = static_cast<float>(quadSeedChi2Dof3);
		cb.chromaCfg[3] = static_cast<float>(quadSampleSigma);
		const double dirSampleSigma = enableDirStreak
			? (dirLineSeedSigma / static_cast<double>(kSubQuadSizeHalfPx))
			: 0.0;
		const double dirSampleChi2Dof3 = (enableDirStreak && hasChroma)
			? (dirLineSeedChi2Dof3 / static_cast<double>(kSubQuadSizeHalfPx * kSubQuadSizeHalfPx))
			: 0.0;
		cb.dirCfg[0] = static_cast<float>(dirLineSeedSigma);
		cb.dirCfg[1] = static_cast<float>(dirLineSeedChi2Dof3);
		cb.dirCfg[2] = static_cast<float>(dirSampleChi2Dof3);
		cb.dirCfg[3] = static_cast<float>(dirSampleSigma);
		cb.grainOriginCfg[0] = grainOriginXf;
		cb.grainOriginCfg[1] = grainOriginYf;
		cb.grainOriginCfg[2] = 0.0f;
		cb.grainOriginCfg[3] = 0.0f;

		for (int i = 0; i < 4; ++i) cb.mapPrev0[i] = static_cast<float>(mapToPrev.h[i]);
		for (int i = 0; i < 4; ++i) cb.mapPrev1[i] = static_cast<float>(mapToPrev.h[4 + i]);
		cb.mapPrev2[0] = static_cast<float>(mapToPrev.h[8]);
		cb.mapPrev2[1] = 1.0f / static_cast<float>(in.width);
		cb.mapPrev2[2] = 1.0f / static_cast<float>(in.height);
		cb.mapPrev2[3] = static_cast<float>(kMadToSigma);

		for (int i = 0; i < 4; ++i) cb.mapNext0[i] = static_cast<float>(mapToNext.h[i]);
		for (int i = 0; i < 4; ++i) cb.mapNext1[i] = static_cast<float>(mapToNext.h[4 + i]);
		cb.mapNext2[0] = static_cast<float>(mapToNext.h[8]);
		cb.mapNext2[1] = static_cast<float>(sigmaQ); // Exact quantization floor delta_code / sqrt(12) for P_SKIP-immune MAD
		cb.mapNext2[2] = 1.0f / static_cast<float>(chromaW);
		cb.mapNext2[3] = 1.0f / static_cast<float>(chromaH);

		D3D11_MAPPED_SUBRESOURCE mapped = {};
		const HRESULT cbMapHr = context->Map(impl_->cbParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		if (FAILED(cbMapHr) || !mapped.pData)
		{
			if (SUCCEEDED(cbMapHr))
				context->Unmap(impl_->cbParams.Get(), 0);
			SetFailure(GpuFailure::ResourceCreate, "Map(cbParams) failed");
			return false;
		}
		std::memcpy(mapped.pData, &cb, sizeof(cb));
		context->Unmap(impl_->cbParams.Get(), 0);

		Impl::RingSlot& slot = impl_->ring[impl_->writeHead];
		slot.timingQueried = timingEnabled_;
		if (timingEnabled_)
		{
			context->Begin(slot.tsDisjoint.Get());
			context->End(slot.tsStart.Get());
		}

		ID3D11Buffer* cbs[1] = { impl_->cbParams.Get() };
		ID3D11SamplerState* samplers[1] = { impl_->pointClampSampler.Get() };
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetSamplers(0, 1, samplers);

		// Pass 0: Clear counter header + publish baseline noise (or run 3-SM parallel stratified Camera-block MAD).
		const bool runPass0Mad = needMadLuma && !(wantTileOnlyActive && dispatchedTileCount == 0u);
		if (reuseSteadyMad)
		{
			++impl_->framesSinceMad;
			++impl_->madReuseCount;
		}
		else if (runPass0Mad)
		{
			impl_->framesSinceMad = 0u;
		}
		ID3D11UnorderedAccessView* uavs0[4] = { nullptr, nullptr, impl_->compactUav.Get(), impl_->noiseUav.Get() };
		if (runPass0Mad)
		{
			ID3D11ShaderResourceView* srvs0[12] = {
				in.lumaPrevSrv,
				in.lumaCurSrv,
				nullptr,
				hasChroma ? (packedChroma ? in.cbCrPrevSrv : in.cbPrevSrv) : nullptr,
				hasChroma ? (packedChroma ? in.cbCrCurSrv : in.cbCurSrv) : nullptr,
				nullptr,
				(hasChroma && !packedChroma) ? in.crPrevSrv : nullptr,
				(hasChroma && !packedChroma) ? in.crCurSrv : nullptr,
				nullptr,
				nullptr,
				hasGuard ? in.guardMapSrv : nullptr,
				nullptr
			};
			context->CSSetShaderResources(0, 12, srvs0);
			context->CSSetUnorderedAccessViews(0, 4, uavs0, nullptr);
			context->CSSetShader((packedChroma ? impl_->csComputeMadPacked.Get() : impl_->csComputeMad.Get()), nullptr, 0);
			context->Dispatch((hasChroma && needMadChroma) ? 3u : 1u, 1u, 1u);
		}
		else
		{
			context->CSSetUnorderedAccessViews(0, 4, uavs0, nullptr);
			context->CSSetShader(impl_->csClear.Get(), nullptr, 0);
			context->Dispatch(1, 1, 1);
		}
		if (timingEnabled_)
			context->End(slot.tsAfterClearMad.Get());

		// Unbind noiseUav before binding noiseSrv at t12 in Pass 1 (strict D3D11 hazard rule).
		ID3D11UnorderedAccessView* nullUavs4[4] = { nullptr, nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, 4, nullUavs4, nullptr);

		// Pass 1 (fused): 3-frame residual + upper-bound gate + Sobel/curvature + 4x4 reduce + compaction.
		ID3D11ShaderResourceView* srvs1[14] = {
			in.lumaPrevSrv,
			in.lumaCurSrv,
			in.lumaNextSrv,
			hasChroma ? (packedChroma ? in.cbCrPrevSrv : in.cbPrevSrv) : nullptr,
			hasChroma ? (packedChroma ? in.cbCrCurSrv : in.cbCurSrv) : nullptr,
			hasChroma ? (packedChroma ? in.cbCrNextSrv : in.cbNextSrv) : nullptr,
			(hasChroma && !packedChroma) ? in.crPrevSrv : nullptr,
			(hasChroma && !packedChroma) ? in.crCurSrv : nullptr,
			(hasChroma && !packedChroma) ? in.crNextSrv : nullptr,
			hasGrain ? in.grainVarSrv : nullptr,
			hasGuard ? in.guardMapSrv : nullptr,
			nullptr,
			runPass0Mad ? impl_->noiseSrv.Get() : nullptr,
			(wantTileOnlyActive && dispatchedTileCount > 0u) ? impl_->activeTileSrv.Get() : nullptr
		};
		ID3D11UnorderedAccessView* uavs1[3] = {
			wantZMap ? impl_->zMapUav.Get() : nullptr,
			wantCellGrid ? impl_->cellGridUav.Get() : nullptr,
			impl_->compactUav.Get()
		};
		context->CSSetShaderResources(0, 14, srvs1);
		context->CSSetUnorderedAccessViews(0, 3, uavs1, nullptr);

		// Speedup #4 / M5-A: 8-DOF homography check across all 4 picture corners for tileW x tileH shared GatherRed tiles.
		auto fitsSharedTileDim = [&](const CameraModel::Params& hm, double tileW, double tileH) -> bool
		{
			const double picCx = pic.CentreX();
			const double picCy = pic.CentreY();
			const double invSc = 1.0 / scale;
			const double cornerX[2] = { static_cast<double>(pic.left), static_cast<double>(pic.right) - tileW * scale };
			const double cornerY[2] = { static_cast<double>(pic.top), static_cast<double>(pic.bottom) - tileH * scale };
			for (int iy = 0; iy < 2; ++iy)
			{
				for (int ix = 0; ix < 2; ++ix)
				{
					const double bx = std::fmax(static_cast<double>(pic.left), cornerX[ix]);
					const double by = std::fmax(static_cast<double>(pic.top), cornerY[iy]);
					const double tx0 = bx - picCx;
					const double ty0 = by - picCy;
					const double w0 = hm.h[6] * tx0 + hm.h[7] * ty0 + hm.h[8];
					if (!(w0 > 1e-6)) return false;
					double ox0 = 0.0, oy0 = 0.0;
					CameraModel::Apply(hm, tx0, ty0, &ox0, &oy0);
					const double h0x = (ox0 + picCx) * invSc - 0.5;
					const double h0y = (oy0 + picCy) * invSc - 0.5;
					const double offs[3][2] = { { tileW - 1.0, 0.0 }, { 0.0, tileH - 1.0 }, { tileW - 1.0, tileH - 1.0 } };
					for (int c = 0; c < 3; ++c)
					{
						const double cx = tx0 + offs[c][0] * scale;
						const double cy = ty0 + offs[c][1] * scale;
						const double wc = hm.h[6] * cx + hm.h[7] * cy + hm.h[8];
						if (!(wc > 1e-6)) return false;
						double oxc = 0.0, oyc = 0.0;
						CameraModel::Apply(hm, cx, cy, &oxc, &oyc);
						const double dx = ((oxc + picCx) * invSc - 0.5) - h0x - offs[c][0];
						const double dy = ((oyc + picCy) * invSc - 0.5) - h0y - offs[c][1];
						if (std::fabs(dx) > 0.95 || std::fabs(dy) > 0.95)
							return false;
					}
				}
			}
			return true;
		};

		if (wantTileOnlyActive)
		{
			if (dispatchedTileCount > 0u)
			{
				const bool useActiveTile16 = !wantZMap && !wantCellGrid &&
					(!hasChroma || !subsampledChroma || exactHalfChroma420) &&
					fitsSharedTileDim(mapToPrev, 16.0, 16.0) && fitsSharedTileDim(mapToNext, 16.0, 16.0);
				if (useActiveTile16)
				{
					ID3D11ComputeShader* activeCs = !hasChroma
						? impl_->csResidualLumaTile16ActiveTiles.Get()
						: (exactHalfChroma420
							? (packedChroma ? impl_->csResidualChroma420Tile16ActiveTilesPacked.Get() : impl_->csResidualChroma420Tile16ActiveTiles.Get())
							: (packedChroma ? impl_->csResidualChromaTile16ActiveTilesPacked.Get() : impl_->csResidualChromaTile16ActiveTiles.Get()));
					context->CSSetShader(activeCs, nullptr, 0);
					context->Dispatch(4u, 4u, dispatchedTileCount);
				}
				else
				{
					ID3D11ComputeShader* activeCs = hasChroma
						? (packedChroma ? impl_->csResidualChromaActiveTilesPacked.Get() : impl_->csResidualChromaActiveTiles.Get())
						: impl_->csResidualLumaActiveTiles.Get();
					context->CSSetShader(activeCs, nullptr, 0);
					context->Dispatch(4u, 8u, dispatchedTileCount);
				}
			}
		}
		else
		{
			// Route 3-DOF Chroma (both 1:1 and native 4:2:0) to 16x16 Stage-1-only Tile16 (eliminates 10 KB TGSM pressure &
			// evaluates 4:2:0 Chroma once per 2x2 quad); route Luma-only to 16x8 zero-barrier TileFast (lowest register pressure!).
			const bool useTile16 = hasChroma && !in.dormantCoarseMode && !wantZMap && !wantCellGrid &&
				(!subsampledChroma || exactHalfChroma420) &&
				fitsSharedTileDim(mapToPrev, 16.0, 16.0) && fitsSharedTileDim(mapToNext, 16.0, 16.0);
			const bool useTileFast = !useTile16 && !in.dormantCoarseMode && !subsampledChroma &&
				fitsSharedTileDim(mapToPrev, 16.0, 8.0) && fitsSharedTileDim(mapToNext, 16.0, 8.0);

			ID3D11ComputeShader* pass1Cs = nullptr;
			UINT groupsX1 = (effW + 15u) / 16u;
			UINT groupsY1 = (effH + 7u) / 8u;
			if (useTile16)
			{
				pass1Cs = exactHalfChroma420
					? (packedChroma ? impl_->csResidualChroma420Tile16Packed.Get() : impl_->csResidualChroma420Tile16.Get())
					: (packedChroma ? impl_->csResidualChromaTile16Packed.Get() : impl_->csResidualChromaTile16.Get());
				groupsY1 = (effH + 15u) / 16u;
			}
			else if (in.dormantCoarseMode)
			{
				pass1Cs = hasChroma
					? (packedChroma ? impl_->csResidualDormantChromaPacked.Get() : impl_->csResidualDormantChroma.Get())
					: impl_->csResidualDormant.Get();
			}
			else if (hasChroma)
			{
				pass1Cs = useTileFast
					? (packedChroma ? impl_->csResidualChromaTilePacked.Get() : impl_->csResidualChromaTile.Get())
					: (packedChroma ? impl_->csResidualChromaPacked.Get() : impl_->csResidualChroma.Get());
			}
			else
			{
				pass1Cs = useTileFast ? impl_->csResidualLumaTile.Get() : impl_->csResidualLuma.Get();
			}
			context->CSSetShader(pass1Cs, nullptr, 0);
			context->Dispatch(groupsX1, groupsY1, 1);
		}

		// Cleanly unbind all samplers, CBVs, SRVs & UAVs so caller pipeline sees zero lingering state.
		ID3D11SamplerState* nullSamplers[1] = { nullptr };
		ID3D11Buffer* nullCbs[1] = { nullptr };
		ID3D11ShaderResourceView* nullSrvs[14] = {};
		context->CSSetSamplers(0, 1, nullSamplers);
		context->CSSetConstantBuffers(0, 1, nullCbs);
		context->CSSetUnorderedAccessViews(0, 4, nullUavs4, nullptr);
		context->CSSetShaderResources(0, 14, nullSrvs);
		context->CSSetShader(nullptr, nullptr, 0);

		if (timingEnabled_)
			context->End(slot.tsAfterWarpResidual.Get());

		// Async copy <= 4,128 B into staging ring slot and record per-pass readback timestamp + completion event query.
		context->CopyResource(slot.staging.Get(), impl_->compactBuf.Get());
		if (timingEnabled_)
		{
			context->End(slot.tsEnd.Get());
			context->End(slot.tsDisjoint.Get());
		}
		context->End(slot.eventQuery.Get());

		slot.inFlight = true;
		slot.frameIndex = frameIndex;
		slot.submissionToken = submissionToken;
		slot.cellW = outCellW;
		slot.cellH = outCellH;
		slot.maxActiveCells = effectiveCap;
		slot.submittedCompactCap = impl_->compactCapacity;
		slot.abstainReason = abstain;
		slot.chromaUsed = hasChroma;
		slot.packedChromaUsed = packedChroma;
		slot.causalMode = in.causalTwoBack;
		slot.dormantCoarse = in.dormantCoarseMode;
		slot.dispatchedTileCount = dispatchedTileCount;
		slot.activeTileCap = effTileCap;
		slot.tilesDroppedCap = tilesDroppedCap;
		slot.tileOnlyActive = wantTileOnlyActive;
		slot.activeTilesCapped = activeTilesCapped;
		slot.madReused = reuseSteadyMad;
		slot.madWasComputed = runPass0Mad;
		slot.usedNoiseStandIn = wantMadLuma;
		uint32_t evaluatedCells = outCellW * outCellH;
		if (wantTileOnlyActive)
		{
			evaluatedCells = 0u;
			for (uint32_t ti = 0u; ti < dispatchedTileCount; ++ti)
			{
				const uint32_t tx = impl_->tileDedupScratch[ti].originX;
				const uint32_t ty = impl_->tileDedupScratch[ti].originY;
				const uint32_t cx0 = tx / static_cast<uint32_t>(kCellSizeHalfPx);
				const uint32_t cy0 = ty / static_cast<uint32_t>(kCellSizeHalfPx);
				const uint32_t cx1 = (std::min)(outCellW, (tx + static_cast<uint32_t>(kActiveTileSamples) + static_cast<uint32_t>(kCellSizeHalfPx) - 1u) / static_cast<uint32_t>(kCellSizeHalfPx));
				const uint32_t cy1 = (std::min)(outCellH, (ty + static_cast<uint32_t>(kActiveTileSamples) + static_cast<uint32_t>(kCellSizeHalfPx) - 1u) / static_cast<uint32_t>(kCellSizeHalfPx));
				if (cx1 > cx0 && cy1 > cy0)
					evaluatedCells += (cx1 - cx0) * (cy1 - cy0);
			}
		}
		slot.evaluatedCells = evaluatedCells;
		slot.madEpoch = impl_->madEpoch;
		slot.madNonZeroUsed = reuseSteadyMad ? impl_->madNonZero : 0u;
		slot.madHadChroma = needMadChroma;
		slot.madPackedChroma = needMadChroma && packedChroma;
		slot.madFadePrev = in.fadePrev;
		slot.madFadeGainPrev = in.fadeGainPrev;
		slot.madFadeOffPrev = in.fadeOffsetPrev;
		slot.madSigmaQ = sigmaQ;
		slot.madPic = pic;
		slot.madHasGuard = hasGuard;
		slot.madW = in.width;
		slot.madH = in.height;
		slot.madCw = chromaW;
		slot.madCh = chromaH;
		slot.madBitDepth = cfg.lumaBitDepth;
		slot.madScale = in.sourceScale;
		slot.noiseSigmaEst = static_cast<float>(std::sqrt(baseDiffVarLuma));
		slot.noiseSigmaCbEst = static_cast<float>(std::sqrt(baseDiffVarCb));
		slot.noiseSigmaCrEst = static_cast<float>(std::sqrt(baseDiffVarCr));
		if (runPass0Mad || reuseSteadyMad)
		{
			impl_->madLastSubmittedFrameIndex = frameIndex;
			impl_->madHasSubmittedFrame = true;
		}

		impl_->writeHead = (impl_->writeHead + 1) % kStagingRingSlots;
		++impl_->pending;
		lastFailure_ = GpuFailure::None;
		lastError_.clear();
		return true;
	}

	bool FastObjectGpu::Collect(ID3D11DeviceContext* context, bool wait, GpuReadbackResult& out)
	{
		out.Clear();
		if (!ready_ || !context || impl_->pending <= 0)
			return false;

		Impl::RingSlot& slot = impl_->ring[impl_->readHead];
		if (!slot.inFlight)
			return false;

		// Non-blocking readiness check when wait == false.
		if (!wait)
		{
			BOOL done = FALSE;
			const HRESULT qhr = context->GetData(slot.eventQuery.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (qhr != S_OK || !done)
				return false;
		}

		D3D11_MAPPED_SUBRESOURCE mapped = {};
		const UINT mapFlags = wait ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT;
		const HRESULT mhr = context->Map(slot.staging.Get(), 0, D3D11_MAP_READ, mapFlags, &mapped);
		if (mhr == DXGI_ERROR_WAS_STILL_DRAWING)
			return false;
		if (FAILED(mhr) || !mapped.pData)
		{
			if (SUCCEEDED(mhr))
				context->Unmap(slot.staging.Get(), 0);
			SetFailure(GpuFailure::Readback, "Map(staging) failed");
			slot.inFlight = false;
			impl_->readHead = (impl_->readHead + 1) % kStagingRingSlots;
			--impl_->pending;
			return false;
		}

		const GpuActiveCell* raw = static_cast<const GpuActiveCell*>(mapped.pData);
		const uint32_t totalActive = raw[0].cellXY;
		const uint32_t stored = std::min(totalActive, std::min(slot.maxActiveCells, slot.submittedCompactCap));

		// Read back exact GPU MAD/baseline noise variances and Rule-4 fallback flags from fixed slot 1.
		const GpuActiveCell& nrec = raw[1];
		float dvY = nrec.maxAbsZ;
		float dvCb = nrec.zCell;
		float dvCr = 0.0f;
		std::memcpy(&dvCr, &nrec.cellXY, sizeof(float));

		out.frameIndex = slot.frameIndex;
		out.submissionToken = slot.submissionToken;
		out.totalActiveCells = totalActive;
		out.cellCount = stored;
		out.effectiveMaxActiveCells = slot.maxActiveCells;
		out.cellW = slot.cellW;
		out.cellH = slot.cellH;
		out.abstainReason = slot.abstainReason;
		out.madNonZeroSamples = slot.madReused ? slot.madNonZeroUsed : (nrec.flagsGrow & 0x7FFFFFFFu);
		out.madFellBackToQuant = slot.madReused ? false : ((nrec.flagsGrow & 0x80000000u) != 0u);
		out.madReusedFromPrev = slot.madReused;
		out.usedNoiseStandIn = slot.usedNoiseStandIn;
		out.stagingDropsSinceLast = impl_->stagingDropsSinceLast;
		out.stagingDropped = (impl_->stagingDropsSinceLast > 0u);
		impl_->stagingDropsSinceLast = 0u;
		out.chromaUsed = slot.chromaUsed;
		out.packedChromaUsed = slot.packedChromaUsed;
		out.causalMode = slot.causalMode;
		out.dormantCoarse = slot.dormantCoarse;
		out.dispatchedTileCount = slot.dispatchedTileCount;
		out.activeTileCap = slot.activeTileCap;
		out.tilesDroppedCap = slot.tilesDroppedCap;
		out.tileOnlyActive = slot.tileOnlyActive;
		out.activeTilesCapped = slot.activeTilesCapped;
		out.noiseSigmaEst = (dvY > 0.0f) ? std::sqrt(dvY) : slot.noiseSigmaEst;
		out.noiseSigmaCbEst = (dvCb > 0.0f) ? std::sqrt(dvCb) : slot.noiseSigmaCbEst;
		out.noiseSigmaCrEst = (dvCr > 0.0f) ? std::sqrt(dvCr) : slot.noiseSigmaCrEst;

		// Update steady-frame MAD cache when a fresh same-epoch GPU MAD readback completes
		// (never cache quant fallback, and never let pre-cut in-flight slots resurrect stale MAD; M5-AUD-H1).
		const bool willOverflow = (totalActive > slot.maxActiveCells) || (totalActive > slot.submittedCompactCap);
		if (slot.madWasComputed && slot.madEpoch == impl_->madEpoch)
		{
			if (!out.madFellBackToQuant && dvY > 0.0f)
			{
				const bool sameFadeRamp = (!slot.madFadePrev) ||
					(impl_->madFadeGainPrev == slot.madFadeGainPrev && impl_->madFadeOffPrev == slot.madFadeOffPrev);
				const bool samePic = (impl_->madPic.left == slot.madPic.left && impl_->madPic.top == slot.madPic.top &&
					impl_->madPic.right == slot.madPic.right && impl_->madPic.bottom == slot.madPic.bottom);
				const bool sameStream = impl_->madWarm &&
					impl_->madW == slot.madW && impl_->madH == slot.madH &&
					impl_->madCw == slot.madCw && impl_->madCh == slot.madCh &&
					impl_->madHasChroma == slot.madHadChroma &&
					impl_->madPackedChroma == slot.madPackedChroma &&
					impl_->madFadePrev == slot.madFadePrev && sameFadeRamp &&
					impl_->madHasGuard == slot.madHasGuard &&
					impl_->madBitDepth == slot.madBitDepth &&
					impl_->madSigmaQ == slot.madSigmaQ &&
					impl_->madScale == slot.madScale &&
					samePic;
				auto blendStationaryVar = [](float oldVar, float newVar) -> float
				{
					// Gate 1/2 EMA smoothing to stationary variance ratios [0.25x, 4.0x] ([0.5x, 2.0x] sigma);
					// snap immediately on large unflagged noise regime steps (M5-AUD-M2).
					if (oldVar > 0.0f && newVar >= 0.25f * oldVar && newVar <= 4.0f * oldVar)
						return 0.5f * oldVar + 0.5f * newVar;
					return newVar;
				};
				if (sameStream)
				{
					impl_->madDiffVarY = blendStationaryVar(impl_->madDiffVarY, dvY);
					impl_->madDiffVarCb = blendStationaryVar(impl_->madDiffVarCb, dvCb);
					impl_->madDiffVarCr = blendStationaryVar(impl_->madDiffVarCr, dvCr);
				}
				else
				{
					impl_->madDiffVarY = dvY;
					impl_->madDiffVarCb = dvCb;
					impl_->madDiffVarCr = dvCr;
				}
				impl_->madNonZero = out.madNonZeroSamples;
				impl_->madW = slot.madW;
				impl_->madH = slot.madH;
				impl_->madCw = slot.madCw;
				impl_->madCh = slot.madCh;
				impl_->madHasChroma = slot.madHadChroma;
				impl_->madPackedChroma = slot.madPackedChroma;
				impl_->madFadePrev = slot.madFadePrev;
				impl_->madFadeGainPrev = slot.madFadeGainPrev;
				impl_->madFadeOffPrev = slot.madFadeOffPrev;
				impl_->madSigmaQ = slot.madSigmaQ;
				impl_->madPic = slot.madPic;
				impl_->madHasGuard = slot.madHasGuard;
				impl_->madBitDepth = slot.madBitDepth;
				impl_->madScale = slot.madScale;
				impl_->madLastFrameIndex = slot.frameIndex;
				if (slot.evaluatedCells > 0u)
				{
					impl_->madLastActiveCells = totalActive;
					impl_->madLastEvalCells = slot.evaluatedCells;
				}
				impl_->madWarm = true;
			}
			else
			{
				impl_->ResetMadState();
			}
		}
		else if (slot.madReused && slot.madEpoch == impl_->madEpoch)
		{
			// M6-1: Auto-invalidate cached MAD immediately on overflow OR >2x evaluated-density active-cell
			// spike above the derived 2 * kCellSizeHalfPx (8-cell) quiet-noise floor so exposure/AGC shifts
			// recover on the very next frame without false spikes across tile-only <-> full-frame switches.
			constexpr uint32_t kMinSpikeCells = 2u * static_cast<uint32_t>(kCellSizeHalfPx);
			bool activeSpike = willOverflow;
			if (!activeSpike && slot.evaluatedCells > 0u && totalActive > kMinSpikeCells)
			{
				if (impl_->madLastEvalCells > 0u)
				{
					const uint32_t effPrevActive = (slot.evaluatedCells > impl_->madLastEvalCells)
						? (std::max)(impl_->madLastActiveCells, 1u)
						: impl_->madLastActiveCells;
					activeSpike = (static_cast<uint64_t>(totalActive) * static_cast<uint64_t>(impl_->madLastEvalCells) >
						2ull * static_cast<uint64_t>(effPrevActive) * static_cast<uint64_t>(slot.evaluatedCells));
				}
				else
				{
					activeSpike = (totalActive > 2u * impl_->madLastActiveCells);
				}
			}
			if (activeSpike)
			{
				impl_->ResetMadState();
			}
			else
			{
				if (slot.evaluatedCells > 0u)
				{
					impl_->madLastActiveCells = totalActive;
					impl_->madLastEvalCells = slot.evaluatedCells;
				}
				impl_->madLastFrameIndex = slot.frameIndex;
			}
		}

		if (totalActive > slot.maxActiveCells)
		{
			out.clutterOverflow = true;
			out.abstainReason |= AbstainReason::ClutterOverflow;
			out.cellCount = 0;
		}
		else if (totalActive > slot.submittedCompactCap)
		{
			// Active cell count is within area-scaled cap (<= 2048) but exceeded base 256-slot buffer:
			// latch lazy upgrade to 2048-slot ceiling (actual upgrade + single counter increment occur in Submit; PROD-H1).
			if (impl_->compactCapacity < kMaxActiveCellsCeiling)
				impl_->pendingCapacityUpgrade = true;
			out.capacityUpgraded = true;
			out.clutterOverflow = true;
			out.abstainReason |= AbstainReason::ClutterOverflow;
			out.cellCount = 0;
		}
		else if (stored > 0)
		{
			std::memcpy(out.cells, raw + 2, static_cast<size_t>(stored) * sizeof(GpuActiveCell));
			// Deterministic raster order independent of GPU InterlockedAdd thread scheduling.
			std::sort(out.cells, out.cells + stored, CompareGpuActiveCell);
		}
		context->Unmap(slot.staging.Get(), 0);

		if (slot.timingQueried)
		{
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj = {};
			UINT64 tStart = 0, tAfterClear = 0, tAfterWarp = 0, tEnd = 0;
			HRESULT hrD = S_FALSE, hrS = S_FALSE, hrC = S_FALSE, hrW = S_FALSE, hrE = S_FALSE;
			for (int tries = 0; tries < (wait ? 1000 : 1); ++tries)
			{
				hrD = context->GetData(slot.tsDisjoint.Get(), &disj, sizeof(disj), 0);
				hrS = context->GetData(slot.tsStart.Get(), &tStart, sizeof(tStart), 0);
				hrC = context->GetData(slot.tsAfterClearMad.Get(), &tAfterClear, sizeof(tAfterClear), 0);
				hrW = context->GetData(slot.tsAfterWarpResidual.Get(), &tAfterWarp, sizeof(tAfterWarp), 0);
				hrE = context->GetData(slot.tsEnd.Get(), &tEnd, sizeof(tEnd), 0);
				if (hrD == S_OK && hrS == S_OK && hrC == S_OK && hrW == S_OK && hrE == S_OK)
					break;
			}
			if (hrD == S_OK && hrS == S_OK && hrC == S_OK && hrW == S_OK && hrE == S_OK &&
				!disj.Disjoint && disj.Frequency > 0 && tEnd >= tStart)
			{
				const double invFreqMs = 1000.0 / static_cast<double>(disj.Frequency);
				out.timing.valid = true;
				out.timing.gpuMs = static_cast<double>(tEnd - tStart) * invFreqMs;
				out.timing.clearMadMs = (tAfterClear >= tStart) ? (static_cast<double>(tAfterClear - tStart) * invFreqMs) : 0.0;
				out.timing.warpResidualMs = (tAfterWarp >= tAfterClear) ? (static_cast<double>(tAfterWarp - tAfterClear) * invFreqMs) : 0.0;
				out.timing.blobSeedMs = 0.0;
				out.timing.blobSeedFusedInPass1 = true;
				out.timing.readbackMs = (tEnd >= tAfterWarp) ? (static_cast<double>(tEnd - tAfterWarp) * invFreqMs) : 0.0;
			}
		}

		slot.inFlight = false;
		impl_->readHead = (impl_->readHead + 1) % kStagingRingSlots;
		--impl_->pending;
		lastFailure_ = GpuFailure::None;
		lastError_.clear();
		return true;
	}

	void FastObjectGpu::Flush(ID3D11DeviceContext* context)
	{
		if (context != nullptr)
			context->Flush();
	}

	bool FastObjectGpu::RunSync(
		ID3D11DeviceContext* context,
		const Config& cfg,
		const GpuResidualInput& in,
		GpuReadbackResult& out,
		uint64_t frameIndex)
	{
		out.Clear();
		out.frameIndex = frameIndex;
		if (impl_ && impl_->pending > 0)
		{
			SetFailure(GpuFailure::InvalidInput, "FastObjectGpu::RunSync requires PendingCount() == 0; collect in-flight Submit slots first");
			return false;
		}
		if (cfg.originalPathway)
		{
			lastFailure_ = GpuFailure::None;
			lastError_.clear();
			out.abstainReason = AbstainReason::OriginalPathway;
			return false;
		}
		if (!cfg.enabled)
		{
			lastFailure_ = GpuFailure::None;
			lastError_.clear();
			out.abstainReason = AbstainReason::Disabled;
			return false;
		}
		if (in.sceneDiscontinuity)
		{
			if (impl_)
				impl_->ResetMadState();
			lastFailure_ = GpuFailure::None;
			lastError_.clear();
			out.abstainReason = AbstainReason::SceneDiscontinuity;
			return false;
		}
		if (!in.camPrevUsable || !in.camNextUsable)
		{
			lastFailure_ = GpuFailure::None;
			lastError_.clear();
			out.abstainReason = AbstainReason::NoUsableCamera;
			return false;
		}
		if (!Submit(context, cfg, in, frameIndex))
			return false;
		if (!Collect(context, true, out))
			return false;
		// Zero-loss immediate retry on synchronous RunSync when 256 -> 2048 compact buffer upgrade triggered.
		if (out.capacityUpgraded && impl_->pendingCapacityUpgrade && impl_->pending == 0)
		{
			if (!Submit(context, cfg, in, frameIndex))
				return false;
			if (!Collect(context, true, out))
				return false;
			// Preserve Rule-4 visibility that this transition frame triggered the 256 -> 2048 upgrade (PROD-H2).
			out.capacityUpgraded = true;
		}
		return true;
	}

	int FastObjectGpu::PendingCount() const
	{
		return impl_ ? impl_->pending : 0;
	}

	uint32_t FastObjectGpu::StagingDrops() const
	{
		return impl_ ? impl_->stagingDrops : 0u;
	}

	uint32_t FastObjectGpu::CompactCapacity() const
	{
		return impl_ ? impl_->compactCapacity : kMaxActiveCells;
	}

	uint32_t FastObjectGpu::CapacityUpgradeCount() const
	{
		return impl_ ? impl_->capacityUpgrades : 0u;
	}

	uint32_t FastObjectGpu::MadReuseCount() const
	{
		return impl_ ? impl_->madReuseCount : 0u;
	}

	void FastObjectGpu::ResetMadState()
	{
		if (impl_)
			impl_->ResetMadState();
	}

	ID3D11ShaderResourceView* FastObjectGpu::ZMapSrv() const
	{
		return (impl_ && impl_->zMapSrv) ? impl_->zMapSrv.Get() : nullptr;
	}

	ID3D11ShaderResourceView* FastObjectGpu::CellGridSrv() const
	{
		return (impl_ && impl_->cellGridSrv) ? impl_->cellGridSrv.Get() : nullptr;
	}

	ID3D11ShaderResourceView* FastObjectGpu::SweptCorridorMaskSrv() const
	{
		return (impl_ && impl_->sweptMaskActive && impl_->sweptMaskSrv) ? impl_->sweptMaskSrv.Get() : nullptr;
	}

	ID3D11Texture2D* FastObjectGpu::SweptCorridorMaskTexture() const
	{
		return (impl_ && impl_->sweptMaskActive && impl_->sweptMaskTex) ? impl_->sweptMaskTex.Get() : nullptr;
	}

	size_t FastObjectGpu::SweptCorridorMaskVramBytes() const
	{
		return impl_ ? impl_->SweptMaskBytes() : 0u;
	}

	bool FastObjectGpu::BuildSweptCorridorMask(
		ID3D11DeviceContext* context,
		const GpuSweptMaskInput& in,
		ID3D11ShaderResourceView*& outMaskSrv,
		ID3D11Texture2D** outMaskTex,
		uint32_t* outActiveTrackCount)
	{
		outMaskSrv = nullptr;
		if (outMaskTex) *outMaskTex = nullptr;
		if (outActiveTrackCount) *outActiveTrackCount = 0u;
		if (impl_)
			impl_->sweptMaskActive = false;

		if (!ready_ || !impl_ || !impl_->device || !impl_->csSweptMask || !context)
		{
			SetFailure(GpuFailure::Unavailable, "FastObjectGpu::BuildSweptCorridorMask called without initialized D3D11 device/context");
			return false;
		}
		if (in.activeWidth <= 0 || in.activeHeight <= 0)
		{
			SetFailure(GpuFailure::InvalidInput, "FastObjectGpu::BuildSweptCorridorMask requires positive activeWidth/activeHeight");
			return false;
		}

		// Collect up to kMaxTracksHardCap (32) protectable tracks (Valid, Predicted, Uncertain, Coasting; never Clutter).
		int picked[kMaxTracksHardCap] = {};
		uint32_t pickedCount = 0u;
		if (in.tracks != nullptr && in.tracks->hasFrame && in.tracks->count > 0u)
		{
			const uint32_t n = (std::min)(in.tracks->count, kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds fixed capacity)
			for (uint32_t i = 0; i < n; ++i)
			{
				const FastObjectTrack& trk = in.tracks->tracks[i];
				if (!IsProtectableTrack(trk))
					continue;
				if (!std::isfinite(trk.cx) || !std::isfinite(trk.cy) || !std::isfinite(trk.radiusPx))
					continue;
				if (trk.hasImpulse && (!std::isfinite(trk.impulseX) || !std::isfinite(trk.impulseY)))
					continue;
				if (pickedCount < kMaxTracksHardCap)
				{
					picked[pickedCount++] = static_cast<int>(i);
				}
			}
		}

		if (outActiveTrackCount)
			*outActiveTrackCount = pickedCount;
		if (pickedCount == 0u)
			return true; // Zero protectable tracks -> 0 dispatches, outMaskSrv = nullptr!

		const int effCellPx = (in.cellPx > 0) ? in.cellPx : 16;
		const int cellsW = (in.activeWidth + effCellPx - 1) / effCellPx;
		const int cellsH = (in.activeHeight + effCellPx - 1) / effCellPx;
		ID3D11Device* dev = impl_->device.Get();

		if (!impl_->cbSweptMask)
		{
			D3D11_BUFFER_DESC cbd = {};
			cbd.ByteWidth = sizeof(SweptMaskCB);
			cbd.Usage = D3D11_USAGE_DYNAMIC;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(dev->CreateBuffer(&cbd, nullptr, &impl_->cbSweptMask)) || !impl_->cbSweptMask)
			{
				SetFailure(GpuFailure::ResourceCreate, "CreateBuffer(SweptMaskCB) failed");
				return false;
			}
		}

		if (!impl_->sweptMaskTex || impl_->sweptMaskW != cellsW || impl_->sweptMaskH != cellsH)
		{
			impl_->sweptMaskSrv.Reset();
			impl_->sweptMaskUav.Reset();
			impl_->sweptMaskTex.Reset();
			impl_->sweptMaskW = 0;
			impl_->sweptMaskH = 0;

			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(cellsW);
			td.Height = static_cast<UINT>(cellsH);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R8_UNORM; // PRECISION-OK OWNER-2026-12-04: analysis-only fast-object 16x16 cell exclusion mask (never modifies video pixels)
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

			if (FAILED(dev->CreateTexture2D(&td, nullptr, &impl_->sweptMaskTex)) ||
				FAILED(dev->CreateUnorderedAccessView(impl_->sweptMaskTex.Get(), nullptr, &impl_->sweptMaskUav)) ||
				FAILED(dev->CreateShaderResourceView(impl_->sweptMaskTex.Get(), nullptr, &impl_->sweptMaskSrv)))
			{
				impl_->ReleaseSweptMask();
				allocatedVramBytes_ = impl_->ComputeActualVramBytes();
				SetFailure(GpuFailure::ResourceCreate, "CreateTexture2D(sweptMaskTex) failed");
				return false;
			}
			impl_->sweptMaskW = cellsW;
			impl_->sweptMaskH = cellsH;
		}
		allocatedVramBytes_ = impl_->ComputeActualVramBytes();

		const float cellPxF = static_cast<float>(effCellPx);
		const float cellHalfDiag = 0.70710678f * cellPxF;
		SweptMaskCB cb = {};
		cb.smDims[0] = static_cast<uint32_t>(cellsW);
		cb.smDims[1] = static_cast<uint32_t>(cellsH);
		cb.smDims[2] = pickedCount;
		cb.smDims[3] = 0u;
		cb.smGeom[0] = std::isfinite(in.cropOriginX) ? in.cropOriginX : 0.0f;
		cb.smGeom[1] = std::isfinite(in.cropOriginY) ? in.cropOriginY : 0.0f;
		cb.smGeom[2] = cellPxF;
		cb.smGeom[3] = (std::max)(in.baseDilationPx, 0.0f) + cellHalfDiag;

		for (uint32_t k = 0u; k < pickedCount; ++k)
		{
			const FastObjectTrack& trk = in.tracks->tracks[picked[k]];
			const float rBase = (std::max)(trk.radiusPx, 1.0f);
			const float posSig3 = 3.0f * (std::max)(std::isfinite(trk.posSigmaPx) ? trk.posSigmaPx : 0.0f, 0.0f);
			const bool hasCap = std::isfinite(trk.disocclusionCapsule.radiusPx) && trk.disocclusionCapsule.radiusPx > 0.0f &&
				std::isfinite(trk.disocclusionCapsule.x0) && std::isfinite(trk.disocclusionCapsule.y0) &&
				std::isfinite(trk.disocclusionCapsule.x1) && std::isfinite(trk.disocclusionCapsule.y1);
			const bool twoLeg = hasCap && trk.type == TrajectoryType::Impulse && trk.hasImpulse &&
				trk.impulseTau > 1e-4f && trk.impulseTau < 1.0f - 1e-4f &&
				std::isfinite(trk.vx) && std::isfinite(trk.vy);
			const bool hasBack = trk.hasBackVector && std::isfinite(trk.backVx) && std::isfinite(trk.backVy);
			const bool hasStreak = std::isfinite(trk.streakLenPx) && trk.streakLenPx > rBase && std::isfinite(trk.streakAngleRad);
			const bool hasBox = !trk.maskBox.Empty();
			const bool hasNextStreak = trk.hasNextStreak && IsMeasuredValid(trk) &&
				std::isfinite(trk.vx) && std::isfinite(trk.vy);
			const bool hasNextChord = hasNextStreak &&
				std::isfinite(trk.nextStreakLenPx) && trk.nextStreakLenPx > rBase &&
				std::isfinite(trk.nextStreakAngleRad);

			uint32_t fbits = 0u;
			if (hasCap) fbits |= 1u;
			if (twoLeg) fbits |= 2u;
			if (hasBack) fbits |= 4u;
			if (hasStreak) fbits |= 8u;
			if (hasBox) fbits |= 16u;
			if (hasNextStreak) fbits |= 32u;

			cb.smPosRad[k][0] = trk.cx;
			cb.smPosRad[k][1] = trk.cy;
			cb.smPosRad[k][2] = rBase;
			cb.smPosRad[k][3] = posSig3;

			if (twoLeg)
			{
				cb.smFwdEnd[k][0] = trk.cx;
				cb.smFwdEnd[k][1] = trk.cy;
				cb.smFwdEnd[k][2] = trk.cx + trk.vx;
				cb.smFwdEnd[k][3] = trk.cy + trk.vy;
			}
			else if (hasCap)
			{
				cb.smFwdEnd[k][0] = trk.disocclusionCapsule.x0;
				cb.smFwdEnd[k][1] = trk.disocclusionCapsule.y0;
				cb.smFwdEnd[k][2] = trk.disocclusionCapsule.x1;
				cb.smFwdEnd[k][3] = trk.disocclusionCapsule.y1;
			}

			cb.smImpBack[k][0] = trk.hasImpulse ? trk.impulseX : 0.0f;
			cb.smImpBack[k][1] = trk.hasImpulse ? trk.impulseY : 0.0f;
			cb.smImpBack[k][2] = hasBack ? trk.backVx : 0.0f;
			cb.smImpBack[k][3] = hasBack ? trk.backVy : 0.0f;

			const float halfChord = hasStreak ? (0.5f * trk.streakLenPx) : 0.0f;
			cb.smShutter[k][0] = hasStreak ? (halfChord * std::cos(trk.streakAngleRad)) : 0.0f;
			cb.smShutter[k][1] = hasStreak ? (halfChord * std::sin(trk.streakAngleRad)) : 0.0f;
			cb.smShutter[k][2] = hasCap ? trk.disocclusionCapsule.radiusPx : rBase;
			std::memcpy(&cb.smShutter[k][3], &fbits, sizeof(uint32_t));

			if (hasBox)
			{
				cb.smMaskBox[k][0] = static_cast<float>(trk.maskBox.left);
				cb.smMaskBox[k][1] = static_cast<float>(trk.maskBox.top);
				cb.smMaskBox[k][2] = static_cast<float>(trk.maskBox.right);
				cb.smMaskBox[k][3] = static_cast<float>(trk.maskBox.bottom);
			}

			if (hasNextStreak)
			{
				const float halfNext = hasNextChord ? (0.5f * trk.nextStreakLenPx) : 0.0f;
				cb.smNextShutter[k][0] = trk.cx + trk.vx;
				cb.smNextShutter[k][1] = trk.cy + trk.vy;
				cb.smNextShutter[k][2] = hasNextChord ? (halfNext * std::cos(trk.nextStreakAngleRad)) : 0.0f;
				cb.smNextShutter[k][3] = hasNextChord ? (halfNext * std::sin(trk.nextStreakAngleRad)) : 0.0f;
			}
		}

		D3D11_MAPPED_SUBRESOURCE mapped = {};
		const HRESULT sweptMapHr = context->Map(impl_->cbSweptMask.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		if (FAILED(sweptMapHr) || !mapped.pData)
		{
			if (SUCCEEDED(sweptMapHr))
				context->Unmap(impl_->cbSweptMask.Get(), 0);
			SetFailure(GpuFailure::ResourceCreate, "Map(cbSweptMask) failed");
			return false;
		}
		std::memcpy(mapped.pData, &cb, sizeof(cb));
		context->Unmap(impl_->cbSweptMask.Get(), 0);

		ID3D11Buffer* cbs[1] = { impl_->cbSweptMask.Get() };
		ID3D11UnorderedAccessView* uavs[1] = { impl_->sweptMaskUav.Get() };
		context->CSSetShader(impl_->csSweptMask.Get(), nullptr, 0);
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->Dispatch(
			static_cast<UINT>((cellsW + 7) / 8),
			static_cast<UINT>((cellsH + 7) / 8),
			1u);
		ID3D11UnorderedAccessView* nullUav[1] = { nullptr };
		ID3D11Buffer* nullCb[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
		context->CSSetConstantBuffers(0, 1, nullCb);
		context->CSSetShader(nullptr, nullptr, 0);

		impl_->sweptMaskActive = true;
		outMaskSrv = impl_->sweptMaskSrv.Get();
		if (outMaskTex)
			*outMaskTex = impl_->sweptMaskTex.Get();
		return true;
	}

	bool FastObjectGpu::CreateProbeTexture1x1(ID3D11Device* device, ID3D11Texture2D*& outTex)
	{
		outTex = nullptr;
		if (!device)
			return false;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = 1u;
		td.Height = 1u;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R16_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &outTex)) && outTex != nullptr;
	}

	bool FastObjectGpu::CreateZeroCopySrvForResource(
		ID3D11Device* device,
		ID3D11Texture2D* tex2d,
		int numComponents,
		ID3D11ShaderResourceView*& outSrv)
	{
		outSrv = nullptr;
		if (!device || !tex2d || (numComponents != 1 && numComponents != 2))
			return false;
		ComPtr<ID3D11Device> resDev;
		tex2d->GetDevice(&resDev);
		if (resDev.Get() != device)
			return false;
		D3D11_TEXTURE2D_DESC td = {};
		tex2d->GetDesc(&td);
		if ((td.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u)
			return false;

		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		const D3D11_SHADER_RESOURCE_VIEW_DESC* pSd = nullptr;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sd.Texture2D.MostDetailedMip = 0u;
		sd.Texture2D.MipLevels = 1u;
		switch (td.Format)
		{
		case DXGI_FORMAT_NV12:
			sd.Format = (numComponents == 2)
				? DXGI_FORMAT_R8G8_UNORM // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector NV12 chroma SRV view (never modifies video pixels)
				: DXGI_FORMAT_R8_UNORM;  // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector NV12 luma SRV view (never modifies video pixels)
			pSd = &sd;
			break;
		case DXGI_FORMAT_P010:
		case DXGI_FORMAT_P016:
			sd.Format = (numComponents == 2) ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM;
			pSd = &sd;
			break;
		case DXGI_FORMAT_R16_TYPELESS:
			if (numComponents != 1) return false;
			sd.Format = DXGI_FORMAT_R16_UNORM;
			pSd = &sd;
			break;
		case DXGI_FORMAT_R16G16_TYPELESS:
			if (numComponents != 2) return false;
			sd.Format = DXGI_FORMAT_R16G16_UNORM;
			pSd = &sd;
			break;
		case DXGI_FORMAT_R32_TYPELESS:
			if (numComponents != 1) return false;
			sd.Format = DXGI_FORMAT_R32_FLOAT;
			pSd = &sd;
			break;
		case DXGI_FORMAT_R32G32_TYPELESS:
			if (numComponents != 2) return false;
			sd.Format = DXGI_FORMAT_R32G32_FLOAT;
			pSd = &sd;
			break;
		default:
			break;
		}
		if (FAILED(device->CreateShaderResourceView(tex2d, pSd, &outSrv)) || !outSrv)
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
		outSrv->GetDesc(&vd);
		if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		{
			outSrv->Release();
			outSrv = nullptr;
			return false;
		}
		return true;
	}

	// =========================================================================
	// FastObjectGpuUploader (clean CPU float plane -> D3D11 SRV upload helper)
	// =========================================================================
	struct FastObjectGpuUploader::Impl
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11Texture2D> texLuma[3];
		ComPtr<ID3D11ShaderResourceView> srvLuma[3];
		ComPtr<ID3D11Texture2D> ringTexLuma[kLumaRingSlots];
		ComPtr<ID3D11ShaderResourceView> ringSrvLuma[kLumaRingSlots];
		uint64_t ringSeq[kLumaRingSlots] = { 0u, 0u, 0u };
		uint64_t ringLastUse[kLumaRingSlots] = { 0u, 0u, 0u };
		bool ringValid[kLumaRingSlots] = { false, false, false };
		uint64_t ringUseCounter = 0u;
		uint64_t ringPlaneUploads = 0u;
		uint64_t ringUploadedBytes = 0u;
		uint64_t legacyFloatUploadedBytes = 0u;
		int ringW = 0, ringH = 0;

		ComPtr<ID3D11Texture2D> chromaRingTex[kChromaRingSlots];
		ComPtr<ID3D11ShaderResourceView> chromaRingSrv[kChromaRingSlots];
		uint64_t chromaRingSeq[kChromaRingSlots] = {};
		uint64_t chromaRingLastUse[kChromaRingSlots] = {};
		float chromaRingNeutral[kChromaRingSlots] = {};
		bool chromaRingValid[kChromaRingSlots] = {};
		int chromaRingW = 0, chromaRingH = 0;

		ComPtr<ID3D11Texture2D> chromaStageTex[kChromaRingSlots];
		DXGI_FORMAT chromaStageFmt[kChromaRingSlots] = {};
		PackedChromaEncoding chromaStageEnc[kChromaRingSlots] = {};
		size_t chromaStageTexelBytes[kChromaRingSlots] = {};
		int chromaStageW[kChromaRingSlots] = {};
		int chromaStageH[kChromaRingSlots] = {};
		uint64_t chromaStageSeq[kChromaRingSlots] = {};
		uint64_t chromaStageLastUse[kChromaRingSlots] = {};
		float chromaStageNeutral[kChromaRingSlots] = {};
		bool chromaStageValid[kChromaRingSlots] = {};

		ComPtr<ID3D11Texture2D> texCb[3];
		ComPtr<ID3D11ShaderResourceView> srvCb[3];
		ComPtr<ID3D11Texture2D> texCr[3];
		ComPtr<ID3D11ShaderResourceView> srvCr[3];
		ComPtr<ID3D11Texture2D> texGrain;
		ComPtr<ID3D11ShaderResourceView> srvGrain;
		ComPtr<ID3D11Texture2D> texGuard;
		ComPtr<ID3D11ShaderResourceView> srvGuard;

		int w = 0, h = 0;
		int cw = 0, ch = 0;
		bool hasChroma = false;
		int grainW = 0, grainH = 0;
		int guardW = 0, guardH = 0;
		std::vector<uint32_t> guardScratch;

		void ResetLumaRingOccupancy()
		{
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				ringSeq[i] = 0u;
				ringLastUse[i] = 0u;
				ringValid[i] = false;
			}
		}

		void ResetChromaRingOccupancy()
		{
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				chromaRingSeq[i] = 0u;
				chromaRingLastUse[i] = 0u;
				chromaRingNeutral[i] = 32768.0f / 65535.0f;
				chromaRingValid[i] = false;
				chromaStageSeq[i] = 0u;
				chromaStageLastUse[i] = 0u;
				chromaStageNeutral[i] = 32768.0f / 65535.0f;
				chromaStageValid[i] = false;
			}
		}

		void ResetRingOccupancy()
		{
			ResetLumaRingOccupancy();
			ResetChromaRingOccupancy();
			ringUseCounter = 0u;
		}

		void ReleaseRingChroma()
		{
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				chromaRingSrv[i].Reset();
				chromaRingTex[i].Reset();
				chromaRingSeq[i] = 0u;
				chromaRingLastUse[i] = 0u;
				chromaRingValid[i] = false;
			}
			chromaRingW = chromaRingH = 0;
		}

		void ReleaseStageChroma()
		{
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				chromaStageTex[i].Reset();
				chromaStageFmt[i] = DXGI_FORMAT_UNKNOWN;
				chromaStageEnc[i] = PackedChromaEncoding::None;
				chromaStageTexelBytes[i] = 0u;
				chromaStageW[i] = 0;
				chromaStageH[i] = 0;
				chromaStageSeq[i] = 0u;
				chromaStageLastUse[i] = 0u;
				chromaStageValid[i] = false;
			}
		}

		void ReleaseRingLuma()
		{
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				ringSrvLuma[i].Reset();
				ringTexLuma[i].Reset();
			}
			ringW = ringH = 0;
			ResetLumaRingOccupancy();
		}

		void ReleaseLegacyTriplet()
		{
			for (int i = 0; i < 3; ++i)
			{
				srvLuma[i].Reset(); texLuma[i].Reset();
				srvCb[i].Reset();   texCb[i].Reset();
				srvCr[i].Reset();   texCr[i].Reset();
			}
			w = h = cw = ch = 0;
			hasChroma = false;
		}

		size_t ComputeVramBytes() const
		{
			size_t bytes = 0u;
			for (int i = 0; i < 3; ++i)
			{
				if (texLuma[i])
					bytes += static_cast<size_t>(w) * static_cast<size_t>(h) * sizeof(float);
				if (texCb[i])
					bytes += static_cast<size_t>(cw) * static_cast<size_t>(ch) * sizeof(float);
				if (texCr[i])
					bytes += static_cast<size_t>(cw) * static_cast<size_t>(ch) * sizeof(float);
			}
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				if (ringTexLuma[i])
					bytes += static_cast<size_t>(ringW) * static_cast<size_t>(ringH) * sizeof(uint16_t);
			}
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				if (chromaRingTex[i] && chromaRingW > 0 && chromaRingH > 0)
					bytes += static_cast<size_t>(chromaRingW) * static_cast<size_t>(chromaRingH) * (2u * sizeof(uint16_t));
				if (chromaStageTex[i] && chromaStageW[i] > 0 && chromaStageH[i] > 0 && chromaStageTexelBytes[i] > 0u)
					bytes += static_cast<size_t>(chromaStageW[i]) * static_cast<size_t>(chromaStageH[i]) * chromaStageTexelBytes[i];
			}
			if (texGrain && grainW > 0 && grainH > 0)
				bytes += static_cast<size_t>(grainW) * static_cast<size_t>(grainH) * sizeof(float);
			if (texGuard && guardW > 0 && guardH > 0)
				bytes += static_cast<size_t>(guardW) * static_cast<size_t>(guardH) * sizeof(uint32_t);
			return bytes;
		}

		void ReleaseAll()
		{
			ReleaseLegacyTriplet();
			ReleaseRingChroma();
			ReleaseStageChroma();
			ReleaseRingLuma();
			srvGrain.Reset(); texGrain.Reset();
			srvGuard.Reset(); texGuard.Reset();
			grainW = grainH = guardW = guardH = 0;
			ringPlaneUploads = 0u;
			ringUploadedBytes = 0u;
			legacyFloatUploadedBytes = 0u;
			guardScratch.clear();
			device.Reset();
		}
	};

	FastObjectGpuUploader::FastObjectGpuUploader() : impl_(new Impl()) {}
	FastObjectGpuUploader::~FastObjectGpuUploader()
	{
		Release();
		delete impl_;
		impl_ = nullptr;
	}

	bool FastObjectGpuUploader::Init(ID3D11Device* device, std::string* why)
	{
		Release();
		if (!device)
		{
			if (why) *why = "null ID3D11Device";
			return false;
		}
		impl_->device = device;
		return true;
	}

	void FastObjectGpuUploader::Release()
	{
		if (impl_)
			impl_->ReleaseAll();
		allocatedVramBytes_ = 0;
	}

	void FastObjectGpuUploader::AbandonDevice()
	{
		Release();
	}

	bool FastObjectGpuUploader::UploadAuxMapsOnly(
		ID3D11DeviceContext* context,
		const Config& cfg,
		const ResidualInput& cpuIn,
		GpuResidualInput& outGpuIn,
		std::string* why)
	{
		outGpuIn = GpuResidualInput{};
		if (!impl_ || !impl_->device || !context || cpuIn.width <= 0 || cpuIn.height <= 0)
		{
			if (why) *why = "invalid uploader state or dimensions for UploadAuxMapsOnly";
			return false;
		}
		ID3D11Device* dev = impl_->device.Get();
		auto makeTexSrv = [&](int tw, int th, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv) -> bool
		{
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(tw);
			td.Height = static_cast<UINT>(th);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = fmt;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)) &&
				SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv));
		};

		// Zero-copy SRV path needs ZERO private luma ring textures: release any prior ring/legacy triplet immediately!
		if (impl_->texLuma[0])
			impl_->ReleaseLegacyTriplet();
		if (impl_->ringTexLuma[0])
			impl_->ReleaseRingLuma();

		const bool wantGrain = (cpuIn.grainVarMap != nullptr && cpuIn.grainGridW > 0 && cpuIn.grainGridH > 0);
		if (wantGrain)
		{
			if (impl_->grainW != cpuIn.grainGridW || impl_->grainH != cpuIn.grainGridH)
			{
				impl_->srvGrain.Reset(); impl_->texGrain.Reset();
				impl_->grainW = impl_->grainH = 0;
				if (!makeTexSrv(cpuIn.grainGridW, cpuIn.grainGridH, DXGI_FORMAT_R32_FLOAT, impl_->texGrain, impl_->srvGrain))
				{
					impl_->srvGrain.Reset(); impl_->texGrain.Reset();
					allocatedVramBytes_ = impl_->ComputeVramBytes();
					if (why) *why = "CreateTexture2D(grainVarMap) failed";
					return false;
				}
				impl_->grainW = cpuIn.grainGridW;
				impl_->grainH = cpuIn.grainGridH;
			}
			context->UpdateSubresource(impl_->texGrain.Get(), 0, nullptr, cpuIn.grainVarMap,
				static_cast<UINT>(cpuIn.grainGridW) * sizeof(float), 0);
			const GrainOriginPrivateTag originTag{ cpuIn.grainOriginSrcX, cpuIn.grainOriginSrcY };
			(void)impl_->srvGrain->SetPrivateData(kGrainOriginPrivateGuid, static_cast<UINT>(sizeof(originTag)), &originTag);
		}

		const bool wantGuard = (cpuIn.guardGridW > 0 && cpuIn.guardGridH > 0 &&
			(cpuIn.blockLabels != nullptr || cpuIn.blockExcluded != nullptr || cpuIn.waterProb != nullptr));
		if (wantGuard)
		{
			if (impl_->guardW != cpuIn.guardGridW || impl_->guardH != cpuIn.guardGridH)
			{
				impl_->srvGuard.Reset(); impl_->texGuard.Reset();
				impl_->guardW = impl_->guardH = 0;
				if (!makeTexSrv(cpuIn.guardGridW, cpuIn.guardGridH, DXGI_FORMAT_R32_UINT, impl_->texGuard, impl_->srvGuard))
				{
					impl_->srvGuard.Reset(); impl_->texGuard.Reset();
					allocatedVramBytes_ = impl_->ComputeVramBytes();
					if (why) *why = "CreateTexture2D(guardMap) failed";
					return false;
				}
				impl_->guardW = cpuIn.guardGridW;
				impl_->guardH = cpuIn.guardGridH;
			}
			BuildGpuGuardGrid(cpuIn, cfg.maxMinorAxisFrac, impl_->guardScratch, cfg.enableP8NvofSplit);
			context->UpdateSubresource(impl_->texGuard.Get(), 0, nullptr, impl_->guardScratch.data(),
				static_cast<UINT>(cpuIn.guardGridW) * sizeof(uint32_t), 0);
		}
		else
		{
			impl_->guardScratch.clear();
		}

		allocatedVramBytes_ = impl_->ComputeVramBytes();
		outGpuIn.width = cpuIn.width;
		outGpuIn.height = cpuIn.height;
		outGpuIn.sourceScale = cpuIn.sourceScale;
		outGpuIn.camPrevToCur = cpuIn.camPrevToCur;
		outGpuIn.camCurToNext = cpuIn.camCurToNext;
		outGpuIn.camPrevUsable = cpuIn.camPrevUsable;
		outGpuIn.camNextUsable = cpuIn.camNextUsable;
		outGpuIn.camSigmaPx = cpuIn.camSigmaPx;
		outGpuIn.picture = cpuIn.picture;
		outGpuIn.sceneDiscontinuity = cpuIn.sceneDiscontinuity;
		outGpuIn.causalTwoBack = cpuIn.causalTwoBack;
		outGpuIn.fadePrev = cpuIn.fadePrev;
		outGpuIn.dtFromPrevSec = cpuIn.dtFromPrevSec;
		outGpuIn.fadeGainPrev = cpuIn.fadeGainPrev;
		outGpuIn.fadeOffsetPrev = cpuIn.fadeOffsetPrev;
		outGpuIn.fadeNext = cpuIn.fadeNext;
		outGpuIn.fadeGainNext = cpuIn.fadeGainNext;
		outGpuIn.fadeOffsetNext = cpuIn.fadeOffsetNext;
		if (wantGrain)
		{
			outGpuIn.grainVarSrv = impl_->srvGrain.Get();
			outGpuIn.grainGridW = cpuIn.grainGridW;
			outGpuIn.grainGridH = cpuIn.grainGridH;
			outGpuIn.grainBlockSrcPx = cpuIn.grainBlockSrcPx;
		}
		outGpuIn.uniformGrainSigma = cpuIn.uniformGrainSigma;
		outGpuIn.uniformChromaGrainSigma = cpuIn.uniformChromaGrainSigma;
		if (wantGuard)
		{
			outGpuIn.guardMapSrv = impl_->srvGuard.Get();
			outGpuIn.guardGridW = cpuIn.guardGridW;
			outGpuIn.guardGridH = cpuIn.guardGridH;
			outGpuIn.guardBlockSrcPx = cpuIn.guardBlockSrcPx;
		}
		return true;
	}

	bool FastObjectGpuUploader::Upload(
		ID3D11DeviceContext* context,
		const Config& cfg,
		const ResidualInput& cpuIn,
		GpuResidualInput& outGpuIn,
		std::string* why)
	{
		outGpuIn = GpuResidualInput{};
		if (!impl_->device || !context || !cpuIn.lumaPrev || !cpuIn.lumaCur || !cpuIn.lumaNext ||
			cpuIn.width <= 0 || cpuIn.height <= 0)
		{
			if (why) *why = "invalid uploader state or missing luma pointers";
			return false;
		}

		ID3D11Device* dev = impl_->device.Get();
		const bool wantChroma = cfg.enableChromaResidual &&
			cpuIn.cbPrev != nullptr && cpuIn.cbCur != nullptr && cpuIn.cbNext != nullptr &&
			cpuIn.crPrev != nullptr && cpuIn.crCur != nullptr && cpuIn.crNext != nullptr;
		const int reqCw = (wantChroma && cpuIn.chromaWidth > 0) ? cpuIn.chromaWidth : cpuIn.width;
		const int reqCh = (wantChroma && cpuIn.chromaHeight > 0) ? cpuIn.chromaHeight : cpuIn.height;

		auto makeTexSrv = [&](int tw, int th, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv) -> bool
		{
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(tw);
			td.Height = static_cast<UINT>(th);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = fmt;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)) &&
				SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv));
		};

		auto recomputeVram = [&]() -> size_t
		{
			allocatedVramBytes_ = impl_->ComputeVramBytes();
			return allocatedVramBytes_;
		};

		// Keep VRAM mutually exclusive between legacy float triplet and live R16_UNORM ring.
		if (impl_->ringTexLuma[0])
			impl_->ReleaseRingLuma();

		if (impl_->w != cpuIn.width || impl_->h != cpuIn.height || impl_->hasChroma != wantChroma ||
			(wantChroma && (impl_->cw != reqCw || impl_->ch != reqCh)))
		{
			auto resetTriplet = [&]()
			{
				impl_->ReleaseLegacyTriplet();
				recomputeVram();
			};
			resetTriplet();
			for (int i = 0; i < 3; ++i)
			{
				if (!makeTexSrv(cpuIn.width, cpuIn.height, DXGI_FORMAT_R32_FLOAT, impl_->texLuma[i], impl_->srvLuma[i]))
				{
					resetTriplet();
					if (why) *why = "CreateTexture2D(luma) failed";
					return false;
				}
				if (wantChroma)
				{
					if (!makeTexSrv(reqCw, reqCh, DXGI_FORMAT_R32_FLOAT, impl_->texCb[i], impl_->srvCb[i]) ||
						!makeTexSrv(reqCw, reqCh, DXGI_FORMAT_R32_FLOAT, impl_->texCr[i], impl_->srvCr[i]))
					{
						resetTriplet();
						if (why) *why = "CreateTexture2D(chroma) failed";
						return false;
					}
				}
			}
			impl_->w = cpuIn.width;
			impl_->h = cpuIn.height;
			impl_->cw = wantChroma ? reqCw : 0;
			impl_->ch = wantChroma ? reqCh : 0;
			impl_->hasChroma = wantChroma;
		}

		const UINT rowPitchFloat = static_cast<UINT>(cpuIn.width) * sizeof(float);
		context->UpdateSubresource(impl_->texLuma[0].Get(), 0, nullptr, cpuIn.lumaPrev, rowPitchFloat, 0);
		context->UpdateSubresource(impl_->texLuma[1].Get(), 0, nullptr, cpuIn.lumaCur, rowPitchFloat, 0);
		context->UpdateSubresource(impl_->texLuma[2].Get(), 0, nullptr, cpuIn.lumaNext, rowPitchFloat, 0);
		impl_->legacyFloatUploadedBytes += 3ull * static_cast<uint64_t>(cpuIn.width) * static_cast<uint64_t>(cpuIn.height) * sizeof(float);

		if (wantChroma)
		{
			const UINT chromaPitchFloat = static_cast<UINT>(reqCw) * sizeof(float);
			context->UpdateSubresource(impl_->texCb[0].Get(), 0, nullptr, cpuIn.cbPrev, chromaPitchFloat, 0);
			context->UpdateSubresource(impl_->texCb[1].Get(), 0, nullptr, cpuIn.cbCur, chromaPitchFloat, 0);
			context->UpdateSubresource(impl_->texCb[2].Get(), 0, nullptr, cpuIn.cbNext, chromaPitchFloat, 0);
			context->UpdateSubresource(impl_->texCr[0].Get(), 0, nullptr, cpuIn.crPrev, chromaPitchFloat, 0);
			context->UpdateSubresource(impl_->texCr[1].Get(), 0, nullptr, cpuIn.crCur, chromaPitchFloat, 0);
			context->UpdateSubresource(impl_->texCr[2].Get(), 0, nullptr, cpuIn.crNext, chromaPitchFloat, 0);
		}

		const bool wantGrain = (cpuIn.grainVarMap != nullptr && cpuIn.grainGridW > 0 && cpuIn.grainGridH > 0);
		if (wantGrain)
		{
			if (impl_->grainW != cpuIn.grainGridW || impl_->grainH != cpuIn.grainGridH)
			{
				impl_->srvGrain.Reset(); impl_->texGrain.Reset();
				impl_->grainW = impl_->grainH = 0;
				if (!makeTexSrv(cpuIn.grainGridW, cpuIn.grainGridH, DXGI_FORMAT_R32_FLOAT, impl_->texGrain, impl_->srvGrain))
				{
					impl_->srvGrain.Reset(); impl_->texGrain.Reset();
					recomputeVram();
					if (why) *why = "CreateTexture2D(grainVarMap) failed";
					return false;
				}
				impl_->grainW = cpuIn.grainGridW;
				impl_->grainH = cpuIn.grainGridH;
			}
			context->UpdateSubresource(impl_->texGrain.Get(), 0, nullptr, cpuIn.grainVarMap,
				static_cast<UINT>(cpuIn.grainGridW) * sizeof(float), 0);
			const GrainOriginPrivateTag originTag{ cpuIn.grainOriginSrcX, cpuIn.grainOriginSrcY };
			(void)impl_->srvGrain->SetPrivateData(kGrainOriginPrivateGuid, static_cast<UINT>(sizeof(originTag)), &originTag);
		}

		const bool wantGuard = (cpuIn.guardGridW > 0 && cpuIn.guardGridH > 0 &&
			(cpuIn.blockLabels != nullptr || cpuIn.blockExcluded != nullptr || cpuIn.waterProb != nullptr));
		if (wantGuard)
		{
			if (impl_->guardW != cpuIn.guardGridW || impl_->guardH != cpuIn.guardGridH)
			{
				impl_->srvGuard.Reset(); impl_->texGuard.Reset();
				impl_->guardW = impl_->guardH = 0;
				if (!makeTexSrv(cpuIn.guardGridW, cpuIn.guardGridH, DXGI_FORMAT_R32_UINT, impl_->texGuard, impl_->srvGuard))
				{
					impl_->srvGuard.Reset(); impl_->texGuard.Reset();
					recomputeVram();
					if (why) *why = "CreateTexture2D(guardMap) failed";
					return false;
				}
				impl_->guardW = cpuIn.guardGridW;
				impl_->guardH = cpuIn.guardGridH;
			}
			BuildGpuGuardGrid(cpuIn, cfg.maxMinorAxisFrac, impl_->guardScratch, cfg.enableP8NvofSplit);
			context->UpdateSubresource(impl_->texGuard.Get(), 0, nullptr, impl_->guardScratch.data(),
				static_cast<UINT>(cpuIn.guardGridW) * sizeof(uint32_t), 0);
		}
		else
		{
			// Clear stale cached guard mask on wantGuard: true -> false transitions (M5-AUD-M1).
			impl_->guardScratch.clear();
		}

		recomputeVram();

		outGpuIn.lumaPrevSrv = impl_->srvLuma[0].Get();
		outGpuIn.lumaCurSrv = impl_->srvLuma[1].Get();
		outGpuIn.lumaNextSrv = impl_->srvLuma[2].Get();
		outGpuIn.width = cpuIn.width;
		outGpuIn.height = cpuIn.height;
		outGpuIn.sourceScale = cpuIn.sourceScale;
		if (wantChroma)
		{
			outGpuIn.cbPrevSrv = impl_->srvCb[0].Get();
			outGpuIn.cbCurSrv = impl_->srvCb[1].Get();
			outGpuIn.cbNextSrv = impl_->srvCb[2].Get();
			outGpuIn.crPrevSrv = impl_->srvCr[0].Get();
			outGpuIn.crCurSrv = impl_->srvCr[1].Get();
			outGpuIn.crNextSrv = impl_->srvCr[2].Get();
			outGpuIn.chromaWidth = cpuIn.chromaWidth;
			outGpuIn.chromaHeight = cpuIn.chromaHeight;
		}
		outGpuIn.camPrevToCur = cpuIn.camPrevToCur;
		outGpuIn.camCurToNext = cpuIn.camCurToNext;
		outGpuIn.camPrevUsable = cpuIn.camPrevUsable;
		outGpuIn.camNextUsable = cpuIn.camNextUsable;
		outGpuIn.camSigmaPx = cpuIn.camSigmaPx;
		outGpuIn.picture = cpuIn.picture;
		outGpuIn.sceneDiscontinuity = cpuIn.sceneDiscontinuity;
		outGpuIn.causalTwoBack = cpuIn.causalTwoBack;
		outGpuIn.fadePrev = cpuIn.fadePrev;
		outGpuIn.dtFromPrevSec = cpuIn.dtFromPrevSec;
		outGpuIn.fadeGainPrev = cpuIn.fadeGainPrev;
		outGpuIn.fadeOffsetPrev = cpuIn.fadeOffsetPrev;
		outGpuIn.fadeNext = cpuIn.fadeNext;
		outGpuIn.fadeGainNext = cpuIn.fadeGainNext;
		outGpuIn.fadeOffsetNext = cpuIn.fadeOffsetNext;
		if (wantGrain)
		{
			outGpuIn.grainVarSrv = impl_->srvGrain.Get();
			outGpuIn.grainGridW = cpuIn.grainGridW;
			outGpuIn.grainGridH = cpuIn.grainGridH;
			outGpuIn.grainBlockSrcPx = cpuIn.grainBlockSrcPx;
		}
		// Preserve negative sentinel (< 0.0) so GPU runs its Camera-block MAD fallback (HIGH-1).
		outGpuIn.uniformGrainSigma = cpuIn.uniformGrainSigma;
		outGpuIn.uniformChromaGrainSigma = cpuIn.uniformChromaGrainSigma;
		if (wantGuard)
		{
			outGpuIn.guardMapSrv = impl_->srvGuard.Get();
			outGpuIn.guardGridW = cpuIn.guardGridW;
			outGpuIn.guardGridH = cpuIn.guardGridH;
			outGpuIn.guardBlockSrcPx = cpuIn.guardBlockSrcPx;
		}
		return true;
	}

	bool FastObjectGpuUploader::UploadLumaRingU16(
		ID3D11DeviceContext* context,
		const Config& cfg,
		const ResidualInput& cpuIn,
		uint64_t prevSeq,
		const uint16_t* prevU16,
		uint64_t curSeq,
		const uint16_t* curU16,
		uint64_t nextSeq,
		const uint16_t* nextU16,
		GpuResidualInput& outGpuIn,
		std::string* why)
	{
		outGpuIn = GpuResidualInput{};
		if (!impl_->device || !context || !prevU16 || !curU16 || !nextU16 ||
			prevSeq == 0u || curSeq == 0u || nextSeq == 0u ||
			cpuIn.width <= 0 || cpuIn.height <= 0)
		{
			if (why) *why = "invalid uploader ring state or missing uint16 luma pointers";
			return false;
		}

		ID3D11Device* dev = impl_->device.Get();
		auto makeTexSrv = [&](int tw, int th, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv) -> bool
		{
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(tw);
			td.Height = static_cast<UINT>(th);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = fmt;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)) &&
				SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv));
		};
		auto recomputeVram = [&]() -> size_t
		{
			allocatedVramBytes_ = impl_->ComputeVramBytes();
			return allocatedVramBytes_;
		};

		// Keep VRAM mutually exclusive between legacy float triplet and live R16_UNORM ring.
		if (impl_->texLuma[0])
			impl_->ReleaseLegacyTriplet();

		if (impl_->ringW != cpuIn.width || impl_->ringH != cpuIn.height || !impl_->ringTexLuma[0])
		{
			impl_->ReleaseRingLuma();
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				if (!makeTexSrv(cpuIn.width, cpuIn.height, DXGI_FORMAT_R16_UNORM, impl_->ringTexLuma[i], impl_->ringSrvLuma[i]))
				{
					impl_->ReleaseRingLuma();
					recomputeVram();
					if (why) *why = "CreateTexture2D(R16_UNORM luma ring) failed";
					return false;
				}
			}
			impl_->ringW = cpuIn.width;
			impl_->ringH = cpuIn.height;
		}

		const uint64_t useTick = ++impl_->ringUseCounter;
		auto findResident = [&](uint64_t seq) -> int
		{
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				if (impl_->ringValid[i] && impl_->ringSeq[i] == seq)
					return i;
			}
			return -1;
		};

		// Pin all already-resident sequences in this triplet BEFORE evicting any missing slot.
		uint32_t pinnedMask = 0u;
		const uint64_t neededSeqs[3] = { prevSeq, curSeq, nextSeq };
		for (int k = 0; k < 3; ++k)
		{
			const int hit = findResident(neededSeqs[k]);
			if (hit >= 0)
				pinnedMask |= (1u << hit);
		}

		const UINT rowPitchU16 = static_cast<UINT>(cpuIn.width) * sizeof(uint16_t);
		const uint64_t planeBytesU16 = static_cast<uint64_t>(cpuIn.width) * static_cast<uint64_t>(cpuIn.height) * sizeof(uint16_t);
		auto ensureSlot = [&](uint64_t seq, const uint16_t* data) -> int
		{
			const int hit = findResident(seq);
			if (hit >= 0)
			{
				impl_->ringLastUse[hit] = useTick;
				pinnedMask |= (1u << hit);
				return hit;
			}
			int victim = -1;
			for (int i = 0; i < kLumaRingSlots; ++i)
			{
				if ((pinnedMask & (1u << i)) != 0u)
					continue;
				if (!impl_->ringValid[i])
				{
					victim = i;
					break;
				}
				if (victim < 0 || impl_->ringLastUse[i] < impl_->ringLastUse[victim])
					victim = i;
			}
			if (victim < 0)
				victim = 0;
			context->UpdateSubresource(impl_->ringTexLuma[victim].Get(), 0, nullptr, data, rowPitchU16, 0);
			impl_->ringSeq[victim] = seq;
			impl_->ringValid[victim] = true;
			impl_->ringLastUse[victim] = useTick;
			pinnedMask |= (1u << victim);
			++impl_->ringPlaneUploads;
			impl_->ringUploadedBytes += planeBytesU16;
			return victim;
		};

		const int sPrev = ensureSlot(prevSeq, prevU16);
		const int sCur = ensureSlot(curSeq, curU16);
		const int sNext = ensureSlot(nextSeq, nextU16);

		const bool wantGrain = (cpuIn.grainVarMap != nullptr && cpuIn.grainGridW > 0 && cpuIn.grainGridH > 0);
		if (wantGrain)
		{
			if (impl_->grainW != cpuIn.grainGridW || impl_->grainH != cpuIn.grainGridH)
			{
				impl_->srvGrain.Reset(); impl_->texGrain.Reset();
				impl_->grainW = impl_->grainH = 0;
				if (!makeTexSrv(cpuIn.grainGridW, cpuIn.grainGridH, DXGI_FORMAT_R32_FLOAT, impl_->texGrain, impl_->srvGrain))
				{
					impl_->srvGrain.Reset(); impl_->texGrain.Reset();
					recomputeVram();
					if (why) *why = "CreateTexture2D(grainVarMap) failed";
					return false;
				}
				impl_->grainW = cpuIn.grainGridW;
				impl_->grainH = cpuIn.grainGridH;
			}
			context->UpdateSubresource(impl_->texGrain.Get(), 0, nullptr, cpuIn.grainVarMap,
				static_cast<UINT>(cpuIn.grainGridW) * sizeof(float), 0);
			const GrainOriginPrivateTag originTag{ cpuIn.grainOriginSrcX, cpuIn.grainOriginSrcY };
			(void)impl_->srvGrain->SetPrivateData(kGrainOriginPrivateGuid, static_cast<UINT>(sizeof(originTag)), &originTag);
		}

		const bool wantGuard = (cpuIn.guardGridW > 0 && cpuIn.guardGridH > 0 &&
			(cpuIn.blockLabels != nullptr || cpuIn.blockExcluded != nullptr || cpuIn.waterProb != nullptr));
		if (wantGuard)
		{
			if (impl_->guardW != cpuIn.guardGridW || impl_->guardH != cpuIn.guardGridH)
			{
				impl_->srvGuard.Reset(); impl_->texGuard.Reset();
				impl_->guardW = impl_->guardH = 0;
				if (!makeTexSrv(cpuIn.guardGridW, cpuIn.guardGridH, DXGI_FORMAT_R32_UINT, impl_->texGuard, impl_->srvGuard))
				{
					impl_->srvGuard.Reset(); impl_->texGuard.Reset();
					recomputeVram();
					if (why) *why = "CreateTexture2D(guardMap) failed";
					return false;
				}
				impl_->guardW = cpuIn.guardGridW;
				impl_->guardH = cpuIn.guardGridH;
			}
			BuildGpuGuardGrid(cpuIn, cfg.maxMinorAxisFrac, impl_->guardScratch, cfg.enableP8NvofSplit);
			context->UpdateSubresource(impl_->texGuard.Get(), 0, nullptr, impl_->guardScratch.data(),
				static_cast<UINT>(cpuIn.guardGridW) * sizeof(uint32_t), 0);
		}
		else
		{
			impl_->guardScratch.clear();
		}

		recomputeVram();

		outGpuIn.lumaPrevSrv = impl_->ringSrvLuma[sPrev].Get();
		outGpuIn.lumaCurSrv = impl_->ringSrvLuma[sCur].Get();
		outGpuIn.lumaNextSrv = impl_->ringSrvLuma[sNext].Get();
		outGpuIn.width = cpuIn.width;
		outGpuIn.height = cpuIn.height;
		outGpuIn.sourceScale = cpuIn.sourceScale;
		outGpuIn.camPrevToCur = cpuIn.camPrevToCur;
		outGpuIn.camCurToNext = cpuIn.camCurToNext;
		outGpuIn.camPrevUsable = cpuIn.camPrevUsable;
		outGpuIn.camNextUsable = cpuIn.camNextUsable;
		outGpuIn.camSigmaPx = cpuIn.camSigmaPx;
		outGpuIn.picture = cpuIn.picture;
		outGpuIn.sceneDiscontinuity = cpuIn.sceneDiscontinuity;
		outGpuIn.causalTwoBack = cpuIn.causalTwoBack;
		outGpuIn.fadePrev = cpuIn.fadePrev;
		outGpuIn.dtFromPrevSec = cpuIn.dtFromPrevSec;
		outGpuIn.fadeGainPrev = cpuIn.fadeGainPrev;
		outGpuIn.fadeOffsetPrev = cpuIn.fadeOffsetPrev;
		outGpuIn.fadeNext = cpuIn.fadeNext;
		outGpuIn.fadeGainNext = cpuIn.fadeGainNext;
		outGpuIn.fadeOffsetNext = cpuIn.fadeOffsetNext;
		if (wantGrain)
		{
			outGpuIn.grainVarSrv = impl_->srvGrain.Get();
			outGpuIn.grainGridW = cpuIn.grainGridW;
			outGpuIn.grainGridH = cpuIn.grainGridH;
			outGpuIn.grainBlockSrcPx = cpuIn.grainBlockSrcPx;
		}
		outGpuIn.uniformGrainSigma = cpuIn.uniformGrainSigma;
		outGpuIn.uniformChromaGrainSigma = cpuIn.uniformChromaGrainSigma;
		if (wantGuard)
		{
			outGpuIn.guardMapSrv = impl_->srvGuard.Get();
			outGpuIn.guardGridW = cpuIn.guardGridW;
			outGpuIn.guardGridH = cpuIn.guardGridH;
			outGpuIn.guardBlockSrcPx = cpuIn.guardBlockSrcPx;
		}
		return true;
	}

	void FastObjectGpuUploader::ResetLumaRing()
	{
		if (impl_)
			impl_->ResetRingOccupancy();
	}

	bool FastObjectGpuUploader::LookupChromaRingSrv(
		uint64_t seq,
		ID3D11ShaderResourceView*& outSrv,
		int& outCw,
		int& outCh,
		float& outNeutral)
	{
		outSrv = nullptr;
		outCw = 0;
		outCh = 0;
		outNeutral = 32768.0f / 65535.0f;
		if (!impl_ || seq == 0u || impl_->chromaRingW <= 0 || impl_->chromaRingH <= 0)
			return false;
		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (impl_->chromaRingValid[i] && impl_->chromaRingSeq[i] == seq && impl_->chromaRingSrv[i])
			{
				impl_->chromaRingLastUse[i] = ++impl_->ringUseCounter;
				outSrv = impl_->chromaRingSrv[i].Get();
				outCw = impl_->chromaRingW;
				outCh = impl_->chromaRingH;
				outNeutral = impl_->chromaRingNeutral[i];
				return true;
			}
		}
		return false;
	}

	bool FastObjectGpuUploader::AcquireChromaRingTarget(
		uint64_t seq,
		int cw,
		int ch,
		float neutral,
		ID3D11Texture2D*& outTex,
		ID3D11ShaderResourceView*& outSrv,
		std::string* why)
	{
		outTex = nullptr;
		outSrv = nullptr;
		if (!impl_ || !impl_->device || seq == 0u || cw <= 0 || ch <= 0)
		{
			if (why) *why = "invalid chroma ring target parameters";
			return false;
		}
		ID3D11Device* dev = impl_->device.Get();
		if (impl_->chromaRingW != cw || impl_->chromaRingH != ch || !impl_->chromaRingTex[0])
		{
			impl_->ReleaseRingChroma();
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(cw);
			td.Height = static_cast<UINT>(ch);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R16G16_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				if (FAILED(dev->CreateTexture2D(&td, nullptr, &impl_->chromaRingTex[i])) ||
					FAILED(dev->CreateShaderResourceView(impl_->chromaRingTex[i].Get(), nullptr, &impl_->chromaRingSrv[i])))
				{
					impl_->ReleaseRingChroma();
					allocatedVramBytes_ = impl_->ComputeVramBytes();
					if (why) *why = "CreateTexture2D(R16G16_UNORM chroma ring) failed";
					return false;
				}
			}
			impl_->chromaRingW = cw;
			impl_->chromaRingH = ch;
			allocatedVramBytes_ = impl_->ComputeVramBytes();
		}
		int slot = -1;
		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (impl_->chromaRingValid[i] && impl_->chromaRingSeq[i] == seq)
			{
				slot = i;
				break;
			}
		}
		if (slot < 0)
		{
			for (int i = 0; i < kChromaRingSlots; ++i)
			{
				if (!impl_->chromaRingValid[i])
				{
					slot = i;
					break;
				}
				if (slot < 0 || impl_->chromaRingLastUse[i] < impl_->chromaRingLastUse[slot])
					slot = i;
			}
		}
		if (slot < 0)
			slot = 0;
		impl_->chromaRingSeq[slot] = seq;
		impl_->chromaRingLastUse[slot] = ++impl_->ringUseCounter;
		impl_->chromaRingNeutral[slot] = neutral;
		impl_->chromaRingValid[slot] = true;
		outTex = impl_->chromaRingTex[slot].Get();
		outSrv = impl_->chromaRingSrv[slot].Get();
		return true;
	}

	bool FastObjectGpuUploader::UploadPackedChromaSlot(
		ID3D11DeviceContext* context,
		uint64_t seq,
		int cw,
		int ch,
		const uint16_t* packedRg16,
		float neutral,
		ID3D11ShaderResourceView*& outSrv,
		std::string* why)
	{
		outSrv = nullptr;
		if (!context || !packedRg16)
		{
			if (why) *why = "null context or packedRg16 buffer";
			return false;
		}
		int existingCw = 0, existingCh = 0;
		float existingNeutral = neutral;
		if (LookupChromaRingSrv(seq, outSrv, existingCw, existingCh, existingNeutral) &&
			existingCw == cw && existingCh == ch &&
			std::fabs(existingNeutral - neutral) <= 1e-6f)
		{
			return true;
		}
		ID3D11Texture2D* dstTex = nullptr;
		if (!AcquireChromaRingTarget(seq, cw, ch, neutral, dstTex, outSrv, why))
			return false;
		context->UpdateSubresource(dstTex, 0, nullptr, packedRg16,
			static_cast<UINT>(cw) * static_cast<UINT>(2u * sizeof(uint16_t)), 0);
		return true;
	}

	bool FastObjectGpuUploader::InspectAndStagePackedChromaSrv(
		ID3D11DeviceContext* context,
		uint64_t seq,
		ID3D11ShaderResourceView* srv,
		int& outCw,
		int& outCh,
		float& outNeutral,
		std::string* why)
	{
		outCw = 0;
		outCh = 0;
		outNeutral = 0.5f;
		if (!impl_ || !impl_->device || !context || seq == 0u || !srv)
		{
			if (why) *why = "invalid chroma SRV staging inputs";
			return false;
		}
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		PackedChromaEncoding enc = PackedChromaEncoding::None;
		size_t texelBytes = 0u;
		UINT mip = 0u;
		if (!InspectPackedChromaSrv(srv, fmt, enc, outNeutral, texelBytes, mip))
		{
			if (why) *why = "unsupported packed cbCr SRV format";
			return false;
		}
		ComPtr<ID3D11Resource> res;
		srv->GetResource(&res);
		ComPtr<ID3D11Texture2D> srcTex;
		if (!res || FAILED(res.As(&srcTex)) || !srcTex)
		{
			if (why) *why = "packed cbCr SRV is not backed by ID3D11Texture2D";
			return false;
		}
		D3D11_TEXTURE2D_DESC srcDesc = {};
		srcTex->GetDesc(&srcDesc);
		const int mipW = static_cast<int>((std::max)(1u, srcDesc.Width >> mip));
		const int mipH = static_cast<int>((std::max)(1u, srcDesc.Height >> mip));
		outCw = mipW;
		outCh = mipH;

		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (impl_->chromaRingValid[i] && impl_->chromaRingSeq[i] == seq && impl_->chromaRingSrv[i].Get() == srv)
			{
				outNeutral = impl_->chromaRingNeutral[i];
				break;
			}
		}

		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (impl_->chromaStageValid[i] && impl_->chromaStageSeq[i] == seq &&
				impl_->chromaStageW[i] == mipW && impl_->chromaStageH[i] == mipH &&
				impl_->chromaStageFmt[i] == fmt && impl_->chromaStageEnc[i] == enc &&
				std::fabs(impl_->chromaStageNeutral[i] - outNeutral) <= 1e-6f &&
				impl_->chromaStageTex[i])
			{
				impl_->chromaStageLastUse[i] = ++impl_->ringUseCounter;
				return true;
			}
		}

		int victim = -1;
		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (!impl_->chromaStageValid[i])
			{
				victim = i;
				break;
			}
			if (victim < 0 || impl_->chromaStageLastUse[i] < impl_->chromaStageLastUse[victim])
				victim = i;
		}
		if (victim < 0)
			victim = 0;

		if (!impl_->chromaStageTex[victim] ||
			impl_->chromaStageFmt[victim] != fmt ||
			impl_->chromaStageW[victim] != mipW ||
			impl_->chromaStageH[victim] != mipH)
		{
			impl_->chromaStageTex[victim].Reset();
			impl_->chromaStageValid[victim] = false;
			impl_->chromaStageW[victim] = 0;
			impl_->chromaStageH[victim] = 0;
			impl_->chromaStageTexelBytes[victim] = 0u;

			D3D11_TEXTURE2D_DESC stDesc = {};
			stDesc.Width = static_cast<UINT>(mipW);
			stDesc.Height = static_cast<UINT>(mipH);
			stDesc.MipLevels = 1;
			stDesc.ArraySize = 1;
			stDesc.Format = fmt;
			stDesc.SampleDesc.Count = 1;
			stDesc.Usage = D3D11_USAGE_STAGING;
			stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(impl_->device->CreateTexture2D(&stDesc, nullptr, &impl_->chromaStageTex[victim])))
			{
				allocatedVramBytes_ = impl_->ComputeVramBytes();
				if (why) *why = "CreateTexture2D(STAGING packed cbCr) failed";
				return false;
			}
			impl_->chromaStageFmt[victim] = fmt;
			impl_->chromaStageEnc[victim] = enc;
			impl_->chromaStageTexelBytes[victim] = texelBytes;
			impl_->chromaStageW[victim] = mipW;
			impl_->chromaStageH[victim] = mipH;
			allocatedVramBytes_ = impl_->ComputeVramBytes();
		}

		context->CopySubresourceRegion(impl_->chromaStageTex[victim].Get(), 0, 0, 0, 0, srcTex.Get(), mip, nullptr);
		impl_->chromaStageSeq[victim] = seq;
		impl_->chromaStageNeutral[victim] = outNeutral;
		impl_->chromaStageLastUse[victim] = ++impl_->ringUseCounter;
		impl_->chromaStageValid[victim] = true;
		return true;
	}

	bool FastObjectGpuUploader::TryReadStagedChroma(
		ID3D11DeviceContext* context,
		uint64_t seq,
		std::vector<float>& outCb,
		std::vector<float>& outCr,
		int& outCw,
		int& outCh)
	{
		outCw = 0;
		outCh = 0;
		if (!impl_ || !context || seq == 0u)
			return false;
		int slot = -1;
		for (int i = 0; i < kChromaRingSlots; ++i)
		{
			if (impl_->chromaStageValid[i] && impl_->chromaStageSeq[i] == seq && impl_->chromaStageTex[i])
			{
				slot = i;
				break;
			}
		}
		if (slot < 0)
			return false;

		D3D11_MAPPED_SUBRESOURCE mapped = {};
		const HRESULT mhr = context->Map(impl_->chromaStageTex[slot].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (FAILED(mhr) || mapped.pData == nullptr)
		{
			if (SUCCEEDED(mhr))
				context->Unmap(impl_->chromaStageTex[slot].Get(), 0);
			return false;
		}

		const int sw = impl_->chromaStageW[slot];
		const int sh = impl_->chromaStageH[slot];
		const float neutral = impl_->chromaStageNeutral[slot];
		const PackedChromaEncoding enc = impl_->chromaStageEnc[slot];
		const size_t total = static_cast<size_t>(sw) * static_cast<size_t>(sh);
		outCb.resize(total);
		outCr.resize(total);
		const unsigned char* basePtr = static_cast<const unsigned char*>(mapped.pData);

		for (int y = 0; y < sh; ++y)
		{
			const unsigned char* rowPtr = basePtr + static_cast<size_t>(y) * static_cast<size_t>(mapped.RowPitch);
			float* dstB = &outCb[static_cast<size_t>(y) * static_cast<size_t>(sw)];
			float* dstR = &outCr[static_cast<size_t>(y) * static_cast<size_t>(sw)];
			switch (enc)
			{
			case PackedChromaEncoding::Rg8Unorm:
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = static_cast<float>(rowPtr[2 * x]) * (1.0f / 255.0f) - neutral;
					dstR[x] = static_cast<float>(rowPtr[2 * x + 1]) * (1.0f / 255.0f) - neutral;
				}
				break;
			case PackedChromaEncoding::Rg16Unorm:
			{
				const uint16_t* row16 = reinterpret_cast<const uint16_t*>(rowPtr);
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = static_cast<float>(row16[2 * x]) * (1.0f / 65535.0f) - neutral;
					dstR[x] = static_cast<float>(row16[2 * x + 1]) * (1.0f / 65535.0f) - neutral;
				}
				break;
			}
			case PackedChromaEncoding::Rg16Float:
			{
				const uint16_t* row16 = reinterpret_cast<const uint16_t*>(rowPtr);
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = DecodeBinary16ToFloat(row16[2 * x]) - neutral;
					dstR[x] = DecodeBinary16ToFloat(row16[2 * x + 1]) - neutral;
				}
				break;
			}
			case PackedChromaEncoding::Rg32Float:
			{
				const float* row32 = reinterpret_cast<const float*>(rowPtr);
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = row32[2 * x] - neutral;
					dstR[x] = row32[2 * x + 1] - neutral;
				}
				break;
			}
			case PackedChromaEncoding::Rg8Snorm:
			{
				const signed char* rowS8 = reinterpret_cast<const signed char*>(rowPtr);
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = std::fmax(-1.0f, static_cast<float>(rowS8[2 * x]) * (1.0f / 127.0f)) - neutral;
					dstR[x] = std::fmax(-1.0f, static_cast<float>(rowS8[2 * x + 1]) * (1.0f / 127.0f)) - neutral;
				}
				break;
			}
			case PackedChromaEncoding::Rg16Snorm:
			{
				const int16_t* rowS16 = reinterpret_cast<const int16_t*>(rowPtr);
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = std::fmax(-1.0f, static_cast<float>(rowS16[2 * x]) * (1.0f / 32767.0f)) - neutral;
					dstR[x] = std::fmax(-1.0f, static_cast<float>(rowS16[2 * x + 1]) * (1.0f / 32767.0f)) - neutral;
				}
				break;
			}
			default:
				for (int x = 0; x < sw; ++x)
				{
					dstB[x] = 0.0f;
					dstR[x] = 0.0f;
				}
				break;
			}
		}

		context->Unmap(impl_->chromaStageTex[slot].Get(), 0);
		outCw = sw;
		outCh = sh;
		return true;
	}

	uint64_t FastObjectGpuUploader::LumaRingPlaneUploads() const
	{
		return impl_ ? impl_->ringPlaneUploads : 0u;
	}

	uint64_t FastObjectGpuUploader::LumaRingUploadedBytes() const
	{
		return impl_ ? impl_->ringUploadedBytes : 0u;
	}

	uint64_t FastObjectGpuUploader::LegacyFloatUploadedBytes() const
	{
		return impl_ ? impl_->legacyFloatUploadedBytes : 0u;
	}

	const uint32_t* FastObjectGpuUploader::LastGuardGrid() const
	{
		return (impl_ && !impl_->guardScratch.empty()) ? impl_->guardScratch.data() : nullptr;
	}

	size_t FastObjectGpuUploader::LastGuardGridSize() const
	{
		return impl_ ? impl_->guardScratch.size() : 0u;
	}
#else
	struct FastObjectGpu::Impl {};
	FastObjectGpu::FastObjectGpu() : impl_(nullptr) {}
	FastObjectGpu::~FastObjectGpu() {}
	void FastObjectGpu::SetFailure(GpuFailure f, const std::string& msg) { lastFailure_ = f; lastError_ = msg; }
	void FastObjectGpu::Release() { ready_ = false; allocatedVramBytes_ = 0; }
	void FastObjectGpu::AbandonDevice() { Release(); }
	bool FastObjectGpu::Init(ID3D11Device*, std::string* why)
	{
		SetFailure(GpuFailure::Unavailable, "D3D11 requires Windows");
		if (why) *why = lastError_;
		return false;
	}
	bool FastObjectGpu::EnsureFrameResources(int, int, bool, bool) { return false; }
	bool FastObjectGpu::Submit(ID3D11DeviceContext*, const Config&, const GpuResidualInput&, uint64_t, uint64_t) { return false; }
	bool FastObjectGpu::Collect(ID3D11DeviceContext*, bool, GpuReadbackResult& out) { out.Clear(); return false; }
	void FastObjectGpu::Flush(ID3D11DeviceContext*) {}
	bool FastObjectGpu::RunSync(ID3D11DeviceContext*, const Config&, const GpuResidualInput&, GpuReadbackResult& out, uint64_t) { out.Clear(); return false; }
	int FastObjectGpu::PendingCount() const { return 0; }
	uint32_t FastObjectGpu::StagingDrops() const { return 0u; }
	uint32_t FastObjectGpu::CompactCapacity() const { return kMaxActiveCells; }
	uint32_t FastObjectGpu::CapacityUpgradeCount() const { return 0u; }
	uint32_t FastObjectGpu::MadReuseCount() const { return 0u; }
	void FastObjectGpu::ResetMadState() {}
	ID3D11ShaderResourceView* FastObjectGpu::ZMapSrv() const { return nullptr; }
	ID3D11ShaderResourceView* FastObjectGpu::CellGridSrv() const { return nullptr; }
	bool FastObjectGpu::BuildSweptCorridorMask(ID3D11DeviceContext*, const GpuSweptMaskInput&, ID3D11ShaderResourceView*& outSrv, ID3D11Texture2D** outTex, uint32_t* outCnt)
	{ outSrv = nullptr; if (outTex) *outTex = nullptr; if (outCnt) *outCnt = 0u; return false; }
	ID3D11ShaderResourceView* FastObjectGpu::SweptCorridorMaskSrv() const { return nullptr; }
	ID3D11Texture2D* FastObjectGpu::SweptCorridorMaskTexture() const { return nullptr; }
	size_t FastObjectGpu::SweptCorridorMaskVramBytes() const { return 0u; }
	bool FastObjectGpu::CreateProbeTexture1x1(ID3D11Device*, ID3D11Texture2D*& outTex) { outTex = nullptr; return false; }
	bool FastObjectGpu::CreateZeroCopySrvForResource(ID3D11Device*, ID3D11Texture2D*, int, ID3D11ShaderResourceView*& outSrv) { outSrv = nullptr; return false; }

	struct FastObjectGpuUploader::Impl {};
	FastObjectGpuUploader::FastObjectGpuUploader() : impl_(nullptr) {}
	FastObjectGpuUploader::~FastObjectGpuUploader() {}
	bool FastObjectGpuUploader::Init(ID3D11Device*, std::string* why) { if (why) *why = "D3D11 requires Windows"; return false; }
	void FastObjectGpuUploader::Release() { allocatedVramBytes_ = 0; }
	void FastObjectGpuUploader::AbandonDevice() { Release(); }
	bool FastObjectGpuUploader::UploadAuxMapsOnly(ID3D11DeviceContext*, const Config&, const ResidualInput&, GpuResidualInput&, std::string* why)
	{ if (why) *why = "D3D11 requires Windows"; return false; }
	bool FastObjectGpuUploader::Upload(ID3D11DeviceContext*, const Config&, const ResidualInput&, GpuResidualInput&, std::string* why)
	{
		if (why) *why = "D3D11 requires Windows";
		return false;
	}
	bool FastObjectGpuUploader::UploadLumaRingU16(ID3D11DeviceContext*, const Config&, const ResidualInput&,
		uint64_t, const uint16_t*, uint64_t, const uint16_t*, uint64_t, const uint16_t*,
		GpuResidualInput&, std::string* why)
	{
		if (why) *why = "D3D11 requires Windows";
		return false;
	}
	void FastObjectGpuUploader::ResetLumaRing() {}
	bool FastObjectGpuUploader::LookupChromaRingSrv(uint64_t, ID3D11ShaderResourceView*& outSrv, int& outCw, int& outCh, float& outNeutral)
	{
		outSrv = nullptr; outCw = outCh = 0; outNeutral = 0.5f; return false;
	}
	bool FastObjectGpuUploader::AcquireChromaRingTarget(uint64_t, int, int, float, ID3D11Texture2D*& outTex, ID3D11ShaderResourceView*& outSrv, std::string* why)
	{
		outTex = nullptr; outSrv = nullptr; if (why) *why = "D3D11 requires Windows"; return false;
	}
	bool FastObjectGpuUploader::UploadPackedChromaSlot(ID3D11DeviceContext*, uint64_t, int, int, const uint16_t*, float, ID3D11ShaderResourceView*& outSrv, std::string* why)
	{
		outSrv = nullptr; if (why) *why = "D3D11 requires Windows"; return false;
	}
	bool FastObjectGpuUploader::InspectAndStagePackedChromaSrv(ID3D11DeviceContext*, uint64_t, ID3D11ShaderResourceView*, int& outCw, int& outCh, float& outNeutral, std::string* why)
	{
		outCw = outCh = 0; outNeutral = 0.5f; if (why) *why = "D3D11 requires Windows"; return false;
	}
	bool FastObjectGpuUploader::TryReadStagedChroma(ID3D11DeviceContext*, uint64_t, std::vector<float>&, std::vector<float>&, int& outCw, int& outCh)
	{
		outCw = outCh = 0; return false;
	}
	uint64_t FastObjectGpuUploader::LumaRingPlaneUploads() const { return 0u; }
	uint64_t FastObjectGpuUploader::LumaRingUploadedBytes() const { return 0u; }
	uint64_t FastObjectGpuUploader::LegacyFloatUploadedBytes() const { return 0u; }
	const uint32_t* FastObjectGpuUploader::LastGuardGrid() const { return nullptr; }
	size_t FastObjectGpuUploader::LastGuardGridSize() const { return 0u; }
#endif
}
