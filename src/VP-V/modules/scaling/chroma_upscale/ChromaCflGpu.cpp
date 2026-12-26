// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale GPU passes (ChromaCflGpu.h). Mirrors ChromaUpscale::Upsample (ChromaCfl.h) pass by pass; the model's
// steps are named in the comments (A grain guard, B luma at the sites, C regression, D upsample, E bars).
// SA7: with Params::arena the chroma-grid temporaries (lo, ab, rho, lohi, avg) are arena temporaries (one scope per Apply,
// opened strictly after kP10GrainSplit / kP10cGrainSplitChroma memo acquires so arena scopes never nest).
#include <pch.h>

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCflGpu.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace ChromaUpscale
{
	namespace Gpu
	{
		namespace
		{
			// Compute workgroup edge (16 x 16 invocations) and Catmull-Rom 4-tap footprint (taps floor(u)-1 .. floor(u)+2).
			constexpr int kWg = 16;
			constexpr int kCrTaps = 4;

			// B: luma at the chroma sites (separable tent, rows inner then columns); A: the clean chroma.
			// GEM-074: chroma grain (raw - cc) is computed inline in UP_BODY instead of writing/storing an intermediate gc texture.
			const char* const LO_BODY = R"GLSL(
ivec2 j = ivec2(gl_GlobalInvocationID.xy);
if (j.x < cfl_csize.x && j.y < cfl_csize.y) {
    float px = (float(j.x + cfl_corg.x) + 0.5) * cfl_scale.x + cfl_shift.x - 0.5;
    float py = (float(j.y + cfl_corg.y) + 0.5) * cfl_scale.y + cfl_shift.y - 0.5;
    int x0 = int(ceil(px - cfl_scale.x)), x1 = int(floor(px + cfl_scale.x));
    int y0 = int(ceil(py - cfl_scale.y)), y1 = int(floor(py + cfl_scale.y));
    float wsx = 0.0, wsy = 0.0;
    for (int x = x0; x <= x1; x++) wsx += max(0.0, 1.0 - abs(float(x) - px) / cfl_scale.x);
    for (int y = y0; y <= y1; y++) wsy += max(0.0, 1.0 - abs(float(y) - py) / cfl_scale.y);
    float acc = 0.0;
    for (int y = y0; y <= y1; y++) {
        float wy = max(0.0, 1.0 - abs(float(y) - py) / cfl_scale.y);
        float rs = 0.0;
        for (int x = x0; x <= x1; x++) {
            float wx = max(0.0, 1.0 - abs(float(x) - px) / cfl_scale.x);
            rs += wx * cfl_yc(ivec2(clamp(x - cfl_lrect.x, 0, cfl_lrect.z - 1), clamp(y - cfl_lrect.y, 0, cfl_lrect.w - 1)));
        }
        if (wsx > 0.0 && wsy > 0.0) acc += (wy / wsy) * (rs / wsx);
    }
    vec2 cc = cfl_cc(j);
    imageStore(o_lo, j, vec4(acc, cc.x, cc.y, 0.0));
}
)GLSL";

			// C: fused Cb/Cr regression in (2*CFL_R + 1)^2 (centred two-pass moments, shared mY/vY) and neighbour range in
			// (2*CFL_CLAMPR + 1)^2, tiled into shared memory sh_lo[CFL_ST_T][CFL_ST_T] (20x20 for CFL_R=2, CFL_CLAMPR=1).
			const char* const STATS_HEADER = R"GLSL(
shared vec4 sh_lo[CFL_ST_T][CFL_ST_T];
)GLSL";

			const char* const STATS_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * CFL_WG;
for (uint idx = li; idx < uint(CFL_ST_T * CFL_ST_T); idx += uint(CFL_WG * CFL_WG)) {
    int ty = int(idx / uint(CFL_ST_T));
    int tx = int(idx % uint(CFL_ST_T));
    ivec2 q = ivec2(clamp(org.x - CFL_ST_H + tx, 0, cfl_csize.x - 1), clamp(org.y - CFL_ST_H + ty, 0, cfl_csize.y - 1));
    sh_lo[ty][tx] = texelFetch(t_lo, q, 0);
}
barrier();
ivec2 j = org + lid;
if (j.x < cfl_csize.x && j.y < cfl_csize.y) {
    int cx = lid.x + CFL_ST_H;
    int cy = lid.y + CFL_ST_H;
    float sy = 0.0, scB = 0.0, scR = 0.0;
    for (int jj = -CFL_R; jj <= CFL_R; jj++)
        for (int ii = -CFL_R; ii <= CFL_R; ii++) {
            vec4 t = sh_lo[cy + jj][cx + ii];
            sy += t.x;
            scB += t.y;
            scR += t.z;
        }
    float n = float((2 * CFL_R + 1) * (2 * CFL_R + 1));
    float mY = sy / n, mCB = scB / n, mCR = scR / n;
    float syy = 0.0, sccB = 0.0, sycB = 0.0, sccR = 0.0, sycR = 0.0;
    for (int jj = -CFL_R; jj <= CFL_R; jj++)
        for (int ii = -CFL_R; ii <= CFL_R; ii++) {
            vec4 t = sh_lo[cy + jj][cx + ii];
            float dy = t.x - mY;
            float dcB = t.y - mCB, dcR = t.z - mCR;
            syy += dy * dy;
            sccB += dcB * dcB;
            sycB += dy * dcB;
            sccR += dcR * dcR;
            sycR += dy * dcR;
        }
    float vY = max(syy / n, 0.0);
    float vCB = max(sccB / n, 0.0), covB = sycB / n;
    float vCR = max(sccR / n, 0.0), covR = sycR / n;
    float sy3 = 0.0;
    for (int jj = -1; jj <= 1; jj++)
        for (int ii = -1; ii <= 1; ii++)
            sy3 += sh_lo[cy + jj][cx + ii].x;
    float mY3 = sy3 / 9.0;
    float syy3 = 0.0;
    for (int jj = -1; jj <= 1; jj++)
        for (int ii = -1; ii <= 1; ii++) {
            float dy3 = sh_lo[cy + jj][cx + ii].x - mY3;
            syy3 += dy3 * dy3;
        }
    float vY3 = max(syy3 / 9.0, 0.0);
    float gammaMax = float(max(1, 2 * CFL_R + 1));
    float gammaMin = 1.0 / gammaMax;
    float gamma = clamp((vY3 + cfl_eps1) / (vY + cfl_eps1), gammaMin, gammaMax);
    float regEps = cfl_eps / gamma;
    float aB = covB / (vY + regEps), bB = mCB - aB * mY;
    float aR = covR / (vY + regEps), bR = mCR - aR * mY;
    float rho2B_raw = covB * covB / ((vY + regEps) * (vCB + cfl_eps));
    float rho2R_raw = covR * covR / ((vY + regEps) * (vCR + cfl_eps));
    float rho2B = ((floatBitsToUint(rho2B_raw) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(rho2B_raw, 0.0, 1.0);
    float rho2R = ((floatBitsToUint(rho2R_raw) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(rho2R_raw, 0.0, 1.0);
    float mnB = 1e30, mxB = -1e30, mnR = 1e30, mxR = -1e30;
    for (int jj = -CFL_CLAMPR; jj <= CFL_CLAMPR; jj++)
        for (int ii = -CFL_CLAMPR; ii <= CFL_CLAMPR; ii++) {
            vec4 t = sh_lo[cy + jj][cx + ii];
            mnB = min(mnB, t.y);
            mxB = max(mxB, t.y);
            mnR = min(mnR, t.z);
            mxR = max(mxR, t.z);
        }
    imageStore(o_ab, j, vec4(aB, bB, aR, bR));
    imageStore(o_rho, j, vec4(rho2B, rho2R, 0.0, 0.0));
    imageStore(o_lohi, j, vec4(mnB, mxB, mnR, mxR));
}
)GLSL";

			// The guided filter's luma-edge-weighted aggregation of a and b (T1#3), tiled into sh_ab and sh_y (20x20 for CFL_R=2).
			const char* const AVG_HEADER = R"GLSL(
shared vec4 sh_ab[CFL_AVG_T][CFL_AVG_T];
shared float sh_y[CFL_AVG_T][CFL_AVG_T];
)GLSL";

			const char* const AVG_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * CFL_WG;
for (uint idx = li; idx < uint(CFL_AVG_T * CFL_AVG_T); idx += uint(CFL_WG * CFL_WG)) {
    int ty = int(idx / uint(CFL_AVG_T));
    int tx = int(idx % uint(CFL_AVG_T));
    ivec2 q = ivec2(clamp(org.x - CFL_AVG_H + tx, 0, cfl_csize.x - 1), clamp(org.y - CFL_AVG_H + ty, 0, cfl_csize.y - 1));
    sh_ab[ty][tx] = texelFetch(t_ab, q, 0);
    sh_y[ty][tx] = texelFetch(t_lo, q, 0).x;
}
barrier();
ivec2 j = org + lid;
if (j.x < cfl_csize.x && j.y < cfl_csize.y) {
    int cx = lid.x + CFL_AVG_H;
    int cy = lid.y + CFL_AVG_H;
    float sy3 = 0.0;
    for (int jj = -1; jj <= 1; jj++)
        for (int ii = -1; ii <= 1; ii++)
            sy3 += sh_y[cy + jj][cx + ii];
    float mY3 = sy3 / 9.0;
    float syy3 = 0.0;
    for (int jj = -1; jj <= 1; jj++)
        for (int ii = -1; ii <= 1; ii++) {
            float dy3 = sh_y[cy + jj][cx + ii] - mY3;
            syy3 += dy3 * dy3;
        }
    float vY3 = max(syy3 / 9.0, 0.0);
    float sigmaE2 = max(vY3, cfl_eps);
    float yc = sh_y[cy][cx];
    vec4 s = vec4(0.0);
    float sw = 0.0;
    for (int jj = -CFL_R; jj <= CFL_R; jj++)
        for (int ii = -CFL_R; ii <= CFL_R; ii++) {
            float dy = sh_y[cy + jj][cx + ii] - yc;
            float w = 1.0 / (1.0 + (dy * dy) / sigmaE2);
            s += w * sh_ab[cy + jj][cx + ii];
            sw += w;
        }
    imageStore(o_avg, j, sw > 0.0 ? s / sw : vec4(0.0));
}
)GLSL";

			const char* const UP_FUNCS = R"GLSL(
shared vec4 sh_avg[CFL_UP_TH][CFL_UP_TW];
shared vec4 sh_lohi[CFL_UP_TH][CFL_UP_TW];
shared vec4 sh_rp[CFL_UP_TH][CFL_UP_TW];
shared vec4 sh_bg[CFL_UP_TH][CFL_UP_TW];

vec4 cfl_cr(float t)
{
    float t2 = t * t, t3 = t2 * t;
    return vec4(-0.5 * t3 + t2 - 0.5 * t, 1.5 * t3 - 2.5 * t2 + 1.0, -1.5 * t3 + 2.0 * t2 + 0.5 * t, 0.5 * t3 - 0.5 * t2);
}
)GLSL";

			// D inside the active picture (CfL on the crop grid, tiled into shared memory), E outside (bar-side Catmull-Rom of raw chroma).
			const char* const UP_BODY = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * CFL_WG;
float pu0 = (float(org.x) + 0.5 - cfl_shift.x) / cfl_scale.x - 0.5;
float pv0 = (float(org.y) + 0.5 - cfl_shift.y) / cfl_scale.y - 0.5;
ivec2 tileOrg = ivec2(int(floor(pu0 - float(cfl_crect.x))) - 1, int(floor(pv0 - float(cfl_crect.y))) - 1);
bool wgInside = org.x < cfl_active.z && (org.x + CFL_WG) > cfl_active.x && org.y < cfl_active.w && (org.y + CFL_WG) > cfl_active.y;
if (wgInside) {
    for (uint idx = li; idx < uint(CFL_UP_TW * CFL_UP_TH); idx += uint(CFL_WG * CFL_WG)) {
        int ty = int(idx / uint(CFL_UP_TW));
        int tx = int(idx % uint(CFL_UP_TW));
        ivec2 q = ivec2(clamp(tileOrg.x + tx, 0, cfl_csize.x - 1), clamp(tileOrg.y + ty, 0, cfl_csize.y - 1));
        vec4 av = texelFetch(t_avg, q, 0);
        vec4 lo = texelFetch(t_lo, q, 0);
        vec2 rho = texelFetch(t_rho, q, 0).xy;
        vec4 lohi = texelFetch(t_lohi, q, 0);
        vec2 pred = vec2(av.x * lo.x + av.y, av.z * lo.x + av.w);
#if CFL_GUARD
        vec2 gc = cfl_csrc(q + cfl_crect.xy) - lo.yz;
#else
        vec2 gc = vec2(0.0);
#endif
        sh_avg[ty][tx] = av;
        sh_lohi[ty][tx] = lohi;
        sh_rp[ty][tx] = vec4(rho, pred);
        sh_bg[ty][tx] = vec4(lo.yz, gc);
    }
}
barrier();
ivec2 p = org + lid;
if (p.x < cfl_size.x && p.y < cfl_size.y) {
    float pu = (float(p.x) + 0.5 - cfl_shift.x) / cfl_scale.x - 0.5;
    float pv = (float(p.y) + 0.5 - cfl_shift.y) / cfl_scale.y - 0.5;
    vec2 res = vec2(0.0);
    bool inside = p.x >= cfl_active.x && p.x < cfl_active.z && p.y >= cfl_active.y && p.y < cfl_active.w;
    if (inside) {
        float u = pu - float(cfl_crect.x), v = pv - float(cfl_crect.y);
        int iu = int(floor(u)), iv = int(floor(v));
        vec4 wu4 = cfl_cr(u - float(iu)), wv4 = cfl_cr(v - float(iv));
        float wu[4] = float[4](wu4.x, wu4.y, wu4.z, wu4.w);
        float wv[4] = float[4](wv4.x, wv4.y, wv4.z, wv4.w);
        int bx = iu - 1 - tileOrg.x;
        int by = iv - 1 - tileOrg.y;
        vec4 sA = vec4(0.0), sL = vec4(0.0);
        vec2 sR = vec2(0.0), sG = vec2(0.0), sB = vec2(0.0), sP = vec2(0.0);
        for (int m = 0; m < 4; m++) {
            int ty = by + m;
            vec4 rA = vec4(0.0), rL = vec4(0.0);
            vec2 rR = vec2(0.0), rG = vec2(0.0), rB = vec2(0.0), rP = vec2(0.0);
            for (int n = 0; n < 4; n++) {
                int tx = bx + n;
                vec4 av = sh_avg[ty][tx];
                vec4 lh = sh_lohi[ty][tx];
                vec4 rp = sh_rp[ty][tx];
                vec4 bg = sh_bg[ty][tx];
                rA += wu[n] * av;
                rP += wu[n] * rp.zw;
                rR += wu[n] * rp.xy;
                rL += wu[n] * lh;
                rB += wu[n] * bg.xy;
                rG += wu[n] * bg.zw;
            }
            sA += wv[m] * rA;
            sL += wv[m] * rL;
            sR += wv[m] * rR;
            sB += wv[m] * rB;
            sG += wv[m] * rG;
            sP += wv[m] * rP;
        }
        vec2 am = vec2(sA.x, sA.z), bm = vec2(sA.y, sA.w);
        vec2 mm = vec2(
            ((floatBitsToUint(sR.x) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(sR.x, 0.0, 1.0),
            ((floatBitsToUint(sR.y) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(sR.y, 0.0, 1.0));
        float yv = cfl_yc(p - cfl_active.xy);
        vec2 lo2 = min(vec2(sL.x, sL.z), vec2(sL.y, sL.w));
        vec2 hi2 = max(vec2(sL.x, sL.z), vec2(sL.y, sL.w));
        res = sB + mm * (clamp(am * yv + bm, lo2, hi2) - sP) + sG;
    } else {
        int xlo = 0, xhi = cfl_psize.x - 1, ylo = 0, yhi = cfl_psize.y - 1;
        if (p.x < cfl_active.x) xhi = max(cfl_crect.x - 1, 0);
        else if (p.x >= cfl_active.z) xlo = min(cfl_crect.z, cfl_psize.x - 1);
        if (p.y < cfl_active.y) yhi = max(cfl_crect.y - 1, 0);
        else if (p.y >= cfl_active.w) ylo = min(cfl_crect.w, cfl_psize.y - 1);
        int iu = int(floor(pu)), iv = int(floor(pv));
        vec4 wu4 = cfl_cr(pu - float(iu)), wv4 = cfl_cr(pv - float(iv));
        float wu[4] = float[4](wu4.x, wu4.y, wu4.z, wu4.w);
        float wv[4] = float[4](wv4.x, wv4.y, wv4.z, wv4.w);
        vec2 sr = vec2(0.0);
        for (int m = 0; m < 4; m++) {
            int yy = clamp(iv - 1 + m, ylo, yhi);
            vec2 rs = vec2(0.0);
            for (int n = 0; n < 4; n++) rs += wu[n] * cfl_csrc(ivec2(clamp(iu - 1 + n, xlo, xhi), yy));
            sr += wv[m] * rs;
        }
        res = sr;
    }
    imageStore(o_up, p, vec4(res * cfl_cu_out, 0.0, 0.0));
}
)GLSL";

			// vec2 fn(ivec2 p): (Cb, Cr) in codes from the descriptor(s) d0 / d1 (d1 unused when one texture holds both).
			std::string RawReader(const char* fn, const char* d0, const char* d1, bool same, int comp0, int comp1)
			{
				static const char* const kComp = "xyzw";
				return std::string("vec2 ") + fn + "(ivec2 p)\n{\n    return vec2(texelFetch(" + d0 + ", p, 0)." + kComp[comp0] + ", texelFetch(" +
					(same ? d0 : d1) + ", p, 0)." + kComp[comp1] + ") * cfl_inv_cu_c;\n}\n";
			}

			int Groups(int n) { return (n + kWg - 1) / kWg; }

			// Derived worst-case chroma-site tile edge for a kWg-pixel workgroup under 4-tap Catmull-Rom, independent of siting
			// shift and active crop so varying siting, crop, or same-class plane size compiles zero new shaders.
			// Over lid in [0, kWg - 1], exact u(lid) - u(0) = span = (kWg - 1) / ratio. With arbitrary phase f0 in [0, 1) and
			// float32 rounding across at most 4 coordinate ops at GPU texture dimensions <= 32768 (2^15 px, >= D3D11 16384 max),
			// the endpoint difference error is bounded by eta = 2 * 4 * 0.5 * 32768 * FLT_EPSILON = 2^-6. Because f0 < 1:
			//   floor(u(lid)) - floor(u(0)) = floor(f0 + span + err) <= ceil(span + eta),
			// so bx + (kCrTaps - 1) < ceil(span + eta) + kCrTaps unconditionally:
			//   ratio = 2.0 (4:2:0): ceil( 7.5 + 2^-6) + 4 = 12  (12 x 12 x 64 B =  9,216 B < 16 KB)
			//   ratio = 1.0 (4:2:2): ceil(15.0 + 2^-6) + 4 = 20  (12 x 20 x 64 B = 15,360 B < 16 KB)
			//   ratio = 4.0 (4:1:0): ceil( 3.75 + 2^-6) + 4 = 8  ( 8 x  8 x 64 B =  4,096 B < 16 KB)
			int UpTileDim(double ratio)
			{
				constexpr double kMaxCoord = 32768.0; // 2^15 px (>= D3D11 16384 max texture edge)
				constexpr double kCoordOps = 4.0;     // +0.5, -shift, /ratio, -0.5-cx0 (both endpoints -> 2 * 4 * 0.5 ULP)
				const double eta = kCoordOps * kMaxCoord * static_cast<double>(std::numeric_limits<float>::epsilon());
				const double span = static_cast<double>(kWg - 1) / ratio;
				return static_cast<int>(std::ceil(span + eta)) + kCrTaps;
			}

			// SA7: opens the arena scope of one Apply and closes it on every exit path. A refused (nested) scope is not ours to close;
			// its Acquires then fail visibly (the arena counts it).
			struct ArenaScopeGuard
			{
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena;
				bool opened = false;
				ArenaScopeGuard(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* a, uint16_t scope) : arena(a) { if (arena) opened = arena->BeginScope(scope); }
				~ArenaScopeGuard() { if (arena && opened) arena->EndScope(); }
				ArenaScopeGuard(const ArenaScopeGuard&) = delete;
				ArenaScopeGuard& operator=(const ArenaScopeGuard&) = delete;
			};

			// One plane's grain accessor under its own names (the luma, Cb and Cr frames may differ in layout, and one shader
			// binds several). The ONE read accessor (GrainSplit::Gpu::ViewGlsl / BindView) with every name prefixed per plane:
			// plane 0 "gsL_", 1 "gsB_", 2 "gsR_" (not "gl_": reserved in GLSL). Appends the prelude to `glsl`, the plane's
			// sampled descriptors to `descs`, and (for Compact storage) replaces the baked `const float gs<P>_cu = ...;`
			// declaration with a dynamic pl_shader_var backed by `cuStorage` so code-unit changes compile zero new shaders.
			void AddGrainView(const GrainSplit::Gpu::Frame& f, int plane, std::string& glsl, std::vector<pl_shader_desc>& descs,
				std::vector<pl_shader_var>& vars, float& cuStorage)
			{
				static const char* const kNames[3][6] = {
					{ "gsL_split", "gsL_gblocks", "gsL_a", "gsL_b", "gsL_multi_clean_d", "gsL_multi_grain_d" },
					{ "gsB_split", "gsB_gblocks", "gsB_a", "gsB_b", "gsB_multi_clean_d", "gsB_multi_grain_d" },
					{ "gsR_split", "gsR_gblocks", "gsR_a", "gsR_b", "gsR_multi_clean_d", "gsR_multi_grain_d" } };
				static const char* const kPfx[3] = { "gsL_", "gsB_", "gsR_" };
				static const char* const kMacroPfx[3] = { "GSL_", "GSB_", "GSR_" };
				static const char* const kCuNames[3] = { "gsL_cu", "gsB_cu", "gsR_cu" };
				auto replaceAll = [](std::string& t, const std::string& from, const std::string& to) {
					for (size_t at = t.find(from); at != std::string::npos; at = t.find(from, at + to.size()))
						t.replace(at, from.size(), to);
				};
				// F34 M4: luma plane 0 reads through unified pixel accessor (multi pixels when latched Multi, single otherwise).
				std::string v = (plane == 0)
					? GrainSplit::Gpu::ViewGlslPixels(f)
					: GrainSplit::Gpu::ViewGlsl(f.storage, f.codeUnit);
				replaceAll(v, "gs_", kPfx[plane]);                                        // gs_fetch, gs_blocks, gs_a, gs_b, gs_cu, gs_multi_*
				replaceAll(v, "GS_", kMacroPfx[plane]);                                   // GS_UNIT_VERSION, GS_HAS_ENERGIES, GS_HAS_MULTI_PIXELS
				replaceAll(v, "texelFetch(split,", std::string("texelFetch(") + kNames[plane][0] + ",");   // Full: the sampler names
				replaceAll(v, "texelFetch(gblocks,", std::string("texelFetch(") + kNames[plane][1] + ",");
				if (f.storage == GrainSplit::Storage::Compact)
				{
					const std::string cuDecl = std::string("const float ") + kCuNames[plane] + " = ";
					const size_t pos = v.find(cuDecl);
					const size_t end = pos != std::string::npos ? v.find(";\n", pos) : std::string::npos;
					if (pos != std::string::npos && end != std::string::npos)
					{
						v.erase(pos, end - pos + 2);
						cuStorage = static_cast<float>(f.codeUnit);
						vars.push_back({ pl_var_float(kCuNames[plane]), &cuStorage, true });
					}
				}
				glsl += v;
				std::vector<pl_shader_desc> bound;
				if (plane == 0)
					GrainSplit::Gpu::BindViewPixels(f, bound);
				else
					GrainSplit::Gpu::BindView(f, bound);
				for (pl_shader_desc& d : bound)
				{
					const char* n = d.desc.name;
					if (!std::strcmp(n, "split")) d.desc.name = kNames[plane][0];
					else if (!std::strcmp(n, "gblocks")) d.desc.name = kNames[plane][1];
					else if (!std::strcmp(n, "gs_a")) d.desc.name = kNames[plane][2];
					else if (!std::strcmp(n, "gs_b")) d.desc.name = kNames[plane][3];
					else if (!std::strcmp(n, "gs_multi_clean_d")) d.desc.name = kNames[plane][4];
					else if (!std::strcmp(n, "gs_multi_grain_d")) d.desc.name = kNames[plane][5];
					descs.push_back(d);
				}
			}
		}

		struct CflModule::Impl
		{
			pl_gpu ownerGpu = nullptr;
			pl_tex lo = nullptr, ab = nullptr, rho = nullptr, lohi = nullptr, avg = nullptr, out = nullptr;
		};

		CflModule::~CflModule() { delete m_impl; }

		void CflModule::Release(pl_gpu gpu)
		{
			if (m_impl && gpu && (!m_impl->ownerGpu || m_impl->ownerGpu == gpu))
			{
				Impl& m = *m_impl;
				for (pl_tex* t : { &m.lo, &m.ab, &m.rho, &m.lohi, &m.avg, &m.out })
					if (*t) pl_tex_destroy(gpu, t);
			}
			delete m_impl;
			m_impl = nullptr;
		}

		uint64_t CflModule::TextureBytes(int W, int H, int cw, int ch, bool tempsInArena)
		{
			const uint64_t px = static_cast<uint64_t>(W) * static_cast<uint64_t>(H);
			const uint64_t cpx = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
			uint64_t b = px * 4;                          // output (rg16)
			// SA7 + GEM-074 + G7: lo..avg (72 B per chroma pixel) move into the scratch arena when tempsInArena;
			// grain splits are owned by the shared P10/P10c product / memo owner.
			if (!tempsInArena)
				b += cpx * (16 + 16 + 8 + 16 + 16);       // lo, ab, rho, lohi, avg
			return b;
		}

		std::vector<VpSkeleton::ArenaRequest> CflModule::GridRequests(VpSkeleton::TexFormat t4, VpSkeleton::TexFormat t2, int cw, int ch)
		{
			std::vector<VpSkeleton::ArenaRequest> r;
			auto add = [&](VpSkeleton::TexFormat f, int count) {
				VpSkeleton::ArenaRequest q;
				q.scope = kArenaScope;
				q.owner = kArenaOwner;
				q.tier = VpSkeleton::Tier::T1;
				q.shape.w = static_cast<uint32_t>(cw);
				q.shape.h = static_cast<uint32_t>(ch);
				q.shape.fmt = f;
				q.count = static_cast<uint8_t>(count);
				for (VpSkeleton::ArenaRequest& have : r)
					if (have.shape == q.shape)   // same scope and owner by construction: held together, so the counts add
					{
						have.count = static_cast<uint8_t>(have.count + count);
						return;
					}
				r.push_back(q);
			};
			add(t4, 4);   // lo, ab, lohi, avg
			add(t2, 1);   // rho (GEM-074: gc removed, grain computed inline as raw - cc in UP_BODY)
			return r;
		}

		std::vector<VpSkeleton::ArenaRequest> CflModule::ArenaRequests(pl_gpu gpu, int W, int H, int cw, int ch, double lumaLines,
			double chromaLines, bool ownSplit)
		{
			(void)lumaLines;
			(void)chromaLines;
			(void)ownSplit;
			std::vector<VpSkeleton::ArenaRequest> r;
			VpSkeleton::TexFormat t4{}, t2{};
			if (!gpu || W < 1 || H < 1 || cw < 1 || ch < 1 ||
				!VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 4), &t4) || !VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 2), &t2))
				return r;
			r = GridRequests(t4, t2, cw, ch);
			return r;
		}

		bool CflModule::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result)
		{
			using namespace VpvGpu;
			m_error.clear();
			m_scratchShort = false;
			m_acquireCause = VpSkeleton::AcquireCause::None;
			m_acquireStatus = VpSkeleton::AcquireStatus::Unavailable;
			if (params.settings.mode == Mode::Off)
			{
				m_status = "off";
				m_grainStatus = GrainSplit::GrainStatus::Ring;   // not reading the grain: no fallback to show
				result = source;
				return true;
			}
			auto fail = [&](const std::string& why) {
				m_error = "chroma upscale: " + why;
				m_status = m_error;
				++m_failures;
				return false;
			};
			if (!gpu || !dispatch || source.num_planes < 2 || source.num_planes > PL_MAX_PLANES) return fail("a luma plane and chroma plane(s) are needed");
			if (source.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION) return fail("Dolby Vision IPT planes cannot use YCbCr CfL");
			if (!pl_color_system_is_ycbcr_like(source.repr.sys)) return fail("the frame is not YCbCr");
			const pl_plane& lp = source.planes[0];
			const pl_tex luma = lp.texture;
			if (!luma || !luma->params.sampleable || lp.components != 1 || lp.component_mapping[0] != PL_CHANNEL_Y)
				return fail("plane 0 is not a sampleable luma plane");

			// The chroma layout: one plane with CB and CR, or one plane each.
			pl_tex cbTex = nullptr, crTex = nullptr;
			int cbComp = 0, crComp = 0;
			const pl_plane* cbPlane = nullptr;
			const pl_plane* crPlane = nullptr;
			for (int i = 1; i < source.num_planes; ++i)
			{
				const pl_plane& pp = source.planes[i];
				if (!pp.texture) continue;
				for (int c = 0; c < pp.components && c < 4; ++c)
				{
					if (pp.component_mapping[c] == PL_CHANNEL_CB && !cbTex) { cbTex = pp.texture; cbComp = c; cbPlane = &pp; }
					else if (pp.component_mapping[c] == PL_CHANNEL_CR && !crTex) { crTex = pp.texture; crComp = c; crPlane = &pp; }
				}
			}
			if (!cbTex || !crTex) return fail("the chroma planes (CB, CR) were not found");
			if (!cbTex->params.sampleable || !crTex->params.sampleable) return fail("a chroma plane is not sampleable");
			if (cbTex->params.w != crTex->params.w || cbTex->params.h != crTex->params.h || cbTex->params.format != crTex->params.format)
				return fail("the Cb and Cr planes differ in size or format");
			if (std::fabs(cbPlane->shift_x - crPlane->shift_x) > 1e-6 || std::fabs(cbPlane->shift_y - crPlane->shift_y) > 1e-6)
				return fail("the Cb and Cr planes have different siting");

			const int W = luma->params.w, H = luma->params.h, cw = cbTex->params.w, ch = cbTex->params.h;
			if (cw == W && ch == H)
			{
				m_status = "4:4:4: nothing to upsample";
				m_grainStatus = GrainSplit::GrainStatus::Ring;   // not reading the grain: no fallback to show
				result = source;
				return true;
			}
			if (cw > W || ch > H || cw < 1 || ch < 1) return fail("the chroma plane is larger than the luma plane");
			const double fx = SubsamplingScale(W, cw), fy = SubsamplingScale(H, ch);
			const double sx = cbPlane->shift_x, sy = cbPlane->shift_y;
			const ActiveRect r = params.active.Resolve(W, H);
			const bool whole = r.left == 0 && r.top == 0 && r.right == W && r.bottom == H;
			const Rect cRect = ChromaRect(r, fx, fy, cw, ch, sx, sy, W, H);
			const bool chromaWhole = cRect.x0 == 0 && cRect.y0 == 0 && cRect.x1 == cw && cRect.y1 == ch;
			const int rw = r.Width(), rh = r.Height(), pcw = cRect.W(), pch = cRect.H();
			const bool guard = params.cfl.grainGuard;
			const bool sameTex = crTex == cbTex;

			if (!m_impl) m_impl = new Impl();
			Impl& m = *m_impl;
			if (m.ownerGpu && m.ownerGpu != gpu)
			{
				// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
				m.lo = m.ab = m.rho = m.lohi = m.avg = m.out = nullptr;
				m.ownerGpu = nullptr;
			}
			m.ownerGpu = gpu;

			// --- Textures ---
			const pl_fmt f4 = FloatFormat(gpu, 4), f2 = FloatFormat(gpu, 2), outFmt = StorableLike(gpu, cbTex->params.format, 2);
			if (!f4 || !f2) return fail("no float storage texture");
			if (!outFmt) return fail("no 16-bit two-component output format");
			const bool useArena = params.arena != nullptr;   // SA7 + GEM-074: lo, ab, rho, lohi, avg
			if (!(useArena || (Ensure(gpu, m.lo, cw, ch, f4) && Ensure(gpu, m.ab, cw, ch, f4) &&
				Ensure(gpu, m.rho, cw, ch, f2) && Ensure(gpu, m.lohi, cw, ch, f4) && Ensure(gpu, m.avg, cw, ch, f4))) ||
				!Ensure(gpu, m.out, W, H, outFmt, true))
				return fail("no storage texture for the module");
			if (useArena)
				for (pl_tex* t : { &m.lo, &m.ab, &m.rho, &m.lohi, &m.avg })   // the private temporaries of the non-arena path: free them
					if (*t) pl_tex_destroy(gpu, t);

			// --- A: the grain guard (shared P10 / P10c product or memo variant; strictly BEFORE ArenaScopeGuard) ---
			// Anchor frame.repr.bits strictly to Plane 0 (luma) so widening 8-bit UNORM chroma to 16-bit rg16/float
			// stays on the exact [0, 1] code unit expected by libplacebo's frame-wide repr.bits.
			pl_bit_encoding outBits = source.repr.bits;
			VpvGpu::AnchorOutputFrameBitEncoding(luma, outBits);
			const double cuL = CodeUnit(luma, outBits, params.colorDepth);
			const double cuC = CodeUnit(cbTex, outBits, params.colorDepth);
			if (!(cuL > 0.0) || !(cuC > 0.0))
				return fail("invalid plane code unit");
			const double cuOut = cuL;
			const double lines = params.lumaLines > 0.0 ? params.lumaLines : static_cast<double>(H);
			const double linesC = lines / fy;
			// Shared grain.split products when they fit (one producer, many readers), else the skeleton memo's variant
			// (kP10GrainSplit / kP10cGrainSplitChroma). Pins remain alive across Apply; zero private Splitter fallback.
			const GrainSplit::Gpu::Frame* gL = nullptr;
			const GrainSplit::Gpu::Frame* gB = nullptr;
			const GrainSplit::Gpu::Frame* gR = nullptr;
			VpSkeleton::AcquireResult pinL, pinB, pinR;
			m_grainStatus = GrainSplit::GrainStatus::Ring;   // recomputed every frame: a fitting product is read again at once
			if (guard)
			{
				const GrainSplit::Gpu::ActiveRect gsLumaRect = whole
					? GrainSplit::Gpu::ActiveRect{}
					: GrainSplit::Gpu::ActiveRect{ r.left, r.top, r.right, r.bottom };
				const GrainSplit::Gpu::ActiveRect gsChromaRect = chromaWhole
					? GrainSplit::Gpu::ActiveRect{}
					: GrainSplit::Gpu::ActiveRect{ cRect.x0, cRect.y0, cRect.x1, cRect.y1 };
				auto mergeGrainStatus = [&](GrainSplit::GrainStatus s) {
					if (m_grainStatus == GrainSplit::GrainStatus::Ring || s == GrainSplit::GrainStatus::Shed ||
						(s == GrainSplit::GrainStatus::Stale && m_grainStatus != GrainSplit::GrainStatus::Shed) ||
						(s == GrainSplit::GrainStatus::WrongSize && m_grainStatus == GrainSplit::GrainStatus::Missing))
						m_grainStatus = s;
				};
				auto checkSharedFit = [&](const GrainSplit::Gpu::Frame* shared, int cropW, int cropH, int planeW, int planeH,
					const GrainSplit::Gpu::ActiveRect& planeRect, int B, double sc, double cu, int comp) -> GrainSplit::Gpu::FitResult {
					// Accept either pre-cropped shared product (cropW x cropH, full rect) or plane-sized cropped product (planeW x planeH, planeRect).
					const GrainSplit::Gpu::FitResult fitCrop = GrainSplit::Gpu::CheckFit(shared, cropW, cropH, B, sc, cu, comp, params.grainSeq);
					if (fitCrop == GrainSplit::Gpu::FitResult::Fits)
						return fitCrop;
					const GrainSplit::Gpu::FitResult fitPlane = GrainSplit::Gpu::CheckFit(shared, planeW, planeH, B, sc, cu, comp, params.grainSeq, planeRect);
					if (fitPlane == GrainSplit::Gpu::FitResult::Fits)
						return fitPlane;
					return fitCrop != GrainSplit::Gpu::FitResult::Missing ? fitCrop : fitPlane;
				};
				auto noteSharedMiss = [&](GrainSplit::Gpu::FitResult fit) {
					const GrainSplit::GrainStatus planeStatus = params.grainShed ? GrainSplit::GrainStatus::Shed :
						(fit == GrainSplit::Gpu::FitResult::Stale ? GrainSplit::GrainStatus::Stale :
						(fit == GrainSplit::Gpu::FitResult::WrongSize ? GrainSplit::GrainStatus::WrongSize : GrainSplit::GrainStatus::Missing));
					mergeGrainStatus(planeStatus);
				};
				const void* const frameHost = Vpv::Hub::ThisThreadFrame().host;
				const uint8_t effStage = (params.stage != 0)
					? params.stage
					: ((!params.enableMemoCropAndPackedChroma &&
						VpRebase::OwnerFills::HasPublishedRebasedPlane(params.seq, 0, luma, W, H, frameHost))
						? VpRebase::OwnerFills::RebasedStage()
						: uint8_t(0));
				const bool wave2MemoVariants = params.enableMemoCropAndPackedChroma || effStage != 0;
				// A1 / S7 / F34 Review Point 2: ONE unified range stamp and ONE FrameSplitFormOf helper for luma;
				// chroma stays kSplitLawSingle by design (kP10cGrainSplitChroma serves single-frame splits only).
				const uint8_t sourceRange = GrainSplit::Gpu::RangeStampOf(source.repr.levels);
				const VpSkeleton::FrameSplitForm lumaLatchedForm = (params.memo != nullptr)
					? GrainSplit::Gpu::FrameSplitFormOf(*params.memo, params.seq)
					: VpSkeleton::FrameSplitForm{};
				auto acquireSingle = [&](int planeW, int planeH, const GrainSplit::Gpu::ActiveRect& planeRect,
					int comp, double cu, double ln, VpSkeleton::ProductId productId, int chromaPlane,
					VpSkeleton::AcquireResult& pin, const GrainSplit::Gpu::Frame*& outF) -> bool {
					const double sc = Scale(ln);
					const int B = BlockPx(ln);
					if (!params.memo)
					{
						m_acquireCause = VpSkeleton::AcquireCause::NoOwnerFill;
						m_acquireStatus = VpSkeleton::AcquireStatus::Unavailable;
						return fail("grain split unavailable: no skeleton memo");
					}
					if (!wave2MemoVariants && !GrainSplit::Gpu::IsFull(planeRect, planeW, planeH))
					{
						m_acquireCause = VpSkeleton::AcquireCause::VariantUndeclared;
						m_acquireStatus = VpSkeleton::AcquireStatus::Unavailable;
						return fail("grain split unavailable: variant not served by the owner (cropped active picture)");
					}
					if (!GrainSplit::Gpu::ScaleRepresentable(sc))
					{
						m_acquireCause = VpSkeleton::AcquireCause::VariantUndeclared;
						m_acquireStatus = VpSkeleton::AcquireStatus::Unavailable;
						return fail("grain split unavailable: variant not served by the owner (Scale not a whole number of eighths)");
					}
					// Luma uses the frame's latched split form; chroma stays Single by design.
					const VpSkeleton::VariantKey vk = (chromaPlane == 0)
						? GrainSplit::Gpu::VariantFor(planeW, planeH, sc, params.colorDepth, planeRect, effStage,
							sourceRange, VpSkeleton::kPlaneFormDefault, lumaLatchedForm.splitLaw)
						: GrainSplit::Gpu::ChromaVariantFor(chromaPlane, planeW, planeH, sc, params.colorDepth, planeRect, effStage,
							sourceRange, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
					pin = params.memo->Acquire(productId, params.seq, VpSkeleton::AcquireForm::Gpu, vk);
					m_acquireCause = pin.cause;
					m_acquireStatus = pin.status;
					if (!pin.Ok())
						return fail(std::string("grain split unavailable: ") + VpSkeleton::Token(pin.cause));
					const GrainSplit::Gpu::Frame* split = GrainSplit::Gpu::FrameOf(pin);
					const GrainSplit::Gpu::FitResult postFit = GrainSplit::Gpu::CheckFit(split, planeW, planeH, B, sc, cu, comp, params.seq, planeRect);
					if (postFit != GrainSplit::Gpu::FitResult::Fits)
					{
						m_acquireCause = VpSkeleton::AcquireCause::OwnerDeclined;
						m_acquireStatus = VpSkeleton::AcquireStatus::Unavailable;
						mergeGrainStatus(postFit == GrainSplit::Gpu::FitResult::Stale ? GrainSplit::GrainStatus::Stale : GrainSplit::GrainStatus::WrongSize);
						return fail("grain split unavailable: the memo variant does not fit this plane");
					}
					outF = split;
					return true;
				};
				using RegionEvidence::GrainPlane;
				{
					const double scL = Scale(lines);
					const int BL = BlockPx(lines);
					const GrainSplit::Gpu::Frame* sharedL = params.grain.Gpu(GrainPlane::Luma);
					const GrainSplit::Gpu::FitResult fitL = checkSharedFit(sharedL, rw, rh, W, H, gsLumaRect, BL, scL, cuL, 0);
					if (fitL == GrainSplit::Gpu::FitResult::Fits && !params.grainShed)
					{
						gL = sharedL;
					}
					else
					{
						noteSharedMiss(fitL);
						if (!acquireSingle(W, H, gsLumaRect, 0, cuL, lines, VpSkeleton::kP10GrainSplit, 0, pinL, gL))
							return false;
					}
				}
				{
					const double scC = Scale(linesC);
					const int BC = BlockPx(linesC);
					const GrainSplit::Gpu::Frame* sharedB = params.grain.Gpu(GrainPlane::Cb);
					const GrainSplit::Gpu::Frame* sharedR = params.grain.Gpu(GrainPlane::Cr);
					const GrainSplit::Gpu::FitResult fitB = checkSharedFit(sharedB, pcw, pch, cw, ch, gsChromaRect, BC, scC, cuC, cbComp);
					const GrainSplit::Gpu::FitResult fitR = checkSharedFit(sharedR, pcw, pch, cw, ch, gsChromaRect, BC, scC, cuC, crComp);
					const bool haveSharedB = (fitB == GrainSplit::Gpu::FitResult::Fits && !params.grainShed);
					const bool haveSharedR = (fitR == GrainSplit::Gpu::FitResult::Fits && !params.grainShed);
					if (haveSharedB) gB = sharedB; else noteSharedMiss(fitB);
					if (haveSharedR) gR = sharedR; else noteSharedMiss(fitR);

					// Wave-2 Step 6B (B-10): on semi-planar 2-component CbCr, acquire packed ChromaPairVariantFor
					// (7 vec2 passes instead of 14 scalar passes), falling back cleanly to per-channel acquires if declined.
					const bool canPair = wave2MemoVariants && !haveSharedB && !haveSharedR && sameTex && params.memo != nullptr &&
						GrainSplit::Gpu::ScaleRepresentable(scC) &&
						((cbComp == 0 && crComp == 1) || (cbComp == 1 && crComp == 0));
					bool pairServed = false;
					if (canPair)
					{
						// Chroma stays kSplitLawSingle by design.
						const VpSkeleton::VariantKey pairKey = GrainSplit::Gpu::ChromaPairVariantFor(
							cw, ch, scC, params.colorDepth, gsChromaRect, effStage,
							sourceRange, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
						VpSkeleton::AcquireResult pairPin = params.memo->Acquire(
							VpSkeleton::kP10cGrainSplitChroma, params.seq, VpSkeleton::AcquireForm::Gpu, pairKey);
						if (pairPin.Ok() && pairPin.gpu.resource != nullptr)
						{
							const GrainSplit::Gpu::ChromaPairFrame* pair = GrainSplit::Gpu::ChromaPairFrameOf(pairPin);
							if (pair != nullptr)
							{
								// VariantOwner maps pair->cb to channel CB (comp cbComp) and pair->cr to channel CR (comp crComp).
								const bool fitPairB = (GrainSplit::Gpu::CheckFit(&pair->cb, cw, ch, BC, scC, cuC, cbComp, params.seq, gsChromaRect) == GrainSplit::Gpu::FitResult::Fits);
								const bool fitPairR = (GrainSplit::Gpu::CheckFit(&pair->cr, cw, ch, BC, scC, cuC, crComp, params.seq, gsChromaRect) == GrainSplit::Gpu::FitResult::Fits);
								if (fitPairB && fitPairR)
								{
									m_acquireCause = pairPin.cause;
									m_acquireStatus = pairPin.status;
									pinB = std::move(pairPin);
									gB = &pair->cb;
									gR = &pair->cr;
									pairServed = true;
								}
							}
						}
					}
					if (!pairServed)
					{
						if (!haveSharedB && !acquireSingle(cw, ch, gsChromaRect, cbComp, cuC, linesC, VpSkeleton::kP10cGrainSplitChroma, 1, pinB, gB))
							return false;
						if (!haveSharedR && !acquireSingle(cw, ch, gsChromaRect, crComp, cuC, linesC, VpSkeleton::kP10cGrainSplitChroma, 2, pinR, gR))
							return false;
					}
				}
			}

			// --- The per-frame temporaries: the arena's (SA7) or this module's own ---
			// One scope for the rest of the Apply, opened strictly AFTER the memo acquires above (H-SCOPE: never nest scopes).
			ArenaScopeGuard arenaScope(params.arena, kArenaScope);
			pl_tex loTex = m.lo, abTex = m.ab, rhoTex = m.rho, lohiTex = m.lohi, avgTex = m.avg;
			if (useArena)
			{
				loTex = abTex = rhoTex = lohiTex = avgTex = nullptr;
				VpSkeleton::TexFormat t4{}, t2{};
				if (VpSkeleton::PlTexBackend::FormatOf(f4, &t4) && VpSkeleton::PlTexBackend::FormatOf(f2, &t2))
				{
					const VpSkeleton::TexShape s4{ static_cast<uint32_t>(cw), static_cast<uint32_t>(ch), t4 };
					const VpSkeleton::TexShape s2{ static_cast<uint32_t>(cw), static_cast<uint32_t>(ch), t2 };
					loTex = params.arena->Acquire(kArenaOwner, s4);   // fixed order per shape: lo, ab, lohi, avg / rho
					abTex = params.arena->Acquire(kArenaOwner, s4);
					lohiTex = params.arena->Acquire(kArenaOwner, s4);
					avgTex = params.arena->Acquire(kArenaOwner, s4);
					rhoTex = params.arena->Acquire(kArenaOwner, s2);
				}
				if (!loTex || !abTex || !lohiTex || !avgTex || !rhoTex)
				{
					m_scratchShort = true;
					return fail("scratch memory short (the chroma-grid temporaries)");
				}
			}

			// --- Headers & dynamic uniforms (GEM-076: per-frame geometry/crop/siting/eps/scale are pl_shader_var uniforms) ---
			const int safeBits = (params.colorDepth >= 1 && params.colorDepth <= 16) ? params.colorDepth : 10;
			double peak = 1.0;
			for (int i = 0; i < safeBits; ++i) peak *= 2.0;
			const double eps = (params.cfl.epsFrac * (peak - 1.0)) * (params.cfl.epsFrac * (peak - 1.0));
			const double eps1 = (0.001 * (peak - 1.0)) * (0.001 * (peak - 1.0));
			// D3D11 CS 5.0 LDS limit is 32,768 B; avgShmem holds 5 floats (20 B) per tile texel.
			constexpr int kMaxHaloCs50 = 12; // floor((sqrt(32768 / 20) - 16) / 2) = 12 -> 40*40*20 = 32,000 B
			const int safeRadius = (std::min)(kMaxHaloCs50, (std::max)(0, params.cfl.radius));
			const int safeClampR = (std::min)(kMaxHaloCs50, (std::max)(0, params.cfl.clampR));
			const int stHalo = (std::max)(1, (std::max)(safeRadius, safeClampR));
			const int stTile = kWg + 2 * stHalo;
			const int avgHalo = (std::max)(1, safeRadius);
			const int avgTile = kWg + 2 * avgHalo;
			const int upTileW = UpTileDim(fx);
			const int upTileH = UpTileDim(fy);
			const size_t stShmem = static_cast<size_t>(stTile) * static_cast<size_t>(stTile) * 4u * sizeof(float);
			const size_t avgShmem = static_cast<size_t>(avgTile) * static_cast<size_t>(avgTile) * 5u * sizeof(float);
			const size_t upShmem = static_cast<size_t>(upTileW) * static_cast<size_t>(upTileH) * 4u * 4u * sizeof(float);
			const int uSize[2] = { W, H };
			const int uPsize[2] = { cw, ch };
			const int uActive[4] = { r.left, r.top, r.right, r.bottom };
			const int uLrect[4] = { r.left, r.top, rw, rh };
			const int uCrect[4] = { cRect.x0, cRect.y0, cRect.x1, cRect.y1 };
			const int uLorg[2] = { r.left, r.top };
			const int uCorg[2] = { cRect.x0, cRect.y0 };
			const int uGsLorg[2] = {
				(guard && gL && !whole && gL->w == W) ? r.left : 0,
				(guard && gL && !whole && gL->h == H) ? r.top : 0
			};
			const int uGsCorgB[2] = {
				(guard && gB && !chromaWhole && gB->w == cw) ? cRect.x0 : 0,
				(guard && gB && !chromaWhole && gB->h == ch) ? cRect.y0 : 0
			};
			const int uGsCorgR[2] = {
				(guard && gR && !chromaWhole && gR->w == cw) ? cRect.x0 : 0,
				(guard && gR && !chromaWhole && gR->h == ch) ? cRect.y0 : 0
			};
			const int uCsize[2] = { pcw, pch };
			const float uScale[2] = { static_cast<float>(fx), static_cast<float>(fy) };
			const float uShift[2] = { static_cast<float>(sx), static_cast<float>(sy) };
			const float uEps = (std::max)(static_cast<float>(eps), 1e-12f);
			const float uEps1 = (std::max)(static_cast<float>(eps1), 1e-12f);
			const float uInvCuL = static_cast<float>(1.0 / cuL);
			const float uInvCuC = static_cast<float>(1.0 / cuC);
			const float uCuOut = static_cast<float>(cuOut);
			float uGsCu[3] = { 0.0f, 0.0f, 0.0f };
			// With the guard every grain read goes through the accessor of its plane's frame (prelude + BindView, per-plane names).
			std::string lumaView, chromaView;
			std::vector<pl_shader_desc> lumaDescs, chromaDescs;
			std::vector<pl_shader_var> lumaVars, chromaVars;
			if (guard)
			{
				AddGrainView(*gL, 0, lumaView, lumaDescs, lumaVars, uGsCu[0]);
				AddGrainView(*gB, 1, chromaView, chromaDescs, chromaVars, uGsCu[1]);
				AddGrainView(*gR, 2, chromaView, chromaDescs, chromaVars, uGsCu[2]);
			}
			const std::string lumaReader = guard ?
				lumaView + "float cfl_yc(ivec2 p)\n{\n    vec4 s = gsL_fetch(p + cfl_gs_lorg);\n    return s.w + s.x + s.y;\n}\n" :
				"float cfl_yc(ivec2 p)\n{\n    return texelFetch(ysrc, p + cfl_lorg, 0).x * cfl_inv_cu_l;\n}\n";

			const int cgx = Groups(pcw), cgy = Groups(pch);

			// --- B + A (chroma): luma at the sites, clean chroma ---
			{
				std::string hdr = lumaReader;
				std::vector<pl_shader_desc> d;
				std::vector<pl_shader_var> v = {
					{ pl_var_ivec2("cfl_csize"), uCsize, true },
					{ pl_var_ivec2("cfl_corg"), uCorg, true },
					{ pl_var_ivec4("cfl_lrect"), uLrect, true },
					{ pl_var_vec2("cfl_scale"), uScale, true },
					{ pl_var_vec2("cfl_shift"), uShift, true } };
				if (guard)
				{
					hdr += chromaView + "vec2 cfl_cc(ivec2 j)\n{\n    vec4 b = gsB_fetch(j + cfl_gs_corg_b), r = gsR_fetch(j + cfl_gs_corg_r);\n    return vec2(b.w + b.x + b.y, r.w + r.x + r.y);\n}\n";
					d.insert(d.end(), lumaDescs.begin(), lumaDescs.end());
					d.insert(d.end(), chromaDescs.begin(), chromaDescs.end());
					v.insert(v.end(), lumaVars.begin(), lumaVars.end());
					v.insert(v.end(), chromaVars.begin(), chromaVars.end());
					v.push_back({ pl_var_ivec2("cfl_gs_lorg"), uGsLorg, true });
					v.push_back({ pl_var_ivec2("cfl_gs_corg_b"), uGsCorgB, true });
					v.push_back({ pl_var_ivec2("cfl_gs_corg_r"), uGsCorgR, true });
				}
				else
				{
					hdr += RawReader("cfl_craw", "craw0", "craw1", sameTex, cbComp, crComp) + "vec2 cfl_cc(ivec2 j)\n{\n    return cfl_craw(j + cfl_corg);\n}\n";
					d.push_back(Sampled("ysrc", luma));
					d.push_back(Sampled("craw0", cbTex));
					if (!sameTex) d.push_back(Sampled("craw1", crTex));
					v.push_back({ pl_var_ivec2("cfl_lorg"), uLorg, true });
					v.push_back({ pl_var_float("cfl_inv_cu_l"), &uInvCuL, true });
					v.push_back({ pl_var_float("cfl_inv_cu_c"), &uInvCuC, true });
				}
				d.push_back(Storage("o_lo", loTex));
				if (!Pass(dispatch, "VideoProcessor chroma upscale: luma at the sites", hdr, LO_BODY, d.data(), static_cast<int>(d.size()),
					v.data(), static_cast<int>(v.size()), cgx, cgy, 0, kWg, kWg))
					return fail("luma-at-sites pass failed");
			}
			// --- C: fused WGIF regression and neighbour range (tiled sh_lo[CFL_ST_T][CFL_ST_T]) ---
			{
				const std::string hdr = DefineInt("CFL_WG", kWg) + DefineInt("CFL_R", safeRadius) +
					DefineInt("CFL_CLAMPR", safeClampR) + DefineInt("CFL_ST_H", stHalo) + DefineInt("CFL_ST_T", stTile) + STATS_HEADER;
				const pl_shader_desc d[4] = { Sampled("t_lo", loTex), Storage("o_ab", abTex), Storage("o_rho", rhoTex), Storage("o_lohi", lohiTex) };
				const pl_shader_var v[3] = {
					{ pl_var_ivec2("cfl_csize"), uCsize, true },
					{ pl_var_float("cfl_eps"), &uEps, true },
					{ pl_var_float("cfl_eps1"), &uEps1, true } };
				if (!Pass(dispatch, "VideoProcessor chroma upscale: regression", hdr, STATS_BODY, d, 4, v, 3, cgx, cgy, stShmem, kWg, kWg))
					return fail("regression pass failed");
			}
			// --- C2: luma-edge-weighted average of a and b (tiled sh_ab + sh_y) ---
			{
				const std::string hdr = DefineInt("CFL_WG", kWg) + DefineInt("CFL_R", safeRadius) +
					DefineInt("CFL_AVG_H", avgHalo) + DefineInt("CFL_AVG_T", avgTile) + AVG_HEADER;
				const pl_shader_desc d[3] = { Sampled("t_ab", abTex), Sampled("t_lo", loTex), Storage("o_avg", avgTex) };
				const pl_shader_var v[2] = {
					{ pl_var_ivec2("cfl_csize"), uCsize, true },
					{ pl_var_float("cfl_eps"), &uEps, true } };
				if (!Pass(dispatch, "VideoProcessor chroma upscale: averaging", hdr, AVG_BODY, d, 3, v, 2, cgx, cgy, avgShmem, kWg, kWg))
					return fail("averaging pass failed");
			}
			// --- D + E: the upsample (tiled active-picture chroma neighborhood + inline grain raw - cc) ---
			{
				std::string hdr = DefineInt("CFL_WG", kWg) + DefineInt("CFL_UP_TW", upTileW) + DefineInt("CFL_UP_TH", upTileH) +
					DefineInt("CFL_GUARD", guard ? 1 : 0) + lumaReader + UP_FUNCS + RawReader("cfl_csrc", "csrc0", "csrc1", sameTex, cbComp, crComp);
				std::vector<pl_shader_desc> d;
				std::vector<pl_shader_var> v = {
					{ pl_var_ivec2("cfl_size"), uSize, true },
					{ pl_var_ivec2("cfl_psize"), uPsize, true },
					{ pl_var_ivec4("cfl_active"), uActive, true },
					{ pl_var_ivec4("cfl_crect"), uCrect, true },
					{ pl_var_ivec2("cfl_csize"), uCsize, true },
					{ pl_var_vec2("cfl_scale"), uScale, true },
					{ pl_var_vec2("cfl_shift"), uShift, true },
					{ pl_var_float("cfl_inv_cu_c"), &uInvCuC, true },
					{ pl_var_float("cfl_cu_out"), &uCuOut, true } };
				if (guard)
				{
					d.insert(d.end(), lumaDescs.begin(), lumaDescs.end());
					v.insert(v.end(), lumaVars.begin(), lumaVars.end());
					v.push_back({ pl_var_ivec2("cfl_gs_lorg"), uGsLorg, true });
				}
				else
				{
					d.push_back(Sampled("ysrc", luma));
					v.push_back({ pl_var_ivec2("cfl_lorg"), uLorg, true });
					v.push_back({ pl_var_float("cfl_inv_cu_l"), &uInvCuL, true });
				}
				d.push_back(Sampled("t_avg", avgTex));
				d.push_back(Sampled("t_rho", rhoTex));
				d.push_back(Sampled("t_lohi", lohiTex));
				d.push_back(Sampled("t_lo", loTex));
				d.push_back(Sampled("csrc0", cbTex));
				if (!sameTex) d.push_back(Sampled("csrc1", crTex));
				d.push_back(Storage("o_up", m.out));
				if (!Pass(dispatch, "VideoProcessor chroma upscale: upsample", hdr, UP_BODY, d.data(), static_cast<int>(d.size()),
					v.data(), static_cast<int>(v.size()), Groups(W), Groups(H), upShmem, kWg, kWg))
					return fail("upsample pass failed");
			}

			// --- The frame for libplacebo: luma unchanged, full-size CbCr (shifts 0), extra non-Cb/Cr planes preserved ---
			pl_frame frame = source;
			frame.repr.bits = outBits;
			for (int i = 1; i < PL_MAX_PLANES; ++i) frame.planes[i] = pl_plane{};
			pl_plane up{};
			up.texture = m.out;
			up.components = 2;
			up.component_mapping[0] = PL_CHANNEL_CB;
			up.component_mapping[1] = PL_CHANNEL_CR;
			up.component_mapping[2] = PL_CHANNEL_NONE;
			up.component_mapping[3] = PL_CHANNEL_NONE;
			up.shift_x = 0.0f;
			up.shift_y = 0.0f;
			frame.planes[1] = up;
			int outIdx = 2;
			for (int i = 1; i < source.num_planes; ++i)
			{
				const pl_plane& sp = source.planes[i];
				bool hasExtra = false;
				bool hasChromaOrLuma = false;
				for (int c = 0; c < sp.components && c < 4; ++c)
				{
					const int cm = sp.component_mapping[c];
					if (cm == PL_CHANNEL_CB || cm == PL_CHANNEL_CR || cm == PL_CHANNEL_Y) hasChromaOrLuma = true;
					else if (cm != PL_CHANNEL_NONE) hasExtra = true;
				}
				if (!hasExtra) continue;
				if (outIdx >= PL_MAX_PLANES) return fail("too many planes to preserve extra channels");
				pl_plane extra = sp;
				if (hasChromaOrLuma)
				{
					for (int c = 0; c < extra.components && c < 4; ++c)
					{
						const int cm = extra.component_mapping[c];
						if (cm == PL_CHANNEL_CB || cm == PL_CHANNEL_CR || cm == PL_CHANNEL_Y)
							extra.component_mapping[c] = PL_CHANNEL_NONE;
					}
				}
				frame.planes[outIdx++] = extra;
			}
			frame.num_planes = outIdx;
			result = frame;
			m_status = "ok";
			return true;
		}
	}
}
