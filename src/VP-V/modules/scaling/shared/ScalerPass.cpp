// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.shared: ScalerPass (see ScalerPass.h). The libplacebo calls mirror today's users exactly
// (SourceRebase's chroma passes: across first, rect = the whole texture; AdaptiveDownscale's faithful ortho
// branch: down first, integer window on the unscaled axis, offset rect in the second pass) so the identity
// tests can compare bit for bit.
#include <pch.h>

#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>

#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

namespace ScalerKernels
{
	bool ParseToken(const std::string& token, Spec& out)
	{
		size_t a = 0;
		while (a < token.size() && std::isspace(static_cast<unsigned char>(token[a])))
			++a;
		size_t b = token.size();
		while (b > a && std::isspace(static_cast<unsigned char>(token[b - 1])))
			--b;
		std::string v;
		v.reserve(b - a);
		for (size_t i = a; i < b; ++i)
			v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(token[i]))));
		if (v == "lanczos3_dilated" || v == "dilated_lanczos3")
		{
			out = DilatedLanczos3AliasSafe();
			return true;
		}
		if (v == "ks4_95_5" || v == "kaiser4_95_5")
		{
			out = Kaiser8Enlarge95Beta5();
			return true;
		}
		const char* tableName = nullptr;
		if (v == "lanczos2") tableName = "lanczos2";
		else if (v == "lanczos3") tableName = "lanczos3";
		else if (v == "lanczos4") tableName = "lanczos4";
		else if (v == "ewa_lanczossharp") tableName = "ewa_lanczossharp";
		else if (v == "hermite") tableName = "hermite";
		else if (v == "bilinear") tableName = "bilinear";
		else if (v == "mitchell") tableName = "mitchell";
		else if (v == "bicubic" || v == "catmull_rom") tableName = "bicubic C0.5 (Catmull-Rom)";
		else return false;
		const int idx = Find(tableName);
		if (idx < 0 || static_cast<size_t>(idx) >= Table().size())
			return false;
		out = Table()[static_cast<size_t>(idx)].spec;
		if (v == "catmull_rom")
			out.kind = Kind::CatmullRom;
		return true;
	}

	bool IsAliasSafeKind(const Spec& s)
	{
		const double b = EffectiveBlur(s);
		return s.kind == Kind::CatmullRom || s.kind == Kind::Hermite || s.kind == Kind::Bilinear ||
			(s.kind == Kind::Lanczos && b >= (kDilatedLanczos3Blur - 1e-6)) ||
			(s.kind == Kind::Bicubic &&
				((std::fabs(s.B - 1.0 / 3.0) < 1e-9 && std::fabs(s.C - 1.0 / 3.0) < 1e-9) ||
				 (std::fabs(s.B) < 1e-9 && std::fabs(s.C - 0.5) < 1e-9)));
	}

	Spec DefaultAliasSafe()
	{
		Spec s;
		const bool ok = ParseToken(kDefaultAliasSafeToken, s);
		(void)ok;
		return s;
	}

	Spec MitchellAliasSafe()
	{
		Spec s;
		s.kind = Kind::Bicubic;
		s.radius = 2;
		s.B = 1.0 / 3.0;
		s.C = 1.0 / 3.0;
		s.blur = 1.0;
		return s;
	}

	Spec DilatedLanczos3AliasSafe()
	{
		Spec s;
		s.kind = Kind::Lanczos;
		s.radius = 3;
		s.B = 0.0;
		s.C = 0.0;
		s.blur = kDilatedLanczos3Blur;
		return s;
	}

	Spec Kaiser8Enlarge95Beta5()
	{
		Spec s;
		s.kind = Kind::KaiserSinc;
		s.radius = 4;
		s.B = 0.0;
		s.C = 0.0;
		s.blur = 1.0;
		s.cut = 0.95;
		s.beta = 5.0;
		return s;
	}
}

namespace ScalerPass
{
	namespace
	{
		constexpr unsigned kRenderCaps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR;

		const char* KindName(ScalerKernels::Kind k)
		{
			switch (k)
			{
			case ScalerKernels::Kind::Lanczos: return "lanczos";
			case ScalerKernels::Kind::KaiserSinc: return "kaiser_sinc";
			case ScalerKernels::Kind::CatmullRom: return "catmull_rom";
			case ScalerKernels::Kind::Bicubic: return "bicubic";
			case ScalerKernels::Kind::Hermite: return "hermite";
			case ScalerKernels::Kind::Bilinear: return "bilinear";
			default: return "ewa_lanczossharp";
			}
		}

		// Sub-LSB floating-point identity guard for bypassing an unscaled separable axis:
		// 1e-5f < 1/65536 (16-bit LSB ~= 1.53e-5) and << 1/256 (libplacebo's 256-entry LUT phase step ~= 3.91e-3),
		// so any coordinate within this tolerance of an integer texel grid has sub-LSB shift even on a full-scale
		// step edge, while any real subpixel siting phase or non-unit ratio is rejected.
		constexpr float kAxisIdentityEps = 1e-5f;

		// W23-C14: upstream pl_shader_sample_ortho2 treats 1:1 spans (rect_w == new_w && rect_h == new_h) as unscaled
		// and silently falls back to hardware bilinear even when one axis has a subpixel siting/crop shift. Dispatch an
		// exact 1D separable FIR shader using ScalerKernels::Weight directly so 1:1 subpixel shifts preserve the kernel.
		constexpr int kMaxUnitShiftTaps = 32;
		const char* const kUnitShift1DBody = R"GLSL(
ivec2 p = ivec2(gl_FragCoord.xy);
ivec2 sz = textureSize(src, 0);
vec4 acc = vec4(0.0);
vec4 lo = vec4(1e30);
vec4 hi = vec4(-1e30);
for (int t = 0; t < u_taps; ++t) {
    ivec2 q = u_along_x != 0
        ? ivec2(clamp(p.x + u_first + t, 0, sz.x - 1), clamp(p.y + u_other0, 0, sz.y - 1))
        : ivec2(clamp(p.x + u_other0, 0, sz.x - 1), clamp(p.y + u_first + t, 0, sz.y - 1));
    vec4 v = texelFetch(src, q, 0);
    acc += u_w[t] * v;
    if (t == u_near0 || t == u_near1) {
        lo = min(lo, v);
        hi = max(hi, v);
    }
}
bvec4 sp_bad = bvec4(
    ((floatBitsToUint(acc.x) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.x) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.x) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.y) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.y) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.y) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.z) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.z) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.z) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.w) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.w) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.w) & 0x7fffffffu) >= 0x7f800000u));
if (u_antiring > 0.0 && u_near0 >= 0) {
    vec4 sl = vec4(max(u_slack, 0.0));
    vec4 clamped = mix(acc, clamp(acc, lo - sl, hi + sl), u_antiring);
    acc = vec4(sp_bad.x ? acc.x : clamped.x, sp_bad.y ? acc.y : clamped.y, sp_bad.z ? acc.z : clamped.z, sp_bad.w ? acc.w : clamped.w);
}
color = vec4(
    ((floatBitsToUint(acc.x) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.x,
    ((floatBitsToUint(acc.y) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.y,
    ((floatBitsToUint(acc.z) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.z,
    ((floatBitsToUint(acc.w) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.w);
)GLSL";

		bool IsIntegerUnitAxis(float a0, float a1, int dim)
		{
			return std::isfinite(a0) && std::isfinite(a1) && dim >= 1 &&
				std::fabs(a0 - std::round(a0)) <= kAxisIdentityEps &&
				std::fabs((static_cast<double>(a1) - static_cast<double>(a0)) - static_cast<double>(dim)) <= static_cast<double>(kAxisIdentityEps);
		}

		bool OrthoUnitShift1D(pl_dispatch dispatch, pl_tex from, pl_tex to, bool alongX, float a0, int other0,
			const ScalerKernels::Spec& spec, float antiring, float slack)
		{
			const double radius = ScalerKernels::Radius(spec);
			const int first = static_cast<int>(std::ceil(static_cast<double>(a0) - radius));
			const int last = static_cast<int>(std::floor(static_cast<double>(a0) + radius));
			const int count = last - first + 1;
			if (count < 1 || count > kMaxUnitShiftTaps)
				return false;
			float weights[kMaxUnitShiftTaps] = {};
			double sum = 0.0;
			for (int t = 0; t < count; ++t)
			{
				const double dist = static_cast<double>(first + t) - static_cast<double>(a0);
				const double w = ScalerKernels::Weight(spec, dist);
				weights[t] = static_cast<float>(w);
				sum += w;
			}
			if (!(std::fabs(sum) > 1e-12))
				return false;
			for (int t = 0; t < count; ++t)
				weights[t] = static_cast<float>(static_cast<double>(weights[t]) / sum);
			const int k0 = static_cast<int>(std::floor(static_cast<double>(a0)));
			const int near0 = (k0 >= first && k0 <= last) ? (k0 - first) : -1;
			const int near1 = (k0 + 1 >= first && k0 + 1 <= last) ? (k0 + 1 - first) : near0;
			const int alongFlag = alongX ? 1 : 0;

			pl_shader_desc desc{};
			desc.desc.name = "src";
			desc.desc.type = PL_DESC_SAMPLED_TEX;
			desc.binding.object = from;
			desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;

			pl_var weightVar = pl_var_float("u_w");
			weightVar.dim_a = kMaxUnitShiftTaps;
			const pl_shader_var vars[9] = {
				{ weightVar, weights, true },
				{ pl_var_int("u_taps"), &count, true },
				{ pl_var_int("u_first"), &first, true },
				{ pl_var_int("u_other0"), &other0, true },
				{ pl_var_int("u_along_x"), &alongFlag, true },
				{ pl_var_float("u_antiring"), &antiring, true },
				{ pl_var_float("u_slack"), &slack, true },
				{ pl_var_int("u_near0"), &near0, true },
				{ pl_var_int("u_near1"), &near1, true },
			};

			pl_custom_shader cs{};
			cs.description = alongX ? "ScalerPass: 1:1 subpixel shift X" : "ScalerPass: 1:1 subpixel shift Y";
			cs.body = kUnitShift1DBody;
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_COLOR;
			cs.descriptors = &desc;
			cs.num_descriptors = 1;
			cs.variables = vars;
			cs.num_variables = 9;

			pl_shader sh = pl_dispatch_begin(dispatch);
			pl_dispatch_params d{};
			d.shader = &sh;
			d.target = to;
			if (!pl_shader_custom(sh, &cs) || !pl_dispatch_finish(dispatch, &d))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			return true;
		}

		const char* const kPhysicsOrtho1DHeader = R"GLSL(
float sp_sinc(float x)
{
    float ax = abs(x);
    if (ax < 1e-6)
        return 1.0;
    float px = 3.14159265358979323846 * ax;
    return sin(px) / px;
}
float sp_cubic_bc(float x, float b_val, float c_val)
{
    float ax = abs(x);
    if (ax < 1.0) {
        return ((12.0 - 9.0 * b_val - 6.0 * c_val) * ax * ax * ax +
                (-18.0 + 12.0 * b_val + 6.0 * c_val) * ax * ax +
                (6.0 - 2.0 * b_val)) / 6.0;
    }
    if (ax < 2.0) {
        return ((-b_val - 6.0 * c_val) * ax * ax * ax +
                (6.0 * b_val + 30.0 * c_val) * ax * ax +
                (-12.0 * b_val - 48.0 * c_val) * ax +
                (8.0 * b_val + 24.0 * c_val)) / 6.0;
    }
    return 0.0;
}
float sp_kernel_weight(int kind, float radius, float b_val, float c_val, float x)
{
    float ax = abs(x);
    if (ax >= radius)
        return 0.0;
    if (kind == 0)
        return sp_sinc(ax) * sp_sinc(ax / radius);
    if (kind == 1)
        return sp_cubic_bc(ax, b_val, c_val);
    if (kind == 2)
        return ax < 1.0 ? (2.0 * ax * ax * ax - 3.0 * ax * ax + 1.0) : 0.0;
    if (kind == 3)
        return ax < 1.0 ? (1.0 - ax) : 0.0;
    return 0.0;
}
)GLSL";

		const char* const kPhysicsOrtho1DBody = R"GLSL(
ivec2 p = ivec2(gl_FragCoord.xy);
ivec2 sz = textureSize(src, 0);
int out_coord = u_along_x != 0 ? p.x : p.y;
int other_coord = u_along_x != 0 ? clamp(p.y + u_other0, 0, sz.y - 1) : clamp(p.x + u_other0, 0, sz.x - 1);
int axis_limit = (u_along_x != 0 ? sz.x : sz.y) - 1;
float c = u_a0 + (float(out_coord) + 0.5) * u_scale - 0.5;
int first = int(ceil(c - u_eff_radius));
int last = int(floor(c + u_eff_radius));
int k0 = int(floor(c));
vec4 acc = vec4(0.0);
float wsum = 0.0;
vec4 lo = vec4(1e30);
vec4 hi = vec4(-1e30);
bool have_near = false;
for (int t = 0; t < 64; ++t) {
    int k = first + t;
    if (k > last)
        break;
    float w = sp_kernel_weight(u_kind, u_radius, u_b, u_c, (float(k) - c) * u_inv_fscale);
    int kc = clamp(k, 0, axis_limit);
    ivec2 q = u_along_x != 0 ? ivec2(kc, other_coord) : ivec2(other_coord, kc);
    vec4 v = texelFetch(src, q, 0);
    acc += w * v;
    wsum += w;
    if (k == k0 || k == k0 + 1) {
        lo = min(lo, v);
        hi = max(hi, v);
        have_near = true;
    }
}
if (abs(wsum) > 1e-12)
    acc /= wsum;
bvec4 sp_bad = bvec4(
    ((floatBitsToUint(acc.x) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.x) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.x) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.y) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.y) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.y) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.z) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.z) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.z) & 0x7fffffffu) >= 0x7f800000u),
    ((floatBitsToUint(acc.w) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(lo.w) & 0x7fffffffu) >= 0x7f800000u) || ((floatBitsToUint(hi.w) & 0x7fffffffu) >= 0x7f800000u));
if (u_antiring > 0.0 && have_near) {
    vec4 sl = vec4(max(u_slack, 0.0));
    vec4 clamped = mix(acc, clamp(acc, lo - sl, hi + sl), u_antiring);
    acc = vec4(sp_bad.x ? acc.x : clamped.x, sp_bad.y ? acc.y : clamped.y, sp_bad.z ? acc.z : clamped.z, sp_bad.w ? acc.w : clamped.w);
}
color = vec4(
    ((floatBitsToUint(acc.x) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.x,
    ((floatBitsToUint(acc.y) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.y,
    ((floatBitsToUint(acc.z) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.z,
    ((floatBitsToUint(acc.w) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : acc.w);
)GLSL";

		bool MapPhysicsOrthoKernel(const ScalerKernels::Spec& spec, int& kindOut, float& radiusOut, float& bOut, float& cOut)
		{
			radiusOut = 0.0f;
			bOut = 0.0f;
			cOut = 0.0f;
			switch (spec.kind)
			{
			case ScalerKernels::Kind::Lanczos:
				kindOut = 0;
				radiusOut = static_cast<float>(spec.radius);
				return radiusOut >= 1.0f;
			case ScalerKernels::Kind::Bicubic:
				kindOut = 1;
				radiusOut = 2.0f;
				bOut = static_cast<float>(spec.B);
				cOut = static_cast<float>(spec.C);
				return true;
			case ScalerKernels::Kind::CatmullRom:
				kindOut = 1;
				radiusOut = 2.0f;
				bOut = 0.0f;
				cOut = 0.5f;
				return true;
			case ScalerKernels::Kind::Hermite:
				kindOut = 2;
				radiusOut = 1.0f;
				return true;
			case ScalerKernels::Kind::Bilinear:
				kindOut = 3;
				radiusOut = 1.0f;
				return true;
			default:
				return false;
			}
		}

		bool OrthoPhysics1D(pl_dispatch dispatch, pl_tex from, pl_tex to, bool alongX, float a0, float a1, int outDim,
			int other0, const ScalerKernels::Spec& spec, float antiring, float slack)
		{
			int kind = 0;
			float baseRadius = 0.0f, bVal = 0.0f, cVal = 0.0f;
			if (outDim <= 0 || !MapPhysicsOrthoKernel(spec, kind, baseRadius, bVal, cVal))
				return false;
			const double scaleD = (static_cast<double>(a1) - static_cast<double>(a0)) / static_cast<double>(outDim);
			if (!std::isfinite(scaleD) || std::fabs(scaleD) <= 1e-12)
				return false;
			const double fscaleD = (std::max)(1.0, std::fabs(scaleD));
			const double supportScaleD = fscaleD * ScalerKernels::EffectiveBlur(spec);
			const double effRadiusD = static_cast<double>(baseRadius) * supportScaleD;
			if (static_cast<int>(std::ceil(2.0 * effRadiusD)) + 2 > 64)
				return false;

			const float scaleF = static_cast<float>(scaleD);
			const float invFscaleF = static_cast<float>(1.0 / supportScaleD);
			const float effRadiusF = static_cast<float>(effRadiusD);
			const float radius = baseRadius;
			const int alongFlag = alongX ? 1 : 0;

			pl_shader_desc desc{};
			desc.desc.name = "src";
			desc.desc.type = PL_DESC_SAMPLED_TEX;
			desc.binding.object = from;
			desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;

			const pl_shader_var vars[12] = {
				{ pl_var_int("u_along_x"), &alongFlag, true },
				{ pl_var_int("u_other0"), &other0, true },
				{ pl_var_int("u_kind"), &kind, true },
				{ pl_var_float("u_a0"), &a0, true },
				{ pl_var_float("u_scale"), &scaleF, true },
				{ pl_var_float("u_inv_fscale"), &invFscaleF, true },
				{ pl_var_float("u_eff_radius"), &effRadiusF, true },
				{ pl_var_float("u_radius"), &radius, true },
				{ pl_var_float("u_b"), &bVal, true },
				{ pl_var_float("u_c"), &cVal, true },
				{ pl_var_float("u_antiring"), &antiring, true },
				{ pl_var_float("u_slack"), &slack, true },
			};

			pl_custom_shader cs{};
			cs.description = alongX ? "ScalerPass: physics-slack 1D ortho X" : "ScalerPass: physics-slack 1D ortho Y";
			cs.header = kPhysicsOrtho1DHeader;
			cs.body = kPhysicsOrtho1DBody;
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_COLOR;
			cs.descriptors = &desc;
			cs.num_descriptors = 1;
			cs.variables = vars;
			cs.num_variables = 12;

			pl_shader sh = pl_dispatch_begin(dispatch);
			pl_dispatch_params d{};
			d.shader = &sh;
			d.target = to;
			if (!pl_shader_custom(sh, &cs) || !pl_dispatch_finish(dispatch, &d))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			return true;
		}

		bool Ortho(pl_dispatch dispatch, pl_tex from, pl_tex to, float x0, float y0, float x1, float y1, int newW, int newH,
			const ScalerKernels::Spec& spec, const pl_filter_config& cfg, float antiring, float slack, float rawAntiring, pl_shader_obj* lut)
		{
			const bool sameW = std::fabs((static_cast<double>(x1) - static_cast<double>(x0)) - static_cast<double>(newW)) <= 1e-4;
			const bool sameH = std::fabs((static_cast<double>(y1) - static_cast<double>(y0)) - static_cast<double>(newH)) <= 1e-4;
			const bool intX = sameW && IsIntegerUnitAxis(x0, x1, newW);
			const bool intY = sameH && IsIntegerUnitAxis(y0, y1, newH);
			if (sameW && sameH && intX != intY)
			{
				const bool alongX = !intX;
				const float a0 = alongX ? x0 : y0;
				const int other0 = static_cast<int>(std::lround(alongX ? y0 : x0));
				return OrthoUnitShift1D(dispatch, from, to, alongX, a0, other0, spec, rawAntiring, slack);
			}
			if (rawAntiring > 0.0f && slack > 0.0f && (intX != intY))
			{
				const bool alongX = !intX;
				const float a0 = alongX ? x0 : y0;
				const float a1 = alongX ? x1 : y1;
				const int outDim = alongX ? newW : newH;
				const double inSpan = std::fabs(static_cast<double>(a1) - static_cast<double>(a0));
				if (static_cast<double>(outDim) > inSpan + 1e-4)
				{
					const int other0 = static_cast<int>(std::lround(alongX ? y0 : x0));
					if (OrthoPhysics1D(dispatch, from, to, alongX, a0, a1, outDim, other0, spec, rawAntiring, slack))
						return true;
				}
			}
			pl_shader sh = pl_dispatch_begin(dispatch);
			pl_sample_src s{};
			s.tex = from;
			s.rect = { x0, y0, x1, y1 };
			s.new_w = newW;
			s.new_h = newH;
			s.components = from->params.format->num_components;
			pl_sample_filter_params f{};
			f.filter = cfg;
			f.antiring = antiring;
			f.lut = lut;
			pl_dispatch_params d{};
			d.shader = &sh;
			d.target = to;
			if (!pl_shader_sample_ortho2(sh, &s, &f) || !pl_dispatch_finish(dispatch, &d))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			return true;
		}

		bool Polar(pl_dispatch dispatch, pl_tex from, pl_tex to, float x0, float y0, float x1, float y1, int newW, int newH,
			const pl_filter_config& cfg, float antiring, pl_shader_obj* lut)
		{
			pl_shader sh = pl_dispatch_begin(dispatch);
			pl_sample_src s{};
			s.tex = from;
			s.rect = { x0, y0, x1, y1 };
			s.new_w = newW;
			s.new_h = newH;
			s.components = from->params.format->num_components;
			pl_sample_filter_params f{};
			f.filter = cfg;
			f.antiring = antiring;
			f.lut = lut;
			pl_dispatch_params d{};
			d.shader = &sh;
			d.target = to;
			if (!pl_shader_sample_polar(sh, &s, &f) || !pl_dispatch_finish(dispatch, &d))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			return true;
		}

		// Hermite (cubic B=C=0): 1 - 3x^2 + 2x^3 on [0,1], zero beyond. libplacebo's
		// ortho sampler turns an all-positive kernel (radius == radius_zero) into
		// half-as-many hardware-bilinear fetches whose sub-texel fraction is only
		// ~8-bit, costing ~1 code at 10-bit. This kernel gives the identical
		// weights but a -1e-12 tail on (1,1.5): that is far below fp16/fp32 LUT
		// resolution (the filter LUT stores it as a ~zero weight; it is not removed,
		// it is just negligible), and it makes radius > radius_zero so the exact
		// one-tap-per-texel path runs (about 4x the texture reads of the 2-fetch path).
		// ExactTapsTaken() checks this on an EQUIVALENT filter (same kernel, window and
		// radius; the sampler's own filter has 256 LUT entries and blur = inv_scale, and blur
		// scales radius and radius_zero alike, so the comparison is the same); it is checked,
		// not assumed. The real fix is an explicit fork flag (102b UPSC1-EXACT-TAPS-FLAG).
		double HermiteExactWeight(const pl_filter_ctx*, double x)
		{
			x = x < 0 ? -x : x;
			if (x < 1.0) return 1.0 - 3.0 * x * x + 2.0 * x * x * x;
			return x < 1.5 ? -1e-12 : 0.0;
		}
		const pl_filter_function kHermiteExact = { "hermite_exact", 2.0f, false, {}, {}, HermiteExactWeight };

		// Bilinear (triangle, 1 - |x| on [0,1]) is all-positive too, so it had the same ~1 code
		// hardware-bilinear error (C4 union WARP TRX: 1.0084 codes at 2.22x, upsc1 SHOULD 6). The same
		// -1e-12 tail on (1,1.5) keeps the weights and makes the exact one-tap-per-texel path run.
		double BilinearExactWeight(const pl_filter_ctx*, double x)
		{
			x = x < 0 ? -x : x;
			if (x < 1.0) return 1.0 - x;
			return x < 1.5 ? -1e-12 : 0.0;
		}
		const pl_filter_function kBilinearExact = { "bilinear_exact", 2.0f, false, {}, {}, BilinearExactWeight };

		double KaiserSincWeight(const pl_filter_ctx* f, double x)
		{
			const double r = (f && f->radius > 0.0f) ? static_cast<double>(f->radius) : 4.0;
			const double cut = f ? static_cast<double>(f->params[0]) : 1.0;
			const double beta = f ? static_cast<double>(f->params[1]) : 0.0;
			const double ax = x < 0.0 ? -x : x;
			if (!(ax < r))
				return 0.0;
			const double u = ax / r;
			const double arg = 1.0 - u * u;
			const double rad = arg > 0.0 ? std::sqrt(arg) : 0.0;
			const double i0b = ScalerKernels::BesselI0(beta);
			const double win = (i0b > 0.0 && std::isfinite(i0b)) ? (ScalerKernels::BesselI0(beta * rad) / i0b) : 0.0;
			return ScalerKernels::Sinc(ax * cut) * win;
		}
		const pl_filter_function kKaiserSinc = { "kaiser_sinc", 4.0f, true, { true, true }, { 0.95f, 5.0f }, KaiserSincWeight };

		// True when libplacebo's ortho sampler will NOT use the half-fetch hardware-bilinear
		// path for this filter (it does so exactly when radius == radius_zero).
		bool ExactTapsTaken(const pl_filter_config& cfg)
		{
			pl_filter_params fp{};
			fp.config = cfg;
			fp.lut_entries = 64;
			fp.row_stride_align = 4;
			pl_filter f = pl_filter_generate(nullptr, &fp);
			if (!f) return false;
			const bool exact = f->radius != f->radius_zero;
			pl_filter_free(&f);
			return exact;
		}

		// The Hermite config is a constant (FilterConfig ignores the spec's parameters for it), so
		// the filter is generated once, not on every Apply on the render thread.
		bool HermiteTakesExactTaps(const pl_filter_config& cfg)
		{
			static const bool exact = ExactTapsTaken(cfg);
			return exact;
		}

		// The Bilinear config is a constant too (no spec parameters).
		bool BilinearTakesExactTaps(const pl_filter_config& cfg)
		{
			static const bool exact = ExactTapsTaken(cfg);
			return exact;
		}

		// True when [a0, a1] is an exact integer-aligned 1:1 span completely inside [0, srcDim] (zero fractional
		// offset, exact unit scale, and no out-of-bounds clamping), returning its integer start index in `originOut`.
		bool IsExactIdentityAxis(float a0, float a1, int outDim, int srcDim, int& originOut)
		{
			if (!std::isfinite(a0) || !std::isfinite(a1) || outDim < 1 || outDim > srcDim)
				return false;
			const float r0 = std::round(a0);
			if (std::fabs(a0 - r0) > kAxisIdentityEps)
				return false;
			if (std::fabs((static_cast<double>(a1) - static_cast<double>(a0)) - static_cast<double>(outDim)) > static_cast<double>(kAxisIdentityEps))
				return false;
			if (a0 < 0.0f || a1 > static_cast<float>(srcDim))
				return false;
			const int i0 = static_cast<int>(r0);
			if (i0 < 0 || i0 > srcDim - outDim)
				return false;
			originOut = i0;
			return true;
		}
	}

	pl_filter_config FilterConfig(const ScalerKernels::Spec& spec)
	{
		pl_filter_config c{};
		switch (spec.kind)
		{
		case ScalerKernels::Kind::Lanczos:
			c = pl_filter_lanczos;
			c.radius = static_cast<float>(spec.radius);
			break;
		case ScalerKernels::Kind::KaiserSinc:
			c.name = "kaiser_sinc";
			c.description = "Kaiser-windowed sinc";
			c.allowed = PL_FILTER_SCALING;
			c.recommended = PL_FILTER_UPSCALING;
			c.kernel = &kKaiserSinc;
			c.radius = static_cast<float>(spec.radius);
			c.params[0] = static_cast<float>(spec.cut);
			c.params[1] = static_cast<float>(spec.beta);
			break;
		case ScalerKernels::Kind::CatmullRom: c = pl_filter_catmull_rom; break;
		case ScalerKernels::Kind::Bicubic:
			c = pl_filter_bicubic;
			c.params[0] = static_cast<float>(spec.B);
			c.params[1] = static_cast<float>(spec.C);
			break;
		case ScalerKernels::Kind::Hermite:
			c = pl_filter_hermite;
			c.kernel = &kHermiteExact;
			break;
		case ScalerKernels::Kind::Bilinear:
			c = pl_filter_bilinear;
			c.kernel = &kBilinearExact;
			break;
		default: c = pl_filter_ewa_lanczossharp; break;
		}
		const double b = ScalerKernels::EffectiveBlur(spec);
		if (std::fabs(b - 1.0) > 1e-9)
			c.blur = static_cast<float>(b);
		return c;
	}

	float EffectiveAntiring(float antiring, float grainVarianceNb, float quantStep)
	{
		const float ar = HybridBlend::SanitizeUnit(antiring);
		if (!(ar > 0.0f))
			return 0.0f;
		const float slack = HybridBlend::PhysicsAntiringSlack(grainVarianceNb, quantStep);
		if (!(slack > 0.0f))
			return ar;
		constexpr float kLanczosStepGibbsRef = 0.06535f;
		const float keep = kLanczosStepGibbsRef / (kLanczosStepGibbsRef + slack);
		return HybridBlend::SanitizeUnit(ar * keep);
	}

	const char* Name(Axis a)
	{
		return a == Axis::X ? "x" : a == Axis::Y ? "y" : "both";
	}

	void Module::Release(pl_gpu gpu)
	{
		// SCO-S-3 + SCLR-SH-01: handles of another device (or a lost/null device) are forgotten, never destroyed.
		const bool canDestroy = (gpu != nullptr && ownerGpu == gpu);
		for (int s = 0; s < kSlots; ++s)
		{
			if (textures[s] && canDestroy) pl_tex_destroy(gpu, &textures[s]);
			textures[s] = nullptr;
			if (temps[s] && canDestroy) pl_tex_destroy(gpu, &temps[s]);
			temps[s] = nullptr;
			if (canDestroy)
			{
				pl_shader_obj_destroy(&luts[s][0]);
				pl_shader_obj_destroy(&luts[s][1]);
			}
			else
				luts[s][0] = luts[s][1] = nullptr;
		}
		ownerGpu = nullptr;
	}

	size_t Module::TextureBytes() const
	{
		size_t total = 0;
		auto add = [&](pl_tex t) {
			if (!t || !t->params.format || t->params.w <= 0 || t->params.h <= 0)
				return;
			const size_t bpp = t->params.format->texel_size ? t->params.format->texel_size : t->params.format->internal_size;
			total += static_cast<size_t>(t->params.w) * static_cast<size_t>(t->params.h) * bpp;
		};
		for (int s = 0; s < kSlots; ++s)
		{
			add(textures[s]);
			add(temps[s]);
		}
		return total;
	}

	pl_fmt Module::SelectFloatFormat(pl_gpu gpu, int comps, Precision precision, bool preferStorable, bool& fellBackTo16)
	{
		fellBackTo16 = false;
		if (!gpu || comps < 1)
			return nullptr;
		auto findFloatBits = [&](int bits, unsigned caps) -> pl_fmt {
			pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, comps, bits, bits, static_cast<enum pl_fmt_caps>(caps));
			if (!f && comps == 3)
				f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, bits, bits, static_cast<enum pl_fmt_caps>(caps));
			return f;
		};
		// POD2-M6: preserve 32-bit float precision before falling back to 16-bit half-float:
		// F32+storable -> F32+renderable -> F16+storable -> F16+renderable.
		if (precision == Precision::F32)
		{
			if (preferStorable)
				if (pl_fmt f = findFloatBits(32, kRenderCaps | PL_FMT_CAP_STORABLE))
					return f;
			if (pl_fmt f = findFloatBits(32, kRenderCaps))
				return f;
			pl_fmt f16 = preferStorable ? findFloatBits(16, kRenderCaps | PL_FMT_CAP_STORABLE) : nullptr;
			if (!f16)
				f16 = findFloatBits(16, kRenderCaps);
			if (f16)
				fellBackTo16 = true;
			return f16;
		}
		if (preferStorable)
			if (pl_fmt f = findFloatBits(16, kRenderCaps | PL_FMT_CAP_STORABLE))
				return f;
		return findFloatBits(16, kRenderCaps);
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const Source& src, int dstW, int dstH, const Settings& st, pl_tex& out, int slot)
	{
		error.clear();
		auto fail = [this](const std::string& why) {
			error = "ScalerPass: " + why;
			++failures;
			return false;
		};
		if (!gpu || !dispatch || !src.tex || !src.tex->params.sampleable) return fail("no sampleable source");
		if (st.light == Light::Linear) return fail("linear light is not built (B0 scales in the signal domain)");
		if (slot < 0 || slot >= kSlots) return fail("slot out of range (0..2)");
		if (ownerGpu && ownerGpu != gpu)
		{
			// SCO-S-3: the handles belong to another device (a skipped host Release). That device may be gone, so they are
			// forgotten, not destroyed through it; recreating them through the new gpu would use freed memory.
			for (int s = 0; s < kSlots; ++s)
			{
				textures[s] = nullptr;
				temps[s] = nullptr;
				luts[s][0] = nullptr;
				luts[s][1] = nullptr;
			}
		}
		ownerGpu = gpu;
		if (src.tex == textures[slot] || src.tex == temps[slot])
			return fail("source texture aliases active output slot");
		constexpr float kMaxCoord = 1.0e7f;
		if (!std::isfinite(src.x0) || !std::isfinite(src.y0) || !std::isfinite(src.x1) || !std::isfinite(src.y1) ||
			!std::isfinite(st.sitingX) || !std::isfinite(st.sitingY) ||
			std::fabs(src.x0) > kMaxCoord || std::fabs(src.y0) > kMaxCoord ||
			std::fabs(src.x1) > kMaxCoord || std::fabs(src.y1) > kMaxCoord ||
			std::fabs(st.sitingX) > kMaxCoord || std::fabs(st.sitingY) > kMaxCoord)
			return fail("non-finite or out-of-range geometry");

		const bool hasExplicitCrop = (src.x0 != 0.0f || src.y0 != 0.0f || src.x1 != 0.0f || src.y1 != 0.0f);
		if (hasExplicitCrop && !(src.x1 > src.x0 && src.y1 > src.y0))
			return fail("invalid source crop rectangle");
		const float sx0 = (src.x1 > src.x0 && src.y1 > src.y0) ? src.x0 : 0.0f;
		const float sy0 = (src.x1 > src.x0 && src.y1 > src.y0) ? src.y0 : 0.0f;
		const float sx1 = (src.x1 > src.x0 && src.y1 > src.y0) ? src.x1 : static_cast<float>(src.tex->params.w);
		const float sy1 = (src.x1 > src.x0 && src.y1 > src.y0) ? src.y1 : static_cast<float>(src.tex->params.h);
		const bool polar = ScalerKernels::IsPolar(st.filter.kind);
		if (polar && st.axis != Axis::Both) return fail("ewa_lanczossharp is a both-axes (polar) filter");

		// The unscaled axis of a single-axis pass keeps its integer window (as the faithful ortho branch).
		const ScalerGeometry::Window wx = ScalerGeometry::IntegerWindow(sx0, sx1), wy = ScalerGeometry::IntegerWindow(sy0, sy1);
		int outW = dstW, outH = dstH;
		if (st.axis == Axis::X) outH = wy.size;
		if (st.axis == Axis::Y) outW = wx.size;
		if ((st.axis == Axis::X && dstH != 0 && dstH != wy.size) || (st.axis == Axis::Y && dstW != 0 && dstW != wx.size))
			return fail("the unscaled axis must keep its window size");
		if (outW < 1 || outH < 1) return fail("no destination size");

		// The span, with the siting phase on each scaled axis.
		const bool scaleX = st.axis != Axis::Y, scaleY = st.axis != Axis::X;
		const float px = scaleX ? st.sitingX : 0.0f, py = scaleY ? st.sitingY : 0.0f;
		const float ax0 = sx0 + px, ax1 = sx1 + px, ay0 = sy0 + py, ay1 = sy1 + py;

		// The output format: the target's own (Target), else 32-bit float (default) or half float (visible).
		const pl_fmt srcFmt = src.tex->params.format;
		pl_fmt fmt = nullptr;
		std::string newNote;
		const bool preferStorable = polar && gpu->glsl.compute && gpu->glsl.max_shmem_size > 0;
		if (st.precision == Precision::Target)
		{
			fmt = st.targetFormat ? st.targetFormat : srcFmt;
			if (preferStorable && fmt && !(fmt->caps & PL_FMT_CAP_STORABLE))
			{
				const int reqBits = fmt->component_depth[0] > 0 ? fmt->component_depth[0] : 16;
				if (pl_fmt f = pl_find_fmt(gpu, fmt->type, fmt->num_components, reqBits, reqBits,
					static_cast<enum pl_fmt_caps>(kRenderCaps | PL_FMT_CAP_STORABLE)))
					fmt = f;
				else if (fmt->num_components == 3)
					if (pl_fmt f4 = pl_find_fmt(gpu, fmt->type, 4, reqBits, reqBits,
						static_cast<enum pl_fmt_caps>(kRenderCaps | PL_FMT_CAP_STORABLE)))
						fmt = f4;
			}
		}
		else
		{
			bool fellBackTo16 = false;
			fmt = SelectFloatFormat(gpu, srcFmt->num_components, st.precision, preferStorable, fellBackTo16);
			if (fellBackTo16)
				newNote = "scaler precision: half float (f32 not renderable)";
			else if (st.precision == Precision::F16)
				newNote = "scaler precision: half float (f16 requested)";
		}
		if (!fmt || !(fmt->caps & PL_FMT_CAP_RENDERABLE)) return fail("no renderable output format");

		auto ensure = [&](pl_tex& t, int w, int h, pl_fmt texFmt) {
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = texFmt;
			p.sampleable = true;
			p.renderable = true;
			p.storable = (texFmt->caps & PL_FMT_CAP_STORABLE) != 0;
			p.blit_src = (texFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			p.blit_dst = (texFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			return pl_tex_recreate(gpu, &t, &p);
		};
		if (!ensure(textures[slot], outW, outH, fmt)) return fail("texture allocation failed");

		// W23-C13: for 2-pass separable scaling under Precision::Target with an integer/UNORM output format,
		// keep the pass-1 intermediate in floating point (F32 -> F16 -> target) so negative Lanczos/bicubic
		// lobes and >1 overshoots are not clamped between pass 1 and pass 2 (matching SourceRebase GEM-065/072).
		auto selectTempFormat = [&]() -> pl_fmt {
			if (st.precision == Precision::Target && fmt->type != PL_FMT_FLOAT)
			{
				bool tempFellBackTo16 = false;
				if (pl_fmt f = SelectFloatFormat(gpu, fmt->num_components, Precision::F32, false, tempFellBackTo16))
				{
					if (tempFellBackTo16 && newNote.empty())
						newNote = "scaler intermediate: half float (f32 not renderable)";
					return f;
				}
				if (newNote.empty())
					newNote = "scaler intermediate: target format (no renderable float format)";
			}
			return fmt;
		};

		const pl_filter_config cfg = FilterConfig(st.filter);
		if (st.filter.kind == ScalerKernels::Kind::Hermite && !HermiteTakesExactTaps(cfg))
			return fail("Hermite did not take the exact-tap ortho path (hardware-bilinear half fetches would cost ~1 code)");
		if (st.filter.kind == ScalerKernels::Kind::Bilinear && !BilinearTakesExactTaps(cfg))
			return fail("Bilinear did not take the exact-tap ortho path (hardware-bilinear half fetches would cost ~1 code)");

		auto dropTemp = [&]() {
			if (temps[slot])
			{
				pl_tex_destroy(gpu, &temps[slot]);
				temps[slot] = nullptr;
			}
		};

		const float nonNeg = (st.filter.kind == ScalerKernels::Kind::Hermite || st.filter.kind == ScalerKernels::Kind::Bilinear) ? 0.0f : 1.0f;
		const float arRaw = HybridBlend::SanitizeUnit(st.antiring) * nonNeg;
		const float arSlack = HybridBlend::PhysicsAntiringSlack(st.grainVarianceNb, st.quantStep);
		const float arEff = EffectiveAntiring(arRaw, st.grainVarianceNb, st.quantStep);
		bool ok = true;
		const char* pathTag = "";
		if (polar)
		{
			dropTemp();
			ok = Polar(dispatch, src.tex, textures[slot], ax0, ay0, ax1, ay1, outW, outH, cfg, arEff, &luts[slot][0]);
		}
		else if (st.axis == Axis::X)
		{
			dropTemp();
			ok = Ortho(dispatch, src.tex, textures[slot], ax0, static_cast<float>(wy.origin), ax1, static_cast<float>(wy.origin + wy.size),
				outW, wy.size, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]);
		}
		else if (st.axis == Axis::Y)
		{
			dropTemp();
			ok = Ortho(dispatch, src.tex, textures[slot], static_cast<float>(wx.origin), ay0, static_cast<float>(wx.origin + wx.size), ay1,
				wx.size, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]);
		}
		else
		{
			int ix0 = 0, iy0 = 0;
			const bool idX = IsExactIdentityAxis(ax0, ax1, outW, src.tex->params.w, ix0);
			const bool idY = IsExactIdentityAxis(ay0, ay1, outH, src.tex->params.h, iy0);
			if (idX && idY)
			{
				dropTemp();
				const bool canBlit = srcFmt == fmt && src.tex != textures[slot] && src.tex->params.d == 0 &&
					src.tex->params.blit_src && textures[slot]->params.blit_dst &&
					(srcFmt->caps & PL_FMT_CAP_BLITTABLE) != 0 && (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
				if (canBlit)
				{
					pl_tex_blit_params bp{};
					bp.src = src.tex;
					bp.dst = textures[slot];
					bp.src_rc = { ix0, iy0, 0, ix0 + outW, iy0 + outH, 1 };
					bp.dst_rc = { 0, 0, 0, outW, outH, 1 };
					bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
					pl_tex_blit(gpu, &bp);
					pathTag = " [1:1 blit]";
				}
				else
				{
					ok = Ortho(dispatch, src.tex, textures[slot], static_cast<float>(ix0), static_cast<float>(iy0),
						static_cast<float>(ix0 + outW), static_cast<float>(iy0 + outH), outW, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]);
					pathTag = " [1:1 single-pass]";
				}
			}
			else if (idX)
			{
				dropTemp();
				ok = Ortho(dispatch, src.tex, textures[slot], static_cast<float>(ix0), ay0, static_cast<float>(ix0 + outW), ay1,
					outW, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]);
				pathTag = " [y-only bypass]";
			}
			else if (idY)
			{
				dropTemp();
				ok = Ortho(dispatch, src.tex, textures[slot], ax0, static_cast<float>(iy0), ax1, static_cast<float>(iy0 + outH),
					outW, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]);
				pathTag = " [x-only bypass]";
			}
			else if (st.order == Order::AcrossFirst)
			{
				// Across into a temporary (rows of the integer window), then down.
				const ScalerGeometry::Window w = ScalerGeometry::IntegerWindow(ay0, ay1);
				if (!ensure(temps[slot], outW, w.size, selectTempFormat())) return fail("texture allocation failed");
				ok = Ortho(dispatch, src.tex, temps[slot], ax0, static_cast<float>(w.origin), ax1, static_cast<float>(w.origin + w.size),
						outW, w.size, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]) &&
					Ortho(dispatch, temps[slot], textures[slot], 0.0f, ay0 - w.origin, static_cast<float>(outW), ay1 - w.origin,
						outW, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][1]);
			}
			else
			{
				// Down into a temporary (columns of the integer window), then across.
				const ScalerGeometry::Window w = ScalerGeometry::IntegerWindow(ax0, ax1);
				if (!ensure(temps[slot], w.size, outH, selectTempFormat())) return fail("texture allocation failed");
				ok = Ortho(dispatch, src.tex, temps[slot], static_cast<float>(w.origin), ay0, static_cast<float>(w.origin + w.size), ay1,
						w.size, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][0]) &&
					Ortho(dispatch, temps[slot], textures[slot], ax0 - w.origin, 0.0f, ax1 - w.origin, static_cast<float>(outH),
						outW, outH, st.filter, cfg, arEff, arSlack, arRaw, &luts[slot][1]);
			}
		}
		if (!ok) return fail("sampling pass failed");

		out = textures[slot];
		note = newNote;
		char line[256];
		std::snprintf(line, sizeof line, "ScalerPass: %s %s %s, %.4gx%.4g (derived ratios), %dx%d -> %dx%d, %s%s", KindName(st.filter.kind),
			Name(st.axis), st.plane == Plane::Chroma ? "chroma" : "luma", scaleX ? (static_cast<double>(sx1) - sx0) / outW : 1.0,
			scaleY ? (static_cast<double>(sy1) - sy0) / outH : 1.0, src.tex->params.w, src.tex->params.h, outW, outH,
			fmt->name ? fmt->name : "?", pathTag);
		status = line;
		return true;
	}
}
