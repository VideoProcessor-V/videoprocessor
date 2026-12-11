// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split / GrainLevelTemporalGpu.cpp: GPU compute implementation of multi-frame grain separation
// matching GrainLevel.h CPU v5 reference math (L1 temporal NLF_t, L2 coherence gate, Option B neighbour-window
// Wiener with 8x8 DCT over 4 or 2 half-shifted tile grids, leave-one-out gate looGate=4.0, flat-tile PSD
// estimation, and C8 repeat gate with captureRepeat + block-test primary fallback).
//
// Texture lifecycle: all internal textures are created strictly through VpSkeleton::PlTexBackend and destroyed
// in Release(pl_gpu) (zero private texture allocations). Every SSBO and pl_timer is destroyed in Release(pl_gpu).

#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace GrainSplit
{
	namespace LevelGpu
	{
		// Out-of-line C++14 definitions for static constexpr class members (prevents LNK2001 on ODR-use under /std:c++14).
		constexpr int TemporalEstimator::kMaxNeighbours;
		constexpr int TemporalEstimator::kMaxLevelBins;
		constexpr int TemporalEstimator::kPsdStrips;
		constexpr int TemporalEstimator::kFlowBufSlots;
		constexpr int TemporalEstimator::kTimerSets;
		constexpr int TemporalEstimator::kTimersPerSet;
		constexpr int TemporalEstimator::kMaxDispatchesPerTimer;
		constexpr int TemporalEstimator::kDiagSlots;

		namespace
		{
			constexpr int kGroup16 = 16;
			constexpr int kGroup8 = 8;
			constexpr int kHistTotal = TemporalEstimator::kMaxLevelBins * GrainSplit::kLevelKeys;   // 16 * 160 = 2560
			constexpr int kPsdStripStride = 65;                                                    // 64 DCT bins + 1 tile count
			constexpr int kPsdStripTotal = TemporalEstimator::kPsdStrips * kPsdStripStride;        // 64 * 65 = 4160
			constexpr int kPsdBufElems = 65;                                                       // 64 PSD shape + 1 white flag
			constexpr int kRepCountElems = TemporalEstimator::kMaxNeighbours * 2;                  // 12 * (judged, quiet)

			inline pl_var MakeArrayVar(pl_var base, int count)
			{
				base.dim_a = (std::max)(2, count);
				return base;
			}

			inline pl_shader_desc MakeSsboDesc(const char* blockName, pl_buf buf, pl_buffer_var* bvar,
				enum pl_desc_access access, bool coherent = false)
			{
				pl_shader_desc d{};
				d.desc.name = blockName;
				d.desc.type = PL_DESC_BUF_STORAGE;
				d.desc.access = access;
				d.binding.object = buf;
				d.buffer_vars = bvar;
				d.num_buffer_vars = 1;
				if (coherent)
					d.memory = PL_MEMORY_COHERENT;
				return d;
			}

			inline float BaseScaleFromNScale(float nScale)
			{
				return (std::isfinite(nScale) && nScale > 0.0f) ? std::sqrt(nScale) : 1.0f;
			}

			inline std::string FlowSamplerGlsl(int flowW, int flowH, int flowStepPx, bool bilinear, bool useSsbo)
			{
				std::string h;
				h += VpvGpu::DefineInt("GLT_FLOW_W", flowW);
				h += VpvGpu::DefineInt("GLT_FLOW_H", flowH);
				h += VpvGpu::DefineInt("GLT_FLOW_STEP", flowStepPx);
				h += VpvGpu::DefineInt("GLT_FLOW_BILINEAR", bilinear ? 1 : 0);
				h += VpvGpu::DefineInt("GLT_FLOW_SSBO", useSsbo ? 1 : 0);
				h += R"GLSL(
vec4 glt_flow_cell(ivec2 c)
{
    ivec2 cc = clamp(c, ivec2(0), ivec2(GLT_FLOW_W - 1, GLT_FLOW_H - 1));
#if GLT_FLOW_SSBO
    return glt_flow_data[cc.y * GLT_FLOW_W + cc.x];
#else
    return texelFetch(glt_flow_tex, cc, 0);
#endif
}
bool glt_scalar_finite(float v)
{
    return (floatBitsToUint(v) & 0x7f800000u) != 0x7f800000u;
}
bool glt_flow_finite(vec3 f)
{
    return glt_scalar_finite(f.x) && glt_scalar_finite(f.y) && glt_scalar_finite(f.z);
}
vec3 glt_sample_flow(ivec2 p)
{
#if GLT_FLOW_BILINEAR
    vec2 rawG = (vec2(p) + vec2(0.5)) / float(GLT_FLOW_STEP) - vec2(0.5);
    vec2 g = clamp(rawG, vec2(0.0), vec2(float(GLT_FLOW_W - 1), float(GLT_FLOW_H - 1)));
    ivec2 c0 = clamp(ivec2(floor(g)), ivec2(0), ivec2(GLT_FLOW_W - 1, GLT_FLOW_H - 1));
    ivec2 c1 = min(c0 + ivec2(1), ivec2(GLT_FLOW_W - 1, GLT_FLOW_H - 1));
    vec2 fr = clamp(g - vec2(c0), vec2(0.0), vec2(1.0));
    float wgt[4] = float[4](
        (1.0 - fr.x) * (1.0 - fr.y),
        fr.x * (1.0 - fr.y),
        (1.0 - fr.x) * fr.y,
        fr.x * fr.y);
    ivec2 cc[4] = ivec2[4](c0, ivec2(c1.x, c0.y), ivec2(c0.x, c1.y), c1);
    float wSum = 0.0;
    vec2 dSum = vec2(0.0);
    float tSum = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        if (wgt[i] <= 0.0) continue;
        vec4 f = glt_flow_cell(cc[i]);
        if (!glt_flow_finite(f.xyz) || !(f.z > 0.0)) continue;
        wSum += wgt[i];
        dSum += wgt[i] * f.xy;
        tSum += wgt[i] * f.z;
    }
    if (wSum > 0.0)
        return vec3(dSum / wSum, tSum / wSum);
    return vec3(0.0, 0.0, 0.0);
#else
    ivec2 b = ivec2(p.x / GLT_FLOW_STEP, p.y / GLT_FLOW_STEP);
    vec4 f = glt_flow_cell(b);
    if (!glt_flow_finite(f.xyz))
        return vec3(0.0, 0.0, 0.0);
    return vec3(f.xy, f.z);
#endif
}
)GLSL";
				return h;
			}

			// Exact reject-footprint Catmull-Rom (Keys a = -0.5) bicubic sampler matching VpComposed::SampleBicubic.
			inline const char* BicubicRefGlsl()
			{
				return R"GLSL(
bool glt_sample_bicubic_ref(float sx, float sy, out float val)
{
    if (!(sx >= 1.0 && sy >= 1.0 && sx < float(GLT_W - 2) && sy < float(GLT_H - 2)))
    {
        val = 0.0;
        return false;
    }
    float fx0 = floor(sx);
    float fy0 = floor(sy);
    int x0 = int(fx0);
    int y0 = int(fy0);
    float tx = sx - fx0;
    float ty = sy - fy0;
    float tx2 = tx * tx;
    float tx3 = tx2 * tx;
    float ty2 = ty * ty;
    float ty3 = ty2 * ty;
    float wx[4] = float[4](
        -0.5 * tx3 + tx2 - 0.5 * tx,
         1.5 * tx3 - 2.5 * tx2 + 1.0,
        -1.5 * tx3 + 2.0 * tx2 + 0.5 * tx,
         0.5 * tx3 - 0.5 * tx2);
    float wy[4] = float[4](
        -0.5 * ty3 + ty2 - 0.5 * ty,
         1.5 * ty3 - 2.5 * ty2 + 1.0,
        -1.5 * ty3 + 2.0 * ty2 + 0.5 * ty,
         0.5 * ty3 - 0.5 * ty2);
    float acc = 0.0;
    for (int j = 0; j < 4; ++j)
    {
        float row = 0.0;
        for (int i = 0; i < 4; ++i)
            row += wx[i] * texelFetch(glt_ref, ivec2(x0 - 1 + i, y0 - 1 + j), 0).x;
        acc += wy[j] * row;
    }
    val = acc;
    return true;
}
vec2 glt_warp_at(ivec2 p)
{
    vec3 fl = glt_sample_flow(p);
    if (!(fl.z > 0.0))
        return vec2(0.0, 0.0);
    float v = 0.0;
    if (!glt_sample_bicubic_ref(float(p.x) + fl.x, float(p.y) + fl.y, v))
        return vec2(0.0, 0.0);
    return vec2(v, 1.0);
}
)GLSL";
			}

			// Exact orthonormal 8x8 DCT-II basis array emitted from GrainLevel::DctBasis() (single source of truth).
			inline std::string DctBasisGlsl()
			{
				const double* t = GrainLevel::DctBasis();
				return VpvGpu::ConstArray("glt_dct", 64, [t](int i) { return t[i]; });
			}

			// Utility: copy R32F texture via compute (needs only sampleable + storable, never blit_dst).
			constexpr const char* kCopyR32FBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
imageStore(glt_copy_dst, p, vec4(texelFetch(glt_copy_src, p, 0).x, 0.0, 0.0, 0.0));
)GLSL";

			// Pass 1: Extract D = Y / codeUnit - base * baseScale into R32F texture (native codes).
			constexpr const char* kExtractDBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
vec4 lv = texelFetch(glt_luma, p, 0);
float yVal = (GLT_COMP == 0) ? lv.r : ((GLT_COMP == 1) ? lv.g : ((GLT_COMP == 2) ? lv.b : lv.a));
float yCodes = yVal / glt_code_unit;
float baseCodes = gs_fetch(p).w * glt_base_scale;
float dVal = yCodes - baseCodes;
if ((floatBitsToUint(dVal) & 0x7f800000u) == 0x7f800000u) dVal = 0.0;
imageStore(glt_dst_d, p, vec4(dVal, 0.0, 0.0, 0.0));
)GLSL";

			// Exact single-frame unit-4 P10g pass (bit-identical to GrainLevelGpu.h kBodyGlslUniforms).
			constexpr const char* kSingleFrameP10gBody = R"GLSL(
ivec2 gv_blk = ivec2(gl_WorkGroupID.xy);
ivec2 gv_org = gv_origin + gv_blk * GV_B;
uint gv_li = gl_LocalInvocationIndex;
vec2 gv_acc = vec2(0.0);
for (int y = int(gl_LocalInvocationID.y); y < GV_B; y += 16)
    for (int x = int(gl_LocalInvocationID.x); x < GV_B; x += 16)
    {
        ivec2 p = gv_org + ivec2(x, y);
        if (p.x >= gv_active_rect.x && p.x < gv_active_rect.z && p.y >= gv_active_rect.y && p.y < gv_active_rect.w)
        {
            float f = gs_fetch(p).z;
            gv_acc += vec2(f * f, 1.0);
        }
    }
gv_sum[gv_li] = gv_acc;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u)
{
    if (gv_li < s)
        gv_sum[gv_li] += gv_sum[gv_li + s];
    barrier();
}
if (gv_li == 0u)
{
    vec2 t = gv_sum[0];
    if (t.y > 0.0)
    {
        float n = gs_blocks(gv_blk).x * gv_n_scale;
        float mf2 = t.x / t.y;
        imageStore(gv_out, gv_blk, vec4(n, 0.0, mf2 * n, -1.0));
    }
    else
    {
        imageStore(gv_out, gv_blk, vec4(gs_blocks(gv_blk).x * gv_n_scale, 0.0, 0.0, -1.0));
    }
}
)GLSL";

			// Single-frame pixel fallback matching GrainLevel::FillSingle (cleanD = s1 + s2, grainD = D_t - cleanD, keff = 0).
			constexpr const char* kSingleFramePixelBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
vec4 sp = gs_fetch(p);
float cleanVal = (sp.x + sp.y) * glt_base_scale;
#if GLT_HAS_D
float grainVal = texelFetch(glt_cur_d, p, 0).x - cleanVal;
#else
float grainVal = 0.0;
#endif
imageStore(glt_clean_out, p, vec4(cleanVal, 0.0, 0.0, 0.0));
imageStore(glt_grain_out, p, vec4(grainVal, 0.0, 0.0, 0.0));
imageStore(glt_keff_out, p, vec4(0.0, 0.0, 0.0, 0.0));
)GLSL";

			// Pass 2: L1/L2 CrossRegions (8x8 workgroup per R x R region) + active-rect masked frame histogram atomicAdd.
			constexpr const char* kCrossRegionsBody = R"GLSL(
ivec2 reg = ivec2(gl_WorkGroupID.xy);
if (reg.x >= GLT_RW || reg.y >= GLT_RH) return;
int x0 = reg.x * GLT_R;
int y0 = reg.y * GLT_R;
int x1 = min(GLT_W, x0 + GLT_R);
int y1 = min(GLT_H, y0 + GLT_R);
int rw_sz = x1 - x0;
int rh_sz = y1 - y0;
uint li = gl_LocalInvocationIndex;
// Active-rect mask: exclude letterbox/pillarbox bar regions so bars under camera pan never pollute bin 0.
bool inActive = (x0 >= glt_active_rect.x && x1 <= glt_active_rect.z && y0 >= glt_active_rect.y && y1 <= glt_active_rect.w);
float le = 0.0;
float lc = 0.0;
float lok = inActive ? 1.0 : 0.0;
if (inActive)
{
    for (int dy = int(gl_LocalInvocationID.y); dy < rh_sz; dy += 8)
    {
        for (int dx = int(gl_LocalInvocationID.x); dx < rw_sz; dx += 8)
        {
            ivec2 p = ivec2(x0 + dx, y0 + dy);
            vec2 wv = glt_warp_at(p);
            if (wv.y < 0.5)
            {
                lok = 0.0;
            }
            else
            {
                float dv = texelFetch(glt_cur_d, p, 0).x;
                le += dv * dv;
                lc += dv * wv.x;
            }
        }
    }
}
sh_e[li] = le;
sh_c[li] = lc;
sh_ok[li] = lok;
barrier();
for (uint s = 32u; s > 0u; s >>= 1u)
{
    if (li < s)
    {
        sh_e[li] += sh_e[li + s];
        sh_c[li] += sh_c[li + s];
        sh_ok[li] = min(sh_ok[li], sh_ok[li + s]);
    }
    barrier();
}
if (li == 0u)
{
    if (sh_ok[0] < 0.5 || rw_sz <= 0 || rh_sz <= 0)
    {
        imageStore(glt_reg_out, reg, vec4(0.0, 0.0, 0.0, 0.0));
        return;
    }
    float cnt = float(rw_sz * rh_sz);
    float E = sh_e[0] / cnt;
    float C = sh_c[0] / cnt;
    float I = E - C;
    int cx = min(GLT_W - 1, x0 + rw_sz / 2);
    int cy = min(GLT_H - 1, y0 + rh_sz / 2);
    float luma = gs_fetch(ivec2(cx, cy)).w * glt_base_scale;
    vec3 fl = glt_sample_flow(ivec2(cx, cy));
    float speed = length(fl.xy);
    ivec2 blk = clamp((ivec2(cx, cy) - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
    float refN = gs_blocks(blk).x * glt_n_scale;
    float den = max(I, max(glt_rho_floor * refN, 1e-12));
    float rho = C / den;
    bool skip = (glt_skip_guard > 0) && (speed < glt_skip_speed) && (I < glt_skip_efrac * refN);
    imageStore(glt_reg_out, reg, vec4(E, C, rho, skip ? -1.0 : 1.0));
    bool finiteStats = ((floatBitsToUint(I) & 0x7f800000u) != 0x7f800000u) &&
        ((floatBitsToUint(luma) & 0x7f800000u) != 0x7f800000u);
    if (!skip && finiteStats)
    {
        float eNorm = I / glt_es;
        int bin = clamp(int(floor((luma / glt_cs) * float(GLT_LEVEL_BINS) / 1024.0)), 0, GLT_LEVEL_BINS - 1);
        // M3-01 (GS 155 parity, GrainLevel.h:248-252): exclude zero-energy (< 1/12 code^2) clipped rail patches
        // in boundary bins so panning across crushed black or clipped white never collapses NLF_t.
        bool railClipped = (bin == 0 || bin == GLT_LEVEL_BINS - 1) && (eNorm < (1.0 / 12.0));
        if (!railClipped)
        {
            float q10 = max(eNorm, 1.0 / 64.0);
            int key = clamp(int(floatBitsToUint(q10) >> 20u) - 968, 0, 159);
            atomicAdd(glt_frame_hist[bin * 160 + key], 1u);
        }
    }
}
)GLSL";

			// Pass 3: L1 NLF_t accumulator decay + merge frame histogram + per-bin percentile -> glt_level_t[bins].
			constexpr const char* kAccUpdateBody = R"GLSL(
int bin = int(gl_WorkGroupID.x);
if (bin >= GLT_LEVEL_BINS) return;
int baseIdx = bin * 160;
float total = 0.0;
for (int k = 0; k < 160; ++k)
{
    uint cnt = (glt_use_frame_hist > 0) ? glt_frame_hist[baseIdx + k] : 0u;
    if (glt_clear_frame_hist > 0)
        glt_frame_hist[baseIdx + k] = 0u;
    float v = glt_acc[baseIdx + k] * glt_decay + float(cnt);
    glt_acc[baseIdx + k] = v;
    total += v;
}
if (!(total >= glt_min_evidence) || !(total > 0.0))
{
    glt_level_t[bin] = vec2(0.0, 0.0);
    return;
}
float target = total * float(glt_percentile) / 100.0;
float cum = 0.0;
float lv = uintBitsToFloat((uint(159 + 968) << 20u) | (1u << 19u));
for (int k = 0; k < 160; ++k)
{
    cum += glt_acc[baseIdx + k];
    if (cum >= target && cum > 0.0)
    {
        lv = uintBitsToFloat((uint(k + 968) << 20u) | (1u << 19u));
        break;
    }
}
glt_level_t[bin] = vec2(lv, 1.0);
)GLSL";

			// Pass 4a: Per-block N_b = min(N_unit4 * nScale, ct * NLF_t(L_b) * es).
			constexpr const char* kBlockNbBody = R"GLSL(
ivec2 blk = ivec2(gl_GlobalInvocationID.xy);
if (blk.x >= GLT_BW || blk.y >= GLT_BH) return;
float nb = gs_blocks(blk).x * glt_n_scale;
int cx = min(glt_origin.x + blk.x * GLT_B + GLT_B / 2, GLT_W - 1);
int cy = min(glt_origin.y + blk.y * GLT_B + GLT_B / 2, GLT_H - 1);
float lumaTen = (gs_fetch(ivec2(cx, cy)).w * glt_base_scale) / glt_cs;
int lo = -1;
int hi = -1;
float pos = lumaTen * float(GLT_LEVEL_BINS) / 1024.0 - 0.5;
for (int j = 0; j < GLT_LEVEL_BINS; ++j)
{
    if (glt_level_t[j].y < 0.5) continue;
    if (float(j) <= pos) lo = j;
    if (float(j) >= pos && hi < 0) hi = j;
}
if (lo >= 0 || hi >= 0)
{
    float cap = 0.0;
    if (lo < 0) cap = glt_level_t[hi].x;
    else if (hi < 0 || hi == lo) cap = glt_level_t[lo].x;
    else cap = glt_level_t[lo].x + (glt_level_t[hi].x - glt_level_t[lo].x) * ((pos - float(lo)) / float(hi - lo));
    float nt = glt_ct * cap * glt_es;
    if (nt < nb) nb = nt;
}
imageStore(glt_nb_out, blk, vec4(nb, 0.0, 0.0, 0.0));
)GLSL";

			// Pass 4b: L2 gate gReg (and optional mirror gate hReg) per region.
			constexpr const char* kGateRegBody = R"GLSL(
ivec2 reg = ivec2(gl_GlobalInvocationID.xy);
if (reg.x >= GLT_RW || reg.y >= GLT_RH) return;
vec4 rv = texelFetch(glt_reg_in, reg, 0);
if (rv.w < 0.5)
{
    imageStore(glt_gate_out, reg, vec4(0.0, 0.0, 0.0, 0.0));
    return;
}
float rho = rv.z;
float g = (glt_gate_b > glt_gate_a)
    ? clamp((rho - glt_gate_a) / (glt_gate_b - glt_gate_a), 0.0, 1.0)
    : (rho >= glt_gate_b ? 1.0 : 0.0);
float h = 0.0;
if (glt_mirror_active > 0 && g == 0.0 && glt_mirror_rho > 0.0)
{
    int cx = min(GLT_W - 1, reg.x * GLT_R + GLT_R / 2);
    int cy = min(GLT_H - 1, reg.y * GLT_R + GLT_R / 2);
    ivec2 blk = clamp((ivec2(cx, cy) - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
    float refN = texelFetch(glt_nb_in, blk, 0).x;
    float I = rv.x - rv.y;
    if (rho < glt_mirror_rho && I >= glt_mirror_min_e * refN)
        h = clamp(1.0 - rho / glt_mirror_rho, 0.0, 1.0);
}
imageStore(glt_gate_out, reg, vec4(g, h, 0.0, 0.0));
)GLSL";

			// Pass 4c: Per-pixel L1+L2 Wiener share f' and clean detail t1D = f' * D_t (plus g per pixel).
			constexpr const char* kT1PixelBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
float e = 0.0;
for (int j = -1; j <= 1; ++j)
{
    for (int i = -1; i <= 1; ++i)
    {
        ivec2 q = clamp(p + ivec2(i, j), ivec2(0), ivec2(GLT_W - 1, GLT_H - 1));
        float dv = texelFetch(glt_cur_d, q, 0).x;
        e += dv * dv;
    }
}
e /= 9.0;
ivec2 blk = clamp((p - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
float N = texelFetch(glt_nb_in, blk, 0).x;
float f = clamp(1.0 - glt_split_kappa * N / max(e, glt_floor_e), 0.0, 1.0);
float g = 0.0;
float hh = 0.0;
ivec2 own = ivec2(min(GLT_RW - 1, p.x / GLT_R), min(GLT_RH - 1, p.y / GLT_R));
if (texelFetch(glt_reg_in, own, 0).w > 0.5)
{
    float u = (float(p.x) + 0.5) / float(GLT_R) - 0.5;
    float v = (float(p.y) + 0.5) / float(GLT_R) - 0.5;
    int i0 = int(floor(u));
    int j0 = int(floor(v));
    float fx = u - float(i0);
    float fy = v - float(j0);
    float sw = 0.0, sg = 0.0, sh = 0.0;
    for (int dj = 0; dj < 2; ++dj)
    {
        for (int di = 0; di < 2; ++di)
        {
            ivec2 rc = clamp(ivec2(i0 + di, j0 + dj), ivec2(0), ivec2(GLT_RW - 1, GLT_RH - 1));
            if (texelFetch(glt_reg_in, rc, 0).w < 0.5) continue;
            float wgt = ((di != 0) ? fx : (1.0 - fx)) * ((dj != 0) ? fy : (1.0 - fy));
            vec2 gh = texelFetch(glt_gate_in, rc, 0).xy;
            sw += wgt;
            sg += wgt * gh.x;
            sh += wgt * gh.y;
        }
    }
    if (sw > 0.0)
    {
        g = sg / sw;
        hh = sh / sw;
    }
}
float fp = f + g * (1.0 - f);
if (glt_mirror_active > 0 && hh > 0.0)
    fp = fp * (1.0 - hh);
float dCur = texelFetch(glt_cur_d, p, 0).x;
imageStore(glt_t1_out, p, vec4(fp, fp * dCur, g, 0.0));
)GLSL";

			// Pass 5a: C8 repeat block test for one candidate neighbour k (16x16 workgroup per B x B block).
			constexpr const char* kRepeatBlockTestBody = R"GLSL(
ivec2 blk = ivec2(gl_WorkGroupID.xy);
if (blk.x >= GLT_BW || blk.y >= GLT_BH) return;
ivec2 org = glt_origin + blk * GLT_B;
uint li = gl_LocalInvocationIndex;
float ls = 0.0;
float lc = 0.0;
for (int y = int(gl_LocalInvocationID.y); y < GLT_B; y += 16)
{
    for (int x = int(gl_LocalInvocationID.x); x < GLT_B; x += 16)
    {
        ivec2 p = org + ivec2(x, y);
        // Active-rect mask: exclude letterbox/pillarbox bars so zero-energy bars never bias quiet/judged repeat counts.
        if (p.x >= glt_active_rect.x && p.x < glt_active_rect.z && p.y >= glt_active_rect.y && p.y < glt_active_rect.w)
        {
            vec2 wv = glt_warp_at(p);
            if (wv.y > 0.5)
            {
                float r = wv.x - texelFetch(glt_cur_d, p, 0).x;
                ls += r * r;
                lc += 1.0;
            }
        }
    }
}
sh_rep[li] = vec2(ls, lc);
barrier();
for (uint s = 128u; s > 0u; s >>= 1u)
{
    if (li < s)
        sh_rep[li] += sh_rep[li + s];
    barrier();
}
if (li == 0u)
{
    float cnt = sh_rep[0].y;
    if (cnt >= float((GLT_B * GLT_B) / 4))
    {
        atomicAdd(glt_rep_counts[glt_nb_slot * 2 + 0], 1u);
        float nb = texelFetch(glt_nb_in, blk, 0).x;
        if (sh_rep[0].x / cnt <= glt_rep_thr * nb)
            atomicAdd(glt_rep_counts[glt_nb_slot * 2 + 1], 1u);
    }
}
)GLSL";

			// Pass 5a-decide: GPU-resident C8 repeat decision (zero blocking CPU readback on live path).
			constexpr const char* kRepeatDecideBody = R"GLSL(
int slot = int(gl_LocalInvocationID.x);
if (slot >= GLT_MAX_NB) return;
if (glt_repeat_gate_on == 0)
{
    glt_rep_flags[slot] = 0u;
    return;
}
uint judged = glt_rep_counts[slot * 2 + 0];
uint quiet = glt_rep_counts[slot * 2 + 1];
glt_rep_flags[slot] = (judged > 0u && float(quiet) >= glt_rep_share * float(judged)) ? 1u : 0u;
)GLSL";

			// Pass 5b: Candidate sum accumulation (ping-pong RG32F: sum, cand; skips GPU-flagged repeat neighbours).
			constexpr const char* kCandAccumBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
vec2 prev = (glt_first_k > 0) ? vec2(0.0) : texelFetch(glt_cand_in, p, 0).xy;
if (glt_rep_flags[glt_nb_slot] == 0u)
{
    vec2 wv = glt_warp_at(p);
    if (wv.y > 0.5)
        prev += vec2(wv.x, 1.0);
}
imageStore(glt_cand_out, p, vec4(prev, 0.0, 0.0));
)GLSL";

			// Pass 5c: Fused LOO residual + 5x5 shared-memory boxmean + kept-sum accumulation (skips GPU-flagged repeats).
			constexpr const char* kLooKeepBody = R"GLSL(
ivec2 org = ivec2(gl_WorkGroupID.xy) * 16;
uint li = gl_LocalInvocationIndex;
if (glt_rep_flags[glt_nb_slot] != 0u)
{
    ivec2 p = org + ivec2(gl_LocalInvocationID.xy);
    if (p.x < GLT_W && p.y < GLT_H)
    {
        vec2 prevKeep = (glt_first_k > 0) ? vec2(0.0) : texelFetch(glt_kept_in, p, 0).xy;
        imageStore(glt_kept_out, p, vec4(prevKeep, 0.0, 0.0));
    }
    return;
}
for (uint idx = li; idx < 400u; idx += 256u)
{
    int ty = int(idx / 20u);
    int tx = int(idx - uint(ty) * 20u);
    ivec2 p = org + ivec2(tx - 2, ty - 2);
    vec2 outR = vec2(0.0, 0.0);
    float wkVal = 0.0;
    if (p.x >= 0 && p.y >= 0 && p.x < GLT_W && p.y < GLT_H)
    {
        vec2 wv = glt_warp_at(p);
        wkVal = wv.x;
        vec2 cs = texelFetch(glt_cand_in, p, 0).xy;
        if (wv.y > 0.5 && cs.y >= 1.5)
        {
            float others = (cs.x - wv.x) / (cs.y - 1.0);
            float rr = wv.x - others;
            outR = vec2(rr * rr, 1.0);
        }
    }
    sh_r2[idx] = outR;
    if (tx >= 2 && tx < 18 && ty >= 2 && ty < 18)
        sh_wk[(ty - 2) * 16 + (tx - 2)] = wkVal;
}
barrier();
ivec2 p = org + ivec2(gl_LocalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
vec2 prevKeep = (glt_first_k > 0) ? vec2(0.0) : texelFetch(glt_kept_in, p, 0).xy;
int cx = int(gl_LocalInvocationID.x) + 2;
int cy = int(gl_LocalInvocationID.y) + 2;
vec2 own = sh_r2[cy * 20 + cx];
if (own.y > 0.5)
{
    float s = 0.0;
    float c = 0.0;
    for (int dj = -2; dj <= 2; ++dj)
    {
        for (int di = -2; di <= 2; ++di)
        {
            vec2 v = sh_r2[(cy + dj) * 20 + (cx + di)];
            if (v.y > 0.5)
            {
                s += v.x;
                c += 1.0;
            }
        }
    }
    ivec2 blk = clamp((p - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
    float N = texelFetch(glt_nb_in, blk, 0).x;
    float cand = texelFetch(glt_cand_in, p, 0).y;
    float V = N / max(cand - 1.0, 1.0);
    if (c > 0.5 && (s / c) <= glt_loo_gate * (N + V))
        prevKeep += vec2(sh_wk[int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x)], 1.0);
}
imageStore(glt_kept_out, p, vec4(prevKeep, 0.0, 0.0));
)GLSL";

			// Pass 6a: Deterministic flat-tile PSD strip reduction (64 workgroups of 8x8 threads, zero float atomics).
			constexpr const char* kPsdStripBody = R"GLSL(
int strip = int(gl_WorkGroupID.x);
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int kIdx = ly * 8 + lx;
int tilesX = GLT_W / 8;
int tilesY = GLT_H / 8;
float accK = 0.0;
float flatTiles = 0.0;
for (int tyIdx = strip; tyIdx < tilesY; tyIdx += GLT_PSD_STRIPS)
{
    int ty = tyIdx * 8;
    for (int txIdx = 0; txIdx < tilesX; ++txIdx)
    {
        int tx = txIdx * 8;
        // Active-rect mask (uniform across 8x8 workgroup): skip bar tiles so black borders never inflate flatTiles.
        if (tx < glt_active_rect.x || tx + 8 > glt_active_rect.z || ty < glt_active_rect.y || ty + 8 > glt_active_rect.w)
            continue;
        float v = texelFetch(glt_cur_d, ivec2(tx + lx, ty + ly), 0).x;
        sh_a[kIdx] = v;
        sh_e[kIdx] = v * v;
        barrier();
        for (int s = 32; s > 0; s >>= 1)
        {
            if (kIdx < s)
                sh_e[kIdx] += sh_e[kIdx + s];
            barrier();
        }
        float meanE = sh_e[0] / 64.0;
        ivec2 blk = clamp((ivec2(tx + 4, ty + 4) - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
        float nb = texelFetch(glt_nb_in, blk, 0).x;
        if (meanE <= glt_psd_flat_factor * nb)
        {
            float rowSum = 0.0;
            for (int n = 0; n < 8; ++n)
                rowSum += glt_dct[lx * 8 + n] * sh_a[ly * 8 + n];
            sh_b[kIdx] = rowSum;
            barrier();
            float colSum = 0.0;
            for (int n = 0; n < 8; ++n)
                colSum += glt_dct[ly * 8 + n] * sh_b[n * 8 + lx];
            accK += colSum * colSum;
            flatTiles += 1.0;
        }
        barrier();
    }
}
int outBase = strip * 65;
glt_psd_strips[outBase + kIdx] = accK;
if (kIdx == 0)
    glt_psd_strips[outBase + 64] = flatTiles;
)GLSL";

			// Pass 6b: Combine PSD strips into normalized 64-bin PSD shape + white flag (1 workgroup of 64 threads).
			constexpr const char* kPsdFinishBody = R"GLSL(
int k = int(gl_LocalInvocationID.x);
float sumK = 0.0;
float tiles = 0.0;
for (int s = 0; s < GLT_PSD_STRIPS; ++s)
{
    sumK += glt_psd_strips[s * 65 + k];
    if (k == 0)
        tiles += glt_psd_strips[s * 65 + 64];
}
sh_psd[k] = sumK;
if (k == 0)
    sh_tiles = tiles;
barrier();
float meanVal = 0.0;
for (int i = 0; i < 64; ++i)
    meanVal += sh_psd[i];
meanVal /= 64.0;
bool white = (sh_tiles < float(glt_psd_min_tiles)) || !(meanVal > 0.0);
glt_psd[k] = white ? 1.0 : (sh_psd[k] / meanVal);
if (k == 0)
    glt_psd[64] = white ? 1.0 : 0.0;
)GLSL";

			// Pass 7a: Form neighbour mean m(p) = (keff >= minNeighbours) ? keptSum / keff : t1D(p).
			constexpr const char* kFormMeanBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
vec2 kp = texelFetch(glt_kept_in, p, 0).xy;
vec2 t1 = texelFetch(glt_t1_in, p, 0).xy;
float mVal = (kp.y >= float(glt_min_nb) - 0.5) ? (kp.x / max(kp.y, 1.0)) : t1.y;
imageStore(glt_mean_out, p, vec4(mVal, kp.y, 0.0, 0.0));
)GLSL";

			// Pass 7b: Per-frequency 8x8 DCT Wiener on one shifted grid (8x8 workgroup per tile, ping-pong acc).
			constexpr const char* kDctWienerShiftBody = R"GLSL(
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int kIdx = ly * 8 + lx;
int tx = -8 + glt_shift_x + int(gl_WorkGroupID.x) * 8;
int ty = -8 + glt_shift_y + int(gl_WorkGroupID.y) * 8;
int xLo = clamp(glt_active_rect.x, 0, GLT_W - 1);
int yLo = clamp(glt_active_rect.y, 0, GLT_H - 1);
int xHi = clamp(glt_active_rect.z - 1, xLo, GLT_W - 1);
int yHi = clamp(glt_active_rect.w - 1, yLo, GLT_H - 1);
int xx = clamp(tx + lx, xLo, xHi);
int yy = clamp(ty + ly, yLo, yHi);
vec2 mk = texelFetch(glt_mean_in, ivec2(xx, yy), 0).xy;
ivec2 blk = clamp((ivec2(xx, yy) - glt_origin) / GLT_B, ivec2(0), ivec2(GLT_BW - 1, GLT_BH - 1));
float nb = texelFetch(glt_nb_in, blk, 0).x;
float okK = (mk.y >= float(glt_min_nb) - 0.5) ? 1.0 : 0.0;
sh_a[kIdx] = mk.x;
sh_kt[kIdx] = okK * mk.y;
sh_kc[kIdx] = okK;
sh_nt[kIdx] = nb;
barrier();
for (int s = 32; s > 0; s >>= 1)
{
    if (kIdx < s)
    {
        sh_kt[kIdx] += sh_kt[kIdx + s];
        sh_kc[kIdx] += sh_kc[kIdx + s];
        sh_nt[kIdx] += sh_nt[kIdx + s];
    }
    barrier();
}
float rec = mk.x;
if (sh_kc[0] > 0.5 && sh_kt[0] > 0.0)
{
    float kt = sh_kt[0] / sh_kc[0];
    float nt = sh_nt[0] / 64.0;
    float rowSum = 0.0;
    for (int n = 0; n < 8; ++n)
        rowSum += glt_dct[lx * 8 + n] * sh_a[ly * 8 + n];
    sh_b[kIdx] = rowSum;
    barrier();
    float co = 0.0;
    for (int n = 0; n < 8; ++n)
        co += glt_dct[ly * 8 + n] * sh_b[n * 8 + lx];
    float c2 = co * co;
    float V = glt_psd[kIdx] * nt / kt;
    float wg = (c2 > 0.0) ? clamp(1.0 - glt_nb_kappa * V / c2, 0.0, 1.0) : 0.0;
    sh_a[kIdx] = co * wg;
    barrier();
    float icol = 0.0;
    for (int k = 0; k < 8; ++k)
        icol += glt_dct[k * 8 + ly] * sh_a[k * 8 + lx];
    sh_b[kIdx] = icol;
    barrier();
    float irow = 0.0;
    for (int k = 0; k < 8; ++k)
        irow += glt_dct[k * 8 + lx] * sh_b[ly * 8 + k];
    rec = irow;
}
int px = tx + lx;
int py = ty + ly;
if (px >= 0 && px < GLT_W && py >= 0 && py < GLT_H)
{
    float prev = (glt_first_shift > 0) ? 0.0 : texelFetch(glt_acc_in, ivec2(px, py), 0).x;
    imageStore(glt_acc_out, ivec2(px, py), vec4(prev + glt_grid_w * rec, 0.0, 0.0, 0.0));
}
)GLSL";

			// Pass 8a: Finalize pixel outputs cleanD, grainD = curD - cleanD, and keff (only dispatched when requested).
			constexpr const char* kFinalizePixelBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GLT_W || p.y >= GLT_H) return;
float dCur = texelFetch(glt_cur_d, p, 0).x;
vec2 t1 = texelFetch(glt_t1_in, p, 0).xy;
float cleanVal = t1.y;
float keffVal = 0.0;
#if GLT_USE_OPTION_B
vec2 mk = texelFetch(glt_mean_in, p, 0).xy;
if (mk.y >= float(glt_min_nb) - 0.5)
{
    cleanVal = texelFetch(glt_dct_acc, p, 0).x;
    keffVal = mk.y;
}
#endif
imageStore(glt_clean_out, p, vec4(cleanVal, 0.0, 0.0, 0.0));
imageStore(glt_grain_out, p, vec4(dCur - cleanVal, 0.0, 0.0, 0.0));
imageStore(glt_keff_out, p, vec4(keffVal, 0.0, 0.0, 0.0));
)GLSL";

			// Pass 8b: Finalize kP10gGrainLevel RGBA32F block map: (N_b, block-mean g, block-mean f'^2 * N_b, rho1).
			constexpr const char* kFinalizeP10gBody = R"GLSL(
ivec2 blk = ivec2(gl_WorkGroupID.xy);
if (blk.x >= GLT_BW || blk.y >= GLT_BH) return;
ivec2 org = glt_origin + blk * GLT_B;
uint li = gl_LocalInvocationIndex;
vec4 acc = vec4(0.0);   // x=sum(f'^2), y=sum(g), z=count, w=unused
for (int y = int(gl_LocalInvocationID.y); y < GLT_B; y += 16)
{
    for (int x = int(gl_LocalInvocationID.x); x < GLT_B; x += 16)
    {
        ivec2 p = org + ivec2(x, y);
        if (p.x >= glt_active_rect.x && p.x < glt_active_rect.z && p.y >= glt_active_rect.y && p.y < glt_active_rect.w)
        {
            vec4 t1 = texelFetch(glt_t1_in, p, 0);
            acc.x += t1.x * t1.x;
            acc.y += t1.z;
            acc.z += 1.0;
        }
    }
}
sh_blk[li] = acc;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u)
{
    if (li < s)
        sh_blk[li] += sh_blk[li + s];
    barrier();
}
if (li == 0u)
{
    float nb = texelFetch(glt_nb_in, blk, 0).x;
    vec4 t = sh_blk[0];
    if (t.z <= 0.0)
    {
        imageStore(glt_p10g_out, blk, vec4(nb, 0.0, 0.0, -1.0));
        return;
    }
    float mf2 = t.x / t.z;
    float mg = t.y / t.z;
    // Block-mean lag-1 temporal correlation rho1 = C_r / max(E_r, 1e-12) over trusted non-skip regions in this block.
    int rx0 = max(0, org.x / GLT_R);
    int ry0 = max(0, org.y / GLT_R);
    int rx1 = min(GLT_RW, (org.x + GLT_B + GLT_R - 1) / GLT_R);
    int ry1 = min(GLT_RH, (org.y + GLT_B + GLT_R - 1) / GLT_R);
    float rSum = 0.0;
    float rCnt = 0.0;
    for (int ry = ry0; ry < ry1; ++ry)
    {
        for (int rx = rx0; rx < rx1; ++rx)
        {
            vec4 rv = texelFetch(glt_reg_in, ivec2(rx, ry), 0);
            if (rv.w > 0.5)
            {
                rSum += clamp(rv.y / max(rv.x, 1e-12), 0.0, 1.0);
                rCnt += 1.0;
            }
        }
    }
    float rho1 = (rCnt > 0.0) ? (rSum / rCnt) : -1.0;
    imageStore(glt_p10g_out, blk, vec4(nb, mg, mf2 * nb, rho1));
}
)GLSL";
		}

		uint64_t TemporalEstimator::WorkingBytes(int w, int h, int B, bool includePixelOutputs, int cachedNeighbourD)
		{
			if (w <= 0 || h <= 0 || B <= 0)
				return 0;
			const int bw = (w + B - 1) / B;
			const int bh = (h + B - 1) / B;
			const int R = (std::max)(2, B / 2);
			const int rw = (w + R - 1) / R;
			const int rh = (h + R - 1) / R;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t blks = static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
			const uint64_t regs = static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
			const uint64_t nbCacheCount = includePixelOutputs ? static_cast<uint64_t>(cachedNeighbourD > 0 ? cachedNeighbourD : 0) : 0u;
			const uint64_t pixelOutPlanes = includePixelOutputs ? 3u : 0u;
			const uint64_t optBWorkBytesPerPx = includePixelOutputs ? (3u * 8u) : 0u;
			// curD + prevD (2 x R32F) + t1Tex (RGBA32F) + optional Option B [cachedNeighbourD x R32F + cleanD/grainD/keff (3 x R32F) + workA/B/C (3 x RG32F)]
			// + regTex (RGBA32F) + gateRegTex (RG32F) + nbTex (R32F) + p10gOut (RGBA32F).
			return px * ((2u + nbCacheCount + pixelOutPlanes) * 4u + 16u + optBWorkBytesPerPx) + regs * (16u + 8u) + blks * (4u + 16u);
		}

		void TemporalEstimator::DestroyTex(pl_gpu gpu, pl_tex& tex, VpSkeleton::TexShape& shape)
		{
			if (tex != nullptr)
			{
				const uint64_t b = VpSkeleton::ShapeBytes(shape);
				if (m_allocatedTexBytes >= b)
					m_allocatedTexBytes -= b;
				else
					m_allocatedTexBytes = 0;
				VpSkeleton::PlTexBackend backend(gpu);
				backend.Destroy(tex);
			}
			shape = VpSkeleton::TexShape{};
		}

		bool TemporalEstimator::EnsureTex(pl_gpu gpu, pl_tex& tex, VpSkeleton::TexShape& curShape,
			uint32_t w, uint32_t h, VpSkeleton::TexFormat fmt)
		{
			VpSkeleton::TexShape want;
			want.w = w;
			want.h = h;
			want.fmt = fmt;
			if (tex != nullptr && curShape == want)
				return true;
			DestroyTex(gpu, tex, curShape);
			VpSkeleton::PlTexBackend backend(gpu);
			tex = backend.Create(want);
			if (tex == nullptr)
				return false;
			curShape = want;
			m_allocatedTexBytes += VpSkeleton::ShapeBytes(want);
			return true;
		}

		bool TemporalEstimator::EnsureWorkTextures(pl_gpu gpu, int w, int h, int bw, int bh, int rw, int rh,
			bool needL1L2, bool needOptionB, bool needP10gOut, bool needCleanD, bool needGrainD, bool needKeff)
		{
			const uint32_t uw = static_cast<uint32_t>(w);
			const uint32_t uh = static_cast<uint32_t>(h);
			const uint32_t ubw = static_cast<uint32_t>(bw);
			const uint32_t ubh = static_cast<uint32_t>(bh);
			const uint32_t urw = static_cast<uint32_t>(rw);
			const uint32_t urh = static_cast<uint32_t>(rh);

			if (needP10gOut && !EnsureTex(gpu, m_p10gOut, m_p10gOutShape, ubw, ubh, VpSkeleton::TexFormat::RGBA32F))
			{
				m_error = "grain level temporal: failed to allocate RGBA32F P10g output texture";
				return false;
			}
			if (needCleanD && !EnsureTex(gpu, m_cleanDOut, m_cleanDOutShape, uw, uh, VpSkeleton::TexFormat::R32F))
			{
				m_error = "grain level temporal: failed to allocate cleanD output texture";
				return false;
			}
			if (needGrainD && !EnsureTex(gpu, m_grainDOut, m_grainDOutShape, uw, uh, VpSkeleton::TexFormat::R32F))
			{
				m_error = "grain level temporal: failed to allocate grainD output texture";
				return false;
			}
			if (needKeff && !EnsureTex(gpu, m_keffOut, m_keffOutShape, uw, uh, VpSkeleton::TexFormat::R32F))
			{
				m_error = "grain level temporal: failed to allocate keff output texture";
				return false;
			}
			if (needL1L2)
			{
				if (!EnsureTex(gpu, m_curD, m_curDShape, uw, uh, VpSkeleton::TexFormat::R32F) ||
					!EnsureTex(gpu, m_prevD, m_prevDShape, uw, uh, VpSkeleton::TexFormat::R32F) ||
					!EnsureTex(gpu, m_regTex, m_regShape, urw, urh, VpSkeleton::TexFormat::RGBA32F) ||
					!EnsureTex(gpu, m_gateRegTex, m_gateRegShape, urw, urh, VpSkeleton::TexFormat::RG32F) ||
					!EnsureTex(gpu, m_nbTex, m_nbShape, ubw, ubh, VpSkeleton::TexFormat::R32F) ||
					!EnsureTex(gpu, m_t1Tex, m_t1Shape, uw, uh, VpSkeleton::TexFormat::RGBA32F))
				{
					m_error = "grain level temporal: failed to allocate L1/L2 temporal working textures";
					return false;
				}
			}
			if (needOptionB)
			{
				if (!EnsureTex(gpu, m_workA, m_workAShape, uw, uh, VpSkeleton::TexFormat::RG32F) ||
					!EnsureTex(gpu, m_workB, m_workBShape, uw, uh, VpSkeleton::TexFormat::RG32F) ||
					!EnsureTex(gpu, m_workC, m_workCShape, uw, uh, VpSkeleton::TexFormat::RG32F))
				{
					m_error = "grain level temporal: failed to allocate Option B working textures";
					return false;
				}
			}
			return true;
		}

		bool TemporalEstimator::EnsureL1Buffers(pl_gpu gpu)
		{
			auto makeBuf = [&](pl_buf& b, size_t bytes, bool hostWrite, bool hostRead) -> bool {
				if (b != nullptr && b->params.size >= bytes)
					return true;
				if (b != nullptr)
					pl_buf_destroy(gpu, &b);
				pl_buf_params bp{};
				bp.size = bytes;
				bp.storable = true;
				bp.host_writable = hostWrite;
				bp.host_readable = hostRead;
				b = pl_buf_create(gpu, &bp);
				return b != nullptr;
			};

			const bool histNew = (m_frameHistBuf == nullptr || m_accBuf == nullptr || m_levelTBuf == nullptr);
			if (!makeBuf(m_frameHistBuf, static_cast<size_t>(kHistTotal) * sizeof(uint32_t), true, false) ||
				!makeBuf(m_accBuf, static_cast<size_t>(kHistTotal) * sizeof(float), true, false) ||
				!makeBuf(m_levelTBuf, static_cast<size_t>(kMaxLevelBins) * 2u * sizeof(float), true, false))
			{
				m_error = "grain level temporal: failed to allocate L1 GPU storage buffers";
				return false;
			}
			if (histNew || !m_accInitialized)
			{
				const std::vector<uint32_t> zeroU(static_cast<size_t>(kHistTotal), 0u);
				const std::vector<float> zeroF(static_cast<size_t>(kHistTotal), 0.0f);
				const std::vector<float> zeroLv(static_cast<size_t>(kMaxLevelBins) * 2u, 0.0f);
				pl_buf_write(gpu, m_frameHistBuf, 0, zeroU.data(), zeroU.size() * sizeof(uint32_t));
				pl_buf_write(gpu, m_accBuf, 0, zeroF.data(), zeroF.size() * sizeof(float));
				pl_buf_write(gpu, m_levelTBuf, 0, zeroLv.data(), zeroLv.size() * sizeof(float));
				m_accInitialized = true;
			}
			// Lazily create rotating multi-timer sets (8 timers/set x 12 dispatches/timer = 96 dispatches < 16-query ring).
			for (int s = 0; s < kTimerSets; ++s)
			{
				for (int t = 0; t < kTimersPerSet; ++t)
				{
					if (m_timerSets[s].timers[t] == nullptr)
						m_timerSets[s].timers[t] = pl_timer_create(gpu);
				}
			}
			return true;
		}

		bool TemporalEstimator::EnsureOptionBBuffers(pl_gpu gpu)
		{
			auto makeBuf = [&](pl_buf& b, size_t bytes, bool hostWrite, bool hostRead) -> bool {
				if (b != nullptr && b->params.size >= bytes)
					return true;
				if (b != nullptr)
					pl_buf_destroy(gpu, &b);
				pl_buf_params bp{};
				bp.size = bytes;
				bp.storable = true;
				bp.host_writable = hostWrite;
				bp.host_readable = hostRead;
				b = pl_buf_create(gpu, &bp);
				return b != nullptr;
			};

			if (!makeBuf(m_repFlagsBuf, static_cast<size_t>(kMaxNeighbours) * sizeof(uint32_t), true, false) ||
				!makeBuf(m_psdStripBuf, static_cast<size_t>(kPsdStripTotal) * sizeof(float), false, false))
			{
				m_error = "grain level temporal: failed to allocate Option B GPU storage buffers";
				return false;
			}
			for (int d = 0; d < kDiagSlots; ++d)
			{
				if (!makeBuf(m_diagSlots[d].repCountsBuf, static_cast<size_t>(kRepCountElems) * sizeof(uint32_t), true, true) ||
					!makeBuf(m_diagSlots[d].psdBuf, static_cast<size_t>(kPsdBufElems) * sizeof(float), false, true))
				{
					m_error = "grain level temporal: failed to allocate diagnostic readback buffers";
					return false;
				}
			}
			return true;
		}

		void TemporalEstimator::DestroyOptionBResources(pl_gpu gpu)
		{
			if (!gpu)
				return;
			for (int i = 0; i < kMaxNeighbours; ++i)
				DestroyTex(gpu, m_nbDCache[i], m_nbDCacheShape[i]);
			DestroyTex(gpu, m_workA, m_workAShape);
			DestroyTex(gpu, m_workB, m_workBShape);
			DestroyTex(gpu, m_workC, m_workCShape);
			if (m_repFlagsBuf) pl_buf_destroy(gpu, &m_repFlagsBuf);
			if (m_psdStripBuf) pl_buf_destroy(gpu, &m_psdStripBuf);
			for (int s = 1; s < kFlowBufSlots; ++s)
			{
				if (m_flowBufs[s]) pl_buf_destroy(gpu, &m_flowBufs[s]);
				m_flowBufElems[s] = 0;
			}
			for (int d = 0; d < kDiagSlots; ++d)
			{
				if (m_diagSlots[d].repCountsBuf) pl_buf_destroy(gpu, &m_diagSlots[d].repCountsBuf);
				if (m_diagSlots[d].psdBuf) pl_buf_destroy(gpu, &m_diagSlots[d].psdBuf);
				m_diagSlots[d] = DiagSlot{};
			}
			m_diagCursor = 0;
			m_lastDiagDroppedByBlockTest = 0;
			m_lastDiagRepeatJudged = 0;
			m_lastDiagPsdWhite = false;
		}

		void TemporalEstimator::DrainAndResetPendingState(pl_gpu gpu)
		{
			if (gpu)
			{
				for (int s = 0; s < kTimerSets; ++s)
				{
					TimerSet& set = m_timerSets[s];
					for (int t = 0; t < kTimersPerSet; ++t)
					{
						if (set.timers[t] != nullptr)
							while (pl_timer_query(gpu, set.timers[t]) != 0) {}
					}
					set.expectedQueries = 0;
					set.collectedQueries = 0;
					set.collectedNs = 0;
					set.submittedFrame = 0;
					set.pending = false;
					set.validForTiming = false;
				}
			}
			for (int d = 0; d < kDiagSlots; ++d)
			{
				m_diagSlots[d].pending = false;
				m_diagSlots[d].hasRepeatTest = false;
				m_diagSlots[d].hasPsd = false;
				m_diagSlots[d].candidateCount = 0;
				m_diagSlots[d].submittedFrame = 0;
			}
		}

		bool TemporalEstimator::EnsureFlowBuffer(pl_gpu gpu, int slot, size_t vec4Count)
		{
			if (slot < 0 || slot >= kFlowBufSlots)
				return false;
			const size_t want = (std::max)(static_cast<size_t>(2), vec4Count);
			const size_t bytes = want * 4u * sizeof(float);
			if (m_flowBufs[slot] != nullptr && m_flowBufElems[slot] >= want)
				return true;
			if (m_flowBufs[slot] != nullptr)
				pl_buf_destroy(gpu, &m_flowBufs[slot]);
			pl_buf_params bp{};
			bp.size = bytes;
			bp.storable = true;
			bp.host_writable = true;
			m_flowBufs[slot] = pl_buf_create(gpu, &bp);
			if (m_flowBufs[slot] == nullptr)
			{
				m_flowBufElems[slot] = 0;
				m_error = "grain level temporal: failed to allocate motion vector SSBO";
				return false;
			}
			m_flowBufElems[slot] = want;
			return true;
		}

		bool TemporalEstimator::UploadFlow(pl_gpu gpu, int slot, const TemporalFlowInput& flow,
			int& flowW, int& flowH, int& flowStepPx, bool& bilinear, bool& useSsbo, int& ssboElemCount)
		{
			if (flow.flowTex != nullptr && flow.flowStepPx > 0)
			{
				flowW = flow.flowTex->params.w;
				flowH = flow.flowTex->params.h;
				flowStepPx = flow.flowStepPx;
				bilinear = flow.bilinear;
				useSsbo = false;
				ssboElemCount = 0;
				return flowW > 0 && flowH > 0;
			}
			if (flow.composedPlane != nullptr && flow.composedPlane->w > 0 && flow.composedPlane->h > 0 && flow.composedPlane->step > 0)
			{
				const VpComposed::Plane& cp = *flow.composedPlane;
				flowW = cp.w;
				flowH = cp.h;
				flowStepPx = cp.step;
				bilinear = true;
				useSsbo = true;
				const size_t n = static_cast<size_t>(flowW) * static_cast<size_t>(flowH);
				if (cp.dx.size() < n || cp.dy.size() < n || cp.trust.size() < n)
					return false;
				if (!EnsureFlowBuffer(gpu, slot, n))
					return false;
				std::vector<float> packed(m_flowBufElems[slot] * 4u, 0.0f);
				for (size_t i = 0; i < n; ++i)
				{
					packed[i * 4u + 0u] = cp.dx[i];
					packed[i * 4u + 1u] = cp.dy[i];
					packed[i * 4u + 2u] = cp.trust[i];
					packed[i * 4u + 3u] = (i < cp.unc.size()) ? cp.unc[i] : 0.0f;
				}
				pl_buf_write(gpu, m_flowBufs[slot], 0, packed.data(), packed.size() * sizeof(float));
				ssboElemCount = static_cast<int>(m_flowBufElems[slot]);
				return true;
			}
			if (flow.blockField != nullptr && flow.blockField->Has() && flow.blockField->B > 0)
			{
				const GrainLevel::BlockField& bf = *flow.blockField;
				flowW = bf.bw;
				flowH = bf.bh;
				flowStepPx = bf.B;
				bilinear = false;
				useSsbo = true;
				const size_t n = static_cast<size_t>(flowW) * static_cast<size_t>(flowH);
				if (!EnsureFlowBuffer(gpu, slot, n))
					return false;
				std::vector<float> packed(m_flowBufElems[slot] * 4u, 0.0f);
				for (size_t i = 0; i < n; ++i)
				{
					packed[i * 4u + 0u] = static_cast<float>(bf.vx[i]);
					packed[i * 4u + 1u] = static_cast<float>(bf.vy[i]);
					packed[i * 4u + 2u] = bf.trusted[i] ? 1.0f : 0.0f;
					packed[i * 4u + 3u] = 0.0f;
				}
				pl_buf_write(gpu, m_flowBufs[slot], 0, packed.data(), packed.size() * sizeof(float));
				ssboElemCount = static_cast<int>(m_flowBufElems[slot]);
				return true;
			}
			return false;
		}

		bool TemporalEstimator::DispatchCopyTexR32F(pl_dispatch dispatch, pl_tex src, pl_tex dst, int w, int h, pl_timer timer)
		{
			if (!src || !dst || w <= 0 || h <= 0)
				return false;
			const pl_shader_desc desc[2] = {
				VpvGpu::Sampled("glt_copy_src", src),
				VpvGpu::Storage("glt_copy_dst", dst),
			};
			const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h);
			return VpvGpu::Pass(dispatch, "VP-V grain level temporal: copy D", header, kCopyR32FBody,
				desc, 2, nullptr, 0,
				VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
				0, kGroup16, kGroup16, timer);
		}

		bool TemporalEstimator::DispatchExtractD(pl_dispatch dispatch, const Gpu::Frame& split, pl_tex luma, int comp,
			double codeUnit, float baseScale, pl_tex dstD, pl_timer timer)
		{
			if (!luma || !(codeUnit > 0.0) || !dstD)
				return false;
			std::vector<pl_shader_desc> desc;
			Gpu::BindView(split, desc);
			desc.push_back(VpvGpu::Sampled("glt_luma", luma));
			desc.push_back(VpvGpu::Storage("glt_dst_d", dstD));
			const float cu = static_cast<float>(codeUnit);
			const pl_shader_var vars[2] = {
				VpvGpu::Var("glt_code_unit", &cu),
				VpvGpu::Var("glt_base_scale", &baseScale),
			};
			const std::string header = Gpu::ViewGlsl(split.storage, split.codeUnit) +
				VpvGpu::DefineInt("GLT_W", split.w) +
				VpvGpu::DefineInt("GLT_H", split.h) +
				VpvGpu::DefineInt("GLT_COMP", (std::max)(0, (std::min)(3, comp)));
			return VpvGpu::Pass(dispatch, "VP-V grain level temporal: extract D", header, kExtractDBody,
				desc.data(), static_cast<int>(desc.size()), vars, 2,
				VpvGpu::DispatchGroups(split.w, kGroup16), VpvGpu::DispatchGroups(split.h, kGroup16),
				0, kGroup16, kGroup16, timer);
		}

		bool TemporalEstimator::DispatchSingleFrameP10g(pl_dispatch dispatch, const Gpu::Frame& split,
			int ax0, int ay0, int ax1, int ay1, float nScale, pl_tex dstP10g, pl_timer timer)
		{
			std::vector<pl_shader_desc> desc;
			Gpu::BindView(split, desc);
			desc.push_back(VpvGpu::Storage("gv_out", dstP10g));
			const int activeRect[4] = { ax0, ay0, ax1, ay1 };
			const Gpu::ActiveRect originRect = Gpu::BlockOrigin(split);
			const int originPx[2] = { originRect.x0, originRect.y0 };
			const pl_shader_var vars[3] = {
				{ pl_var_ivec4("gv_active_rect"), activeRect, true },
				{ pl_var_float("gv_n_scale"), &nScale, true },
				{ pl_var_ivec2("gv_origin"), originPx, true }
			};
			const std::string header = Gpu::ViewGlsl(split.storage, split.codeUnit) +
				"#define GV_B " + std::to_string(split.B) + "\n#define GV_W " + std::to_string(split.w) +
				"\n#define GV_H " + std::to_string(split.h) + "\nshared vec2 gv_sum[256];\n";
			const size_t shmem = static_cast<size_t>(kGroup16) * static_cast<size_t>(kGroup16) * 2u * sizeof(float);
			return VpvGpu::Pass(dispatch, "VP-V grain level (single-frame fallback)", header, kSingleFrameP10gBody,
				desc.data(), static_cast<int>(desc.size()), vars, 3, split.bw, split.bh, shmem, kGroup16, kGroup16, timer);
		}

		bool TemporalEstimator::DispatchSingleFramePixels(pl_dispatch dispatch, const Gpu::Frame& split, pl_tex curD,
			float baseScale, pl_tex dstCleanD, pl_tex dstGrainD, pl_tex dstKeff)
		{
			if (!dstCleanD || !dstGrainD || !dstKeff)
				return false;
			std::vector<pl_shader_desc> desc;
			Gpu::BindView(split, desc);
			if (curD != nullptr)
				desc.push_back(VpvGpu::Sampled("glt_cur_d", curD));
			desc.push_back(VpvGpu::Storage("glt_clean_out", dstCleanD));
			desc.push_back(VpvGpu::Storage("glt_grain_out", dstGrainD));
			desc.push_back(VpvGpu::Storage("glt_keff_out", dstKeff));
			const pl_shader_var vars[1] = { VpvGpu::Var("glt_base_scale", &baseScale) };
			const std::string header = Gpu::ViewGlsl(split.storage, split.codeUnit) +
				VpvGpu::DefineInt("GLT_W", split.w) +
				VpvGpu::DefineInt("GLT_H", split.h) +
				VpvGpu::DefineInt("GLT_HAS_D", curD != nullptr ? 1 : 0);
			return VpvGpu::Pass(dispatch, "VP-V grain level (single-frame pixel fallback)", header, kSingleFramePixelBody,
				desc.data(), static_cast<int>(desc.size()), vars, 1,
				VpvGpu::DispatchGroups(split.w, kGroup16), VpvGpu::DispatchGroups(split.h, kGroup16),
				0, kGroup16, kGroup16, nullptr);
		}

		bool TemporalEstimator::DispatchResetOrDecayAcc(pl_dispatch dispatch, int bins, double decay, bool clearFrameHist,
			int percentile, double minEvidence, pl_timer timer)
		{
			pl_buffer_var histVar = { MakeArrayVar(pl_var_uint("glt_frame_hist"), kHistTotal), {} };
			histVar.layout = pl_std430_layout(0, &histVar.var);
			pl_buffer_var accVar = { MakeArrayVar(pl_var_float("glt_acc"), kHistTotal), {} };
			accVar.layout = pl_std430_layout(0, &accVar.var);
			pl_buffer_var lvVar = { MakeArrayVar(pl_var_vec2("glt_level_t"), kMaxLevelBins), {} };
			lvVar.layout = pl_std430_layout(0, &lvVar.var);

			const pl_shader_desc desc[3] = {
				MakeSsboDesc("glt_hist_blk", m_frameHistBuf, &histVar, PL_DESC_ACCESS_READWRITE, true),
				MakeSsboDesc("glt_acc_blk", m_accBuf, &accVar, PL_DESC_ACCESS_READWRITE, true),
				MakeSsboDesc("glt_lvt_blk", m_levelTBuf, &lvVar, PL_DESC_ACCESS_WRITEONLY, true),
			};
			const float decayF = static_cast<float>(decay);
			const float minEvF = static_cast<float>(minEvidence);
			const int useHist = clearFrameHist ? 1 : 0;
			const int clrHist = clearFrameHist ? 1 : 0;
			const int pctI = percentile;
			const pl_shader_var vars[5] = {
				VpvGpu::Var("glt_decay", &decayF),
				VpvGpu::Var("glt_min_evidence", &minEvF),
				VpvGpu::VarInt("glt_use_frame_hist", &useHist),
				VpvGpu::VarInt("glt_clear_frame_hist", &clrHist),
				VpvGpu::VarInt("glt_percentile", &pctI),
			};
			const std::string header = VpvGpu::DefineInt("GLT_LEVEL_BINS", bins);
			return VpvGpu::Pass(dispatch, "VP-V grain level temporal: L1 NLF_t update", header, kAccUpdateBody,
				desc, 3, vars, 5, bins, 1, 0, 1, 1, timer);
		}

		double TemporalEstimator::PollMeasuredGpuMs(pl_gpu gpu)
		{
			if (!gpu || (m_gpu != nullptr && gpu != m_gpu))
				return m_lastMeasuredGpuMs;
			for (int s = 0; s < kTimerSets; ++s)
			{
				TimerSet& set = m_timerSets[s];
				if (!set.pending)
					continue;
				for (int t = 0; t < kTimersPerSet; ++t)
				{
					if (set.timers[t] == nullptr)
						continue;
					uint64_t ns = 0;
					while ((ns = pl_timer_query(gpu, set.timers[t])) != 0)
					{
						set.collectedNs += ns;
						++set.collectedQueries;
					}
				}
				// Commit complete-frame GPU timing only once every dispatched pass in a successful frame has reported.
				if (set.expectedQueries > 0 && set.collectedQueries >= set.expectedQueries)
				{
					if (set.validForTiming)
					{
						m_lastMeasuredGpuMs = static_cast<double>(set.collectedNs) / 1.0e6;
						m_hasMeasuredGpuMs = true;
					}
					set.pending = false;
					set.validForTiming = false;
					set.expectedQueries = 0;
					set.collectedQueries = 0;
					set.collectedNs = 0;
					set.submittedFrame = 0;
				}
				else if (m_temporalFrameSeq > set.submittedFrame &&
					(m_temporalFrameSeq - set.submittedFrame) > static_cast<uint64_t>(kTimerSets + 1))
				{
					// D3D11 disjoint/dropped query recovery: force-retire stale set without updating timing so the pool never wedges.
					for (int t = 0; t < kTimersPerSet; ++t)
					{
						if (set.timers[t] == nullptr)
							continue;
						while (pl_timer_query(gpu, set.timers[t]) != 0) {}
					}
					set.pending = false;
					set.validForTiming = false;
					set.expectedQueries = 0;
					set.collectedQueries = 0;
					set.collectedNs = 0;
					set.submittedFrame = 0;
				}
			}
			return m_lastMeasuredGpuMs;
		}

		void TemporalEstimator::DrainCompletedDiagSlots(pl_gpu gpu, bool blocking)
		{
			if (!gpu)
				return;
			for (int d = 0; d < kDiagSlots; ++d)
			{
				DiagSlot& ds = m_diagSlots[d];
				if (!ds.pending)
					continue;
				if (!blocking)
				{
					// Wait at least 2 temporal frames before reading non-blockingly so D3D11's no-op pl_buf_poll never stalls frame N+1.
					if (m_temporalFrameSeq < ds.submittedFrame + 2u)
						continue;
					if (ds.hasRepeatTest && ds.repCountsBuf && pl_buf_poll(gpu, ds.repCountsBuf, 0))
						continue;
					if (ds.hasPsd && ds.psdBuf && pl_buf_poll(gpu, ds.psdBuf, 0))
						continue;
				}
				if (ds.hasRepeatTest && ds.repCountsBuf)
				{
					uint32_t counts[kRepCountElems] = {};
					if (pl_buf_read(gpu, ds.repCountsBuf, 0, counts, sizeof(counts)))
					{
						int judgedCnt = 0;
						int droppedCnt = 0;
						for (int i = 0; i < ds.candidateCount && i < kMaxNeighbours; ++i)
						{
							const int slot = ds.candidateSlots[i];
							const uint32_t j = counts[slot * 2 + 0];
							const uint32_t q = counts[slot * 2 + 1];
							if (j > 0u)
								++judgedCnt;
							if (j > 0u && static_cast<double>(q) >= ds.repeatShare * static_cast<double>(j))
								++droppedCnt;
						}
						m_lastDiagRepeatJudged = judgedCnt;
						m_lastDiagDroppedByBlockTest = droppedCnt;
					}
				}
				if (ds.hasPsd && ds.psdBuf)
				{
					float whiteFlag = 0.0f;
					if (pl_buf_read(gpu, ds.psdBuf, 64u * sizeof(float), &whiteFlag, sizeof(whiteFlag)))
						m_lastDiagPsdWhite = (whiteFlag > 0.5f);
				}
				ds.pending = false;
			}
		}

		void TemporalEstimator::Forget()
		{
			m_accInitialized = false;
			m_hasPrev = false;
			m_prevW = 0;
			m_prevH = 0;
			m_ageFrames = 0;
		}

		void TemporalEstimator::ForgetGpuHandles()
		{
			m_curD = nullptr; m_curDShape = {};
			m_prevD = nullptr; m_prevDShape = {};
			for (int i = 0; i < kMaxNeighbours; ++i)
			{
				m_nbDCache[i] = nullptr;
				m_nbDCacheShape[i] = {};
			}
			m_regTex = nullptr; m_regShape = {};
			m_gateRegTex = nullptr; m_gateRegShape = {};
			m_nbTex = nullptr; m_nbShape = {};
			m_t1Tex = nullptr; m_t1Shape = {};
			m_workA = nullptr; m_workAShape = {};
			m_workB = nullptr; m_workBShape = {};
			m_workC = nullptr; m_workCShape = {};
			m_p10gOut = nullptr; m_p10gOutShape = {};
			m_cleanDOut = nullptr; m_cleanDOutShape = {};
			m_grainDOut = nullptr; m_grainDOutShape = {};
			m_keffOut = nullptr; m_keffOutShape = {};
			m_frameHistBuf = nullptr;
			m_accBuf = nullptr;
			m_levelTBuf = nullptr;
			m_repFlagsBuf = nullptr;
			m_psdStripBuf = nullptr;
			for (int s = 0; s < kFlowBufSlots; ++s)
			{
				m_flowBufs[s] = nullptr;
				m_flowBufElems[s] = 0;
			}
			for (int d = 0; d < kDiagSlots; ++d)
				m_diagSlots[d] = DiagSlot{};
			for (int s = 0; s < kTimerSets; ++s)
				m_timerSets[s] = TimerSet{};
			m_timerSetCursor = 0;
			m_temporalFrameSeq = 0;
			m_diagCursor = 0;
			m_lastDiagDroppedByBlockTest = 0;
			m_lastDiagRepeatJudged = 0;
			m_lastDiagPsdWhite = false;
			m_gpu = nullptr;
			m_allocatedTexBytes = 0;
			m_accInitialized = false;
			m_hasPrev = false;
			m_prevW = 0;
			m_prevH = 0;
			m_ageFrames = 0;
			m_hasMeasuredGpuMs = false;
			m_lastMeasuredGpuMs = 0.0;
			m_error.clear();
		}

		void TemporalEstimator::Release(pl_gpu gpu)
		{
			if (gpu == nullptr)
			{
				ForgetGpuHandles();
				return;
			}
			// Never destroy handles on a mismatched device.
			if (m_gpu != nullptr && gpu != m_gpu)
				return;
			const pl_gpu targetGpu = gpu;

			DestroyTex(targetGpu, m_curD, m_curDShape);
			DestroyTex(targetGpu, m_prevD, m_prevDShape);
			for (int i = 0; i < kMaxNeighbours; ++i)
				DestroyTex(targetGpu, m_nbDCache[i], m_nbDCacheShape[i]);
			DestroyTex(targetGpu, m_regTex, m_regShape);
			DestroyTex(targetGpu, m_gateRegTex, m_gateRegShape);
			DestroyTex(targetGpu, m_nbTex, m_nbShape);
			DestroyTex(targetGpu, m_t1Tex, m_t1Shape);
			DestroyTex(targetGpu, m_workA, m_workAShape);
			DestroyTex(targetGpu, m_workB, m_workBShape);
			DestroyTex(targetGpu, m_workC, m_workCShape);
			DestroyTex(targetGpu, m_p10gOut, m_p10gOutShape);
			DestroyTex(targetGpu, m_cleanDOut, m_cleanDOutShape);
			DestroyTex(targetGpu, m_grainDOut, m_grainDOutShape);
			DestroyTex(targetGpu, m_keffOut, m_keffOutShape);

			if (targetGpu != nullptr)
			{
				if (m_frameHistBuf) pl_buf_destroy(targetGpu, &m_frameHistBuf);
				if (m_accBuf) pl_buf_destroy(targetGpu, &m_accBuf);
				if (m_levelTBuf) pl_buf_destroy(targetGpu, &m_levelTBuf);
				if (m_repFlagsBuf) pl_buf_destroy(targetGpu, &m_repFlagsBuf);
				if (m_psdStripBuf) pl_buf_destroy(targetGpu, &m_psdStripBuf);
				for (int s = 0; s < kFlowBufSlots; ++s)
					if (m_flowBufs[s]) pl_buf_destroy(targetGpu, &m_flowBufs[s]);
				for (int d = 0; d < kDiagSlots; ++d)
				{
					if (m_diagSlots[d].repCountsBuf) pl_buf_destroy(targetGpu, &m_diagSlots[d].repCountsBuf);
					if (m_diagSlots[d].psdBuf) pl_buf_destroy(targetGpu, &m_diagSlots[d].psdBuf);
				}
				for (int s = 0; s < kTimerSets; ++s)
					for (int t = 0; t < kTimersPerSet; ++t)
						if (m_timerSets[s].timers[t]) pl_timer_destroy(targetGpu, &m_timerSets[s].timers[t]);
			}
			m_frameHistBuf = nullptr;
			m_accBuf = nullptr;
			m_levelTBuf = nullptr;
			m_repFlagsBuf = nullptr;
			m_psdStripBuf = nullptr;
			for (int s = 0; s < kFlowBufSlots; ++s)
			{
				m_flowBufs[s] = nullptr;
				m_flowBufElems[s] = 0;
			}
			for (int d = 0; d < kDiagSlots; ++d)
				m_diagSlots[d] = DiagSlot{};
			for (int s = 0; s < kTimerSets; ++s)
				m_timerSets[s] = TimerSet{};
			m_timerSetCursor = 0;
			m_temporalFrameSeq = 0;
			m_diagCursor = 0;
			m_lastDiagDroppedByBlockTest = 0;
			m_lastDiagRepeatJudged = 0;
			m_lastDiagPsdWhite = false;
			m_gpu = nullptr;
			m_allocatedTexBytes = 0;
			m_accInitialized = false;
			m_hasPrev = false;
			m_prevW = 0;
			m_prevH = 0;
			m_ageFrames = 0;
			m_hasMeasuredGpuMs = false;
			m_lastMeasuredGpuMs = 0.0;
			m_error.clear();
		}

		void TemporalEstimator::ReleaseWorking(pl_gpu gpu)
		{
			if (gpu == nullptr)
			{
				Forget();
				return;
			}
			if (m_gpu != nullptr && gpu != m_gpu)
				return;
			const pl_gpu targetGpu = gpu;
			if (targetGpu != nullptr)
			{
				DestroyTex(targetGpu, m_curD, m_curDShape);
				DestroyTex(targetGpu, m_prevD, m_prevDShape);
				DestroyTex(targetGpu, m_regTex, m_regShape);
				DestroyTex(targetGpu, m_gateRegTex, m_gateRegShape);
				DestroyTex(targetGpu, m_nbTex, m_nbShape);
				DestroyTex(targetGpu, m_t1Tex, m_t1Shape);
				DestroyTex(targetGpu, m_p10gOut, m_p10gOutShape);
				DestroyTex(targetGpu, m_cleanDOut, m_cleanDOutShape);
				DestroyTex(targetGpu, m_grainDOut, m_grainDOutShape);
				DestroyTex(targetGpu, m_keffOut, m_keffOutShape);
				DestroyOptionBResources(targetGpu);
				if (m_flowBufs[0])
				{
					pl_buf_destroy(targetGpu, &m_flowBufs[0]);
					m_flowBufElems[0] = 0;
				}
				DrainAndResetPendingState(targetGpu);
			}
			Forget();
		}

		void TemporalEstimator::ReleaseWorkingOpaque(void* opaqueGpu)
		{
			ReleaseWorking(static_cast<pl_gpu>(opaqueGpu));
		}

		void TemporalEstimator::ReleaseOpaque(void* opaqueGpu)
		{
			Release(static_cast<pl_gpu>(opaqueGpu));
		}

		bool TemporalEstimator::Compute(VpSkeleton::OwnerGpuContext& ctx, const TemporalInput& in, TemporalResult& out)
		{
			return Compute(static_cast<pl_gpu>(ctx.Gpu()), static_cast<pl_dispatch>(ctx.Dispatch()), in, out);
		}

		bool TemporalEstimator::Compute(pl_gpu gpu, pl_dispatch dispatch, const TemporalInput& in, TemporalResult& out)
		{
			out = TemporalResult();
			m_error.clear();
			if (gpu == nullptr || dispatch == nullptr)
			{
				m_error = "grain level temporal: no GPU device or dispatch";
				out.error = m_error;
				return false;
			}
			if (m_gpu != nullptr && m_gpu != gpu)
			{
				m_error = "grain level temporal: GPU device changed before Release() was called on the previous device";
				out.error = m_error;
				return false;
			}
			m_gpu = gpu;

			if (in.curSplit == nullptr || in.curSplit->split == nullptr || in.curSplit->blocks == nullptr ||
				(in.curSplit->storage == GrainSplit::Storage::Compact && in.curSplit->splitB == nullptr) ||
				in.curSplit->w <= 0 || in.curSplit->h <= 0 || in.curSplit->B <= 0 ||
				in.curSplit->bw <= 0 || in.curSplit->bh <= 0)
			{
				m_error = "grain level temporal: invalid current Unit-4 grain split (missing texture or Compact splitB)";
				out.error = m_error;
				return false;
			}

			const Gpu::Frame& split = *in.curSplit;
			const int w = split.w;
			const int h = split.h;
			const int B = split.B;
			const int bw = split.bw;
			const int bh = split.bh;
			const int R = in.params.regionPx(B);
			const int rw = (w + R - 1) / R;
			const int rh = (h + R - 1) / R;
			if (in.params.split.levelBins < 1 || in.params.split.levelBins > kMaxLevelBins)
			{
				m_error = "grain level temporal: levelBins out of supported range [1, " + std::to_string(kMaxLevelBins) + "]";
				out.error = m_error;
				return false;
			}
			const int bins = in.params.split.levelBins;

			// Validate caller-supplied optional textures and target dimensions before any GPU work.
			if (in.curD != nullptr && (in.curD->params.w != w || in.curD->params.h != h))
			{
				m_error = "grain level temporal: curD dimensions do not match current grain split";
				out.error = m_error;
				return false;
			}
			if (in.prevD != nullptr && (in.prevD->params.w != w || in.prevD->params.h != h))
			{
				m_error = "grain level temporal: prevD dimensions do not match current grain split";
				out.error = m_error;
				return false;
			}
			if (in.curLuma != nullptr && (in.curLuma->params.w != w || in.curLuma->params.h != h))
			{
				m_error = "grain level temporal: curLuma dimensions do not match current grain split";
				out.error = m_error;
				return false;
			}
			if (in.targets.p10g != nullptr && (in.targets.p10g->params.w != bw || in.targets.p10g->params.h != bh))
			{
				m_error = "grain level temporal: targets.p10g dimensions do not match block grid";
				out.error = m_error;
				return false;
			}
			if (in.targets.cleanD != nullptr && (in.targets.cleanD->params.w != w || in.targets.cleanD->params.h != h))
			{
				m_error = "grain level temporal: targets.cleanD dimensions do not match plane size";
				out.error = m_error;
				return false;
			}
			if (in.targets.grainD != nullptr && (in.targets.grainD->params.w != w || in.targets.grainD->params.h != h))
			{
				m_error = "grain level temporal: targets.grainD dimensions do not match plane size";
				out.error = m_error;
				return false;
			}
			if (in.targets.keff != nullptr && (in.targets.keff->params.w != w || in.targets.keff->params.h != h))
			{
				m_error = "grain level temporal: targets.keff dimensions do not match plane size";
				out.error = m_error;
				return false;
			}

			int ax0 = in.activeX0, ay0 = in.activeY0, ax1 = in.activeX1, ay1 = in.activeY1;
			if (ax1 <= ax0 || ay1 <= ay0)
			{
				ax0 = 0; ay0 = 0; ax1 = w; ay1 = h;
			}
			else
			{
				ax0 = (std::max)(0, (std::min)(w - 1, ax0));
				ay0 = (std::max)(0, (std::min)(h - 1, ay0));
				ax1 = (std::max)(ax0 + 1, (std::min)(w, ax1));
				ay1 = (std::max)(ay0 + 1, (std::min)(h, ay1));
			}

			const float baseScale = BaseScaleFromNScale(in.nScale);
			const int effectiveBits = (in.sourceBits > 0) ? in.sourceBits
				: (in.params.split.sourceBits > 0 ? in.params.split.sourceBits : 10);
			const int minNb = (std::max)(1, in.params.minNeighbours);
			const bool needPixelOutputs = in.wantPixelOutputs ||
				in.targets.cleanD != nullptr || in.targets.grainD != nullptr || in.targets.keff != nullptr;
			const bool needOwnP10g = (in.targets.p10g == nullptr);
			const bool needOwnCleanD = needPixelOutputs && (in.targets.cleanD == nullptr);
			const bool needOwnGrainD = needPixelOutputs && (in.targets.grainD == nullptr);
			const bool needOwnKeff = needPixelOutputs && (in.targets.keff == nullptr);

			out.activeTier = in.activeTier;
			out.window = GrainLevel::ResolveWindow(in.activeTier, in.queueAhead, in.lowLatency);

			// Fast path: ActiveGrainTier::Off runs exact bit-identical Unit-4 single-frame pass with 0 temporal dispatches.
			// Clears previous-frame history, resets or decays L1 accumulator cleanly, drains pending timer/diag state,
			// and releases temporal working textures immediately so Off / FillOff step-down frees VRAM right away.
			if (in.activeTier == GrainLevel::ActiveGrainTier::Off)
			{
				m_hasPrev = false;
				m_prevW = 0;
				m_prevH = 0;
				if (in.reset != GrainLevel::Reset::None)
				{
					if (m_frameHistBuf && m_accBuf && m_levelTBuf)
					{
						const std::vector<uint32_t> zeroU(static_cast<size_t>(kHistTotal), 0u);
						const std::vector<float> zeroF(static_cast<size_t>(kHistTotal), 0.0f);
						const std::vector<float> zeroLv(static_cast<size_t>(kMaxLevelBins) * 2u, 0.0f);
						pl_buf_write(gpu, m_frameHistBuf, 0, zeroU.data(), zeroU.size() * sizeof(uint32_t));
						pl_buf_write(gpu, m_accBuf, 0, zeroF.data(), zeroF.size() * sizeof(float));
						pl_buf_write(gpu, m_levelTBuf, 0, zeroLv.data(), zeroLv.size() * sizeof(float));
					}
					m_accInitialized = false;
					m_ageFrames = 0;
				}
				else if (m_accInitialized && m_frameHistBuf && m_accBuf && m_levelTBuf && in.sourceHz > 0.0)
				{
					++m_ageFrames;
					const double decay = GrainLevel::DecayPerFrame(in.params.halfLifeSeconds, in.sourceHz);
					if (!DispatchResetOrDecayAcc(dispatch, bins, decay, false, in.params.percentile,
							static_cast<double>(in.params.split.levelMinBlocks), nullptr))
					{
						m_error = "grain level temporal: L1 bin-accumulator decay pass failed during Off transition";
						out.error = m_error;
						return false;
					}
				}

				// Release temporal working textures & Option B resources immediately on Off / FillOff.
				const bool needCurDForOffPixels = needPixelOutputs && (in.curD == nullptr) && (in.curLuma != nullptr);
				if (!needCurDForOffPixels)
					DestroyTex(gpu, m_curD, m_curDShape);
				DestroyTex(gpu, m_prevD, m_prevDShape);
				DestroyTex(gpu, m_regTex, m_regShape);
				DestroyTex(gpu, m_gateRegTex, m_gateRegShape);
				DestroyTex(gpu, m_nbTex, m_nbShape);
				DestroyTex(gpu, m_t1Tex, m_t1Shape);
				if (!needOwnCleanD) DestroyTex(gpu, m_cleanDOut, m_cleanDOutShape);
				if (!needOwnGrainD) DestroyTex(gpu, m_grainDOut, m_grainDOutShape);
				if (!needOwnKeff) DestroyTex(gpu, m_keffOut, m_keffOutShape);
				DestroyOptionBResources(gpu);
				if (m_flowBufs[0])
				{
					pl_buf_destroy(gpu, &m_flowBufs[0]);
					m_flowBufElems[0] = 0;
				}
				DrainAndResetPendingState(gpu);

				if (!EnsureWorkTextures(gpu, w, h, bw, bh, rw, rh, false, false, needOwnP10g, needOwnCleanD, needOwnGrainD, needOwnKeff))
				{
					out.error = m_error;
					return false;
				}
				const pl_tex dstP10g = in.targets.p10g ? in.targets.p10g : m_p10gOut;
				if (!DispatchSingleFrameP10g(dispatch, split, ax0, ay0, ax1, ay1, in.nScale, dstP10g, in.timer))
				{
					m_error = "grain level temporal: single-frame P10g dispatch failed";
					out.error = m_error;
					return false;
				}
				if (needPixelOutputs)
				{
					pl_tex curDTex = in.curD;
					if (curDTex == nullptr && in.curLuma != nullptr)
					{
						if (!EnsureTex(gpu, m_curD, m_curDShape, static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::R32F))
						{
							m_error = "grain level temporal: failed to allocate D_t texture for single-frame pixel fallback";
							out.error = m_error;
							return false;
						}
						const double cu = in.curLumaCodeUnit > 0.0 ? in.curLumaCodeUnit : split.codeUnit;
						if (!DispatchExtractD(dispatch, split, in.curLuma, in.curLumaComponent, cu, baseScale, m_curD, nullptr))
						{
							m_error = "grain level temporal: failed to extract D_t for single-frame pixel fallback";
							out.error = m_error;
							return false;
						}
						curDTex = m_curD;
					}
					const pl_tex dstCleanD = in.targets.cleanD ? in.targets.cleanD : m_cleanDOut;
					const pl_tex dstGrainD = in.targets.grainD ? in.targets.grainD : m_grainDOut;
					const pl_tex dstKeff = in.targets.keff ? in.targets.keff : m_keffOut;
					if (!DispatchSingleFramePixels(dispatch, split, curDTex, baseScale, dstCleanD, dstGrainD, dstKeff))
					{
						m_error = "grain level temporal: single-frame pixel fallback dispatch failed";
						out.error = m_error;
						return false;
					}
					out.cleanD = dstCleanD;
					out.grainD = dstGrainD;
					out.keff = dstKeff;
				}
				out.ok = true;
				out.usedTemporal = false;
				out.usedOptionB = false;
				out.mode = GrainLevel::Mode::SingleFrame;
				out.reason = GrainLevel::Reason::None;
				out.ageFrames = m_ageFrames;
				out.temporalDispatches = 0;
				out.p10g = dstP10g;
				return true;
			}

			// Decide whether temporal L1/L2 runs BEFORE extracting D_t so reset/cut/gap frames without curLuma/curD succeed cleanly.
			const pl_tex prevDTex = (in.prevD != nullptr) ? in.prevD
				: ((m_hasPrev && m_prevW == w && m_prevH == h) ? m_prevD : nullptr);

			GrainLevel::Reason why = GrainLevel::Reason::None;
			bool runTemporal = false;
			if (in.reset != GrainLevel::Reset::None)
			{
				why = in.reset == GrainLevel::Reset::Cut ? GrainLevel::Reason::Cut
					: (in.reset == GrainLevel::Reset::FadeStart ? GrainLevel::Reason::FadeStart
						: (in.reset == GrainLevel::Reset::MotionEpoch ? GrainLevel::Reason::MotionEpoch
							: GrainLevel::Reason::SettingsChange));
				out.epochCause = in.epochCause;
			}
			else
			{
				if (in.fading) why = GrainLevel::Reason::Fading;
				else if (!in.engineOn) why = GrainLevel::Reason::EngineOff;
				else if (prevDTex == nullptr) why = GrainLevel::Reason::NoPrevious;
				else if (!in.pairTrusted || !(in.sourceHz > 0.0) || !in.prevFlow.Has()) why = GrainLevel::Reason::UntrustedPair;
				else runTemporal = true;
			}

			// Ensure only the GPU resources actually required by this path (zero Option B / L1-working allocations on Cut/Fade fallback).
			const bool hasCurDSrc = (in.curD != nullptr) || (in.curLuma != nullptr);
			if (runTemporal && !hasCurDSrc)
			{
				m_error = "grain level temporal: neither curD nor curLuma was supplied for temporal frame";
				out.error = m_error;
				return false;
			}
			if (!EnsureWorkTextures(gpu, w, h, bw, bh, rw, rh, runTemporal, false,
					needOwnP10g, needOwnCleanD, needOwnGrainD, needOwnKeff))
			{
				out.error = m_error;
				return false;
			}
			if (runTemporal)
			{
				if (!EnsureL1Buffers(gpu))
				{
					out.error = m_error;
					return false;
				}
			}
			else if (hasCurDSrc)
			{
				// On single-frame Cut/NoPrevious fallback with source luma/D available, allocate ONLY m_prevD (and m_curD if extracting)
				// so the next frame has D_{t-1} without allocating heavy L1/L2 or Option B working textures.
				if (in.curD == nullptr && in.curLuma != nullptr)
				{
					if (!EnsureTex(gpu, m_curD, m_curDShape, static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::R32F))
					{
						m_error = "grain level temporal: failed to allocate D_t texture";
						out.error = m_error;
						return false;
					}
				}
				if (!EnsureTex(gpu, m_prevD, m_prevDShape, static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::R32F))
				{
					m_error = "grain level temporal: failed to allocate previous D_t texture";
					out.error = m_error;
					return false;
				}
			}

			const pl_tex dstP10g = in.targets.p10g ? in.targets.p10g : m_p10gOut;
			const pl_tex dstCleanD = needPixelOutputs ? (in.targets.cleanD ? in.targets.cleanD : m_cleanDOut) : nullptr;
			const pl_tex dstGrainD = needPixelOutputs ? (in.targets.grainD ? in.targets.grainD : m_grainDOut) : nullptr;
			const pl_tex dstKeff = needPixelOutputs ? (in.targets.keff ? in.targets.keff : m_keffOut) : nullptr;

			// Helper to save current D_t into m_prevD for the next frame (never timed by internal temporal timer set).
			auto savePrevD = [&](pl_tex curDTex) -> bool {
				if (curDTex == m_curD && m_curD != nullptr && m_prevD != nullptr)
				{
					std::swap(m_curD, m_prevD);
					std::swap(m_curDShape, m_prevDShape);
					m_hasPrev = true;
					m_prevW = w;
					m_prevH = h;
					return true;
				}
				if (curDTex != nullptr && m_prevD != nullptr)
				{
					if (!DispatchCopyTexR32F(dispatch, curDTex, m_prevD, w, h, nullptr))
						return false;
					m_hasPrev = true;
					m_prevW = w;
					m_prevH = h;
					return true;
				}
				m_hasPrev = false;
				return true;
			};

			// ---- Single-frame fallback (Cut / Fade / Epoch reset / NoPrevious / EngineOff / UntrustedPair) ----
			// Never overwrites m_lastMeasuredGpuMs with single-frame fallback cost; preserves exact Unit-4 output.
			if (!runTemporal)
			{
				if (in.reset != GrainLevel::Reset::None)
				{
					if (m_frameHistBuf && m_accBuf && m_levelTBuf)
					{
						const std::vector<uint32_t> zeroU(static_cast<size_t>(kHistTotal), 0u);
						const std::vector<float> zeroF(static_cast<size_t>(kHistTotal), 0.0f);
						const std::vector<float> zeroLv(static_cast<size_t>(kMaxLevelBins) * 2u, 0.0f);
						pl_buf_write(gpu, m_frameHistBuf, 0, zeroU.data(), zeroU.size() * sizeof(uint32_t));
						pl_buf_write(gpu, m_accBuf, 0, zeroF.data(), zeroF.size() * sizeof(float));
						pl_buf_write(gpu, m_levelTBuf, 0, zeroLv.data(), zeroLv.size() * sizeof(float));
					}
					else
					{
						m_accInitialized = false;
					}
					m_ageFrames = 0;
				}
				else
				{
					++m_ageFrames;
					if (m_accInitialized && m_frameHistBuf && m_accBuf && m_levelTBuf && in.sourceHz > 0.0)
					{
						const double decay = GrainLevel::DecayPerFrame(in.params.halfLifeSeconds, in.sourceHz);
						if (!DispatchResetOrDecayAcc(dispatch, bins, decay, false, in.params.percentile,
								static_cast<double>(in.params.split.levelMinBlocks), nullptr))
						{
							m_error = "grain level temporal: L1 bin-accumulator decay pass failed during single-frame fallback";
							out.error = m_error;
							return false;
						}
					}
				}
				out.ageFrames = m_ageFrames;

				// Only attach caller's external timer (never internal m_timerSets) to single-frame fallback.
				if (!DispatchSingleFrameP10g(dispatch, split, ax0, ay0, ax1, ay1, in.nScale, dstP10g, in.timer))
				{
					m_error = "grain level temporal: single-frame reset P10g dispatch failed";
					out.error = m_error;
					return false;
				}

				pl_tex curDTex = in.curD;
				if (curDTex == nullptr && in.curLuma != nullptr)
				{
					const double cu = in.curLumaCodeUnit > 0.0 ? in.curLumaCodeUnit : split.codeUnit;
					if (DispatchExtractD(dispatch, split, in.curLuma, in.curLumaComponent, cu, baseScale, m_curD, nullptr))
						curDTex = m_curD;
				}
				if (needPixelOutputs)
				{
					if (!DispatchSingleFramePixels(dispatch, split, curDTex, baseScale, dstCleanD, dstGrainD, dstKeff))
					{
						m_error = "grain level temporal: single-frame pixel fallback dispatch failed";
						out.error = m_error;
						return false;
					}
					out.cleanD = dstCleanD;
					out.grainD = dstGrainD;
					out.keff = dstKeff;
				}
				savePrevD(curDTex);

				out.ok = true;
				out.usedTemporal = false;
				out.usedOptionB = false;
				out.mode = GrainLevel::Mode::SingleFrame;
				out.reason = why;
				out.temporalDispatches = 0;
				out.p10g = dstP10g;
				out.hasMeasuredGpuMs = m_hasMeasuredGpuMs;
				out.lastMeasuredGpuMs = m_lastMeasuredGpuMs;
				return true;
			}

			// ---- Temporal L1 + L2 + Option B ----
			++m_ageFrames;
			++m_temporalFrameSeq;
			out.ageFrames = m_ageFrames;

			// Single poll point per temporal frame: drain completed prior-frame timer sets and async diag buffers.
			PollMeasuredGpuMs(gpu);
			if (!in.readbackDiagnostics)
				DrainCompletedDiagSlots(gpu, false);

			// Scan all kTimerSets for any free (!pending) rotating timer set (<= 12 queries/timer -> 0 risk of 16-query ring overflow).
			TimerSet* activeSet = nullptr;
			int activeSetIdx = -1;
			int timerPassCursor = 0;
			if (in.timer == nullptr)
			{
				for (int step = 0; step < kTimerSets; ++step)
				{
					const int idx = (m_timerSetCursor + step) % kTimerSets;
					TimerSet& candSet = m_timerSets[idx];
					if (!candSet.pending)
					{
						candSet.expectedQueries = 0;
						candSet.collectedQueries = 0;
						candSet.collectedNs = 0;
						candSet.submittedFrame = m_temporalFrameSeq;
						activeSet = &candSet;
						activeSetIdx = idx;
						break;
					}
				}
			}
			// Pick a timer without bumping expectedQueries; recordPassTimed() increments strictly AFTER dispatch succeeds.
			auto pickPassTimer = [&]() -> pl_timer {
				if (in.timer != nullptr)
					return in.timer;
				if (activeSet == nullptr)
					return nullptr;
				const int idx = timerPassCursor / kMaxDispatchesPerTimer;
				if (idx >= kTimersPerSet)
					return nullptr;
				return activeSet->timers[idx];
			};
			auto recordPassTimed = [&](pl_timer usedTimer) {
				if (in.timer != nullptr || activeSet == nullptr || usedTimer == nullptr)
					return;
				++timerPassCursor;
				++activeSet->expectedQueries;
			};

			// Seal active rotating timer set for this completed temporal frame (RAII guard ensures partial failed frames still drain without updating timing).
			struct TimerSetScope
			{
				TimerSet* set;
				int* cursor;
				int setIdx;
				uint64_t frameSeq;
				bool committed;
				TimerSetScope(TimerSet* s, int* c, int idx, uint64_t seq) : set(s), cursor(c), setIdx(idx), frameSeq(seq), committed(false) {}
				~TimerSetScope()
				{
					if (set != nullptr && set->expectedQueries > 0 && !committed)
					{
						set->validForTiming = false;
						set->submittedFrame = frameSeq;
						set->pending = true;
						if (setIdx >= 0)
							*cursor = (setIdx + 1) % kTimerSets;
					}
				}
			} timerScope(activeSet, &m_timerSetCursor, activeSetIdx, m_temporalFrameSeq);
			if (activeSet != nullptr)
				activeSet->validForTiming = false;
			// Extract current D_t if caller did not supply curD directly.
			pl_tex curDTex = in.curD;
			if (curDTex == nullptr)
			{
				const double cu = in.curLumaCodeUnit > 0.0 ? in.curLumaCodeUnit : split.codeUnit;
				const pl_timer pt = pickPassTimer();
				if (!DispatchExtractD(dispatch, split, in.curLuma, in.curLumaComponent, cu, baseScale, m_curD, pt))
				{
					m_error = "grain level temporal: failed to extract current detail band D_t";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				curDTex = m_curD;
				++out.temporalDispatches;
			}

			const double cs = GrainSplit::DepthScale(effectiveBits);
			const double es = cs * cs;
			const Gpu::ActiveRect originRect = Gpu::BlockOrigin(split);
			const int originPx[2] = { originRect.x0, originRect.y0 };
			const int activeRect[4] = { ax0, ay0, ax1, ay1 };
			const int mirrorActive = (in.params.mirrorGate && !in.dynamicTexture) ? 1 : 0;

			// Pass 2: L1/L2 CrossRegions (active-rect masked so letterbox bars never pollute bin 0).
			{
				int fW = 0, fH = 0, fStep = 16, ssboElems = 0;
				bool fBilin = false, fSsbo = false;
				if (!UploadFlow(gpu, 0, in.prevFlow, fW, fH, fStep, fBilin, fSsbo, ssboElems))
				{
					m_error = "grain level temporal: failed to prepare lag-1 flow field";
					out.error = m_error;
					return false;
				}
				pl_buffer_var histVar = { MakeArrayVar(pl_var_uint("glt_frame_hist"), kHistTotal), {} };
				histVar.layout = pl_std430_layout(0, &histVar.var);
				pl_buffer_var flowVar = { MakeArrayVar(pl_var_vec4("glt_flow_data"), ssboElems), {} };
				flowVar.layout = pl_std430_layout(0, &flowVar.var);

				std::vector<pl_shader_desc> desc;
				Gpu::BindView(split, desc);
				desc.push_back(VpvGpu::Sampled("glt_cur_d", curDTex));
				desc.push_back(VpvGpu::Sampled("glt_ref", prevDTex));
				if (fSsbo)
					desc.push_back(MakeSsboDesc("glt_flow_blk", m_flowBufs[0], &flowVar, PL_DESC_ACCESS_READONLY));
				else
					desc.push_back(VpvGpu::Sampled("glt_flow_tex", in.prevFlow.flowTex));
				desc.push_back(VpvGpu::Storage("glt_reg_out", m_regTex));
				desc.push_back(MakeSsboDesc("glt_hist_blk", m_frameHistBuf, &histVar, PL_DESC_ACCESS_READWRITE, true));

				const float nScaleF = in.nScale;
				const float rhoFloorF = static_cast<float>(in.params.rhoFloorFrac);
				const int skipGuardI = in.params.skipGuard ? 1 : 0;
				const float skipSpeedF = static_cast<float>(in.params.skipSpeedPx);
				const float skipEfracF = static_cast<float>(in.params.skipEnergyFrac);
				const float csF = static_cast<float>(cs);
				const float esF = static_cast<float>(es);
				const pl_shader_var vars[10] = {
					{ pl_var_ivec2("glt_origin"), originPx, true },
					{ pl_var_ivec4("glt_active_rect"), activeRect, true },
					VpvGpu::Var("glt_n_scale", &nScaleF),
					VpvGpu::Var("glt_base_scale", &baseScale),
					VpvGpu::Var("glt_rho_floor", &rhoFloorF),
					VpvGpu::VarInt("glt_skip_guard", &skipGuardI),
					VpvGpu::Var("glt_skip_speed", &skipSpeedF),
					VpvGpu::Var("glt_skip_efrac", &skipEfracF),
					VpvGpu::Var("glt_cs", &csF),
					VpvGpu::Var("glt_es", &esF),
				};
				const std::string header = Gpu::ViewGlsl(split.storage, split.codeUnit) +
					VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
					VpvGpu::DefineInt("GLT_R", R) + VpvGpu::DefineInt("GLT_RW", rw) + VpvGpu::DefineInt("GLT_RH", rh) +
					VpvGpu::DefineInt("GLT_LEVEL_BINS", bins) +
					FlowSamplerGlsl(fW, fH, fStep, fBilin, fSsbo) +
					BicubicRefGlsl() +
					"shared float sh_e[64];\nshared float sh_c[64];\nshared float sh_ok[64];\n";
				const size_t shmem = 64u * 3u * sizeof(float);
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: L1/L2 cross regions", header, kCrossRegionsBody,
					desc.data(), static_cast<int>(desc.size()), vars, 10, rw, rh, shmem, kGroup8, kGroup8, pt))
				{
					m_error = "grain level temporal: cross-region pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Pass 3: L1 NLF_t accumulator decay + merge + percentile.
			{
				const double decay = GrainLevel::DecayPerFrame(in.params.halfLifeSeconds, in.sourceHz);
				const pl_timer pt = pickPassTimer();
				if (!DispatchResetOrDecayAcc(dispatch, bins, decay, true, in.params.percentile,
					static_cast<double>(in.params.split.levelMinBlocks), pt))
				{
					m_error = "grain level temporal: L1 NLF_t update pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Pass 4a: Per-block N_b cap.
			{
				pl_buffer_var lvVar = { MakeArrayVar(pl_var_vec2("glt_level_t"), kMaxLevelBins), {} };
				lvVar.layout = pl_std430_layout(0, &lvVar.var);
				std::vector<pl_shader_desc> desc;
				Gpu::BindView(split, desc);
				desc.push_back(MakeSsboDesc("glt_lvt_blk", m_levelTBuf, &lvVar, PL_DESC_ACCESS_READONLY));
				desc.push_back(VpvGpu::Storage("glt_nb_out", m_nbTex));
				const float nScaleF = in.nScale;
				const float csF = static_cast<float>(cs);
				const float esF = static_cast<float>(es);
				const float ctF = static_cast<float>(in.params.ct);
				const pl_shader_var vars[6] = {
					{ pl_var_ivec2("glt_origin"), originPx, true },
					VpvGpu::Var("glt_n_scale", &nScaleF),
					VpvGpu::Var("glt_base_scale", &baseScale),
					VpvGpu::Var("glt_cs", &csF),
					VpvGpu::Var("glt_es", &esF),
					VpvGpu::Var("glt_ct", &ctF),
				};
				const std::string header = Gpu::ViewGlsl(split.storage, split.codeUnit) +
					VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
					VpvGpu::DefineInt("GLT_LEVEL_BINS", bins);
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: block N_b cap", header, kBlockNbBody,
					desc.data(), static_cast<int>(desc.size()), vars, 6,
					VpvGpu::DispatchGroups(bw, kGroup16), VpvGpu::DispatchGroups(bh, kGroup16),
					0, kGroup16, kGroup16, pt))
				{
					m_error = "grain level temporal: block N_b cap pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Pass 4b: L2 gate per region.
			{
				const pl_shader_desc desc[3] = {
					VpvGpu::Sampled("glt_reg_in", m_regTex),
					VpvGpu::Sampled("glt_nb_in", m_nbTex),
					VpvGpu::Storage("glt_gate_out", m_gateRegTex),
				};
				const float gateA = static_cast<float>(in.params.gateA);
				const float gateB = static_cast<float>(in.params.gateB);
				const float mirrorRho = static_cast<float>(in.params.mirrorRho);
				const float mirrorMinE = static_cast<float>(in.params.mirrorMinEnergy);
				const pl_shader_var vars[6] = {
					{ pl_var_ivec2("glt_origin"), originPx, true },
					VpvGpu::Var("glt_gate_a", &gateA),
					VpvGpu::Var("glt_gate_b", &gateB),
					VpvGpu::VarInt("glt_mirror_active", &mirrorActive),
					VpvGpu::Var("glt_mirror_rho", &mirrorRho),
					VpvGpu::Var("glt_mirror_min_e", &mirrorMinE),
				};
				const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
					VpvGpu::DefineInt("GLT_R", R) + VpvGpu::DefineInt("GLT_RW", rw) + VpvGpu::DefineInt("GLT_RH", rh);
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: L2 region gate", header, kGateRegBody,
					desc, 3, vars, 6,
					VpvGpu::DispatchGroups(rw, kGroup16), VpvGpu::DispatchGroups(rh, kGroup16),
					0, kGroup16, kGroup16, pt))
				{
					m_error = "grain level temporal: L2 region gate pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Pass 4c: Per-pixel L1+L2 f' and t1D = f' * D_t.
			{
				const pl_shader_desc desc[5] = {
					VpvGpu::Sampled("glt_cur_d", curDTex),
					VpvGpu::Sampled("glt_nb_in", m_nbTex),
					VpvGpu::Sampled("glt_reg_in", m_regTex),
					VpvGpu::Sampled("glt_gate_in", m_gateRegTex),
					VpvGpu::Storage("glt_t1_out", m_t1Tex),
				};
				const float splitKappa = static_cast<float>(in.params.split.kappa);
				const float floorE = static_cast<float>((std::max)(1e-12, in.params.split.energyFloor * es));
				const pl_shader_var vars[4] = {
					{ pl_var_ivec2("glt_origin"), originPx, true },
					VpvGpu::Var("glt_split_kappa", &splitKappa),
					VpvGpu::Var("glt_floor_e", &floorE),
					VpvGpu::VarInt("glt_mirror_active", &mirrorActive),
				};
				const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
					VpvGpu::DefineInt("GLT_R", R) + VpvGpu::DefineInt("GLT_RW", rw) + VpvGpu::DefineInt("GLT_RH", rh);
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: L1+L2 pixel gains", header, kT1PixelBody,
					desc, 5, vars, 4,
					VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
					0, kGroup16, kGroup16, pt))
				{
					m_error = "grain level temporal: L1+L2 pixel pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// ---- Option B: Neighbour-window Wiener (Full 8+4 / Lean 8 / Minimal 6) + GPU-resident C8 repeat gate ----
			// Pass 8b (P10g) reads ONLY L1/L2 (m_t1Tex/m_nbTex/m_regTex); Option B outputs are consumed ONLY by Pass 8a
			// when pixel outputs (cleanD/grainD/keff) are requested. Skip Option B passes and VRAM completely on P10g-only fills.
			struct ActiveNeighbour
			{
				const TemporalNeighbourInput* src = nullptr;
				pl_tex dTex = nullptr;
				int slot = 0;
				int flowSlot = 0;
				int fW = 0, fH = 0, fStep = 16, ssboElems = 0;
				bool fBilin = false, fSsbo = false;
			};
			std::vector<ActiveNeighbour> candidates;
			if (needPixelOutputs && in.neighbours != nullptr && in.neighbourCount > 0)
			{
				candidates.reserve(static_cast<size_t>(kMaxNeighbours));
				for (size_t i = 0; i < in.neighbourCount; ++i)
				{
					const TemporalNeighbourInput& nb = in.neighbours[i];
					const bool hasDTex = (nb.dTex != nullptr && nb.dTex->params.w == w && nb.dTex->params.h == h);
					const bool hasLumaSplit = (nb.lumaTex != nullptr && nb.split != nullptr &&
						nb.lumaTex->params.w == w && nb.lumaTex->params.h == h &&
						nb.split->w == w && nb.split->h == h &&
						nb.split->split != nullptr && nb.split->blocks != nullptr &&
						(nb.split->storage != GrainSplit::Storage::Compact || nb.split->splitB != nullptr));
					if ((!hasDTex && !hasLumaSplit) || !nb.flow.Has())
						continue;
					if (nb.epoch != in.curEpoch)
					{
						++out.droppedCrossEpoch;
						continue;
					}
					const bool behind = nb.offset < 0;
					if (nb.offset == 0 || (behind ? -nb.offset > out.window.back : nb.offset > out.window.ahead))
						continue;
					++out.offered;
					if (in.params.repeatGate && nb.repeatFact == GrainLevel::RepeatFact::Repeat)
					{
						++out.droppedRepeat;
						++out.droppedByFacts;
						continue;
					}
					if (static_cast<int>(candidates.size()) >= kMaxNeighbours)
						continue;
					ActiveNeighbour an;
					an.src = &nb;
					an.slot = static_cast<int>(candidates.size());
					an.flowSlot = 1 + an.slot;
					// Pre-extract neighbour D ONCE per frame into per-slot cache (eliminates 3x redundant extraction).
					if (hasDTex)
					{
						an.dTex = nb.dTex;
					}
					else
					{
						if (!EnsureTex(gpu, m_nbDCache[an.slot], m_nbDCacheShape[an.slot],
								static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::R32F))
							continue;
						const double cu = nb.lumaCodeUnit > 0.0 ? nb.lumaCodeUnit : nb.split->codeUnit;
						const float nbBaseScale = BaseScaleFromNScale(nb.nScale);
						const pl_timer pt = pickPassTimer();
						if (!DispatchExtractD(dispatch, *nb.split, nb.lumaTex, nb.lumaComponent, cu, nbBaseScale,
								m_nbDCache[an.slot], pt))
							continue;
						recordPassTimed(pt);
						++out.temporalDispatches;
						an.dTex = m_nbDCache[an.slot];
					}
					if (!UploadFlow(gpu, an.flowSlot, nb.flow, an.fW, an.fH, an.fStep, an.fBilin, an.fSsbo, an.ssboElems))
						continue;
					candidates.push_back(an);
				}
			}

			const bool runOptionB = needPixelOutputs && !candidates.empty();
			DiagSlot* curDiag = nullptr;
			pl_tex meanTex = nullptr;
			pl_tex dctAccTex = nullptr;

			if (!runOptionB)
			{
				DestroyOptionBResources(gpu);
			}
			else
			{
				if (!EnsureWorkTextures(gpu, w, h, bw, bh, rw, rh, false, true, false, false, false, false) ||
					!EnsureOptionBBuffers(gpu))
				{
					out.error = m_error;
					return false;
				}
				curDiag = &m_diagSlots[m_diagCursor];
				if (curDiag->pending)
					DrainCompletedDiagSlots(gpu, true);
				curDiag->pending = false;
				curDiag->hasRepeatTest = false;
				curDiag->hasPsd = false;
				curDiag->candidateCount = 0;
				meanTex = m_workA;
				dctAccTex = m_workB;

				// Pass 5a: C8 repeat gate block test + GPU-resident repeat decision (clear repCountsBuf on GPU timeline).
				{
					pl_buffer_var repClearVar = { MakeArrayVar(pl_var_uint("glt_rep_counts"), kRepCountElems), {} };
					repClearVar.layout = pl_std430_layout(0, &repClearVar.var);
					const pl_shader_desc clearDesc[1] = {
						MakeSsboDesc("glt_rep_clear_blk", curDiag->repCountsBuf, &repClearVar, PL_DESC_ACCESS_WRITEONLY)
					};
					constexpr const char* kClearRepCountsBody = R"GLSL(
uint idx = gl_LocalInvocationID.x;
if (idx < uint(GLT_REP_ELEMS))
    glt_rep_counts[idx] = 0u;
)GLSL";
					const std::string clearHdr = VpvGpu::DefineInt("GLT_REP_ELEMS", kRepCountElems);
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: clear repeat counts", clearHdr, kClearRepCountsBody,
							clearDesc, 1, nullptr, 0, 1, 1, 0, 32, 1))
					{
						m_error = "grain level temporal: repeat count clear pass failed";
						out.error = m_error;
						return false;
					}
				}
				if (in.params.repeatGate)
				{
					const float repThr = static_cast<float>((std::max)(GrainLevel::kRepeatThresholdMin,
						(std::min)(GrainLevel::kRepeatThresholdMax, in.params.repeatFrac)));

					for (size_t ci = 0; ci < candidates.size(); ++ci)
					{
						const ActiveNeighbour& an = candidates[ci];
						pl_buffer_var repVar = { MakeArrayVar(pl_var_uint("glt_rep_counts"), kRepCountElems), {} };
						repVar.layout = pl_std430_layout(0, &repVar.var);
						pl_buffer_var flowVar = { MakeArrayVar(pl_var_vec4("glt_flow_data"), an.ssboElems), {} };
						flowVar.layout = pl_std430_layout(0, &flowVar.var);

						std::vector<pl_shader_desc> desc;
						desc.push_back(VpvGpu::Sampled("glt_cur_d", curDTex));
						desc.push_back(VpvGpu::Sampled("glt_ref", an.dTex));
						desc.push_back(VpvGpu::Sampled("glt_nb_in", m_nbTex));
						if (an.fSsbo)
							desc.push_back(MakeSsboDesc("glt_flow_blk", m_flowBufs[an.flowSlot], &flowVar, PL_DESC_ACCESS_READONLY));
						else
							desc.push_back(VpvGpu::Sampled("glt_flow_tex", an.src->flow.flowTex));
						desc.push_back(MakeSsboDesc("glt_rep_blk", curDiag->repCountsBuf, &repVar, PL_DESC_ACCESS_READWRITE, true));

						const int slotI = an.slot;
						const pl_shader_var vars[4] = {
							{ pl_var_ivec2("glt_origin"), originPx, true },
							{ pl_var_ivec4("glt_active_rect"), activeRect, true },
							VpvGpu::VarInt("glt_nb_slot", &slotI),
							VpvGpu::Var("glt_rep_thr", &repThr),
						};
						const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
							VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
							FlowSamplerGlsl(an.fW, an.fH, an.fStep, an.fBilin, an.fSsbo) +
							BicubicRefGlsl() +
							"shared vec2 sh_rep[256];\n";
						const pl_timer pt = pickPassTimer();
						if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: C8 repeat block test", header, kRepeatBlockTestBody,
							desc.data(), static_cast<int>(desc.size()), vars, 4, bw, bh,
							256u * 2u * sizeof(float), kGroup16, kGroup16, pt))
						{
							m_error = "grain level temporal: C8 repeat block test pass failed";
							out.error = m_error;
							return false;
						}
						recordPassTimed(pt);
						++out.blockTestRuns;
						++out.temporalDispatches;
						curDiag->candidateSlots[curDiag->candidateCount++] = an.slot;
					}
					curDiag->repeatShare = in.params.repeatShare;
					curDiag->hasRepeatTest = true;
				}

				// Pass 5a-decide: write GPU-resident repeat reject flags (1 workgroup, 12 threads).
				{
					pl_buffer_var repVar = { MakeArrayVar(pl_var_uint("glt_rep_counts"), kRepCountElems), {} };
					repVar.layout = pl_std430_layout(0, &repVar.var);
					pl_buffer_var flgVar = { MakeArrayVar(pl_var_uint("glt_rep_flags"), kMaxNeighbours), {} };
					flgVar.layout = pl_std430_layout(0, &flgVar.var);
					const pl_shader_desc desc[2] = {
						MakeSsboDesc("glt_rep_blk", curDiag->repCountsBuf, &repVar, PL_DESC_ACCESS_READONLY),
						MakeSsboDesc("glt_rep_flg_blk", m_repFlagsBuf, &flgVar, PL_DESC_ACCESS_WRITEONLY),
					};
					const int gateOn = in.params.repeatGate ? 1 : 0;
					const float repShareF = static_cast<float>(in.params.repeatShare);
					const pl_shader_var vars[2] = {
						VpvGpu::VarInt("glt_repeat_gate_on", &gateOn),
						VpvGpu::Var("glt_rep_share", &repShareF),
					};
					const std::string header = VpvGpu::DefineInt("GLT_MAX_NB", kMaxNeighbours);
					const pl_timer pt = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: C8 repeat decide", header, kRepeatDecideBody,
						desc, 2, vars, 2, 1, 1, 0, kMaxNeighbours, 1, pt))
					{
						m_error = "grain level temporal: C8 repeat decide pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(pt);
					++out.temporalDispatches;
				}

				// Pass 5b: Candidate sum (ping-pong between m_workA and m_workB, respecting GPU repeat flags).
				pl_tex candRead = m_workA;
				pl_tex candWrite = m_workB;
				pl_buffer_var flgVar = { MakeArrayVar(pl_var_uint("glt_rep_flags"), kMaxNeighbours), {} };
				flgVar.layout = pl_std430_layout(0, &flgVar.var);
				for (size_t k = 0; k < candidates.size(); ++k)
				{
					const ActiveNeighbour& an = candidates[k];
					pl_buffer_var flowVar = { MakeArrayVar(pl_var_vec4("glt_flow_data"), an.ssboElems), {} };
					flowVar.layout = pl_std430_layout(0, &flowVar.var);

					std::vector<pl_shader_desc> desc;
					desc.push_back(VpvGpu::Sampled("glt_ref", an.dTex));
					desc.push_back(VpvGpu::Sampled("glt_cand_in", candRead));
					desc.push_back(MakeSsboDesc("glt_rep_flg_blk", m_repFlagsBuf, &flgVar, PL_DESC_ACCESS_READONLY));
					if (an.fSsbo)
						desc.push_back(MakeSsboDesc("glt_flow_blk", m_flowBufs[an.flowSlot], &flowVar, PL_DESC_ACCESS_READONLY));
					else
						desc.push_back(VpvGpu::Sampled("glt_flow_tex", an.src->flow.flowTex));
					desc.push_back(VpvGpu::Storage("glt_cand_out", candWrite));

					const int firstK = (k == 0) ? 1 : 0;
					const int slotI = an.slot;
					const pl_shader_var vars[2] = {
						VpvGpu::VarInt("glt_first_k", &firstK),
						VpvGpu::VarInt("glt_nb_slot", &slotI),
					};
					const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
						FlowSamplerGlsl(an.fW, an.fH, an.fStep, an.fBilin, an.fSsbo) + BicubicRefGlsl();
					const pl_timer pt = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: candidate sum", header, kCandAccumBody,
						desc.data(), static_cast<int>(desc.size()), vars, 2,
						VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
						0, kGroup16, kGroup16, pt))
					{
						m_error = "grain level temporal: candidate sum pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(pt);
					std::swap(candRead, candWrite);
					++out.temporalDispatches;
				}
				const pl_tex candFinal = candRead;
				pl_tex keptRead = (candFinal == m_workA) ? m_workB : m_workA;
				pl_tex keptWrite = m_workC;

				// Pass 5c: Fused LOO residual + 5x5 boxmean + kept sum accumulation.
				const float looGateF = static_cast<float>(in.params.looGate);
				for (size_t k = 0; k < candidates.size(); ++k)
				{
					const ActiveNeighbour& an = candidates[k];
					pl_buffer_var flowVar = { MakeArrayVar(pl_var_vec4("glt_flow_data"), an.ssboElems), {} };
					flowVar.layout = pl_std430_layout(0, &flowVar.var);

					std::vector<pl_shader_desc> desc;
					desc.push_back(VpvGpu::Sampled("glt_ref", an.dTex));
					desc.push_back(VpvGpu::Sampled("glt_cand_in", candFinal));
					desc.push_back(VpvGpu::Sampled("glt_kept_in", keptRead));
					desc.push_back(VpvGpu::Sampled("glt_nb_in", m_nbTex));
					desc.push_back(MakeSsboDesc("glt_rep_flg_blk", m_repFlagsBuf, &flgVar, PL_DESC_ACCESS_READONLY));
					if (an.fSsbo)
						desc.push_back(MakeSsboDesc("glt_flow_blk", m_flowBufs[an.flowSlot], &flowVar, PL_DESC_ACCESS_READONLY));
					else
						desc.push_back(VpvGpu::Sampled("glt_flow_tex", an.src->flow.flowTex));
					desc.push_back(VpvGpu::Storage("glt_kept_out", keptWrite));

					const int firstK = (k == 0) ? 1 : 0;
					const int slotI = an.slot;
					const pl_shader_var vars[4] = {
						{ pl_var_ivec2("glt_origin"), originPx, true },
						VpvGpu::VarInt("glt_first_k", &firstK),
						VpvGpu::VarInt("glt_nb_slot", &slotI),
						VpvGpu::Var("glt_loo_gate", &looGateF),
					};
					const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
						VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
						FlowSamplerGlsl(an.fW, an.fH, an.fStep, an.fBilin, an.fSsbo) + BicubicRefGlsl() +
						"shared vec2 sh_r2[400];\nshared float sh_wk[256];\n";
					const size_t shmem = 400u * 2u * sizeof(float) + 256u * sizeof(float);
					const pl_timer pt = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: LOO 5x5 keep", header, kLooKeepBody,
						desc.data(), static_cast<int>(desc.size()), vars, 4,
						VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
						shmem, kGroup16, kGroup16, pt))
					{
						m_error = "grain level temporal: LOO keep pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(pt);
					std::swap(keptRead, keptWrite);
					++out.temporalDispatches;
				}
				meanTex = candFinal;
				{
					const pl_shader_desc desc[3] = {
						VpvGpu::Sampled("glt_kept_in", keptRead),
						VpvGpu::Sampled("glt_t1_in", m_t1Tex),
						VpvGpu::Storage("glt_mean_out", meanTex),
					};
					const pl_shader_var vars[1] = { VpvGpu::VarInt("glt_min_nb", &minNb) };
					const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h);
					const pl_timer pt = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: form neighbour mean", header, kFormMeanBody,
						desc, 3, vars, 1,
						VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
						0, kGroup16, kGroup16, pt))
					{
						m_error = "grain level temporal: neighbour mean pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(pt);
					++out.temporalDispatches;
				}

				// Pass 6a + 6b: Deterministic flat-tile 8x8 DCT PSD shape estimation.
				{
					pl_buffer_var stripVar = { MakeArrayVar(pl_var_float("glt_psd_strips"), kPsdStripTotal), {} };
					stripVar.layout = pl_std430_layout(0, &stripVar.var);
					const pl_shader_desc descA[3] = {
						VpvGpu::Sampled("glt_cur_d", curDTex),
						VpvGpu::Sampled("glt_nb_in", m_nbTex),
						MakeSsboDesc("glt_psd_strip_blk", m_psdStripBuf, &stripVar, PL_DESC_ACCESS_WRITEONLY),
					};
					const float flatFactor = static_cast<float>(in.params.psdFlatFactor);
					const pl_shader_var varsA[3] = {
						{ pl_var_ivec2("glt_origin"), originPx, true },
						{ pl_var_ivec4("glt_active_rect"), activeRect, true },
						VpvGpu::Var("glt_psd_flat_factor", &flatFactor),
					};
					const std::string headerA = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
						VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
						VpvGpu::DefineInt("GLT_PSD_STRIPS", kPsdStrips) +
						DctBasisGlsl() +
						"shared float sh_a[64];\nshared float sh_b[64];\nshared float sh_e[64];\n";
					const pl_timer ptA = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: PSD flat-tile strips", headerA, kPsdStripBody,
						descA, 3, varsA, 3, kPsdStrips, 1, 64u * 3u * sizeof(float), kGroup8, kGroup8, ptA))
					{
						m_error = "grain level temporal: PSD strip pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(ptA);
					++out.temporalDispatches;

					pl_buffer_var psdVar = { MakeArrayVar(pl_var_float("glt_psd"), kPsdBufElems), {} };
					psdVar.layout = pl_std430_layout(0, &psdVar.var);
					const pl_shader_desc descB[2] = {
						MakeSsboDesc("glt_psd_strip_blk", m_psdStripBuf, &stripVar, PL_DESC_ACCESS_READONLY),
						MakeSsboDesc("glt_psd_blk", curDiag->psdBuf, &psdVar, PL_DESC_ACCESS_WRITEONLY),
					};
					const int minTiles = in.params.psdMinTiles;
					const pl_shader_var varsB[1] = { VpvGpu::VarInt("glt_psd_min_tiles", &minTiles) };
					const std::string headerB = VpvGpu::DefineInt("GLT_PSD_STRIPS", kPsdStrips) +
						"shared float sh_psd[64];\nshared float sh_tiles;\n";
					const pl_timer ptB = pickPassTimer();
					if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: PSD finish", headerB, kPsdFinishBody,
						descB, 2, varsB, 1, 1, 1, 65u * sizeof(float), 64, 1, ptB))
					{
						m_error = "grain level temporal: PSD finish pass failed";
						out.error = m_error;
						return false;
					}
					recordPassTimed(ptB);
					++out.temporalDispatches;
					curDiag->hasPsd = true;
				}

				// Pass 7: Per-frequency 8x8 DCT Wiener over 4 (or 2) half-shifted tile grids.
				{
					static const int kShifts4[4][2] = { { 0, 0 }, { 4, 0 }, { 0, 4 }, { 4, 4 } };
					static const int kShifts2[2][2] = { { 0, 0 }, { 4, 4 } };
					const bool twoShifts = (in.params.dctShifts == 2);
					const int nShifts = twoShifts ? 2 : 4;
					const float gridW = 1.0f / static_cast<float>(nShifts);
					const float nbKappa = static_cast<float>(in.params.neighbourKappa);

					pl_tex accRead = keptRead;
					pl_tex accWrite = keptWrite;
					pl_buffer_var psdVar = { MakeArrayVar(pl_var_float("glt_psd"), kPsdBufElems), {} };
					psdVar.layout = pl_std430_layout(0, &psdVar.var);
					const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
						VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
						DctBasisGlsl() +
						"shared float sh_a[64];\nshared float sh_b[64];\nshared float sh_kt[64];\nshared float sh_kc[64];\nshared float sh_nt[64];\n";
					const size_t shmem = 64u * 5u * sizeof(float);

					for (int sidx = 0; sidx < nShifts; ++sidx)
					{
						const int sx = twoShifts ? kShifts2[sidx][0] : kShifts4[sidx][0];
						const int sy = twoShifts ? kShifts2[sidx][1] : kShifts4[sidx][1];
						const int tilesX = (w + 8 - sx + 7) / 8;
						const int tilesY = (h + 8 - sy + 7) / 8;
						const int firstShift = (sidx == 0) ? 1 : 0;

						const pl_shader_desc desc[5] = {
							VpvGpu::Sampled("glt_mean_in", meanTex),
							VpvGpu::Sampled("glt_nb_in", m_nbTex),
							MakeSsboDesc("glt_psd_blk", curDiag->psdBuf, &psdVar, PL_DESC_ACCESS_READONLY),
							VpvGpu::Sampled("glt_acc_in", accRead),
							VpvGpu::Storage("glt_acc_out", accWrite),
						};
						const pl_shader_var vars[8] = {
							{ pl_var_ivec2("glt_origin"), originPx, true },
							{ pl_var_ivec4("glt_active_rect"), activeRect, true },
							VpvGpu::VarInt("glt_shift_x", &sx),
							VpvGpu::VarInt("glt_shift_y", &sy),
							VpvGpu::VarInt("glt_min_nb", &minNb),
							VpvGpu::VarInt("glt_first_shift", &firstShift),
							VpvGpu::Var("glt_grid_w", &gridW),
							VpvGpu::Var("glt_nb_kappa", &nbKappa),
						};
						const pl_timer pt = pickPassTimer();
						if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: 8x8 DCT Wiener", header, kDctWienerShiftBody,
							desc, 5, vars, 8, tilesX, tilesY, shmem, kGroup8, kGroup8, pt))
						{
							m_error = "grain level temporal: DCT Wiener pass failed";
							out.error = m_error;
							return false;
						}
						recordPassTimed(pt);
						std::swap(accRead, accWrite);
						++out.temporalDispatches;
					}
					dctAccTex = accRead;
				}
			}

			// Pass 8a: Finalize pixel outputs cleanD, grainD, keff ONLY when caller requests pixel outputs (saves ~100 MB at 4K).
			if (needPixelOutputs)
			{
				std::vector<pl_shader_desc> desc;
				desc.push_back(VpvGpu::Sampled("glt_cur_d", curDTex));
				desc.push_back(VpvGpu::Sampled("glt_t1_in", m_t1Tex));
				if (runOptionB)
				{
					desc.push_back(VpvGpu::Sampled("glt_mean_in", meanTex));
					desc.push_back(VpvGpu::Sampled("glt_dct_acc", dctAccTex));
				}
				desc.push_back(VpvGpu::Storage("glt_clean_out", dstCleanD));
				desc.push_back(VpvGpu::Storage("glt_grain_out", dstGrainD));
				desc.push_back(VpvGpu::Storage("glt_keff_out", dstKeff));
				const pl_shader_var vars[1] = {
					VpvGpu::VarInt("glt_min_nb", &minNb),
				};
				const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_USE_OPTION_B", runOptionB ? 1 : 0);
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: finalize pixel clean/grain", header, kFinalizePixelBody,
					desc.data(), static_cast<int>(desc.size()), vars, runOptionB ? 1 : 0,
					VpvGpu::DispatchGroups(w, kGroup16), VpvGpu::DispatchGroups(h, kGroup16),
					0, kGroup16, kGroup16, pt))
				{
					m_error = "grain level temporal: finalize pixel pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Pass 8b: Finalize kP10gGrainLevel RGBA32F block map.
			{
				const pl_shader_desc desc[4] = {
					VpvGpu::Sampled("glt_t1_in", m_t1Tex),
					VpvGpu::Sampled("glt_nb_in", m_nbTex),
					VpvGpu::Sampled("glt_reg_in", m_regTex),
					VpvGpu::Storage("glt_p10g_out", dstP10g),
				};
				const pl_shader_var vars[2] = {
					{ pl_var_ivec2("glt_origin"), originPx, true },
					{ pl_var_ivec4("glt_active_rect"), activeRect, true },
				};
				const std::string header = VpvGpu::DefineInt("GLT_W", w) + VpvGpu::DefineInt("GLT_H", h) +
					VpvGpu::DefineInt("GLT_B", B) + VpvGpu::DefineInt("GLT_BW", bw) + VpvGpu::DefineInt("GLT_BH", bh) +
					VpvGpu::DefineInt("GLT_R", R) + VpvGpu::DefineInt("GLT_RW", rw) + VpvGpu::DefineInt("GLT_RH", rh) +
					"shared vec4 sh_blk[256];\n";
				const pl_timer pt = pickPassTimer();
				if (!VpvGpu::Pass(dispatch, "VP-V grain level temporal: finalize P10g RGBA32F", header, kFinalizeP10gBody,
					desc, 4, vars, 2, bw, bh, 256u * 4u * sizeof(float), kGroup16, kGroup16, pt))
				{
					m_error = "grain level temporal: finalize P10g pass failed";
					out.error = m_error;
					return false;
				}
				recordPassTimed(pt);
				++out.temporalDispatches;
			}

			// Seal active rotating timer set for this completed temporal frame.
			if (activeSet != nullptr && activeSet->expectedQueries > 0)
			{
				activeSet->validForTiming = true;
				activeSet->submittedFrame = m_temporalFrameSeq;
				activeSet->pending = true;
				if (activeSetIdx >= 0)
					m_timerSetCursor = (activeSetIdx + 1) % kTimerSets;
				timerScope.committed = true;
			}

			// Diagnostics: zero-stall async on live path; synchronous exact readback only when explicitly requested.
			if (curDiag != nullptr && (curDiag->hasRepeatTest || curDiag->hasPsd))
			{
				curDiag->submittedFrame = m_temporalFrameSeq;
				curDiag->pending = true;
				if (in.readbackDiagnostics)
					DrainCompletedDiagSlots(gpu, true);
				if (in.params.repeatGate && curDiag->hasRepeatTest)
				{
					out.repeatJudged = m_lastDiagRepeatJudged;
					out.droppedByBlockTest = m_lastDiagDroppedByBlockTest;
					out.droppedRepeat = out.droppedByFacts + out.droppedByBlockTest;
					out.usedNeighbours = (std::max)(0, static_cast<int>(candidates.size()) - out.droppedByBlockTest);
				}
				else
				{
					out.repeatJudged = 0;
					out.droppedByBlockTest = 0;
					out.droppedRepeat = out.droppedByFacts;
					out.usedNeighbours = static_cast<int>(candidates.size());
				}
				if (curDiag->hasPsd)
					out.psdWhite = m_lastDiagPsdWhite;
				m_diagCursor = (m_diagCursor + 1) % kDiagSlots;
			}
			else
			{
				out.usedNeighbours = static_cast<int>(candidates.size());
			}

			savePrevD(curDTex);

			out.ok = true;
			out.usedTemporal = true;
			out.usedOptionB = runOptionB;
			out.mode = in.lagged ? GrainLevel::Mode::TemporalLagged : GrainLevel::Mode::Temporal;
			out.reason = GrainLevel::Reason::None;
			out.p10g = dstP10g;
			out.cleanD = dstCleanD;
			out.grainD = dstGrainD;
			out.keff = dstKeff;
			out.hasMeasuredGpuMs = m_hasMeasuredGpuMs;
			out.lastMeasuredGpuMs = m_lastMeasuredGpuMs;
			return true;
		}
	}
}
