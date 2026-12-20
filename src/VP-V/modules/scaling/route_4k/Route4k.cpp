// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <VP-V/modules/scaling/route_4k/Route4k.h>

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/shared/MotionMapDispatch.h>

#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <vector>

namespace Route4k
{
	namespace
	{
		std::string NormaliseToken(const std::string& s)
		{
			size_t a = 0;
			while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a])))
				++a;
			size_t b = s.size();
			while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
				--b;
			std::string out;
			out.reserve(b - a);
			for (size_t i = a; i < b; ++i)
				out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[i]))));
			return out;
		}

		void AppendNote(std::string& dst, const std::string& entry)
		{
			if (entry.empty() || dst.find(entry) != std::string::npos)
				return;
			if (!dst.empty())
				dst += "; ";
			dst += entry;
		}

		// Exact integer subsampling factor matching libplacebo src/renderer.c:1870-1877:
		// rx = planeDim / lumaDim; rrx = rx >= 1 ? roundf(rx) : 1 / roundf(1 / rx).
		int SubsamplingFactor(int planeDim, int lumaDim)
		{
			if (planeDim <= 0 || lumaDim <= 0 || planeDim >= lumaDim)
				return 1;
			const float r = static_cast<float>(planeDim) / static_cast<float>(lumaDim);
			return (std::max)(1, static_cast<int>(std::lround(1.0f / r)));
		}

		// Match libplacebo's plane-to-luma mapping (src/renderer.c:1870-1890) across even/odd luma and chroma sizes.
		// Output chroma texel j sits at output luma (j + 0.5) * subOut + shift * (dstLumaDim / srcLumaDim);
		// input chroma texel i sits at input luma (i + 0.5) * subIn + shift. Solving for input chroma coordinate
		// cancels shift identically: x_cIn(j) = (j + 0.5) * (subOut / subIn) * (srcLumaDim / dstLumaDim).
		void ComputeChromaAxis(int cInDim, int srcLumaDim, int dstLumaDim, int& outDim, float& srcSpan)
		{
			const int subIn = SubsamplingFactor(cInDim, srcLumaDim);
			if (subIn <= 1)
			{
				const double f = static_cast<double>(dstLumaDim) / static_cast<double>(srcLumaDim);
				outDim = (dstLumaDim == srcLumaDim)
					? (std::max)(1, cInDim)
					: (std::max)(1, static_cast<int>(std::lround(static_cast<double>(cInDim) * f)));
				srcSpan = static_cast<float>(cInDim);
				return;
			}
			outDim = (dstLumaDim == srcLumaDim)
				? (std::max)(1, cInDim)
				: (std::max)(1, (dstLumaDim / subIn) + ((dstLumaDim % subIn) != 0 ? 1 : 0));
			const int subOut = SubsamplingFactor(outDim, dstLumaDim);
			const double num = (subOut == subIn)
				? (static_cast<double>(outDim) * static_cast<double>(srcLumaDim))
				: (static_cast<double>(outDim) * static_cast<double>(subOut) * static_cast<double>(srcLumaDim));
			const double den = (subOut == subIn)
				? static_cast<double>(dstLumaDim)
				: (static_cast<double>(subIn) * static_cast<double>(dstLumaDim));
			srcSpan = (num == static_cast<double>(cInDim) * den)
				? static_cast<float>(cInDim)
				: static_cast<float>(num / den);
		}

		const char* const CROP_CLAMP_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst_img);
if (p.x < sz.x && p.y < sz.y) {
    ivec2 q = clamp(p, clamp_lo, clamp_hi);
    imageStore(dst_img, p, texelFetch(src_tex, q, 0));
}
)GLSL";

		// Compute body for the hybrid luma blend. Uses hb_weight from HybridBlend::WeightGlsl()
		// directly (single source of truth) and writes unclamped float output so BTB (< 0.0)
		// and WTW (> 1.0) pass through untouched. On single-plane RGB/RGBA inputs (`rgb_luma_only != 0`),
		// applies the exact HybridBlend::BlendRgb luma-only law with LumaCoeff::ForSystem weights.
		const char* const HYBRID_BLEND_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst_img);
if (p.x < sz.x && p.y < sz.y) {
    vec4 s = texelFetch(sharp_tex, p, 0);
    vec4 f = texelFetch(safe_tex, p, 0);
    vec2 u = (vec2(p) + vec2(0.5)) / max(vec2(sz), vec2(1.0));
    float e = edge_term;
#ifdef R4K_EDGE_TEX
    {
        ivec2 esz = textureSize(edge_tex, 0);
        ivec2 e_lo = clamp(ivec2(floor(crop_uv.xy * vec2(esz) + vec2(1e-6))), ivec2(0), esz - ivec2(1));
        ivec2 e_hi = clamp(ivec2(ceil(crop_uv.zw * vec2(esz) - vec2(1e-6))) - ivec2(1), e_lo, esz - ivec2(1));
        vec2 epos = clamp(u * vec2(esz) - vec2(0.5), vec2(e_lo), vec2(e_hi));
        ivec2 e0 = clamp(ivec2(floor(epos)), e_lo, e_hi);
        ivec2 e1 = min(e0 + ivec2(1), e_hi);
        vec2 et = clamp(epos - vec2(e0), vec2(0.0), vec2(1.0));
        float g00 = texelFetch(edge_tex, e0, 0).x;
        float g10 = texelFetch(edge_tex, ivec2(e1.x, e0.y), 0).x;
        float g01 = texelFetch(edge_tex, ivec2(e0.x, e1.y), 0).x;
        float g11 = texelFetch(edge_tex, e1, 0).x;
        float grad = mix(mix(g00, g10, et.x), mix(g01, g11, et.x), et.y) * edge_code_scale;
        e = hb_edge_ramp(grad, edge_lo, edge_hi);
    }
#endif
    float g = grain_term;
#ifdef R4K_P10G_TEX
    {
        float y_ref = (rgb_luma_only != 0) ? dot(f.rgb, kw) : f.r;
        y_ref = clamp((y_ref - y_range_offset) * y_range_inv_span, 0.0, 1.0);
        float gslope = hb_grain_slope(y_ref);
        ivec2 lsz = textureSize(p10g_tex, 0);
        float pblk = max(p10g_block_px, 1.0);
#ifndef P10G_ORG
#define P10G_ORG vec2(0.0)
#endif
        ivec2 l_lo = clamp(ivec2(floor((crop_uv.xy * p10g_src_size - P10G_ORG) / pblk + vec2(1e-6))), ivec2(0), lsz - ivec2(1));
        ivec2 l_hi = clamp(ivec2(ceil((crop_uv.zw * p10g_src_size - P10G_ORG) / pblk - vec2(1e-6))) - ivec2(1), l_lo, lsz - ivec2(1));
        vec2 lpos = clamp((u * p10g_src_size - P10G_ORG) / pblk - vec2(0.5), vec2(l_lo), vec2(l_hi));
        ivec2 l0 = clamp(ivec2(floor(lpos)), l_lo, l_hi);
        vec2 lt = clamp(lpos - vec2(l0), vec2(0.0), vec2(1.0));
        float nb00 = texelFetch(p10g_tex, clamp(l0 + ivec2(0, 0), l_lo, l_hi), 0).x;
        float nb10 = texelFetch(p10g_tex, clamp(l0 + ivec2(1, 0), l_lo, l_hi), 0).x;
        float nb01 = texelFetch(p10g_tex, clamp(l0 + ivec2(0, 1), l_lo, l_hi), 0).x;
        float nb11 = texelFetch(p10g_tex, clamp(l0 + ivec2(1, 1), l_lo, l_hi), 0).x;
        float g00 = hb_grain_block(nb00, grain_lo, grain_hi, grain_floor, p10g_scale * gslope);
        float g10 = hb_grain_block(nb10, grain_lo, grain_hi, grain_floor, p10g_scale * gslope);
        float g01 = hb_grain_block(nb01, grain_lo, grain_hi, grain_floor, p10g_scale * gslope);
        float g11 = hb_grain_block(nb11, grain_lo, grain_hi, grain_floor, p10g_scale * gslope);
        float gx0 = g00 + lt.x * (g10 - g00);
        float gx1 = g01 + lt.x * (g11 - g01);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#endif
    float m = motion_term;
#ifdef R4K_MOTION_TEX
    {
        ivec2 msz = textureSize(motion_tex, 0);
        float mblk = max(motion_block_px, 1.0);
        ivec2 m_lo = clamp(ivec2(floor((crop_uv.xy * motion_src_size) / mblk + vec2(1e-6))), ivec2(0), msz - ivec2(1));
        ivec2 m_hi = clamp(ivec2(ceil((crop_uv.zw * motion_src_size) / mblk - vec2(1e-6))) - ivec2(1), m_lo, msz - ivec2(1));
        vec2 mpos = clamp((u * motion_src_size) / mblk - vec2(0.5), vec2(m_lo), vec2(m_hi));
        ivec2 m0 = clamp(ivec2(floor(mpos)), m_lo, m_hi);
        vec2 mt = clamp(mpos - vec2(m0), vec2(0.0), vec2(1.0));
        vec4 mm00 = texelFetch(motion_tex, clamp(m0 + ivec2(0, 0), m_lo, m_hi), 0);
        vec4 mm10 = texelFetch(motion_tex, clamp(m0 + ivec2(1, 0), m_lo, m_hi), 0);
        vec4 mm01 = texelFetch(motion_tex, clamp(m0 + ivec2(0, 1), m_lo, m_hi), 0);
        vec4 mm11 = texelFetch(motion_tex, clamp(m0 + ivec2(1, 1), m_lo, m_hi), 0);
        float m00 = ((floatBitsToUint(mm00.r) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(mm00.r, 0.0, 1.0);
        float m10 = ((floatBitsToUint(mm10.r) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(mm10.r, 0.0, 1.0);
        float m01 = ((floatBitsToUint(mm01.r) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(mm01.r, 0.0, 1.0);
        float m11 = ((floatBitsToUint(mm11.r) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(mm11.r, 0.0, 1.0);
        float macc = mix(mix(m00, m10, mt.x), mix(m01, m11, mt.x), mt.y);
#ifdef R4K_PHYSICS_MOTION
        {
            vec2 mv00 = ((floatBitsToUint(mm00.b) & 0x7fffffffu) >= 0x7f800000u || (floatBitsToUint(mm00.a) & 0x7fffffffu) >= 0x7f800000u) ? vec2(0.0) : mm00.ba;
            vec2 mv10 = ((floatBitsToUint(mm10.b) & 0x7fffffffu) >= 0x7f800000u || (floatBitsToUint(mm10.a) & 0x7fffffffu) >= 0x7f800000u) ? vec2(0.0) : mm10.ba;
            vec2 mv01 = ((floatBitsToUint(mm01.b) & 0x7fffffffu) >= 0x7f800000u || (floatBitsToUint(mm01.a) & 0x7fffffffu) >= 0x7f800000u) ? vec2(0.0) : mm01.ba;
            vec2 mv11 = ((floatBitsToUint(mm11.b) & 0x7fffffffu) >= 0x7f800000u || (floatBitsToUint(mm11.a) & 0x7fffffffu) >= 0x7f800000u) ? vec2(0.0) : mm11.ba;
            vec2 mv = mix(mix(mv00, mv10, mt.x), mix(mv01, mv11, mt.x), mt.y) * motion_vel_scale;
            ivec2 s_lo = clamp(ivec2(floor(crop_uv.xy * vec2(sz) + vec2(1e-6))), ivec2(0), sz - ivec2(1));
            ivec2 s_hi = clamp(ivec2(ceil(crop_uv.zw * vec2(sz) - vec2(1e-6))) - ivec2(1), s_lo, sz - ivec2(1));
            ivec2 g_lo = (p.x >= s_lo.x && p.x <= s_hi.x && p.y >= s_lo.y && p.y <= s_hi.y) ? s_lo : ivec2(0);
            ivec2 g_hi = (p.x >= s_lo.x && p.x <= s_hi.x && p.y >= s_lo.y && p.y <= s_hi.y) ? s_hi : (sz - ivec2(1));
            vec4 fL = texelFetch(safe_tex, clamp(p + ivec2(-1, 0), g_lo, g_hi), 0);
            vec4 fR = texelFetch(safe_tex, clamp(p + ivec2( 1, 0), g_lo, g_hi), 0);
            vec4 fU = texelFetch(safe_tex, clamp(p + ivec2( 0,-1), g_lo, g_hi), 0);
            vec4 fD = texelFetch(safe_tex, clamp(p + ivec2( 0, 1), g_lo, g_hi), 0);
            float yL = (rgb_luma_only != 0) ? dot(fL.rgb, kw) : fL.r;
            float yR = (rgb_luma_only != 0) ? dot(fR.rgb, kw) : fR.r;
            float yU = (rgb_luma_only != 0) ? dot(fU.rgb, kw) : fU.r;
            float yD = (rgb_luma_only != 0) ? dot(fD.rgb, kw) : fD.r;
            vec2 grad = vec2((yR - yL) * motion_grad_scale.x, (yD - yU) * motion_grad_scale.y);
            float veff = hb_normal_projected_velocity(mv, grad, motion_sigma_grad);
            float ps = hb_phase_shimmer_survival(veff) * hb_shutter_mtf_envelope(veff, motion_shutter_duty, 0.5);
            float fl_m = clamp(motion_floor_raw, 0.0, 1.0);
            macc = clamp(macc > fl_m ? (fl_m + (macc - fl_m) * ps) : macc, 0.0, 1.0);
        }
#endif
        m = 1.0 - motion_strength * (1.0 - macc);
    }
#endif
    float w = hb_weight(w_base, e, g, m);
    vec4 o;
    if (rgb_luma_only != 0) {
        float ys = dot(s.rgb, kw);
        float yf = dot(f.rgb, kw);
        float d = (1.0 - w) * (yf - ys);
        o = vec4(s.rgb + vec3(d), s.a);
    } else {
        o = vec4(s.rgb + (1.0 - w) * (f.rgb - s.rgb), s.a);
    }
    imageStore(dst_img, p, o);
}
)GLSL";

		bool EnsureMotionTex(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt)
		{
			if (tex && tex->params.w == w && tex->params.h == h && tex->params.format == fmt)
				return true;
			const pl_tex_params tp = VpvGpu::MakeStorablePlaneParams(w, h, fmt, true);
			return pl_tex_recreate(gpu, &tex, &tp);
		}

		pl_fmt SelectBlendFormat(pl_gpu gpu, int components, bool preferFloat32, std::string& note)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			if (preferFloat32)
			{
				if (pl_fmt f32 = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, components, 32, caps))
					return f32;
				if (pl_fmt f16 = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, components, 16, caps))
				{
					AppendNote(note, "route_4k blend: half float (32-bit float not storable)");
					return f16;
				}
				return nullptr;
			}
			if (pl_fmt f16 = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, components, 16, caps))
			{
				AppendNote(note, "route_4k blend: half float (f16 requested)");
				return f16;
			}
			return nullptr;
		}
	}

	Mode ParseMode(const std::string& value, bool* ok)
	{
		const std::string v = NormaliseToken(value);
		if (v == "off")
		{
			if (ok) *ok = true;
			return Mode::Off;
		}
		if (v == "rebased_only")
		{
			if (ok) *ok = true;
			return Mode::RebasedOnly;
		}
		if (v == "always_4k")
		{
			if (ok) *ok = true;
			return Mode::Always4k;
		}
		if (ok) *ok = false;
		return Mode::Off;
	}

	const char* ModeName(Mode mode)
	{
		switch (mode)
		{
		case Mode::RebasedOnly: return "rebased_only";
		case Mode::Always4k: return "always_4k";
		case Mode::Off: break;
		}
		return "off";
	}

	bool ParseKernel(const std::string& token, ScalerKernels::Spec& out)
	{
		return ScalerKernels::ParseToken(token, out);
	}

	bool SameKernel(const ScalerKernels::Spec& a, const ScalerKernels::Spec& b)
	{
		if (a.kind != b.kind)
			return false;
		if (std::fabs(ScalerKernels::EffectiveBlur(a) - ScalerKernels::EffectiveBlur(b)) > 1e-9)
			return false;
		if (a.kind == ScalerKernels::Kind::Lanczos)
			return a.radius == b.radius;
		if (a.kind == ScalerKernels::Kind::Bicubic)
			return std::fabs(a.B - b.B) < 1e-9 && std::fabs(a.C - b.C) < 1e-9;
		return true;
	}

	DerivedGeometry DerivedGeometryRatios(int inputW, int inputH, int targetW, int targetH)
	{
		DerivedGeometry d;
		if (inputW <= 0 || inputH <= 0 || targetW <= 0 || targetH <= 0)
			return d;
		const int dstW = (std::max)(inputW, targetW);
		const int dstH = (std::max)(inputH, targetH);
		d.ratioX = static_cast<double>(dstW) / static_cast<double>(inputW);
		d.ratioY = static_cast<double>(dstH) / static_cast<double>(inputH);
		d.sourceRatioX = static_cast<double>(inputW) / static_cast<double>(dstW);
		d.sourceRatioY = static_cast<double>(inputH) / static_cast<double>(dstH);

		bool parked = false;
		const char* match = Scaling::GeometrySet::ConventionalPair(inputW, dstW, inputH, dstH, dstW, dstH, &parked);
		if (match != nullptr)
		{
			d.conventional = true;
			d.parked = parked;
			d.name = match;
			// Confirm the canonical RatioForms entry for the matched geometry on this target raster.
			std::size_t count = 0;
			const Scaling::GeometrySet::Geometry* g = Scaling::GeometrySet::Geometries(count);
			for (std::size_t i = 0; i < count; ++i)
			{
				if (g[i].name == match)
				{
					double rx[2] = {}, ry[2] = {};
					const int forms = Scaling::GeometrySet::RatioForms(g[i], dstW, dstH, rx, ry);
					for (int f = 0; f < forms; ++f)
					{
						if (Scaling::GeometrySet::Near(d.sourceRatioX, rx[f]) &&
							Scaling::GeometrySet::Near(d.sourceRatioY, ry[f]))
						{
							d.sourceRatioX = rx[f];
							d.sourceRatioY = ry[f];
							break;
						}
					}
					break;
				}
			}
		}
		return d;
	}

	PlanResult Plan(int inputW, int inputH, int deliveredW, int deliveredH, int outputW, int outputH,
		bool wasRebased, bool slotRuns, bool originalPathway, const Config& cfg)
	{
		PlanResult p;
		if (originalPathway)
		{
			p.reason = "original pathway";
			return p;
		}
		if (!slotRuns)
		{
			p.reason = "slot off";
			return p;
		}
		if (cfg.mode == Mode::Off)
		{
			p.reason = "upscale_route off";
			return p;
		}
		const int targetW = (std::max)(deliveredW > 0 ? deliveredW : 0, outputW > 0 ? outputW : 0);
		const int targetH = (std::max)(deliveredH > 0 ? deliveredH : 0, outputH > 0 ? outputH : 0);
		if (inputW <= 0 || inputH <= 0 || targetW <= 0 || targetH <= 0)
		{
			p.reason = "invalid geometry";
			return p;
		}
		const int dstW = (std::max)(inputW, targetW);
		const int dstH = (std::max)(inputH, targetH);
		p.geometry.targetW = targetW;
		p.geometry.targetH = targetH;
		p.geometry.dstW = dstW;
		p.geometry.dstH = dstH;
		p.geometry.factorX = static_cast<double>(dstW) / static_cast<double>(inputW);
		p.geometry.factorY = static_cast<double>(dstH) / static_cast<double>(inputH);
		p.geometry.derived = DerivedGeometryRatios(inputW, inputH, targetW, targetH);

		if (cfg.mode == Mode::RebasedOnly && !wasRebased)
		{
			p.reason = "not rebased (rebased_only)";
			return p;
		}
		const bool upX = targetW > inputW;
		const bool upY = targetH > inputH;
		if (!upX && !upY)
		{
			p.reason = "input already at or above target geometry";
			return p;
		}
		p.shouldRun = true;
		p.oneAxis = (upX != upY);
		p.reason = ModeName(cfg.mode);
		if (p.oneAxis)
			p.reason += " (one-axis)";
		if (p.geometry.derived.conventional && p.geometry.derived.name)
		{
			p.reason += " [";
			p.reason += p.geometry.derived.name;
			p.reason += "]";
		}
		return p;
	}

	bool WillDownstreamUpscale(const PlanResult& plan, int inputW, int inputH, int outputW, int outputH)
	{
		const float postW = static_cast<float>(plan.shouldRun ? plan.geometry.dstW : inputW);
		const float postH = static_cast<float>(plan.shouldRun ? plan.geometry.dstH : inputH);
		return AdaptiveDownscale::UpscaleAxesOf(postW, postH,
			static_cast<float>(outputW), static_cast<float>(outputH)).any;
	}

	Module::~Module()
	{
		// GPU textures belong to a device that may already be destroyed; owner calls Release(gpu).
	}

	void Module::Release(pl_gpu gpu)
	{
		sharpPass.Release(gpu);
		safePass.Release(gpu);
		for (int plane = 0; plane < PL_MAX_PLANES; ++plane)
			chromaPasses[plane].Release(gpu);
		if (ownerGpu && gpu && ownerGpu != gpu)
			gpu = nullptr;   // SCO-S-3: textures of another device are forgotten (the null-gpu path below), never destroyed here
		for (int s = 0; s < kSlots; ++s)
		{
			if (blendTex[s] && gpu)
				pl_tex_destroy(gpu, &blendTex[s]);
			blendTex[s] = nullptr;
			for (int p = 0; p < PL_MAX_PLANES; ++p)
			{
				if (cropClampTex[s][p] && gpu)
					pl_tex_destroy(gpu, &cropClampTex[s][p]);
				cropClampTex[s][p] = nullptr;
			}
		}
		for (int m = 0; m < kMotionSlots; ++m)
		{
			if (motionMap[m] && gpu)
				pl_tex_destroy(gpu, &motionMap[m]);
			motionMap[m] = nullptr;
			motionSeq[m] = 0;
			motionValid[m] = false;
			motionWasCut[m] = false;
			motionField[m] = nullptr;
			motionCrop[m] = pl_rect2df{};
		}
		if (motionState && gpu)
			pl_tex_destroy(gpu, &motionState);
		motionState = nullptr;
		if (focusUploadTex && gpu)
			pl_tex_destroy(gpu, &focusUploadTex);
		focusUploadTex = nullptr;
		activeMotionSlot = -1;
		lastMotionReset = false;
		liveMapDegradedReason.clear();
		staticWeightsActive = false;
		ownerGpu = nullptr;
	}

	bool Module::UpdateMotion(pl_gpu gpu, pl_dispatch dispatch, const Terms& t, const pl_rect2df* activeCrop)
	{
		if (!gpu || !dispatch || !t.field || !t.frameTrust)
			return false;
		const int bw = t.field->params.w, bh = t.field->params.h;
		const auto mapCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
		pl_fmt mapFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16, mapCaps);
		if (!mapFmt)
			mapFmt = VpvGpu::FloatFormat(gpu, 4);
		const pl_fmt f32 = VpvGpu::FloatFormat(gpu, 4);
		if (!mapFmt || !f32)
			return false;
		// Check for geometry resize against any existing cached map.
		bool resized = false;
		for (int m = 0; m < kMotionSlots; ++m)
		{
			if (motionMap[m] && (motionMap[m]->params.w != bw || motionMap[m]->params.h != bh))
				resized = true;
		}
		if (resized)
		{
			for (int m = 0; m < kMotionSlots; ++m)
			{
				motionValid[m] = false;
				motionWasCut[m] = false;
				motionField[m] = nullptr;
				motionCrop[m] = pl_rect2df{};
				motionSeq[m] = 0;
			}
			activeMotionSlot = -1;
		}
		for (int m = 0; m < kMotionSlots; ++m)
		{
			if (!EnsureMotionTex(gpu, motionMap[m], bw, bh, mapFmt))
				return false;
		}
		if (!motionState)
		{
			const float init[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			pl_tex_params tp = VpvGpu::MakeStorablePlaneParams(1, 1, f32);
			tp.initial_data = init;
			motionState = pl_tex_create(gpu, &tp);
			if (!motionState)
				return false;
		}
		// C2-H2 fix: sequence-keyed 3-slot history cache prevents W6 entrance-ahead (B = N + 1)
		// from clobbering A = N's active motion map or forcing pass.first = true on cadence repeats.
		// HIGH #4: guard sequence > 0 (sequence == 0 never caches/poisons slot 0), and on cut == true
		// invalidate any existing slot with motionSeq == t.sequence so stale pre-cut slots cannot survive.
		const int blockPx = t.fieldBlockPx > 0 ? t.fieldBlockPx : 16;
		const int delivW = t.deliveredW > 0 ? t.deliveredW : bw * blockPx;
		const int delivH = t.deliveredH > 0 ? t.deliveredH : bh * blockPx;
		const pl_rect2df resolvedCrop = (activeCrop && activeCrop->x1 > activeCrop->x0 && activeCrop->y1 > activeCrop->y0)
			? *activeCrop
			: pl_rect2df{ 0.0f, 0.0f, static_cast<float>(delivW), static_cast<float>(delivH) };
		if (t.sequence > 0)
		{
			for (int m = 0; m < kMotionSlots; ++m)
			{
				if (motionValid[m] && motionSeq[m] == t.sequence)
				{
					const bool sameCrop = std::fabs(motionCrop[m].x0 - resolvedCrop.x0) <= 1e-3f &&
						std::fabs(motionCrop[m].y0 - resolvedCrop.y0) <= 1e-3f &&
						std::fabs(motionCrop[m].x1 - resolvedCrop.x1) <= 1e-3f &&
						std::fabs(motionCrop[m].y1 - resolvedCrop.y1) <= 1e-3f;
					if (sameCrop && (!t.cut || (motionWasCut[m] && motionField[m] == t.field)))
					{
						activeMotionSlot = m;
						lastMotionReset = false;
						return true;
					}
					// Pre-cut slot, crop change, or cut with updated motion field: invalidate and recompute.
					motionValid[m] = false;
					motionWasCut[m] = false;
					motionField[m] = nullptr;
					motionCrop[m] = pl_rect2df{};
				}
			}
		}
		int prevIdx = -1;
		if (!t.cut && t.sequence > 0)
		{
			for (int m = 0; m < kMotionSlots; ++m)
			{
				if (motionValid[m] && motionSeq[m] + 1 == t.sequence)
				{
					prevIdx = m;
					break;
				}
			}
		}
		// Pick a write slot distinct from prevIdx: prefer an invalid slot, otherwise evict the oldest sequence.
		int writeIdx = -1;
		for (int m = 0; m < kMotionSlots; ++m)
		{
			if (m != prevIdx && !motionValid[m])
			{
				writeIdx = m;
				break;
			}
		}
		if (writeIdx < 0)
		{
			for (int m = 0; m < kMotionSlots; ++m)
			{
				if (m == prevIdx)
					continue;
				if (writeIdx < 0 || motionSeq[m] < motionSeq[writeIdx])
					writeIdx = m;
			}
		}
		const int readIdx = (prevIdx >= 0) ? prevIdx : ((writeIdx + 1) % kMotionSlots);
		AdaptiveDownscale::MotionMapPass pass;
		pass.field = t.field;
		pass.frameTrust = t.frameTrust;
		pass.state = motionState;
		pass.mapIn = motionMap[readIdx];
		pass.mapOut = motionMap[writeIdx];
		pass.refined = t.refined;
		pl_tex activeFocusTex = t.focusTex;
		if (!activeFocusTex && t.focusW > 0 && t.focusH > 0 &&
			t.focusRG16.size() == static_cast<size_t>(t.focusW) * static_cast<size_t>(t.focusH) * 2u)
		{
			const pl_fmt fFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			if (fFmt)
			{
				pl_tex_params fp{};
				fp.w = t.focusW;
				fp.h = t.focusH;
				fp.format = fFmt;
				fp.sampleable = true;
				fp.host_writable = true;
				if (pl_tex_recreate(gpu, &focusUploadTex, &fp))
				{
					pl_tex_transfer_params xfer{};
					xfer.tex = focusUploadTex;
					xfer.ptr = const_cast<uint16_t*>(t.focusRG16.data());
					if (pl_tex_upload(gpu, &xfer))
						activeFocusTex = focusUploadTex;
				}
			}
		}
		pass.focusTex = activeFocusTex;
		pass.minTrustedShare = t.minTrustedShare;
		pass.first = (prevIdx < 0) || t.cut;
		pass.sourceCrop = resolvedCrop;
		pass.prevSourceCrop = pass.first ? resolvedCrop : motionCrop[readIdx];
		const float activeCropH = pass.sourceCrop.y1 - pass.sourceCrop.y0;
		pass.cropH = activeCropH > 0.0f ? activeCropH : static_cast<float>(delivH);
		pass.frameSeconds = t.frameSeconds;
		pass.speedLo = t.motionSpeedLo;
		pass.speedHi = t.motionSpeedHi;
		pass.motionFloor = t.motionFloor;
		pass.smoothMs = t.motionSmoothMs;
		pass.fieldBlockPx = static_cast<float>(blockPx);
		pass.fieldVecScale = t.fieldScaleToSourcePx > 0.0f ? t.fieldScaleToSourcePx : 1.0f;
		pass.refinedBlockPx = static_cast<float>(t.refinedBlockPx > 0 ? t.refinedBlockPx : 8);
		if (!AdaptiveDownscale::DispatchMotionMap(dispatch, pass))
		{
			motionValid[writeIdx] = false;
			motionWasCut[writeIdx] = false;
			motionField[writeIdx] = nullptr;
			motionCrop[writeIdx] = pl_rect2df{};
			activeMotionSlot = -1;
			return false;
		}
		motionValid[writeIdx] = (t.sequence > 0);
		motionWasCut[writeIdx] = (t.sequence > 0) && t.cut;
		motionField[writeIdx] = (t.sequence > 0) ? t.field : nullptr;
		motionCrop[writeIdx] = (t.sequence > 0) ? resolvedCrop : pl_rect2df{};
		motionSeq[writeIdx] = t.sequence;
		activeMotionSlot = writeIdx;
		lastMotionReset = pass.first;
		++motionDispatches;
		return true;
	}

	FallbackCatalog::Decision Module::Fallback() const
	{
		if (!error.empty())
			return FallbackCatalog::Engaged("4K route", "4K route: off (" + error + ")");
		if (staticWeightsActive)
			return FallbackCatalog::Engaged("4K route", "4K route: static hybrid weights (live e/g/m maps not wired)");
		if (!liveMapDegradedReason.empty())
			return FallbackCatalog::Engaged("4K route", "4K route: degraded live maps (" + liveMapDegradedReason + ")");
		return FallbackCatalog::Released("4K route");
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const PlanResult& plan,
		const Config& cfg, pl_frame& out, int slot, const Terms& terms)
	{
		error.clear();
		liveMapDegradedReason.clear();
		staticWeightsActive = false;
		if (!plan.shouldRun)
		{
			formatNote.clear();
			status = "4K route: off (" + plan.reason + ")";
			out = source;
			return true;
		}
		auto fail = [this](const std::string& why) {
			error = why;
			liveMapDegradedReason.clear();
			staticWeightsActive = false;
			status = "4K route: off (" + why + ")";
			++failures;
			return false;
		};
		if (!gpu || !dispatch)
			return fail("no GPU or dispatch");
		if (ownerGpu && ownerGpu != gpu)
		{
			// SCO-S-3 + F-21: a skipped host Release left handles of another device; forget them (including child
			// ScalerPass modules so stale ownerGpu/pl_tex handles cannot survive across unused planes or ABA GPU reuse).
			sharpPass.Release(nullptr);
			safePass.Release(nullptr);
			for (int p = 0; p < PL_MAX_PLANES; ++p)
				chromaPasses[p].Release(nullptr);
			for (int s = 0; s < kSlots; ++s)
			{
				blendTex[s] = nullptr;
				for (int p = 0; p < PL_MAX_PLANES; ++p)
					cropClampTex[s][p] = nullptr;
			}
			for (int m = 0; m < kMotionSlots; ++m)
			{
				motionMap[m] = nullptr;
				motionSeq[m] = 0;
				motionValid[m] = false;
				motionWasCut[m] = false;
				motionField[m] = nullptr;
			}
			motionState = nullptr;
			focusUploadTex = nullptr;
			activeMotionSlot = -1;
			lastMotionReset = false;
		}
		ownerGpu = gpu;
		if (source.num_planes <= 0 || source.num_planes > PL_MAX_PLANES)
			return fail("invalid plane count");
		if (slot < 0 || slot >= kSlots)
			return fail("slot out of range (0..2)");

		const pl_tex lumaIn = source.planes[0].texture;
		if (!lumaIn || !lumaIn->params.sampleable || !lumaIn->params.format ||
			lumaIn->params.w <= 0 || lumaIn->params.h <= 0)
			return fail("plane 0 is not sampleable");

		const int srcW = lumaIn->params.w;
		const int srcH = lumaIn->params.h;
		const int dstW = (std::max)(srcW, plan.geometry.dstW);
		const int dstH = (std::max)(srcH, plan.geometry.dstH);
		if (dstW <= 0 || dstH <= 0)
			return fail("invalid target size");

		const double fx = static_cast<double>(dstW) / static_cast<double>(srcW);
		const double fy = static_cast<double>(dstH) / static_cast<double>(srcH);
		const ScalerPass::Precision prec = cfg.preferFloat32 ? ScalerPass::Precision::F32 : ScalerPass::Precision::F16;

		auto axisFor = [](const ScalerKernels::Spec& spec, int inW, int inH, int outW, int outH) -> ScalerPass::Axis {
			if (ScalerKernels::IsPolar(spec.kind))
				return ScalerPass::Axis::Both;
			const bool sx = outW != inW;
			const bool sy = outH != inH;
			if (sx && !sy) return ScalerPass::Axis::X;
			if (!sx && sy) return ScalerPass::Axis::Y;
			return ScalerPass::Axis::Both;
		};

		std::string note;
		pl_frame result = source;
		VpvGpu::AnchorOutputFrameBitEncoding(lumaIn, result.repr.bits);

		// POD2-H3: clamp input planes to active source.crop before Lanczos/Hermite resampling
		// so letterbox/pillarbox bar borders never ring into the active picture (or vice versa).
		const bool cropFinite = std::isfinite(source.crop.x0) && std::isfinite(source.crop.y0) &&
			std::isfinite(source.crop.x1) && std::isfinite(source.crop.y1);
		const float srcWf = static_cast<float>(srcW);
		const float srcHf = static_cast<float>(srcH);
		const float rawCx0 = cropFinite ? (std::max)(0.0f, (std::min)(srcWf, (std::min)(source.crop.x0, source.crop.x1))) : 0.0f;
		const float rawCx1 = cropFinite ? (std::max)(0.0f, (std::min)(srcWf, (std::max)(source.crop.x0, source.crop.x1))) : 0.0f;
		const float rawCy0 = cropFinite ? (std::max)(0.0f, (std::min)(srcHf, (std::min)(source.crop.y0, source.crop.y1))) : 0.0f;
		const float rawCy1 = cropFinite ? (std::max)(0.0f, (std::min)(srcHf, (std::max)(source.crop.y0, source.crop.y1))) : 0.0f;
		const bool hasActiveCrop = cropFinite && (rawCx1 > rawCx0) && (rawCy1 > rawCy0) &&
			(rawCx0 > 0.5f || rawCy0 > 0.5f || rawCx1 < srcWf - 0.5f || rawCy1 < srcHf - 0.5f);
		auto clampPlaneToActiveCrop = [&](pl_tex inTex, int planeIdx, pl_tex& clampedOut) -> bool {
			clampedOut = inTex;
			if (!hasActiveCrop || !inTex || planeIdx < 0 || planeIdx >= PL_MAX_PLANES)
				return true;
			const int pw = inTex->params.w;
			const int ph = inTex->params.h;
			const double sx = static_cast<double>(pw) / static_cast<double>(srcW);
			const double sy = static_cast<double>(ph) / static_cast<double>(srcH);
			int ax0 = 0, ay0 = 0, ax1 = pw, ay1 = ph;
			// F-13: siting-aware inward chroma active bounds with per-edge uncropped guards so odd crops
			// and LEFT/TOP_LEFT siting never include black-bar chroma texels.
			if (planeIdx > 0 && pw < srcW)
			{
				const double fxSub = static_cast<double>(SubsamplingFactor(pw, srcW));
				const double rawShiftX = static_cast<double>(source.planes[planeIdx].shift_x);
				const double shiftX = std::isfinite(rawShiftX) ? (std::max)(-4.0, (std::min)(4.0, rawShiftX)) : 0.0;
				ax0 = (rawCx0 <= 0.5f) ? 0 : (std::max)(0, (std::min)(pw - 1,
					static_cast<int>(std::ceil((static_cast<double>(rawCx0) + 0.5 - shiftX) / fxSub - 0.5 - 1e-9))));
				ax1 = (rawCx1 >= static_cast<float>(srcW) - 0.5f) ? pw : (std::max)(ax0 + 1, (std::min)(pw,
					static_cast<int>(std::floor((static_cast<double>(rawCx1) - 0.5 - shiftX) / fxSub - 0.5 + 1e-9)) + 1));
			}
			else
			{
				ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(static_cast<double>(rawCx0) * sx + 1e-6))));
				ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(static_cast<double>(rawCx1) * sx - 1e-6))));
			}
			if (planeIdx > 0 && ph < srcH)
			{
				const double fySub = static_cast<double>(SubsamplingFactor(ph, srcH));
				const double rawShiftY = static_cast<double>(source.planes[planeIdx].shift_y);
				const double shiftY = std::isfinite(rawShiftY) ? (std::max)(-4.0, (std::min)(4.0, rawShiftY)) : 0.0;
				ay0 = (rawCy0 <= 0.5f) ? 0 : (std::max)(0, (std::min)(ph - 1,
					static_cast<int>(std::ceil((static_cast<double>(rawCy0) + 0.5 - shiftY) / fySub - 0.5 - 1e-9))));
				ay1 = (rawCy1 >= static_cast<float>(srcH) - 0.5f) ? ph : (std::max)(ay0 + 1, (std::min)(ph,
					static_cast<int>(std::floor((static_cast<double>(rawCy1) - 0.5 - shiftY) / fySub - 0.5 + 1e-9)) + 1));
			}
			else
			{
				ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(static_cast<double>(rawCy0) * sy + 1e-6))));
				ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(static_cast<double>(rawCy1) * sy - 1e-6))));
			}
			if (ax0 == 0 && ay0 == 0 && ax1 == pw && ay1 == ph)
				return true;
			pl_fmt cFmt = ((inTex->params.format->caps & PL_FMT_CAP_STORABLE) != 0 &&
				(inTex->params.format->caps & PL_FMT_CAP_SAMPLEABLE) != 0)
				? inTex->params.format
				: SelectBlendFormat(gpu, inTex->params.format->num_components, cfg.preferFloat32, note);
			if (!cFmt)
				return false;
			pl_tex_params tp{};
			tp.w = pw;
			tp.h = ph;
			tp.format = cFmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.renderable = (cFmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
			tp.blit_src = (cFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.blit_dst = (cFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			if (!pl_tex_recreate(gpu, &cropClampTex[slot][planeIdx], &tp))
				return false;
			const pl_shader_desc cDesc[2] = {
				VpvGpu::Sampled("src_tex", inTex),
				VpvGpu::Storage("dst_img", cropClampTex[slot][planeIdx])
			};
			const int clampLo[2] = { ax0, ay0 };
			const int clampHi[2] = { ax1 - 1, ay1 - 1 };
			const pl_shader_var cVars[2] = {
				{ pl_var_ivec2("clamp_lo"), clampLo, true },
				{ pl_var_ivec2("clamp_hi"), clampHi, true }
			};
			if (!VpvGpu::Pass(dispatch, "VideoProcessor 4K route: active crop edge clamp", static_cast<const char*>(nullptr),
				CROP_CLAMP_BODY, cDesc, 2, cVars, 2, (pw + 15) / 16, (ph + 15) / 16))
				return false;
			clampedOut = cropClampTex[slot][planeIdx];
			return true;
		};

		// Plane 0 (luma / RGB): sharp branch, alias-safe branch, or HybridBlend of both.
		const bool hasLiveEdge = terms.edgeTex != nullptr;
		const bool hasLiveP10g = terms.p10gTex != nullptr;
		const float motionStrength = AdaptiveDownscale::MotionSanitizeUnit(terms.motionStrength);
		const bool wantLiveMotion = !plan.oneAxis && motionStrength > 0.0f;
		bool hasLiveMotion = false;
		bool motionDispatchFailed = false;
		if (wantLiveMotion && terms.field && terms.frameTrust)
		{
			pl_rect2df motionCrop{};
			const pl_rect2df* motionCropPtr = nullptr;
			if (hasActiveCrop)
			{
				const float mW = static_cast<float>(terms.deliveredW > 0 ? terms.deliveredW : srcW);
				const float mH = static_cast<float>(terms.deliveredH > 0 ? terms.deliveredH : srcH);
				motionCrop = {
					(rawCx0 / static_cast<float>(srcW)) * mW,
					(rawCy0 / static_cast<float>(srcH)) * mH,
					(rawCx1 / static_cast<float>(srcW)) * mW,
					(rawCy1 / static_cast<float>(srcH)) * mH
				};
				motionCropPtr = &motionCrop;
			}
			hasLiveMotion = UpdateMotion(gpu, dispatch, terms, motionCropPtr);
			motionDispatchFailed = !hasLiveMotion;
		}
		const bool anyLiveMaps = hasLiveEdge || hasLiveP10g || hasLiveMotion;
		const int sharpRadius = cfg.sharpFilter.kind == ScalerKernels::Kind::Lanczos ? (std::max)(2, cfg.sharpFilter.radius) : 2;
		const float nyquistGate = (terms.codedRatioX < 1.0f - 1e-6f || terms.codedRatioY < 1.0f - 1e-6f ||
			!std::isfinite(terms.codedRatioX) || !std::isfinite(terms.codedRatioY))
			? HybridBlend::SourceNyquistGate(terms.codedRatioX, terms.codedRatioY, sharpRadius)
			: 1.0f;
		const float sharpenCap = 1.0f - HybridBlend::SanitizeUnit(terms.upstreamSharpenConf);
		const float wBase = HybridBlend::SanitizeUnit(cfg.wBase) * nyquistGate * sharpenCap;
		// NEW-02 / Audit #671 LOW-02 (HybridBlend.h:15, 17, 48-55; SCALING #4 / #16): in live-map mode,
		// absent kEdgeMap forces e = 0 (matching "kEdgeMap unavailable (e=0)" telemetry), absent kP10gGrainLevel
		// resolves conservatively to grainFloor (never full sharp 1.0), and absent/gated motion when
		// !plan.oneAxis && motionStrength > 0 resolves to HybridBlend::MotionTerm(false, 1, motionFloor, motionStrength).
		const float edgeTerm = terms.liveTermsRequested
			? 0.0f
			: HybridBlend::SanitizeUnit(cfg.edgeTerm);
		const float grainTerm = terms.liveTermsRequested
			? (hasLiveP10g ? 1.0f : HybridBlend::SanitizeUnit(terms.grainFloor))
			: HybridBlend::SanitizeUnit(cfg.grainTerm);
		const float motionTerm = (wantLiveMotion && !hasLiveMotion)
			? HybridBlend::MotionTerm(false, 1.0f, terms.motionFloor, motionStrength)
			: (terms.liveTermsRequested ? 1.0f : HybridBlend::SanitizeUnit(cfg.motionTerm));
		HybridBlend::Terms blendTerms;
		blendTerms.wBase = wBase;
		blendTerms.edge = edgeTerm;
		blendTerms.grain = grainTerm;
		blendTerms.motion = motionTerm;
		const float effW = HybridBlend::Weight(blendTerms);
		const bool safeOnly = plan.oneAxis || wBase <= 0.0f || (!hasLiveMotion && motionTerm <= 0.0f) || (!anyLiveMaps && effW <= 0.0f);
		const bool sameBranch = SameKernel(cfg.sharpFilter, cfg.safeFilter) &&
			std::fabs(cfg.sharpAntiring - cfg.safeAntiring) < 1e-6f;
		const bool sharpOnly = !safeOnly && (sameBranch || (!anyLiveMaps && effW >= 1.0f));

		// NEW-02 / Rule 4: surface every unavailable or gated live map visibly even when another map (e.g. kEdgeMap)
		// succeeded or when conservative motion_floor/grain_floor forces safeOnly.
		std::string degradedReason;
		if (!plan.oneAxis && !sameBranch && wBase > 0.0f)
		{
			if (terms.liveTermsRequested)
			{
				if (!hasLiveEdge)
					AppendNote(degradedReason, !terms.edgeMissingWhy.empty()
						? ("kEdgeMap: " + terms.edgeMissingWhy) : "kEdgeMap unavailable (e=0)");
				if (!hasLiveP10g)
					AppendNote(degradedReason, !terms.p10gMissingWhy.empty()
						? ("kP10gGrainLevel: " + terms.p10gMissingWhy + " (grain_floor)")
						: "kP10gGrainLevel unavailable (grain_floor)");
			}
			if (wantLiveMotion && !hasLiveMotion)
			{
				if (motionDispatchFailed)
					AppendNote(degradedReason, "kP3AnalysisField: UpdateMotion dispatch failed (motion_floor)");
				else if (!terms.motionMissingWhy.empty())
					AppendNote(degradedReason, "kP3AnalysisField: " + terms.motionMissingWhy + " (motion_floor)");
				else
					AppendNote(degradedReason, "kP3AnalysisField unavailable (motion_floor)");
			}
		}
		pl_tex lumaSampleTex = lumaIn;
		if (!clampPlaneToActiveCrop(lumaIn, 0, lumaSampleTex))
			return fail("active crop edge clamp failed for plane 0");
		const ScalerPass::Source lumaSrc = {
			lumaSampleTex, 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH)
		};

		const int slackSrcBits = (source.repr.bits.color_depth >= 8 && source.repr.bits.color_depth <= 16)
			? source.repr.bits.color_depth
			: ((lumaIn->params.format->type == PL_FMT_UNORM &&
				lumaIn->params.format->component_depth[0] >= 8 && lumaIn->params.format->component_depth[0] <= 16)
				? lumaIn->params.format->component_depth[0] : 10);
		const double slackCuRaw = VpvGpu::CodeUnit(lumaIn, source.repr.bits, slackSrcBits);
		const double slackCu = (std::isfinite(slackCuRaw) && slackCuRaw > 0.0)
			? slackCuRaw : (1.0 / static_cast<double>((1 << slackSrcBits) - 1));
		const double toNativeCodes = std::ldexp(1.0, slackSrcBits - 10);
		const float quantStepNorm = (std::isfinite(terms.quantStepCodes10) && terms.quantStepCodes10 > 0.0f)
			? static_cast<float>(static_cast<double>(terms.quantStepCodes10) * toNativeCodes * slackCu) : 0.0f;
		const float grainVarNorm = (std::isfinite(terms.grainVarianceCodes10) && terms.grainVarianceCodes10 > 0.0f)
			? static_cast<float>(static_cast<double>(terms.grainVarianceCodes10) * (toNativeCodes * slackCu) * (toNativeCodes * slackCu)) : 0.0f;

		pl_tex lumaOut = nullptr;
		const char* branchLabel = "blend";
		if (safeOnly)
		{
			ScalerPass::Settings st;
			st.filter = cfg.safeFilter;
			st.axis = axisFor(st.filter, srcW, srcH, dstW, dstH);
			st.plane = ScalerPass::Plane::Luma;
			st.precision = prec;
			st.order = ScalerPass::Order::AcrossFirst;
			st.antiring = cfg.safeAntiring;
			st.grainVarianceNb = grainVarNorm;
			st.quantStep = quantStepNorm;
			if (!safePass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, st, lumaOut, slot))
				return fail("safe luma pass failed: " + safePass.LastError());
			AppendNote(note, safePass.Note());
			branchLabel = "safe";
		}
		else if (sharpOnly)
		{
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter;
			st.axis = axisFor(st.filter, srcW, srcH, dstW, dstH);
			st.plane = ScalerPass::Plane::Luma;
			st.precision = prec;
			st.order = ScalerPass::Order::AcrossFirst;
			st.antiring = cfg.sharpAntiring;
			st.grainVarianceNb = grainVarNorm;
			st.quantStep = quantStepNorm;
			if (!sharpPass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, st, lumaOut, slot))
				return fail("sharp luma pass failed: " + sharpPass.LastError());
			AppendNote(note, sharpPass.Note());
			branchLabel = "sharp";
		}
		else
		{
			ScalerPass::Settings sharpSt;
			sharpSt.filter = cfg.sharpFilter;
			sharpSt.axis = axisFor(sharpSt.filter, srcW, srcH, dstW, dstH);
			sharpSt.plane = ScalerPass::Plane::Luma;
			sharpSt.precision = prec;
			sharpSt.order = ScalerPass::Order::AcrossFirst;
			sharpSt.antiring = cfg.sharpAntiring;
			sharpSt.grainVarianceNb = grainVarNorm;
			sharpSt.quantStep = quantStepNorm;
			pl_tex sharpTex = nullptr;
			if (!sharpPass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, sharpSt, sharpTex, slot))
				return fail("sharp luma pass failed: " + sharpPass.LastError());
			AppendNote(note, sharpPass.Note());

			ScalerPass::Settings safeSt;
			safeSt.filter = cfg.safeFilter;
			safeSt.axis = axisFor(safeSt.filter, srcW, srcH, dstW, dstH);
			safeSt.plane = ScalerPass::Plane::Luma;
			safeSt.precision = prec;
			safeSt.order = ScalerPass::Order::AcrossFirst;
			safeSt.antiring = cfg.safeAntiring;
			safeSt.grainVarianceNb = grainVarNorm;
			safeSt.quantStep = quantStepNorm;
			pl_tex safeTex = nullptr;
			if (!safePass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, safeSt, safeTex, slot))
				return fail("safe luma pass failed: " + safePass.LastError());
			AppendNote(note, safePass.Note());

			pl_fmt blendFmt = SelectBlendFormat(gpu, lumaIn->params.format->num_components, cfg.preferFloat32, note);
			if (!blendFmt)
				return fail("no storable float format for hybrid blend");

			pl_tex_params tp{};
			tp.w = dstW;
			tp.h = dstH;
			tp.format = blendFmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.renderable = (blendFmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
			tp.blit_src = (blendFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.blit_dst = (blendFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			if (!pl_tex_recreate(gpu, &blendTex[slot], &tp))
				return fail("hybrid blend texture allocation failed");

			std::vector<pl_shader_desc> desc;
			desc.push_back(VpvGpu::Sampled("sharp_tex", sharpTex));
			desc.push_back(VpvGpu::Sampled("safe_tex", safeTex));
			desc.push_back(VpvGpu::Storage("dst_img", blendTex[slot]));
			if (hasLiveEdge) desc.push_back(VpvGpu::Sampled("edge_tex", terms.edgeTex));
			if (hasLiveP10g) desc.push_back(VpvGpu::Sampled("p10g_tex", terms.p10gTex));
			if (hasLiveMotion) desc.push_back(VpvGpu::Sampled("motion_tex", ActiveMotionMap()));

			// W23-NEON-M4: never classify single-plane packed YCbCr (e.g. AYUV/Y410) as RGB.
			const int rgbLumaOnly = (lumaIn->params.format->num_components >= 3 &&
				(source.repr.sys == PL_COLOR_SYSTEM_RGB ||
					(source.num_planes == 1 && source.repr.sys == PL_COLOR_SYSTEM_UNKNOWN))) ? 1 : 0;
			double kwD[3] = {};
			LumaCoeff::ForSystem(source.repr.sys, source.color.primaries, kwD);
			const float kw[3] = {
				static_cast<float>(kwD[0]),
				static_cast<float>(kwD[1]),
				static_cast<float>(kwD[2])
			};

			// C2-M4 + HIGH #4 + LOW #12 + NEW-01: FillEdgeMapDefault outputs un-normalized 4-sum Sobel |G|
			// in 10-bit source codes (EdgeMapFill.h:83,151: full-range [0..1023], limited-range [64..940]
			// span 876 = 219*4 across 8/10/12-bit sources). Divide by 4 and convert 10-bit codes -> full-range
			// 8-bit codes [0..255] before hb_edge_ramp(grad, edge_lo=8, edge_hi=40); derive limited-Y un-ranging
			// via VpvGpu::CodeUnit before hb_grain_slope(y_ref), and pass normalized active source.crop UV bounds.
			const bool limitedY = (source.repr.levels == PL_COLOR_LEVELS_LIMITED);
			const int srcBits = (source.repr.bits.color_depth >= 8 && source.repr.bits.color_depth <= 16)
				? source.repr.bits.color_depth
				: ((lumaIn->params.format->type == PL_FMT_UNORM &&
					lumaIn->params.format->component_depth[0] >= 8 && lumaIn->params.format->component_depth[0] <= 16)
					? lumaIn->params.format->component_depth[0] : 10);
			const double bitScale = std::ldexp(1.0, srcBits - 8);
			const double fallbackCu = 1.0 / static_cast<double>((1 << srcBits) - 1);
			const double codeUnit = VpvGpu::CodeUnit(lumaIn, source.repr.bits, srcBits);
			const double cu = (std::isfinite(codeUnit) && codeUnit > 0.0) ? codeUnit : fallbackCu;
			// F-14: normalize SDR gamma stage edge maps for studio-limited range and LSB-aligned UNORM spans.
			const bool stageSdrGamma = (source.color.transfer != PL_COLOR_TRC_LINEAR &&
				source.color.transfer != PL_COLOR_TRC_PQ &&
				source.color.transfer != PL_COLOR_TRC_HLG);
			const double stageSpan = limitedY
				? (219.0 * bitScale * cu)
				: (static_cast<double>((1 << srcBits) - 1) * cu);
			const float stageEdgeScale = (stageSdrGamma && std::isfinite(stageSpan) && stageSpan > 1e-6)
				? static_cast<float>(0.25 / stageSpan)
				: 0.25f;
			const float edgeCodeScale = terms.edgeIsStageEightBit
				? stageEdgeScale
				: (limitedY ? (0.25f * (255.0f / 876.0f)) : (0.25f * (255.0f / 1023.0f)));
			const float yRangeOffset = limitedY ? static_cast<float>(16.0 * bitScale * cu) : 0.0f;
			const float yRangeInvSpan = limitedY ? static_cast<float>(1.0 / (219.0 * bitScale * cu)) : 1.0f;
			const float cropUv[4] = {
				hasActiveCrop ? (std::max)(0.0f, (std::min)(1.0f, rawCx0 / static_cast<float>(srcW))) : 0.0f,
				hasActiveCrop ? (std::max)(0.0f, (std::min)(1.0f, rawCy0 / static_cast<float>(srcH))) : 0.0f,
				hasActiveCrop ? (std::max)(0.0f, (std::min)(1.0f, rawCx1 / static_cast<float>(srcW))) : 1.0f,
				hasActiveCrop ? (std::max)(0.0f, (std::min)(1.0f, rawCy1 / static_cast<float>(srcH))) : 1.0f
			};
			// CRITICAL #2: kP10gGrainLevel is computed on the delivered raster (terms.deliveredW x terms.deliveredH),
			// matching motionSrcSize below; using rebased {srcW, srcH} sampled only the top-left quadrant of p10g_tex.
			const float p10gSrcSize[2] = {
				static_cast<float>(terms.deliveredW > 0 ? terms.deliveredW : srcW),
				static_cast<float>(terms.deliveredH > 0 ? terms.deliveredH : srcH)
			};
			const float p10gBlockPx = static_cast<float>(terms.p10gBlockPx > 0 ? terms.p10gBlockPx : 16);
			const float p10gOrigin[2] = { static_cast<float>(terms.p10gOriginPx[0]), static_cast<float>(terms.p10gOriginPx[1]) };
			const bool p10gHasOrigin = terms.p10gOriginPx[0] != 0 || terms.p10gOriginPx[1] != 0;
			const float p10gScale = AdaptiveDownscale::kEdgeEnergyPerSigma *
				(terms.p10gCodeToEightBit > 0.0f ? terms.p10gCodeToEightBit : (255.0f / 1023.0f));
			const VpMeasure::GuardTransferParams gdTransfer = VpMeasure::GuardTransfer(source.color);
			const float gdMode = (source.color.transfer == PL_COLOR_TRC_LINEAR) ? 1.0f :
				((source.color.transfer == PL_COLOR_TRC_PQ || source.color.transfer == PL_COLOR_TRC_HLG ||
				  source.color.transfer == PL_COLOR_TRC_BT_1886 || source.color.transfer == PL_COLOR_TRC_GAMMA24 ||
				  source.color.transfer == PL_COLOR_TRC_GAMMA26 || source.color.transfer == PL_COLOR_TRC_GAMMA28 ||
				  source.color.transfer == PL_COLOR_TRC_GAMMA18 || source.color.transfer == PL_COLOR_TRC_GAMMA20) ? 2.0f : 0.0f);
			const int mBlkPx = terms.fieldBlockPx > 0 ? terms.fieldBlockPx : 16;
			const float motionSrcSize[2] = {
				static_cast<float>(terms.deliveredW > 0 ? terms.deliveredW : srcW),
				static_cast<float>(terms.deliveredH > 0 ? terms.deliveredH : srcH)
			};
			const float motionBlockPx = static_cast<float>(mBlkPx);

			std::vector<pl_shader_var> vars = {
				{ pl_var_float("w_base"), &wBase, true },
				{ pl_var_float("edge_term"), &edgeTerm, true },
				{ pl_var_float("grain_term"), &grainTerm, true },
				{ pl_var_float("motion_term"), &motionTerm, true },
				{ pl_var_vec3("kw"), kw, true },
				{ pl_var_int("rgb_luma_only"), &rgbLumaOnly, true }
			};
			if (anyLiveMaps)
				vars.push_back({ pl_var_vec4("crop_uv"), cropUv, true });
			// Wave-2 Strategy 3.3.2: 99% Rayleigh SNR Sobel floor 3 * sqrt(3/2) * (q_eff_8bit / sqrt(12)) = (3 / (2*sqrt(2))) * q_eff_8bit.
			const float qEff8 = (std::isfinite(terms.quantStepCodes10) && terms.quantStepCodes10 > 0.0f)
				? (terms.quantStepCodes10 * (limitedY ? (255.0f / 876.0f) : (255.0f / 1023.0f))) : 0.0f;
			const float snrEdgeFloor = 1.06066017f * qEff8;
			const bool raiseEdgeFloor = (terms.edgeHi > terms.edgeLo && snrEdgeFloor > terms.edgeLo);
			const float effEdgeLo = raiseEdgeFloor ? snrEdgeFloor : terms.edgeLo;
			const float effEdgeHi = raiseEdgeFloor
				? (std::max)(terms.edgeHi, effEdgeLo + (terms.edgeHi - terms.edgeLo))
				: terms.edgeHi;
			const float motionGradScale[2] = {
				static_cast<float>(0.5 * fx),
				static_cast<float>(0.5 * fy)
			};
			const float motionVelScale[2] = {
				motionSrcSize[0] > 0.0f ? (static_cast<float>(srcW) / motionSrcSize[0]) : 1.0f,
				motionSrcSize[1] > 0.0f ? (static_cast<float>(srcH) / motionSrcSize[1]) : 1.0f
			};
			const float motionSigmaGrad = static_cast<float>(std::sqrt(1.5) * (static_cast<double>(quantStepNorm) / std::sqrt(12.0)) +
				std::sqrt(1.5 * static_cast<double>((std::max)(0.0f, grainVarNorm))));
			const float motionShutterDuty = HybridBlend::SanitizeUnit(terms.shutterDuty);
			const float motionFloorRaw = HybridBlend::SanitizeUnit(terms.motionFloor);
			const float safeGrainLo = (std::isfinite(terms.grainLo) && terms.grainLo >= 0.0f) ? terms.grainLo : 0.0f;
			const float safeGrainHi = (std::isfinite(terms.grainHi) && terms.grainHi >= safeGrainLo) ? terms.grainHi : safeGrainLo;
			const float safeGrainFloor = std::isfinite(terms.grainFloor) ? (std::max)(0.0f, (std::min)(1.0f, terms.grainFloor)) : 0.0f;

			std::string header = HybridBlend::WeightGlsl();
			if (hasLiveEdge || hasLiveP10g || (hasLiveMotion && terms.physicsMotion))
				header += HybridBlend::EdgeRampGlsl();
			if (hasLiveEdge)
			{
				header = "#define R4K_EDGE_TEX 1\n" + header;
				vars.push_back({ pl_var_float("edge_code_scale"), &edgeCodeScale, true });
				vars.push_back({ pl_var_float("edge_lo"), &effEdgeLo, true });
				vars.push_back({ pl_var_float("edge_hi"), &effEdgeHi, true });
			}
			if (hasLiveP10g)
			{
				header = "#define R4K_P10G_TEX 1\n" + std::string(p10gHasOrigin ? "#define P10G_ORG p10g_origin\n" : "") + header
					+ HybridBlend::GrainDomainGlsl() + HybridBlend::GrainBlockGlsl();
				vars.push_back({ pl_var_vec2("p10g_src_size"), p10gSrcSize, true });
				vars.push_back({ pl_var_float("p10g_block_px"), &p10gBlockPx, true });
				if (p10gHasOrigin)
					vars.push_back({ pl_var_vec2("p10g_origin"), p10gOrigin, true });
				vars.push_back({ pl_var_float("p10g_scale"), &p10gScale, true });
				vars.push_back({ pl_var_float("y_range_offset"), &yRangeOffset, true });
				vars.push_back({ pl_var_float("y_range_inv_span"), &yRangeInvSpan, true });
				vars.push_back({ pl_var_float("grain_lo"), &safeGrainLo, true });
				vars.push_back({ pl_var_float("grain_hi"), &safeGrainHi, true });
				vars.push_back({ pl_var_float("grain_floor"), &safeGrainFloor, true });
				vars.push_back({ pl_var_float("gd_mode"), &gdMode, true });
				vars.push_back({ pl_var_float("gd_trc"), &gdTransfer.mode, true });
				vars.push_back({ pl_var_float("gd_a"), &gdTransfer.a, true });
				vars.push_back({ pl_var_float("gd_b"), &gdTransfer.b, true });
				vars.push_back({ pl_var_float("gd_g"), &gdTransfer.g, true });
			}
			if (hasLiveMotion)
			{
				header = "#define R4K_MOTION_TEX 1\n" + header;
				vars.push_back({ pl_var_vec2("motion_src_size"), motionSrcSize, true });
				vars.push_back({ pl_var_float("motion_block_px"), &motionBlockPx, true });
				vars.push_back({ pl_var_float("motion_strength"), &motionStrength, true });
				if (terms.physicsMotion)
				{
					header = "#define R4K_PHYSICS_MOTION 1\n" + header + HybridBlend::PhysicsMotionAndGatesGlsl();
					vars.push_back({ pl_var_vec2("motion_grad_scale"), motionGradScale, true });
					vars.push_back({ pl_var_vec2("motion_vel_scale"), motionVelScale, true });
					vars.push_back({ pl_var_float("motion_sigma_grad"), &motionSigmaGrad, true });
					vars.push_back({ pl_var_float("motion_shutter_duty"), &motionShutterDuty, true });
					vars.push_back({ pl_var_float("motion_floor_raw"), &motionFloorRaw, true });
				}
			}

			const VpvGpu::PassStatus blendStatus = VpvGpu::PassDetailed(dispatch,
				"VideoProcessor 4K route: hybrid luma blend", header.c_str(), HYBRID_BLEND_BODY,
				desc.data(), static_cast<int>(desc.size()), vars.data(), static_cast<int>(vars.size()),
				(dstW + 15) / 16, (dstH + 15) / 16);
			if (blendStatus != VpvGpu::PassStatus::Ok)
				return fail(blendStatus == VpvGpu::PassStatus::DispatchFailed
					? "hybrid blend compute dispatch failed" : "hybrid blend shader compilation failed");
			lumaOut = blendTex[slot];
		}
		result.planes[0].texture = lumaOut;

		// Chroma planes (plane > 0): preserve subsampling ratios and scale via ScalerPass.
		for (int plane = 1; plane < source.num_planes; ++plane)
		{
			const pl_tex cIn = source.planes[plane].texture;
			if (!cIn || !cIn->params.sampleable || !cIn->params.format ||
				cIn->params.w <= 0 || cIn->params.h <= 0)
				return fail("plane " + std::to_string(plane) + " is not sampleable");

			int cw = 1, ch = 1;
			float cSrcX1 = static_cast<float>(cIn->params.w);
			float cSrcY1 = static_cast<float>(cIn->params.h);
			ComputeChromaAxis(cIn->params.w, srcW, dstW, cw, cSrcX1);
			ComputeChromaAxis(cIn->params.h, srcH, dstH, ch, cSrcY1);
			pl_tex cSampleTex = cIn;
			if (!clampPlaneToActiveCrop(cIn, plane, cSampleTex))
				return fail("active crop edge clamp failed for plane " + std::to_string(plane));
			// P3: size subsampled chroma as ceil(dst / subIn) and sample [0, cSrcX1] x [0, cSrcY1]
			// so output chroma aligns exactly with libplacebo's integer-ratio plane mapping (src/renderer.c:1870-1890)
			// + ShiftAfterResample on both even and odd source/target dimensions.
			const ScalerPass::Source cSrc = {
				cSampleTex, 0.0f, 0.0f,
				cSrcX1,
				cSrcY1
			};
			const bool subsampledChroma = (cIn->params.w < srcW || cIn->params.h < srcH);
			const bool useSafeChroma = plan.oneAxis || (cfg.cflDownstream && subsampledChroma);
			ScalerPass::Settings cs;
			cs.filter = useSafeChroma ? cfg.safeFilter : cfg.sharpFilter;
			cs.axis = axisFor(cs.filter, cIn->params.w, cIn->params.h, cw, ch);
			cs.plane = ScalerPass::Plane::Chroma;
			cs.precision = prec;
			cs.order = ScalerPass::Order::AcrossFirst;
			cs.antiring = useSafeChroma ? cfg.safeAntiring : cfg.sharpAntiring;

			pl_tex cOut = nullptr;
			if (!chromaPasses[plane].Apply(gpu, dispatch, cSrc, cw, ch, cs, cOut, slot))
				return fail("chroma plane " + std::to_string(plane) + " failed: " + chromaPasses[plane].LastError());
			AppendNote(note, chromaPasses[plane].Note());
			result.planes[plane].texture = cOut;
		}

		// Update chroma siting shifts and crop for the resampled raster.
		for (int plane = 0; plane < result.num_planes; ++plane)
		{
			result.planes[plane].shift_x = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_x, fx);
			result.planes[plane].shift_y = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_y, fy);
		}
		if (cropFinite)
		{
			auto clampCrop = [](double v, int limit) -> float {
				const double lim = static_cast<double>((std::max)(0, limit));
				return std::isfinite(v) ? static_cast<float>((std::max)(0.0, (std::min)(lim, v))) : 0.0f;
			};
			result.crop.x0 = clampCrop(source.crop.x0 * fx, dstW);
			result.crop.y0 = clampCrop(source.crop.y0 * fy, dstH);
			result.crop.x1 = clampCrop(source.crop.x1 * fx, dstW);
			result.crop.y1 = clampCrop(source.crop.y1 * fy, dstH);
		}
		else
		{
			result.crop = pl_rect2df{};
		}

		out = result;
		formatNote = note;
		liveMapDegradedReason = degradedReason;
		staticWeightsActive = !safeOnly && !sharpOnly && !anyLiveMaps && !terms.liveTermsRequested;
		const char* mapLabel = !liveMapDegradedReason.empty()
			? "degraded live maps"
			: (anyLiveMaps ? "live e/g/m" : "static e/g/m");
		char buf[256];
		std::snprintf(buf, sizeof buf, "4K route: %s (%s, w=%.2f, %s), %dx%d -> %dx%d",
			ModeName(cfg.mode), branchLabel, static_cast<double>(effW),
			mapLabel, srcW, srcH, dstW, dstH);
		status = buf;
		if (!liveMapDegradedReason.empty())
			status += " [" + liveMapDegradedReason + "]";
		return true;
	}
}
