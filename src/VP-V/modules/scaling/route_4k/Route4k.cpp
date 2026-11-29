// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <VP-V/modules/scaling/route_4k/Route4k.h>

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/input/source_analysis/regions/MeasureDomainGlsl.h>

#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

		const char* const CROP_CLAMP_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst_img);
if (p.x < sz.x && p.y < sz.y) {
    ivec2 q = clamp(p, clamp_lo, clamp_hi);
    imageStore(dst_img, p, texelFetch(src_tex, q, 0));
}
)GLSL";

		// Audit 2026-11-28 L2: the clamp above feeds the SAMPLERS only. The bar area of the output (outside the scaled active
		// rectangle) takes the input's own bar picture (nearest input texel), so no full-texture reader sees smeared picture.
		const char* const BAR_RESTORE_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst_img);
if (p.x < sz.x && p.y < sz.y) {
    bool inside = p.x >= act_lo.x && p.y >= act_lo.y && p.x <= act_hi.x && p.y <= act_hi.y;
    vec4 o;
    if (inside) {
        o = texelFetch(scaled_tex, p, 0);
    } else {
        ivec2 osz = textureSize(orig_tex, 0);
        ivec2 q = clamp(ivec2(floor((vec2(p) + vec2(0.5)) * src_per_dst)), ivec2(0), osz - ivec2(1));
        o = texelFetch(orig_tex, q, 0);
    }
    imageStore(dst_img, p, o);
}
)GLSL";

		// The hybrid luma blend with the LIVE terms (audit H7). hb_weight is HybridBlend::WeightGlsl() (single source of truth),
		// hb_grain_slope is HybridBlend::GrainDomainGlsl(). Unclamped float output: BTB (< 0.0) and WTW (> 1.0) pass. On single-
		// plane RGB/RGBA inputs (`rgb_luma_only != 0`) the exact HybridBlend::BlendRgb luma-only law with LumaCoeff weights.
		// u = the output pixel's position over the whole plane (the route input is always the whole frame's plane), so the
		// products (at the delivered raster) are read at u x delivered.
		const char* const HYBRID_BLEND_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst_img);
if (p.x < sz.x && p.y < sz.y) {
    vec4 s = texelFetch(sharp_tex, p, 0);
    vec4 f = texelFetch(safe_tex, p, 0);
    vec2 u = (vec2(p) + vec2(0.5)) / vec2(sz);
    float ys = (rgb_luma_only != 0) ? dot(s.rgb, kw) : s.r;
    float slope = hb_grain_slope(clamp((ys - lim_off) * lim_scale, 0.0, 1.0));
    float e = 0.0;
#ifdef RT_EDGE
    {
        ivec2 esz = textureSize(edge_map, 0);
        ivec2 ep = clamp(ivec2(floor(u * vec2(esz))), ivec2(0), esz - ivec2(1));
        float grad = 0.25 * texelFetch(edge_map, ep, 0).r * edge_code_scale * slope;
        e = hb_edge_term(grad, edge_lo, edge_hi);   // HybridBlend::EdgeTermGlsl (U25: one law with the end placement)
    }
#endif
    float g = grain_floor;
#ifdef RT_GRAIN
    {
        ivec2 lsize = textureSize(grain_level, 0);
        vec2 lpos = u * delivered / max(grain_block_px, 1.0) - vec2(0.5);
        ivec2 l0 = ivec2(floor(lpos));
        vec2 lt = lpos - vec2(l0);
        float gg[4];
        for (int k = 0; k < 4; k++) {
            float nb = texelFetch(grain_level, clamp(l0 + ivec2(k & 1, k >> 1), ivec2(0), lsize - ivec2(1)), 0).x;
            gg[k] = hb_grain_block(nb, grain_lo, grain_hi, grain_floor, grain_level_scale * slope);
        }
        float gx0 = gg[0] + lt.x * (gg[1] - gg[0]);
        float gx1 = gg[2] + lt.x * (gg[3] - gg[2]);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#endif
    float m = 1.0;
#ifdef RT_MOTION
    {
        ivec2 msz = textureSize(motion_map, 0);
        vec2 mpos = u * delivered / max(mw_block_px, 1.0) - vec2(0.5);
        ivec2 m0 = ivec2(floor(mpos));
        vec2 mt = mpos - vec2(m0);
        float macc = 0.0;
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++) {
                float mwt = (x == 1 ? mt.x : 1.0 - mt.x) * (y == 1 ? mt.y : 1.0 - mt.y);
                macc += mwt * texelFetch(motion_map, clamp(m0 + ivec2(x, y), ivec2(0), msz - ivec2(1)), 0).r;
            }
        m = 1.0 - motion_strength * (1.0 - clamp(macc, 0.0, 1.0));
    }
#endif
#ifdef RT_MOTION_FLOOR
    m = motion_floor_value;
#endif
    float w = hb_weight(w_base, e, g, m, bitrate_b);
    vec4 o;
    if (rgb_luma_only != 0) {
        float yf = dot(f.rgb, kw);
        float d = (1.0 - w) * (yf - ys);
        o = vec4(s.rgb + vec3(d), s.a);
    } else {
        o = vec4(s.rgb + (1.0 - w) * (f.rgb - s.rgb), s.a);
    }
    imageStore(dst_img, p, o);
}
)GLSL";

		pl_fmt SelectBlendFormat(pl_gpu gpu, int components, bool preferFloat32, std::string& note)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			auto findFloat = [&](int bits) -> pl_fmt {
				pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, components, bits, bits, caps);
				if (!f && components == 3)
					f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, bits, bits, caps);
				return f;
			};
			if (preferFloat32)
			{
				if (pl_fmt f32 = findFloat(32))
					return f32;
				if (pl_fmt f16 = findFloat(16))
				{
					AppendNote(note, "route_4k blend: half float (32-bit float not storable)");
					return f16;
				}
				return nullptr;
			}
			if (pl_fmt f16 = findFloat(16))
			{
				AppendNote(note, "route_4k blend: half float (f16 requested)");
				return f16;
			}
			return nullptr;
		}

		bool EnsureTex(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt)
		{
			if (tex && tex->params.w == w && tex->params.h == h && tex->params.format == fmt)
				return true;
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.renderable = (fmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
			tp.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.blit_dst = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			return pl_tex_recreate(gpu, &tex, &tp);
		}

		pl_shader_desc SampledDesc(const char* name, pl_tex tex)
		{
			pl_shader_desc d{};
			d.desc.name = name;
			d.desc.type = PL_DESC_SAMPLED_TEX;
			d.binding.object = tex;
			d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			d.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			return d;
		}

		pl_shader_desc StorageDesc(const char* name, pl_tex tex)
		{
			pl_shader_desc d{};
			d.desc.name = name;
			d.desc.type = PL_DESC_STORAGE_IMG;
			d.desc.access = PL_DESC_ACCESS_WRITEONLY;
			d.binding.object = tex;
			return d;
		}

		bool RunCompute(pl_dispatch dispatch, const char* description, const char* header, const char* body,
			const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int w, int h)
		{
			pl_custom_shader cs{};
			cs.description = description;
			cs.header = header;
			cs.body = body;
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_NONE;
			cs.descriptors = desc;
			cs.num_descriptors = numDesc;
			cs.variables = vars;
			cs.num_variables = numVars;
			cs.compute = true;
			cs.compute_group_size[0] = 16;
			cs.compute_group_size[1] = 16;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &cs))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params cp{};
			cp.shader = &sh;
			cp.dispatch_size[0] = (w + 15) / 16;
			cp.dispatch_size[1] = (h + 15) / 16;
			cp.dispatch_size[2] = 1;
			if (!pl_dispatch_compute(dispatch, &cp))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			return true;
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

	uint64_t TermsPictureSequence(uint64_t runSequence, uint64_t pictureOverride)
	{
		return pictureOverride != 0 ? pictureOverride : runSequence;
	}

	int TermsEntryFor(TermsCache& cache, uint64_t pictureSequence, bool& gather)
	{
		gather = true;
		if (pictureSequence != 0)
			for (int i = 0; i < 2; ++i)
				if (cache.have[i] && cache.sequence[i] == pictureSequence)
				{
					gather = false;
					return i;
				}
		int e = !cache.have[0] ? 0 : (!cache.have[1] ? 1 : (cache.sequence[0] <= cache.sequence[1] ? 0 : 1));
		cache.sequence[e] = pictureSequence;
		cache.have[e] = pictureSequence != 0;
		return e;
	}

	const char* TermsMotionVerdict(bool vectorsRun, bool live, bool ahead, uint64_t drawnSequence, uint64_t pictureSequence,
		bool& haveLast, uint64_t& lastSequence)
	{
		if (!ahead)
		{
			const char* why = AdaptiveDownscaleStage::MotionDiscontinuity(vectorsRun, false, live, haveLast, lastSequence,
				pictureSequence);
			haveLast = true;
			lastSequence = pictureSequence;
			return why;
		}
		// The drawn frame's chain (read only; equal to the last gathered = the drawn frame already judged), then B = drawn + 1.
		const char* why = AdaptiveDownscaleStage::MotionDiscontinuity(vectorsRun, false, live, haveLast, lastSequence,
			drawnSequence);
		if (why == nullptr && pictureSequence != drawnSequence + 1)
			why = "ahead picture is not the next source frame";
		return why;
	}

	bool ParseTarget(const std::string& value, Target& target, int& w, int& h)
	{
		const std::string v = NormaliseToken(value);
		if (v == "display_fit")
		{
			target = Target::DisplayFit;
			w = h = 0;
			return true;
		}
		const size_t x = v.find('x');
		if (x == std::string::npos || x == 0 || x + 1 >= v.size())
			return false;
		for (size_t i = 0; i < v.size(); ++i)
			if (i != x && !std::isdigit(static_cast<unsigned char>(v[i])))
				return false;
		const long pw = std::strtol(v.substr(0, x).c_str(), nullptr, 10);
		const long ph = std::strtol(v.substr(x + 1).c_str(), nullptr, 10);
		if (pw <= 0 || ph <= 0 || pw > 16384 || ph > 16384)
			return false;
		target = Target::Processing;
		w = static_cast<int>(pw);
		h = static_cast<int>(ph);
		return true;
	}

	bool SameKernel(const ScalerKernels::Spec& a, const ScalerKernels::Spec& b)
	{
		if (a.kind != b.kind)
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

	void ProcessingTarget(const Config& cfg, int deliveredW, int deliveredH, int outputW, int outputH, int& targetW, int& targetH)
	{
		const int dW = deliveredW > 0 ? deliveredW : 0, dH = deliveredH > 0 ? deliveredH : 0;
		if (cfg.target == Target::Processing && cfg.rasterW > 0 && cfg.rasterH > 0 && dW > 0 && dH > 0)
		{
			const double k = (std::max)(1.0, (std::min)(static_cast<double>(cfg.rasterW) / dW, static_cast<double>(cfg.rasterH) / dH));
			targetW = static_cast<int>(std::lround(dW * k));
			targetH = static_cast<int>(std::lround(dH * k));
			return;
		}
		targetW = (std::max)(dW, outputW > 0 ? outputW : 0);
		targetH = (std::max)(dH, outputH > 0 ? outputH : 0);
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
		int targetW = 0, targetH = 0;
		ProcessingTarget(cfg, deliveredW, deliveredH, outputW, outputH, targetW, targetH);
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
		p.reason += cfg.target == Target::Processing && cfg.rasterW > 0 ? " to the processing raster" : " to the display fit";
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
				if (barTex[s][p] && gpu)
					pl_tex_destroy(gpu, &barTex[s][p]);
				barTex[s][p] = nullptr;
			}
		}
		for (pl_tex* t : { &motionMap[0], &motionMap[1], &motionState })
		{
			if (*t && gpu)
				pl_tex_destroy(gpu, t);
			*t = nullptr;
		}
		motionIndex = 0;
		motionReady = false;
		motionSequence = 0;
		termUse = TermUse();
		termNote.clear();
	}

	FallbackCatalog::Decision Module::Fallback() const
	{
		if (!error.empty())
			return FallbackCatalog::Engaged("4K route", "4K route: off (" + error + ")");
		if (!termNote.empty())
			return FallbackCatalog::Engaged("4K route", "4K route: " + termNote);
		return FallbackCatalog::Released("4K route");
	}

	bool Module::UpdateMotion(pl_gpu gpu, pl_dispatch dispatch, const Terms& t)
	{
		const int bw = t.field->params.w, bh = t.field->params.h;
		const pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
		if (!f32)
			return false;
		const bool resized = !motionMap[0] || motionMap[0]->params.w != bw || motionMap[0]->params.h != bh;
		if (!EnsureTex(gpu, motionMap[0], bw, bh, f32) || !EnsureTex(gpu, motionMap[1], bw, bh, f32))
			return false;
		if (!motionState)
		{
			// The 1x1 cut state the motion law reads (a > 1.5 = a confirmed cut); the route passes a cut as `first` instead.
			const float init[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			pl_tex_params tp{};
			tp.w = 1;
			tp.h = 1;
			tp.format = f32;
			tp.sampleable = true;
			tp.storable = true;
			tp.initial_data = init;
			motionState = pl_tex_create(gpu, &tp);
			if (!motionState)
				return false;
		}
		if (motionReady && t.sequence == motionSequence)
			return true;   // a repeat of this source frame: the map stands
		AdaptiveDownscale::MotionMapPass pass;
		pass.field = t.field;
		pass.frameTrust = t.frameTrust;
		pass.state = motionState;
		pass.mapIn = motionMap[motionIndex];
		pass.mapOut = motionMap[1 - motionIndex];
		pass.refined = t.refined;
		pass.minTrustedShare = t.minTrustedShare;
		pass.first = resized || !motionReady || t.cut || t.sequence != motionSequence + 1;
		pass.cropH = static_cast<float>(t.deliveredH > 0 ? t.deliveredH : bh * t.fieldBlockPx);
		pass.frameSeconds = t.frameSeconds;
		pass.speedLo = t.motionSpeedLo;
		pass.speedHi = t.motionSpeedHi;
		pass.motionFloor = t.motionFloor;
		pass.smoothMs = t.motionSmoothMs;
		pass.fieldBlockPx = static_cast<float>(t.fieldBlockPx > 0 ? t.fieldBlockPx : 16);
		pass.fieldVecScale = t.fieldScaleToSourcePx > 0.0f ? t.fieldScaleToSourcePx : 1.0f;
		pass.sourceCrop = { 0.0f, 0.0f, static_cast<float>(t.deliveredW), static_cast<float>(t.deliveredH) };
		if (!AdaptiveDownscale::DispatchMotionMap(dispatch, pass))
		{
			motionReady = false;
			return false;
		}
		motionIndex = 1 - motionIndex;
		motionReady = true;
		motionSequence = t.sequence;
		return true;
	}

	bool Module::RestoreBars(pl_gpu gpu, pl_dispatch dispatch, pl_tex scaled, pl_tex original, int planeIdx, int slot,
		const int activeLo[2], const int activeHi[2], const float srcPerDst[2], pl_tex& out)
	{
		std::string note;
		pl_fmt fmt = (scaled->params.format->caps & PL_FMT_CAP_STORABLE) != 0 ? scaled->params.format :
			SelectBlendFormat(gpu, scaled->params.format->num_components, true, note);
		if (!fmt || !EnsureTex(gpu, barTex[slot][planeIdx], scaled->params.w, scaled->params.h, fmt))
			return false;
		const pl_shader_desc desc[3] = { SampledDesc("scaled_tex", scaled), SampledDesc("orig_tex", original),
			StorageDesc("dst_img", barTex[slot][planeIdx]) };
		const pl_shader_var vars[3] = {
			{ pl_var_ivec2("act_lo"), activeLo, true },
			{ pl_var_ivec2("act_hi"), activeHi, true },
			{ pl_var_vec2("src_per_dst"), srcPerDst, true } };
		if (!RunCompute(dispatch, "VideoProcessor 4K route: bar restore", nullptr, BAR_RESTORE_BODY, desc, 3, vars, 3,
			scaled->params.w, scaled->params.h))
			return false;
		out = barTex[slot][planeIdx];
		return true;
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const PlanResult& plan,
		const Config& cfg, pl_frame& out, int slot, const Terms& terms)
	{
		error.clear();
		termNote.clear();
		termUse = TermUse();
		if (!plan.shouldRun)
		{
			formatNote.clear();
			status = "4K route: off (" + plan.reason + ")";
			out = source;
			return true;
		}
		auto fail = [this](const std::string& why) {
			error = why;
			termNote.clear();
			status = "4K route: off (" + why + ")";
			++failures;
			return false;
		};
		if (!gpu || !dispatch)
			return fail("no GPU or dispatch");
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

		// POD2-H3: clamp input planes to active source.crop before Lanczos/Hermite resampling
		// so letterbox/pillarbox bar borders never ring into the active picture (or vice versa).
		const float rawCx0 = (std::min)(source.crop.x0, source.crop.x1);
		const float rawCx1 = (std::max)(source.crop.x0, source.crop.x1);
		const float rawCy0 = (std::min)(source.crop.y0, source.crop.y1);
		const float rawCy1 = (std::max)(source.crop.y0, source.crop.y1);
		const bool hasActiveCrop = (rawCx1 > rawCx0) && (rawCy1 > rawCy0) &&
			(rawCx0 > 0.5f || rawCy0 > 0.5f || rawCx1 < static_cast<float>(srcW) - 0.5f || rawCy1 < static_cast<float>(srcH) - 0.5f);
		bool clamped[PL_MAX_PLANES] = {};
		auto clampPlaneToActiveCrop = [&](pl_tex inTex, int planeIdx, pl_tex& clampedOut) -> bool {
			clampedOut = inTex;
			if (!hasActiveCrop || !inTex || planeIdx < 0 || planeIdx >= PL_MAX_PLANES)
				return true;
			const int pw = inTex->params.w;
			const int ph = inTex->params.h;
			const double sx = static_cast<double>(pw) / static_cast<double>(srcW);
			const double sy = static_cast<double>(ph) / static_cast<double>(srcH);
			const int ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(static_cast<double>(rawCx0) * sx + 1e-6))));
			const int ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(static_cast<double>(rawCy0) * sy + 1e-6))));
			const int ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(static_cast<double>(rawCx1) * sx - 1e-6))));
			const int ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(static_cast<double>(rawCy1) * sy - 1e-6))));
			if (ax0 == 0 && ay0 == 0 && ax1 == pw && ay1 == ph)
				return true;
			pl_fmt cFmt = ((inTex->params.format->caps & PL_FMT_CAP_STORABLE) != 0 &&
				(inTex->params.format->caps & PL_FMT_CAP_SAMPLEABLE) != 0)
				? inTex->params.format
				: SelectBlendFormat(gpu, inTex->params.format->num_components, cfg.preferFloat32, note);
			if (!cFmt || !EnsureTex(gpu, cropClampTex[slot][planeIdx], pw, ph, cFmt))
				return false;
			const pl_shader_desc cDesc[2] = { SampledDesc("src_tex", inTex), StorageDesc("dst_img", cropClampTex[slot][planeIdx]) };
			const int clampLo[2] = { ax0, ay0 };
			const int clampHi[2] = { ax1 - 1, ay1 - 1 };
			const pl_shader_var cVars[2] = {
				{ pl_var_ivec2("clamp_lo"), clampLo, true },
				{ pl_var_ivec2("clamp_hi"), clampHi, true }
			};
			if (!RunCompute(dispatch, "VideoProcessor 4K route: active crop edge clamp", nullptr, CROP_CLAMP_BODY, cDesc, 2,
				cVars, 2, pw, ph))
				return false;
			clampedOut = cropClampTex[slot][planeIdx];
			clamped[planeIdx] = true;
			return true;
		};
		// L2: the bar area of an output plane from the input plane (only when that plane's sampling was clamped).
		auto restoreBars = [&](pl_tex scaledTex, pl_tex inTex, int planeIdx, pl_tex& outTex) -> bool {
			outTex = scaledTex;
			if (!clamped[planeIdx])
				return true;
			const double sx = static_cast<double>(inTex->params.w) / static_cast<double>(srcW);
			const double sy = static_cast<double>(inTex->params.h) / static_cast<double>(srcH);
			const double ox = static_cast<double>(scaledTex->params.w) / static_cast<double>(inTex->params.w);
			const double oy = static_cast<double>(scaledTex->params.h) / static_cast<double>(inTex->params.h);
			const int lo[2] = { static_cast<int>(std::floor(rawCx0 * sx * ox + 1e-6)), static_cast<int>(std::floor(rawCy0 * sy * oy + 1e-6)) };
			const int hi[2] = { static_cast<int>(std::ceil(rawCx1 * sx * ox - 1e-6)) - 1, static_cast<int>(std::ceil(rawCy1 * sy * oy - 1e-6)) - 1 };
			const float spd[2] = { static_cast<float>(1.0 / ox), static_cast<float>(1.0 / oy) };
			return RestoreBars(gpu, dispatch, scaledTex, inTex, planeIdx, slot, lo, hi, spd, outTex);
		};

		// Plane 0 (luma / RGB): the one-axis faithful 1-D form, the sharp branch alone (no edge map / same kernels), or the
		// HybridBlend of both with the live terms.
		const bool sameBranch = SameKernel(cfg.sharpFilter, cfg.safeFilter) &&
			std::fabs(cfg.sharpAntiring - cfg.safeAntiring) < 1e-6f;
		const bool edgeAvailable = terms.edgeMap != nullptr;
		const bool sharpOnly = plan.oneAxis || sameBranch || !edgeAvailable;
		if (!plan.oneAxis && !sameBranch && !edgeAvailable)
			AppendNote(termNote, "no edge map: sharp branch alone (" + (terms.edgeCause.empty() ? std::string("not supplied") : terms.edgeCause) + ")");
		pl_tex lumaSampleTex = lumaIn;
		if (!clampPlaneToActiveCrop(lumaIn, 0, lumaSampleTex))
			return fail("active crop edge clamp failed for plane 0");
		const ScalerPass::Source lumaSrc = {
			lumaSampleTex, 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH)
		};

		pl_tex lumaOut = nullptr;
		const char* branchLabel = "blend";
		if (sharpOnly)
		{
			// One axis (M6, doc 115 C32): the faithful 1-D kernel = the sharp kernel with its anti-ringing on the scaled axis.
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter;
			st.axis = axisFor(st.filter, srcW, srcH, dstW, dstH);
			st.plane = ScalerPass::Plane::Luma;
			st.precision = prec;
			st.order = ScalerPass::Order::AcrossFirst;
			st.antiring = cfg.sharpAntiring;
			if (!sharpPass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, st, lumaOut, slot))
				return fail("sharp luma pass failed: " + sharpPass.LastError());
			AppendNote(note, sharpPass.Note());
			branchLabel = plan.oneAxis ? "one-axis faithful 1-D" : "sharp";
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
			pl_tex safeTex = nullptr;
			if (!safePass.Apply(gpu, dispatch, lumaSrc, dstW, dstH, safeSt, safeTex, slot))
				return fail("safe luma pass failed: " + safePass.LastError());
			AppendNote(note, safePass.Note());

			pl_fmt blendFmt = SelectBlendFormat(gpu, lumaIn->params.format->num_components, cfg.preferFloat32, note);
			if (!blendFmt)
				return fail("no storable float format for hybrid blend");
			if (!EnsureTex(gpu, blendTex[slot], dstW, dstH, blendFmt))
				return fail("hybrid blend texture allocation failed");

			// The motion term (owner OD 2026-11-23: on everywhere along the strength continuum; strength 0 = the standard blend).
			const float strength = HybridBlend::SanitizeUnit(terms.motionStrength);
			bool useMotion = false, motionFloor = false;
			if (strength > 0.0f)
			{
				if (terms.vectorsValid && terms.field && terms.frameTrust && terms.frameSeconds > 0.0f && UpdateMotion(gpu, dispatch, terms))
					useMotion = true;
				else
				{
					motionFloor = true;
					motionReady = false;
					AppendNote(termNote, "motion: no vectors (alias-safe weight) (" +
						(!terms.motionCause.empty() ? terms.motionCause :
							(terms.frameSeconds > 0.0f ? std::string("motion map not built") : std::string("source frame rate unknown"))) + ")");
				}
			}
			const bool useGrain = terms.grainLevel != nullptr;
			if (!useGrain)
				AppendNote(termNote, "no grain level: grain floor (alias-safe weight) (" +
					(terms.grainCause.empty() ? std::string("not supplied") : terms.grainCause) + ")");

			// W23-NEON-M4: never classify single-plane packed YCbCr (e.g. AYUV/Y410) as RGB.
			const int rgbLumaOnly = (lumaIn->params.format->num_components >= 3 &&
				(source.repr.sys == PL_COLOR_SYSTEM_RGB ||
					(source.num_planes == 1 && source.repr.sys == PL_COLOR_SYSTEM_UNKNOWN))) ? 1 : 0;
			double kwD[3] = {};
			LumaCoeff::ForSystem(source.repr.sys, source.color.primaries, kwD);
			const float kw[3] = { static_cast<float>(kwD[0]), static_cast<float>(kwD[1]), static_cast<float>(kwD[2]) };
			// H1 at the entrance: the planes are source codes. SDR codes are the thresholds' own domain (slope 1); PQ / HLG planes
			// convert per pixel (mode 2: the code itself is the transfer's input). Limited range: the code relative to black/white.
			const bool hdr = source.color.transfer == PL_COLOR_TRC_PQ || source.color.transfer == PL_COLOR_TRC_HLG;
			const float gdMode = hdr ? 2.0f : 0.0f;
			const AdaptiveDownscale::GuardTransferParams gt = AdaptiveDownscale::GuardTransfer(source.color);
			const bool limited = source.repr.levels == PL_COLOR_LEVELS_LIMITED && rgbLumaOnly == 0;
			const float limOff = limited ? 16.0f / 255.0f : 0.0f;
			const float limScale = limited ? 255.0f / 219.0f : 1.0f;
			termUse.domainConverted = hdr;
			const float edgeCodeScale = edgeAvailable ? static_cast<float>(255.0 / 1023.0 *
				std::sqrt((static_cast<double>(terms.edgeMap->params.w) / srcW) * (static_cast<double>(terms.edgeMap->params.h) / srcH))) : 1.0f;
			const float wBase = HybridBlend::SanitizeUnit(cfg.wBase);
			const float bitrateB = HybridBlend::SanitizeUnit(terms.bitrate);
			const float delivered[2] = { static_cast<float>(terms.deliveredW > 0 ? terms.deliveredW : srcW),
				static_cast<float>(terms.deliveredH > 0 ? terms.deliveredH : srcH) };
			const float grainLevelScale = AdaptiveDownscale::GrainLevelEnergyScale(terms.grainCodeToEightBit);
			const float grainBlockPx = static_cast<float>(terms.grainBlockPx > 0 ? terms.grainBlockPx : 16);
			const float mwBlockPx = static_cast<float>(terms.fieldBlockPx > 0 ? terms.fieldBlockPx : 16);
			const float motionFloorValue = HybridBlend::MotionTerm(false, 1.0f, terms.motionFloor, strength);

			std::vector<pl_shader_desc> desc = { SampledDesc("sharp_tex", sharpTex), SampledDesc("safe_tex", safeTex),
				StorageDesc("dst_img", blendTex[slot]) };
			if (edgeAvailable) desc.push_back(SampledDesc("edge_map", terms.edgeMap));
			if (useGrain) desc.push_back(SampledDesc("grain_level", terms.grainLevel));
			if (useMotion) desc.push_back(SampledDesc("motion_map", motionMap[motionIndex]));
			std::vector<pl_shader_var> vars = {
				{ pl_var_float("w_base"), &wBase, true },
				{ pl_var_float("bitrate_b"), &bitrateB, true },
				{ pl_var_vec3("kw"), kw, true },
				{ pl_var_int("rgb_luma_only"), &rgbLumaOnly, true },
				{ pl_var_float("grain_floor"), &terms.grainFloor, true },
				{ pl_var_vec2("delivered"), delivered, true },
				{ pl_var_float("lim_off"), &limOff, true },
				{ pl_var_float("lim_scale"), &limScale, true },
				{ pl_var_float("gd_mode"), &gdMode, true },
				{ pl_var_float("gd_trc"), &gt.mode, true },
				{ pl_var_float("gd_a"), &gt.a, true },
				{ pl_var_float("gd_b"), &gt.b, true },
				{ pl_var_float("gd_g"), &gt.g, true } };
			if (edgeAvailable)
			{
				vars.push_back({ pl_var_float("edge_lo"), &terms.edgeLo, true });
				vars.push_back({ pl_var_float("edge_hi"), &terms.edgeHi, true });
				vars.push_back({ pl_var_float("edge_code_scale"), &edgeCodeScale, true });
			}
			if (useGrain)
			{
				vars.push_back({ pl_var_float("grain_lo"), &terms.grainLo, true });
				vars.push_back({ pl_var_float("grain_hi"), &terms.grainHi, true });
				vars.push_back({ pl_var_float("grain_level_scale"), &grainLevelScale, true });
				vars.push_back({ pl_var_float("grain_block_px"), &grainBlockPx, true });
			}
			if (useMotion)
			{
				vars.push_back({ pl_var_float("mw_block_px"), &mwBlockPx, true });
				vars.push_back({ pl_var_float("motion_strength"), &strength, true });
			}
			if (motionFloor)
				vars.push_back({ pl_var_float("motion_floor_value"), &motionFloorValue, true });
			const std::string header = std::string(HybridBlend::WeightGlsl()) + HybridBlend::EdgeTermGlsl() + VpMeasure::TransferGlsl("gd") + HybridBlend::GrainDomainGlsl() + HybridBlend::GrainTermGlsl() +
				(edgeAvailable ? "#define RT_EDGE 1\n" : "") + (useGrain ? "#define RT_GRAIN 1\n" : "") +
				(useMotion ? "#define RT_MOTION 1\n" : "") + (motionFloor ? "#define RT_MOTION_FLOOR 1\n" : "");
			if (!RunCompute(dispatch, "VideoProcessor 4K route: hybrid luma blend", header.c_str(), HYBRID_BLEND_BODY,
				desc.data(), static_cast<int>(desc.size()), vars.data(), static_cast<int>(vars.size()), dstW, dstH))
				return fail("hybrid blend compute dispatch failed");
			lumaOut = blendTex[slot];
			termUse.edge = edgeAvailable;
			termUse.grain = useGrain;
			termUse.motion = useMotion;
			termUse.motionFloor = motionFloor;
			termUse.refined = useMotion && terms.refined != nullptr;
			if (useMotion && !terms.refined)
				AppendNote(note, "motion: P3 confidence only (refined field not published)");
		}
		pl_tex lumaFinal = lumaOut;
		if (!restoreBars(lumaOut, lumaIn, 0, lumaFinal))
			return fail("bar restore failed for plane 0");
		result.planes[0].texture = lumaFinal;

		// Chroma planes (plane > 0): preserve subsampling ratios and scale via the Catmull-Rom ScalerPass (H2: the N6 standard
		// chroma, never the sharp branch; the coded-grid chroma slot runs before this stage).
		for (int plane = 1; plane < source.num_planes; ++plane)
		{
			const pl_tex cIn = source.planes[plane].texture;
			if (!cIn || !cIn->params.sampleable || !cIn->params.format ||
				cIn->params.w <= 0 || cIn->params.h <= 0)
				return fail("plane " + std::to_string(plane) + " is not sampleable");

			// L3: the chroma plane size follows libplacebo's plane-dimension mapping (dst / cw); an odd product leaves a sub-
			// texel phase error bounded by 0.5 / fx chroma texels over the plane (Route4kCpuTests.ChromaSitingErrorBoundedAtOddRatio).
			const int cw = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(cIn->params.w) * fx)));
			const int ch = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(cIn->params.h) * fy)));
			pl_tex cSampleTex = cIn;
			if (!clampPlaneToActiveCrop(cIn, plane, cSampleTex))
				return fail("active crop edge clamp failed for plane " + std::to_string(plane));
			// W23-NEON-H4: sample the full input chroma span [0, cInW] x [0, cInH] -> [0, cw] x [0, ch] so
			// output chroma matches libplacebo's plane-dimension mapping (dstW/cw, dstH/ch) + ShiftAfterResample
			// with zero progressive drift when cInW * fx is non-integer.
			const ScalerPass::Source cSrc = {
				cSampleTex, 0.0f, 0.0f,
				static_cast<float>(cIn->params.w),
				static_cast<float>(cIn->params.h)
			};
			ScalerPass::Settings cs;
			cs.filter = ChromaFilter();
			cs.axis = axisFor(cs.filter, cIn->params.w, cIn->params.h, cw, ch);
			cs.plane = ScalerPass::Plane::Chroma;
			cs.precision = prec;
			cs.order = ScalerPass::Order::AcrossFirst;
			cs.antiring = 0.0f;

			pl_tex cOut = nullptr;
			if (!chromaPasses[plane].Apply(gpu, dispatch, cSrc, cw, ch, cs, cOut, slot))
				return fail("chroma plane " + std::to_string(plane) + " failed: " + chromaPasses[plane].LastError());
			AppendNote(note, chromaPasses[plane].Note());
			pl_tex cFinal = cOut;
			if (!restoreBars(cOut, cIn, plane, cFinal))
				return fail("bar restore failed for plane " + std::to_string(plane));
			result.planes[plane].texture = cFinal;
		}

		// Update chroma siting shifts and crop for the resampled raster.
		for (int plane = 0; plane < result.num_planes; ++plane)
		{
			result.planes[plane].shift_x = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_x, fx);
			result.planes[plane].shift_y = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_y, fy);
		}
		result.crop.x0 = static_cast<float>(source.crop.x0 * fx);
		result.crop.y0 = static_cast<float>(source.crop.y0 * fy);
		result.crop.x1 = static_cast<float>(source.crop.x1 * fx);
		result.crop.y1 = static_cast<float>(source.crop.y1 * fy);

		out = result;
		formatNote = note;
		char buf[320];
		std::snprintf(buf, sizeof buf, "4K route: %s (%s; terms e%s g%s m%s), %dx%d -> %dx%d",
			ModeName(cfg.mode), branchLabel, termUse.edge ? "+" : "-", termUse.grain ? "+" : "-",
			termUse.motion ? "+" : (termUse.motionFloor ? "floor" : "-"), srcW, srcH, dstW, dstH);
		status = buf;
		return true;
	}
}
