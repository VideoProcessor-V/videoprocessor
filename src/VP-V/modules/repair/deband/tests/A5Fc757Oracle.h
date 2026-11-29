// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// A5 (W6 fix round, repair HIGH-1): TEST-ONLY ORACLE of the debander's grain-split law as it was at fc757b1bc (W1),
// before W23-B3 M2#6 (ba00074f7) moved the split base to the shared P10 product. The GLSL bodies and helpers in the
// anonymous namespace are copied verbatim from `git show fc757b1bc:src/VP-V/modules/repair/deband/VpDebander.cpp`
// (lines 18-280; generator D:\codex\reviews-scratch\w6-fix\a5-gen-oracle.py). Oracle::Apply is that file's
// Module::Apply (lines 386-679) reduced to the default guard (grainGuard + grainSplit) without a field (no hold, no
// vector grain veto, no spatial veto). The product never uses it: it only measures how far the W6 debander's own
// fallback (memo absent, arm L0 of the A5 evaluation) is from the W1 law. The product keeps ONE debander
// (VpDebander::Module); this is the reference a measurement compares against.
#pragma once
#include <vprenderer/GrainPreserve.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace A5Fc757Oracle
{
	namespace
	{
		// One invocation per plane pixel. `src` is sampled bilinearly (a texel
		// centre reads the texel itself); four samples at a fixed random angle
		// and distance (a hash of the position); the mean replaces the pixel by
		// the soft decision w (1 at 0.6 x threshold, 0 at the threshold).
		const char* const BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    vec2 inv = 1.0 / vec2(textureSize(src, 0));
    vec2 pos = vec2(p) + vec2(0.5);
    vec4 c = texture(src, pos * inv);
    uint h = uint(p.x) * 1973u + uint(p.y) * 9277u + 26699u;
    h = (h ^ (h >> 13u)) * 1540483477u;
    h ^= h >> 15u;
    float r1 = float(h & 65535u) / 65535.0;
    float r2 = float(h >> 16u) / 65535.0;
    float d = mix(1.0, radius, r1);
    vec2 o = vec2(cos(r2 * 6.2831853), sin(r2 * 6.2831853)) * d;
    vec2 q = vec2(-o.y, o.x);
#ifdef SPLIT
    // deband_vp_grain_guard split (GrainPreserve::kSplit*): the low band (half
    // resolution, bilinear at pos / 2) is debanded, the residual c - low passes. The
    // ring mean is the low band's; the pixel's own low band gets back its step part:
    // the residual averaged along the contour (the structure tensor's direction),
    // weighted by the contour's coherence and the residual's consistency along it.
    vec2 linv = 0.5 / vec2(textureSize(split_low, 0));
    vec4 lowc = texture(split_low, pos * linv);
    vec4 avg = 0.25 * (texture(split_low, (pos + o) * linv) + texture(split_low, (pos - o) * linv) +
                       texture(split_low, (pos + q) * linv) + texture(split_low, (pos - q) * linv));
    vec4 J = texture(split_tensor, pos / tensor_px / vec2(textureSize(split_tensor, 0)));
    float jd = J.x - J.z;
    float coh = sqrt(jd * jd + 4.0 * J.y * J.y) / (J.x + J.z + coh_eps);
    float theta = (abs(jd) + abs(J.y) > 0.0) ? 0.5 * atan(2.0 * J.y, jd) : 0.0;
    vec2 along = vec2(-sin(theta), cos(theta)) * along_step;
    vec4 ra = vec4(0.0), ra2 = vec4(0.0);
    for (int k = -ALONG_N; k <= ALONG_N; k++) {
        vec2 sp = pos + float(k) * along;
        vec4 rv = texture(src, sp * inv) - texture(split_low, sp * linv);
        ra += along_w(k) * rv;
        ra2 += along_w(k) * rv * rv;
    }
    // The mean's significance: |mean| over its standard error (GrainPreserve::SplitConsistency).
    vec4 rho = abs(ra) / sqrt(max(ra2 - ra * ra, vec4(0.0)) * along_inv_neff + rho_eps);
    vec4 base = lowc + ra * (smoothstep(coh_lo, coh_hi, coh) * smoothstep(rho_lo, rho_hi, rho));
    vec4 diff = abs(base - avg);
#else
    vec4 avg = 0.25 * (texture(src, (pos + o) * inv) + texture(src, (pos - o) * inv) +
                       texture(src, (pos + q) * inv) + texture(src, (pos - q) * inv));
    vec4 diff = abs(c - avg);
#endif
    float m = diff.x;
#if NCOMP > 1
    m = max(m, diff.y);
#endif
#if NCOMP > 2
    m = max(m, diff.z);
#endif
    float w = 1.0 - smoothstep(0.6 * thr, thr, m);
#if defined(HOLD) || defined(GRAIN)
    // The plane position in the de-judder field's source pixels.
    vec2 lp = pos * to_field;
    ivec2 fs = textureSize(field, 0);
    vec4 f = texelFetch(field, clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1)), 0);
#endif
#ifdef GRAIN
    if (f.z > 0.5) {
        ivec2 gs = textureSize(grain, 0);
        float g = texelFetch(grain, clamp(ivec2(floor(lp / 16.0)), ivec2(0), gs - ivec2(1)), 0).r;
        if (g > grain_codes) w = 0.0;   // texture or grain: never blurred
    }
#endif
#ifdef HOLD
    // Held only inside this frame's own blur band (below the threshold): the
    // hold steadies the near-threshold decisions that flicker, and never
    // blurs a pixel this frame sees as texture (block vectors are not
    // pixel-exact in fine grain).
    if (f.z > 0.5 && m < thr) {
        // The previous frame's weight where this content was (constant motion).
        vec2 prev = (lp - f.xy) / to_field;
        float wp = texture(prev_w, prev / vec2(textureSize(prev_w, 0))).r;
        w = mix(wp, w, hold_alpha);
    }
#endif
#ifdef SPATIAL_GUARD
    // deband_vp_grain_guard (owner 2026-10-17): this frame's own grain estimate, no
    // vectors needed - the share of busy pixels per 16x16 block (the regions busy share:
    // Laplacian above bz_lap or a local extremum; a band is flat but for its edges, grain is busy
    // everywhere), bilinear between block centres; blur vetoed from veto_lo to veto_hi.
    {
        float share = texture(grain_spatial, pos / 16.0 / vec2(textureSize(grain_spatial, 0))).r;
        w *= 1.0 - smoothstep(veto_lo, veto_hi, share);
    }
#endif
#ifdef SPLIT
    imageStore(dst, p, c + w * (avg - base));
#else
    imageStore(dst, p, mix(c, avg, w));
#endif
    if (write_w != 0)
        imageStore(w_out, p, vec4(w, 0.0, 0.0, 1.0));
}
)GLSL";

		// The spatial grain estimate per 16x16 block (one workgroup) is the owner's busy share
		// (input.source_analysis/regions, RegionEvidence::BusyShareHeaderGlsl / BusyShareBodyGlsl,
		// CPU oracle BusyEdge::BusyShare): the share of the block's busy pixels, Laplacian
		// |4c - n - s - e - w| (largest channel) above bz_lap, or a strict local extremum along x,
		// y or a diagonal by more than bz_ext on both sides (GrainPreserve::GuardLaplacianCodes /
		// GuardExtremumCodes; a quantised smooth gradient is monotone along every line: never).
		// The guard reads the debander's own input planes (any depth, float or a shifted
		// container), so the taps stay in the plane's normalised units (bz_scale 1) and the
		// thresholds are passed in those units: the comparisons are the ones the private copy made.

		// deband_vp_grain_guard split: the low band at half resolution (GrainPreserve, as
		// the interpolator's): a 2x2 box average, then the separable Gaussian (gp_w).
		const char* const SPLIT_HALF_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    ivec2 p = q * 2;
    vec4 acc = texelFetch(src, clamp(p, ivec2(0), hi), 0) + texelFetch(src, clamp(p + ivec2(1, 0), ivec2(0), hi), 0) +
               texelFetch(src, clamp(p + ivec2(0, 1), ivec2(0), hi), 0) + texelFetch(src, clamp(p + ivec2(1, 1), ivec2(0), hi), 0);
    imageStore(dst, q, 0.25 * acc);
}
)GLSL";
		const char* const SPLIT_H_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    vec4 acc = vec4(0.0);
    for (int i = -GP_R; i <= GP_R; i++)
        acc += gp_w(i) * texelFetch(src, clamp(q + ivec2(i, 0), ivec2(0), hi), 0);
    imageStore(dst, q, acc);
}
)GLSL";
		const char* const SPLIT_V_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    vec4 acc = vec4(0.0);
    for (int i = -GP_R; i <= GP_R; i++)
        acc += gp_w(i) * texelFetch(src, clamp(q + ivec2(0, i), ivec2(0), hi), 0);
    imageStore(dst, q, acc);
}
)GLSL";
		// The structure tensor of the low band per TB x TB block of its (half-resolution)
		// pixels: the mean of (gx^2, gx gy, gy^2), central differences, summed over the
		// plane's components, in codes^2 (code_scale = 1 / one code).
		const char* const SPLIT_TENSOR_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (b.x < size.x && b.y < size.y) {
    ivec2 hi = textureSize(src, 0) - ivec2(1);
    vec4 mask = vec4(1.0, NCOMP > 1 ? 1.0 : 0.0, NCOMP > 2 ? 1.0 : 0.0, 0.0);
    vec3 acc = vec3(0.0);
    float n = 0.0;
    for (int j = 0; j < TB; j++)
        for (int i = 0; i < TB; i++) {
            ivec2 q = b * TB + ivec2(i, j);
            if (q.x > hi.x || q.y > hi.y)
                continue;
            vec4 gx = 0.5 * code_scale * mask * (texelFetch(src, clamp(q + ivec2(1, 0), ivec2(0), hi), 0) - texelFetch(src, clamp(q - ivec2(1, 0), ivec2(0), hi), 0));
            vec4 gy = 0.5 * code_scale * mask * (texelFetch(src, clamp(q + ivec2(0, 1), ivec2(0), hi), 0) - texelFetch(src, clamp(q - ivec2(0, 1), ivec2(0), hi), 0));
            acc += vec3(dot(gx, gx), dot(gx, gy), dot(gy, gy));
            n += 1.0;
        }
    imageStore(dst, b, vec4(acc / max(n, 1.0), 1.0));
}
)GLSL";

		pl_fmt FloatFormat(pl_gpu gpu, int components, bool linear)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | (linear ? PL_FMT_CAP_LINEAR : 0));
			for (int n = (std::max)(1, components); n <= 4; ++n)
				if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, n, 32, 32, caps))
					return f;
			for (int n = (std::max)(1, components); n <= 4; ++n)
				if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, n, 16, 16, caps))
					return f;
			return nullptr;
		}

		bool Pass(pl_dispatch dispatch, const char* description, const std::string& header, const char* body,
			const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY)
		{
			pl_custom_shader custom{};
			custom.description = description;
			custom.header = header.c_str();
			custom.body = body;
			custom.input = PL_SHADER_SIG_NONE;
			custom.output = PL_SHADER_SIG_NONE;
			custom.descriptors = desc;
			custom.num_descriptors = numDesc;
			custom.variables = vars;
			custom.num_variables = numVars;
			custom.compute = true;
			custom.compute_group_size[0] = 16;
			custom.compute_group_size[1] = 16;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &custom))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params compute{};
			compute.shader = &sh;
			compute.dispatch_size[0] = groupsX;
			compute.dispatch_size[1] = groupsY;
			compute.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &compute);
		}

		// along_w(k), k in -ALONG_N..ALONG_N: GrainPreserve::SplitAlongWeight.
		std::string AlongWeightsGlsl()
		{
			const int n = GrainPreserve::kSplitAlongTaps;
			const std::string taps = std::to_string(2 * n + 1);
			std::string s = "#define ALONG_N " + std::to_string(n) + "\nfloat along_w(int k)\n{\n    float w[" + taps + "] = float[" + taps + "](";
			for (int k = -n; k <= n; ++k)
			{
				char number[32];
				snprintf(number, sizeof(number), "%.9g", GrainPreserve::SplitAlongWeight(k));
				s += number;
				if (k < n)
					s += ", ";
			}
			return s + ");\n    return w[k + ALONG_N];\n}\n";
		}

		pl_shader_desc Sampled(const char* name, pl_tex tex, bool linear)
		{
			pl_shader_desc d{};
			d.desc.name = name;
			d.desc.type = PL_DESC_SAMPLED_TEX;
			d.binding.object = tex;
			d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			d.binding.sample_mode = linear ? PL_TEX_SAMPLE_LINEAR : PL_TEX_SAMPLE_NEAREST;
			return d;
		}

		pl_shader_desc Storage(const char* name, pl_tex tex)
		{
			pl_shader_desc d{};
			d.desc.name = name;
			d.desc.type = PL_DESC_STORAGE_IMG;
			d.desc.access = PL_DESC_ACCESS_WRITEONLY;
			d.binding.object = tex;
			return d;
		}

		pl_fmt StorableLike(pl_gpu gpu, pl_fmt like)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
			// At least 16 bits: an 8-bit output would round the debanded gradient back onto its
			// band steps (audit 2026-10-16).
			if (like && (like->caps & caps) == caps && like->component_depth[0] >= 16) return like;
			const int n = like ? like->num_components : 1;
			pl_fmt f = pl_find_fmt(gpu, PL_FMT_UNORM, n, 16, 16, caps);
			return f ? f : pl_find_fmt(gpu, PL_FMT_FLOAT, n, 16, 16, caps);
		}
	}

	// The fc757b1bc split law on one frame (default guard, no field). Textures are owned here; Release frees them.
	struct Oracle
	{
		pl_tex out[PL_MAX_PLANES] = {}, half[PL_MAX_PLANES] = {}, tmp[PL_MAX_PLANES] = {}, low[PL_MAX_PLANES] = {}, tensor[PL_MAX_PLANES] = {};
		pl_tex weightDummy = nullptr;
		std::string error;

		void Release(pl_gpu gpu)
		{
			for (int p = 0; p < PL_MAX_PLANES; ++p)
				for (pl_tex* t : { &out[p], &half[p], &tmp[p], &low[p], &tensor[p] })
					if (*t) pl_tex_destroy(gpu, t);
			if (weightDummy) pl_tex_destroy(gpu, &weightDummy);
		}

		// fc757b1bc Module::SplitLowBand (lines 339-383); blit_src added so the test can read the low band back.
		bool SplitLowBand(pl_gpu gpu, pl_dispatch dispatch, pl_tex in, int plane, int ncomp, double scale, double codeUnit)
		{
			const int hw = (in->params.w + 1) / 2, hh = (in->params.h + 1) / 2;
			const int n = in->params.format->num_components;
			const int tb = GrainPreserve::SplitTensorHalfBlock(scale);
			const int tw = (hw + tb - 1) / tb, th = (hh + tb - 1) / tb;
			auto ensure = [&](pl_tex& tex, int w, int h, pl_fmt fmt) {
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = fmt; tp.sampleable = true; tp.storable = true;
				tp.blit_src = fmt && (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
				return fmt && pl_tex_recreate(gpu, &tex, &tp);
			};
			if (!ensure(half[plane], hw, hh, FloatFormat(gpu, n, false)) || !ensure(tmp[plane], hw, hh, FloatFormat(gpu, n, false)) ||
				!ensure(low[plane], hw, hh, FloatFormat(gpu, n, true)) || !ensure(tensor[plane], tw, th, FloatFormat(gpu, 4, true)))
			{
				error = "oracle: no float texture for the grain split";
				return false;
			}
			const int gx = (hw + 15) / 16, gy = (hh + 15) / 16;
			const std::string weights = GrainPreserve::LowWeightsGlsl(GrainPreserve::kSplitSigma * scale);
			const pl_shader_desc dh[2] = { Sampled("src", in, false), Storage("dst", half[plane]) };
			const pl_shader_desc dx[2] = { Sampled("src", half[plane], false), Storage("dst", tmp[plane]) };
			const pl_shader_desc dy[2] = { Sampled("src", tmp[plane], false), Storage("dst", low[plane]) };
			const pl_shader_desc dt[2] = { Sampled("src", low[plane], false), Storage("dst", tensor[plane]) };
			const float codeScale = static_cast<float>(1.0 / codeUnit);
			const pl_shader_var vt[1] = { { pl_var_float("code_scale"), &codeScale, true } };
			const std::string tensorHeader = "#define NCOMP " + std::to_string(ncomp) + "\n#define TB " + std::to_string(tb) + "\n";
			if (!Pass(dispatch, "A5 oracle fc757b1bc: split (half)", std::string(), SPLIT_HALF_BODY, dh, 2, nullptr, 0, gx, gy) ||
				!Pass(dispatch, "A5 oracle fc757b1bc: split (across)", weights, SPLIT_H_BODY, dx, 2, nullptr, 0, gx, gy) ||
				!Pass(dispatch, "A5 oracle fc757b1bc: split (down)", weights, SPLIT_V_BODY, dy, 2, nullptr, 0, gx, gy) ||
				!Pass(dispatch, "A5 oracle fc757b1bc: split (contours)", tensorHeader, SPLIT_TENSOR_BODY, dt, 2, vt, 1, (tw + 15) / 16, (th + 15) / 16))
			{
				error = "oracle: the grain split passes failed";
				return false;
			}
			return true;
		}

		// fc757b1bc Module::Apply (lines 386-679), default guard (split), no field (no hold, weights not written).
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, double thresholdCodes, int colorDepth, double radiusScale)
		{
			error.clear();
			const pl_tex luma = source.planes[0].texture;
			if (!gpu || !dispatch || !luma || !(thresholdCodes > 0.0)) { error = "oracle: nothing to deband"; return false; }
			const int sampleDepth = source.repr.bits.sample_depth > 0 ? source.repr.bits.sample_depth : luma->params.format->component_depth[0];
			const double codeUnit = luma->params.format->type == PL_FMT_FLOAT ?
				1.0 / (std::pow(2.0, colorDepth) - 1.0) :
				std::pow(2.0, source.repr.bits.bit_shift) / (std::pow(2.0, sampleDepth) - 1.0);
			const float thr = static_cast<float>(thresholdCodes * codeUnit);
			if (!weightDummy)
			{
				pl_tex_params dp{};
				dp.w = 1; dp.h = 1; dp.format = StorableLike(gpu, pl_find_named_fmt(gpu, "r32f")); dp.storable = true;
				if (!dp.format || !pl_tex_recreate(gpu, &weightDummy, &dp)) { error = "oracle: no dummy weight texture"; return false; }
			}
			for (int plane = 0; plane < source.num_planes; ++plane)
			{
				const pl_tex in = source.planes[plane].texture;
				const int w = in->params.w, h = in->params.h;
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = StorableLike(gpu, in->params.format); tp.sampleable = true; tp.storable = true; tp.blit_src = true;
				if (!tp.format || !pl_tex_recreate(gpu, &out[plane], &tp)) { error = "oracle: no storable texture"; return false; }
				const float radius = static_cast<float>((std::max)(2.0, (std::min)(64.0, 16.0 * radiusScale * h / (std::max)(1, luma->params.h))));
				const int ncomp = (std::max)(1, (std::min)(3, source.planes[plane].components));
				const double planeLines = 1080.0 * radiusScale * h / (std::max)(1, luma->params.h);
				const double splitScale = GrainPreserve::GrainScale(planeLines);
				const float tensorPx = static_cast<float>(2 * GrainPreserve::SplitTensorHalfBlock(splitScale));
				const float alongStep = static_cast<float>(GrainPreserve::kSplitAlongStep * splitScale);
				const float cohEps = static_cast<float>(GrainPreserve::kSplitTensorEps);
				const float rhoEps = static_cast<float>(1e-12 * codeUnit * codeUnit);
				const float cohLo = static_cast<float>(GrainPreserve::kSplitCoherenceLo), cohHi = static_cast<float>(GrainPreserve::kSplitCoherenceHi);
				const float rhoLo = static_cast<float>(GrainPreserve::kSplitConsistencyLo), rhoHi = static_cast<float>(GrainPreserve::kSplitConsistencyHi);
				const float alongInvNeff = static_cast<float>(GrainPreserve::SplitAlongInvNeff());
				if (!SplitLowBand(gpu, dispatch, in, plane, ncomp, splitScale, codeUnit))
					return false;
				pl_shader_desc d[5];
				int nd = 0;
				d[nd++] = Sampled("src", in, true);
				d[nd++] = Storage("dst", out[plane]);
				d[nd++] = Storage("w_out", weightDummy);
				d[nd++] = Sampled("split_low", low[plane], true);
				d[nd++] = Sampled("split_tensor", tensor[plane], true);
				const int writeW = 0;
				pl_shader_var v[12];
				int nv = 0;
				v[nv++] = { pl_var_float("thr"), &thr, true };
				v[nv++] = { pl_var_float("radius"), &radius, true };
				v[nv++] = { pl_var_int("write_w"), &writeW, true };
				v[nv++] = { pl_var_float("tensor_px"), &tensorPx, true };
				v[nv++] = { pl_var_float("along_step"), &alongStep, true };
				v[nv++] = { pl_var_float("coh_eps"), &cohEps, true };
				v[nv++] = { pl_var_float("rho_eps"), &rhoEps, true };
				v[nv++] = { pl_var_float("coh_lo"), &cohLo, true };
				v[nv++] = { pl_var_float("coh_hi"), &cohHi, true };
				v[nv++] = { pl_var_float("rho_lo"), &rhoLo, true };
				v[nv++] = { pl_var_float("rho_hi"), &rhoHi, true };
				v[nv++] = { pl_var_float("along_inv_neff"), &alongInvNeff, true };
				const std::string header = "#define NCOMP " + std::to_string(ncomp) + "\n#define SPLIT 1\n" + AlongWeightsGlsl();
				pl_custom_shader custom{};
				custom.description = "A5 oracle fc757b1bc: deband, grain split";
				custom.header = header.c_str();
				custom.body = BODY;
				custom.input = PL_SHADER_SIG_NONE;
				custom.output = PL_SHADER_SIG_NONE;
				custom.descriptors = d;
				custom.num_descriptors = nd;
				custom.variables = v;
				custom.num_variables = nv;
				custom.compute = true;
				custom.compute_group_size[0] = 16;
				custom.compute_group_size[1] = 16;
				pl_shader sh = pl_dispatch_begin(dispatch);
				if (!pl_shader_custom(sh, &custom)) { pl_dispatch_abort(dispatch, &sh); error = "oracle: the deband shader was refused"; return false; }
				pl_dispatch_compute_params compute{};
				compute.shader = &sh;
				compute.dispatch_size[0] = (w + 15) / 16;
				compute.dispatch_size[1] = (h + 15) / 16;
				compute.dispatch_size[2] = 1;
				if (!pl_dispatch_compute(dispatch, &compute)) { error = "oracle: the deband pass failed"; return false; }
			}
			return true;
		}
	};
}
