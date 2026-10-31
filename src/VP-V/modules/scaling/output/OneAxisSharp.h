// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/scaling/rebase/KernelInverse.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

// The one-axis sharp branch (owner 2026-10-31; adaptive_upscale_one_axis). A frame upscaled on one
// axis with the other 1:1 cannot use the CNN doubler (it doubles both axes), and the owner ruled out
// a CNN round trip. Instead the adaptive upscale gets a genuine single-axis sharp branch, blended
// exactly like the two-axis case (w = w_base x grain term [x motion factor]; out = faithful +
// w (sharp - faithful) in luma), so lowering the weight only moves towards the faithful branch.
//
// Both branches are single-axis passes from the source-resolution picture: every output pixel reads
// only the source line (row or column) at its own index on the unchanged axis, so that axis is never
// resampled (bit-exact 1:1). The faithful branch here is a 1-D Lanczos 3 with libplacebo's
// anti-ringing rule (the two central taps); the frame's chroma is the faithful branch's.
//
//   faithful       today's one-axis form (libplacebo's faithful branch, w = 0); the default.
// Both sharp candidates start from the line de-blurred by the regularised least-squares inverse of a
// soft-source model (the cubic B-spline sampled on the source grid, [1/6 2/3 1/6];
// KernelInverse::RegularisedInverse, lambda 1/18: about x1.4 at half the source Nyquist, x2.1 at
// Nyquist) and differ in how they interpolate it:
//   sharp_kernel   candidate A: a fixed 1-D Lanczos 4.
//   edge_directed  candidate B: a 1-D edge-adaptive interpolator (WENO: three cubic stencils over six
//                  samples weighted by their smoothness - a quintic on smooth content, the stencil that
//                  does not cross an edge next to one).
// Both are then limited to the local range of the original line (its four nearest samples), so the
// sharp branch never overshoots an edge (no halo, no ringing) and invents no level the source does not
// have there. Values and decisions come from the line itself.
//
// The CNN residual hold (cnn_residual_stabilise) is not applied to a one-axis sharp frame: it moves the
// residual along the vectors in 2-D, which would resample the unchanged axis.
//
// Luma only for the sharp branch (the blend uses its luma). CPU mirrors below compute in float like
// the shader (the tests compare within rounding).
namespace OneAxisSharp
{
	enum class Branch { Faithful = 0, SharpKernel = 1, EdgeDirected = 2 };

	inline const char* Name(Branch b)
	{
		return b == Branch::SharpKernel ? "sharp_kernel" : b == Branch::EdgeDirected ? "edge_directed" : "faithful";
	}
	inline bool Parse(const std::string& value, Branch& out)
	{
		if (value == "faithful") { out = Branch::Faithful; return true; }
		if (value == "sharp_kernel") { out = Branch::SharpKernel; return true; }
		if (value == "edge_directed") { out = Branch::EdgeDirected; return true; }
		return false;
	}
	// For the status line and the log.
	inline const char* Describe(Branch b)
	{
		return b == Branch::SharpKernel ? "sharp kernel (1-D de-blur + Lanczos 4)" :
			b == Branch::EdgeDirected ? "edge-directed (1-D de-blur + WENO)" : "faithful";
	}

	constexpr int kFaithfulLobes = 3;
	constexpr int kSharpLobes = 4;
	constexpr int kDeblurRadius = 4;
	constexpr double kDeblurLambda = 1.0 / 18.0;
	constexpr float kWenoEpsilon = 1e-6f;
	constexpr float kPi = 3.14159265358979f;

	// The de-blur filter (2 kDeblurRadius + 1 taps, DC 1), computed once.
	inline const std::vector<float>& DeblurTaps()
	{
		static const std::vector<float> taps = [] {
			const std::vector<double> d = KernelInverse::RegularisedInverse({ 1.0 / 6.0, 4.0 / 6.0, 1.0 / 6.0 }, kDeblurLambda, kDeblurRadius);
			std::vector<float> f(d.size());
			for (size_t i = 0; i < d.size(); ++i) f[i] = static_cast<float>(d[i]);
			return f;
		}();
		return taps;
	}

	inline float Sinc(float x)
	{
		if (std::fabs(x) < 1e-4f) return 1.0f;
		const float px = kPi * x;
		return std::sin(px) / px;
	}
	inline float Lanczos(float x, float lobes)
	{
		return std::fabs(x) < lobes ? Sinc(x) * Sinc(x / lobes) : 0.0f;
	}

	// The output sample q's position on the enlarged axis, in source texel indices (centres at
	// integers), and its source index on the unchanged axis (nearest texel, never interpolated).
	inline float Position(float origin, float step, int q)
	{
		return origin + (static_cast<float>(q) + 0.5f) * step - 0.5f;
	}
	inline int FixedIndex(float origin, float step, int q, int n)
	{
		const int i = static_cast<int>(std::floor(origin + (static_cast<float>(q) + 0.5f) * step));
		return (std::min)((std::max)(i, 0), n - 1);
	}

	// One line of samples, clamped at its ends (the shader's clamped texelFetch).
	struct Line
	{
		const float* v = nullptr;
		int n = 0;
		int stride = 1;
		float At(int i) const { return v[static_cast<size_t>((std::min)((std::max)(i, 0), n - 1)) * stride]; }
	};

	inline float AntiRing(float value, float a, float b, float antiring)
	{
		const float lo = (std::min)(a, b), hi = (std::max)(a, b);
		const float c = (std::min)((std::max)(value, lo), hi);
		return value + (c - value) * antiring;
	}

	// Faithful: 1-D Lanczos 3, normalised, anti-ringing against the two central samples (the shader
	// does this per RGBA channel; on one channel, as here, the two are the same).
	inline float Faithful(const Line& l, float x, float antiring)
	{
		const int j = static_cast<int>(std::floor(x));
		const float t = x - static_cast<float>(j);
		float acc = 0.0f, ws = 0.0f;
		for (int k = 1 - kFaithfulLobes; k <= kFaithfulLobes; ++k)
		{
			const float w = Lanczos(t - static_cast<float>(k), static_cast<float>(kFaithfulLobes));
			acc += w * l.At(j + k);
			ws += w;
		}
		return AntiRing(acc / ws, l.At(j), l.At(j + 1), antiring);
	}

	// The de-blurred line at sample i (summed k = -R..R, the shader's order).
	inline float Deblur(const Line& l, int i)
	{
		const std::vector<float>& c = DeblurTaps();
		float acc = 0.0f;
		for (int k = -kDeblurRadius; k <= kDeblurRadius; ++k)
			acc += c[static_cast<size_t>(k + kDeblurRadius)] * l.At(i + k);
		return acc;
	}

	// The sharp branch's limit: the original line's range over its four nearest samples j-1 .. j+2.
	inline float Limit(const Line& src, int j, float value)
	{
		const float a = src.At(j - 1), b = src.At(j), c = src.At(j + 1), d = src.At(j + 2);
		const float lo = (std::min)((std::min)(a, b), (std::min)(c, d)), hi = (std::max)((std::max)(a, b), (std::max)(c, d));
		return (std::min)((std::max)(value, lo), hi);
	}

	// Candidate A: Lanczos 4 over the de-blurred line `pre`, limited to the original's local range.
	inline float SharpKernel(const Line& src, const Line& pre, float x)
	{
		const int j = static_cast<int>(std::floor(x));
		const float t = x - static_cast<float>(j);
		float acc = 0.0f, ws = 0.0f;
		for (int k = 1 - kSharpLobes; k <= kSharpLobes; ++k)
		{
			const float w = Lanczos(t - static_cast<float>(k), static_cast<float>(kSharpLobes));
			acc += w * pre.At(j + k);
			ws += w;
		}
		return Limit(src, j, acc / ws);
	}

	// Lagrange cubic through nodes 0..3 (values a..d) at u.
	inline float Cubic(float a, float b, float c, float d, float u)
	{
		return -a * (u - 1.0f) * (u - 2.0f) * (u - 3.0f) / 6.0f + b * u * (u - 2.0f) * (u - 3.0f) / 2.0f -
			c * u * (u - 1.0f) * (u - 3.0f) / 2.0f + d * u * (u - 1.0f) * (u - 2.0f) / 6.0f;
	}
	inline float Smoothness(float a, float b, float c, float d)
	{
		const float s0 = a - 2.0f * b + c, s1 = b - 2.0f * c + d;
		return s0 * s0 + s1 * s1;
	}
	// The optimal (linear) weights: d0 p0 + d1 p1 + d2 p2 is the quintic through the six samples.
	inline void WenoLinearWeights(float t, float d[3])
	{
		d[0] = (t - 2.0f) * (t - 3.0f) / 20.0f;
		d[1] = -(t + 2.0f) * (t - 3.0f) / 10.0f;
		d[2] = (t + 2.0f) * (t + 1.0f) / 20.0f;
	}
	// Candidate B: WENO over samples j-2 .. j+3 (f[0..5]) at t in [0, 1); `linear` = the quintic
	// (the weights' limit on smooth content; tests).
	inline float Weno(const float f[6], float t, bool linear = false)
	{
		const float p[3] = { Cubic(f[0], f[1], f[2], f[3], t + 2.0f), Cubic(f[1], f[2], f[3], f[4], t + 1.0f),
			Cubic(f[2], f[3], f[4], f[5], t) };
		float d[3];
		WenoLinearWeights(t, d);
		if (linear) return d[0] * p[0] + d[1] * p[1] + d[2] * p[2];
		float acc = 0.0f, as = 0.0f;
		for (int k = 0; k < 3; ++k)
		{
			const float b = kWenoEpsilon + Smoothness(f[k], f[k + 1], f[k + 2], f[k + 3]);
			const float a = d[k] / (b * b);
			acc += a * p[k];
			as += a;
		}
		return acc / as;
	}
	// Candidate B: WENO over the de-blurred line `pre`, limited to the original's local range.
	inline float EdgeDirected(const Line& src, const Line& pre, float x)
	{
		const int j = static_cast<int>(std::floor(x));
		const float t = x - static_cast<float>(j);
		float f[6];
		for (int k = 0; k < 6; ++k) f[k] = pre.At(j - 2 + k);
		return Limit(src, j, Weno(f, t));
	}

	// A plane of one channel (luma), row-major.
	struct Plane
	{
		int w = 0, h = 0;
		std::vector<float> v;
		float At(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
	};

	// The CPU reference of one branch for a whole plane: the output (outW x outH) from `src`
	// enlarged along x (alongX) or y; origin/step on the enlarged axis, fixOrigin/fixStep on the
	// unchanged one (the module's source crop over the destination). Faithful = the 1-D faithful
	// branch of the sharp modes (not libplacebo's).
	inline Plane Resample(const Plane& src, bool alongX, float origin, float step, float fixOrigin, float fixStep,
		int outW, int outH, Branch branch, float antiring)
	{
		Plane out;
		out.w = outW;
		out.h = outH;
		out.v.assign(static_cast<size_t>(outW) * outH, 0.0f);
		const int lines = alongX ? src.h : src.w;
		const int n = alongX ? src.w : src.h;
		const int stride = alongX ? 1 : src.w;
		// The de-blurred lines (the shader's pre pass over the whole picture).
		std::vector<float> pre;
		if (branch != Branch::Faithful)
		{
			pre.assign(src.v.size(), 0.0f);
			for (int li = 0; li < lines; ++li)
			{
				const size_t base = alongX ? static_cast<size_t>(li) * src.w : static_cast<size_t>(li);
				const Line l{ src.v.data() + base, n, stride };
				for (int i = 0; i < n; ++i) pre[base + static_cast<size_t>(i) * stride] = Deblur(l, i);
			}
		}
		for (int y = 0; y < outH; ++y)
			for (int x = 0; x < outW; ++x)
			{
				const int qa = alongX ? x : y, qf = alongX ? y : x;
				const float pos = Position(origin, step, qa);
				const int fi = FixedIndex(fixOrigin, fixStep, qf, lines);
				const size_t base = alongX ? static_cast<size_t>(fi) * src.w : static_cast<size_t>(fi);
				const Line l{ src.v.data() + base, n, stride };
				float value;
				if (branch == Branch::SharpKernel)
					value = SharpKernel(l, Line{ pre.data() + base, n, stride }, pos);
				else if (branch == Branch::EdgeDirected)
					value = EdgeDirected(l, Line{ pre.data() + base, n, stride }, pos);
				else
					value = Faithful(l, pos, antiring);
				out.v[static_cast<size_t>(y) * outW + x] = value;
			}
		return out;
	}

	// The blend's one-axis form on luma (CPU mirror): faithful + w (sharp - faithful), w clamped.
	inline float Blend(float faithful, float sharp, float w)
	{
		w = w < 0.0f ? 0.0f : w > 1.0f ? 1.0f : w;
		return faithful + w * (sharp - faithful);
	}

	// ---- GLSL (the module's passes; generated once; the de-blur taps written with 9 digits) ----
	// Shared helpers: OA_AXIS_Y selects the enlarged axis; OA_POS(i, f, sz) is the texel of line f
	// at sample i (clamped on the enlarged axis), OA_FN(sz) the unchanged axis' length.
	inline const std::string& GlslCommon()
	{
		static const std::string text = R"GLSL(
const vec3 oa_k = vec3(0.2126, 0.7152, 0.0722);
#ifdef OA_AXIS_Y
#define OA_POS(i, f, sz) ivec2(f, clamp(i, 0, sz.y - 1))
#define OA_FN(sz) sz.x
#else
#define OA_POS(i, f, sz) ivec2(clamp(i, 0, sz.x - 1), f)
#define OA_FN(sz) sz.y
#endif
float oa_sinc(float x)
{
    if (abs(x) < 1e-4)
        return 1.0;
    float px = 3.14159265358979 * x;
    return sin(px) / px;
}
float oa_lanczos(float x, float lobes)
{
    return abs(x) < lobes ? oa_sinc(x) * oa_sinc(x / lobes) : 0.0;
}
float oa_cubic(float a, float b, float c, float d, float u)
{
    return -a * (u - 1.0) * (u - 2.0) * (u - 3.0) / 6.0 + b * u * (u - 2.0) * (u - 3.0) / 2.0 -
        c * u * (u - 1.0) * (u - 3.0) / 2.0 + d * u * (u - 1.0) * (u - 2.0) / 6.0;
}
float oa_smooth(float a, float b, float c, float d)
{
    float s0 = a - 2.0 * b + c, s1 = b - 2.0 * c + d;
    return s0 * s0 + s1 * s1;
}
)GLSL";
		return text;
	}

	// The de-blur pass (both sharp branches): pre_out (the picture's size, one channel) = the de-blurred
	// luma along the enlarged axis. Bindings: src (sampled), pre_out (storage).
	inline const std::string& GlslDeblurBody()
	{
		static const std::string text = [] {
			std::string s = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = textureSize(src, 0);
if (p.x < sz.x && p.y < sz.y) {
#ifdef OA_AXIS_Y
    int i = p.y; int fi = p.x;
#else
    int i = p.x; int fi = p.y;
#endif
    float acc = 0.0;
)GLSL";
			const std::vector<float>& c = DeblurTaps();
			char line[160];
			for (int k = -kDeblurRadius; k <= kDeblurRadius; ++k)
			{
				std::snprintf(line, sizeof(line), "    acc += %.9g * dot(texelFetch(src, OA_POS(i + (%d), fi, sz), 0).rgb, oa_k);\n",
					static_cast<double>(c[static_cast<size_t>(k + kDeblurRadius)]), k);
				s += line;
			}
			s += "    imageStore(pre_out, p, vec4(acc, 0.0, 0.0, 1.0));\n}\n";
			return s;
		}();
		return text;
	}

	// The branch pass: fa_out (the destination size, RGBA) = the 1-D faithful branch; sh_out (one
	// channel) = the sharp branch's luma over `pre` (OA_SHARP_KERNEL: Lanczos 4; else WENO), limited
	// to the original line's range over its four nearest samples.
	// Bindings: src, pre, fa_out, sh_out; variables ax_origin, ax_step, fx_origin, fx_step, antiring.
	inline const std::string& GlslBranchBody()
	{
		static const std::string text = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 osz = imageSize(fa_out);
if (q.x < osz.x && q.y < osz.y) {
    ivec2 sz = textureSize(src, 0);
#ifdef OA_AXIS_Y
    int qa = q.y; int qf = q.x;
#else
    int qa = q.x; int qf = q.y;
#endif
    float x = ax_origin + (float(qa) + 0.5) * ax_step - 0.5;
    int fi = clamp(int(floor(fx_origin + (float(qf) + 0.5) * fx_step)), 0, OA_FN(sz) - 1);
    int j = int(floor(x));
    float t = x - float(j);
    vec4 acc = vec4(0.0);
    float ws = 0.0;
    for (int k = -2; k <= 3; k++) {
        float w = oa_lanczos(t - float(k), 3.0);
        acc += w * texelFetch(src, OA_POS(j + k, fi, sz), 0);
        ws += w;
    }
    vec4 c0 = texelFetch(src, OA_POS(j, fi, sz), 0);
    vec4 c1 = texelFetch(src, OA_POS(j + 1, fi, sz), 0);
    vec4 fa = acc / ws;
    fa = fa + (clamp(fa, min(c0, c1), max(c0, c1)) - fa) * antiring;
    imageStore(fa_out, q, fa);
#ifdef OA_SHARP_KERNEL
    float sa = 0.0, sw = 0.0;
    for (int k = -3; k <= 4; k++) {
        float w = oa_lanczos(t - float(k), 4.0);
        sa += w * texelFetch(pre, OA_POS(j + k, fi, sz), 0).r;
        sw += w;
    }
    float ys = sa / sw;
#else
    float f[6];
    for (int k = 0; k < 6; k++)
        f[k] = texelFetch(pre, OA_POS(j - 2 + k, fi, sz), 0).r;
    float p0 = oa_cubic(f[0], f[1], f[2], f[3], t + 2.0);
    float p1 = oa_cubic(f[1], f[2], f[3], f[4], t + 1.0);
    float p2 = oa_cubic(f[2], f[3], f[4], f[5], t);
    float d0 = (t - 2.0) * (t - 3.0) / 20.0;
    float d1 = -(t + 2.0) * (t - 3.0) / 10.0;
    float d2 = (t + 2.0) * (t + 1.0) / 20.0;
    float b0 = 1e-6 + oa_smooth(f[0], f[1], f[2], f[3]);
    float b1 = 1e-6 + oa_smooth(f[1], f[2], f[3], f[4]);
    float b2 = 1e-6 + oa_smooth(f[2], f[3], f[4], f[5]);
    float a0 = d0 / (b0 * b0), a1 = d1 / (b1 * b1), a2 = d2 / (b2 * b2);
    float ys = (a0 * p0 + a1 * p1 + a2 * p2) / (a0 + a1 + a2);
#endif
    float ym = dot(texelFetch(src, OA_POS(j - 1, fi, sz), 0).rgb, oa_k);
    float y0 = dot(c0.rgb, oa_k), y1 = dot(c1.rgb, oa_k);
    float yp = dot(texelFetch(src, OA_POS(j + 2, fi, sz), 0).rgb, oa_k);
    ys = clamp(ys, min(min(ym, y0), min(y1, yp)), max(max(ym, y0), max(y1, yp)));
    imageStore(sh_out, q, vec4(ys, 0.0, 0.0, 1.0));
}
)GLSL";
		return text;
	}
}
