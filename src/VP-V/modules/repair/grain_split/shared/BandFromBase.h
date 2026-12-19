// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared unit U2 "band split (extra sigma)" (doc 62 section 1.2). The unit carries TWO separable-Gaussian laws, each
// used by named entries only:
//   Law 1 (this unit's own, Radius()/Weight()): the CPU reference blur and the GLSL emitter (`vpu_band_from_base_*`) are
//     built from it, so they cannot drift apart. A consumer that needs a band of the picture at a sigma it chooses takes
//     the radius, the normalised weights and the half-resolution sigma from here instead of keeping a private copy.
//   Law 2 (Bill's low-band law, GrainPreserve::LowRadius / LowWeight, called unchanged): used ONLY by BandFromHalf (the
//     CPU oracle of the grain band, B3). Radius = max(kLowRadius, ceil(kLowRadius * hs / hs0 - 1e-9)) with hs the half
//     sigma of the full-resolution sigma and hs0 that of kLowSigma; weights are the normalised Gaussian at the half sigma.
//
// Law 1 (unchanged from the private copies it replaces, bit for bit):
//   radius  r = ceil(factor * sigma - eps), at least 1 when minOne
//   weight  w(k) = exp(-0.5 k k / (sigma sigma)) / sum_{i=-r..r} exp(-0.5 i i / (sigma sigma))   (sum in index order -r..r)
//   half-resolution sigma of a full-resolution sigma (the 2x2 box adds 0.25 px^2 per axis):
//           sqrt(sigma^2 - 0.25) / 2
// Determinism: fixed summation order (taps -r..r, rows then columns), no threads, no atomics.
// Sizes are fractions of the active-picture height (Params::sigmaRel); callers that already hold a pixel sigma
// (the legacy consumers: sigma x scale) pass it straight to Radius()/Weight().
//
// Header-only, C++14, no Windows or GPU headers.
#pragma once

#include <VP-V/core/ComputeOnce.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <VP-V/core/vprenderer/GrainPreserve.h>   // Bill's low-band law (LowWeight/LowRadius), called UNCHANGED

namespace VpUnit
{
namespace BandFromBase
{
	// Bump on ANY change of the law, the radius rule or the emitted GLSL entry names.
	constexpr uint32_t kUnitVersion = 1;

	struct Params
	{
		double sigmaRel = 0.0;       // sigma as a fraction of the active-picture height
		double activeHeight = 0.0;   // active-picture height in px of the plane being filtered
		double factor = 3.0;         // radius = ceil(factor * sigma - eps)
		bool minOne = true;          // at least one tap each side
		double eps = 0.0;
		double SigmaPx() const { return sigmaRel * activeHeight; }
	};

	inline int Radius(double sigma, double factor, bool minOne, double eps)
	{
		const int r = static_cast<int>(std::ceil(factor * sigma - eps));
		return minOne ? (std::max)(1, r) : r;
	}
	inline int Radius(const Params& p) { return Radius(p.SigmaPx(), p.factor, p.minOne, p.eps); }

	// Normalised weight of tap k for radius r. Same expression and summation order as every private copy.
	inline double Weight(int k, double sigma, int r)
	{
		const double s = sigma;
		double sum = 0.0;
		for (int i = -r; i <= r; ++i) sum += std::exp(-0.5 * i * i / (s * s));
		return std::exp(-0.5 * k * k / (s * s)) / sum;
	}

	// The half-resolution sigma of a full-resolution split.
	inline double HalfSigma(double sigma) { const double inner = sigma * sigma - 0.25; return (std::isfinite(inner) && inner > 0.0) ? std::sqrt(inner) / 2.0 : 0.0; }

	// The band sigma table (px at <= 2160 lines; every caller multiplies by its own scale). The single owner of these
	// values: repair.grain_split's Params defaults, texture_restore's kSigma1/2/3, detail_pulse's kSigmaFine and the
	// temporal detail model read them from here (WAIVER-B2-U2-UNITMOVE; values unchanged, so the law version stays 1).
	constexpr double kSigmaFine = 1.0;   // fine band: D1 = Y - G(fine) Y
	constexpr double kSigmaBase = 2.5;   // base = G(base) Y
	constexpr double kSigmaLow = 6.0;    // low-mid band: D3 = base - G(low) Y
	// The ONE band Gaussian of the full-resolution split (the producer's rule, the same as Blur below): radius
	// ceil(3 sigma), at least one tap each side, no epsilon; the normalised taps are Weight() of that radius.
	// Identical to the readers' former private rules (ceil(3 sigma - 1e-9) with or without the minimum) at every
	// scale they run (FIX-B2-ND03; pinned by BandFromBaseUnitMoveTests).
	inline int BandRadius(double sigma) { return Radius(sigma, 3.0, true, 0.0); }
	inline double BandWeight(int k, double sigma) { return Weight(k, sigma, BandRadius(sigma)); }

	// Border handling of the CPU blur: Replicate (clamp to the edge) or Reflect (mirror about the edge sample, no
	// repeat of it: -1 -> 1, n -> n-2; the identity-chain tile blur). ND03: one blur, an edge-mode axis.
	enum class EdgeMode { Replicate, Reflect };

	inline int ReflectIndex(int i, int n)
	{
		if (i < 0) i = -i;
		if (i >= n) i = 2 * (n - 1) - i;
		return i < 0 ? 0 : (i >= n ? n - 1 : i);
	}

	// The normalised taps -r..r of Weight(), as the element type of a blur (float or double).
	template <class T> inline std::vector<T> Taps(double sigma, double factor, bool minOne, double eps)
	{
		const int r = Radius(sigma, factor, minOne, eps);
		std::vector<T> t(static_cast<size_t>(2 * r + 1));
		for (int i = -r; i <= r; ++i) t[static_cast<size_t>(i + r)] = static_cast<T>(Weight(i, sigma, r));
		return t;
	}

	// Separable convolution of a w x h plane with `taps` (odd length), rows across then columns down, each output
	// summed over taps in index order -r..r in the element type T (the fixed order every private copy used).
	template <class T> inline void BlurTaps(const std::vector<T>& src, std::vector<T>& dst, int w, int h, const std::vector<T>& taps, EdgeMode edge)
	{
		const int r = static_cast<int>(taps.size() / 2);
		auto at = [edge](int i, int n) { return edge == EdgeMode::Reflect ? ReflectIndex(i, n) : (std::max)(0, (std::min)(n - 1, i)); };
		std::vector<T> tmp(src.size());
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				T a = T(0);
				for (int k = -r; k <= r; ++k)
					a += taps[static_cast<size_t>(k + r)] * src[static_cast<size_t>(y) * w + at(x + k, w)];
				tmp[static_cast<size_t>(y) * w + x] = a;
			}
		dst.resize(src.size());
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				T a = T(0);
				for (int k = -r; k <= r; ++k)
					a += taps[static_cast<size_t>(k + r)] * tmp[static_cast<size_t>(at(y + k, h)) * w + x];
				dst[static_cast<size_t>(y) * w + x] = a;
			}
	}

	// CPU reference: separable Gaussian of a w x h plane, edges replicated, fixed summation order (rows across,
	// then columns down). sigma <= 0 returns the input.
	inline std::vector<double> Blur(const std::vector<double>& in, int w, int h, double sigma)
	{
		if (!std::isfinite(sigma) || !(sigma > 0.0)) return in;
		VPV_COMPUTE_ONCE("U2", ::ComputeOnce::Variant(w, h, static_cast<int64_t>(sigma * 1024.0)));
		const int r = Radius(sigma, 3.0, true, 0.0);
		std::vector<double> k(static_cast<size_t>(2 * r + 1));
		double sum = 0.0;
		for (int i = -r; i <= r; ++i) sum += k[static_cast<size_t>(i + r)] = std::exp(-0.5 * i * i / (sigma * sigma));
		for (double& x : k) x /= sum;
		auto get = [&](int x, int y) {
			return in[static_cast<size_t>((std::max)(0, (std::min)(h - 1, y))) * w + static_cast<size_t>((std::max)(0, (std::min)(w - 1, x)))];
		};
		std::vector<double> t(in.size()), o(in.size(), 0.0);
		std::vector<double> pad(static_cast<size_t>(w + 2 * r));
		for (int y = 0; y < h; ++y)
		{
			for (int x = -r; x < w + r; ++x) pad[static_cast<size_t>(x + r)] = get(x, y);
			for (int x = 0; x < w; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i) a += k[static_cast<size_t>(i + r)] * pad[static_cast<size_t>(x + r + i)];
				t[static_cast<size_t>(y) * w + x] = a;
			}
		}
		for (int y = 0; y < h; ++y)
		{
			double* dst = &o[static_cast<size_t>(y) * w];
			for (int i = -r; i <= r; ++i)
			{
				const double* src = &t[static_cast<size_t>((std::max)(0, (std::min)(h - 1, y + i))) * w];
				const double kk = k[static_cast<size_t>(i + r)];
				for (int x = 0; x < w; ++x) dst[x] += kk * src[x];
			}
		}
		return o;
	}

	// GLSL number text (shortest round-trip-safe form used by the VP shader emitters: %.9g, ".0" when integral).
	inline std::string GlslNum(double v)
	{
		char s[48];
		std::snprintf(s, sizeof(s), "%.9g", v);
		std::string r = s;
		if (r.find_first_of(".eEn") == std::string::npos) r += ".0";
		return r;
	}

	// GLSL for one band: weights as literals from Weight(), plus the two edge-replicating taps loops.
	// Entry names: vpu_band_from_base_r (radius), vpu_band_from_base_w(k), vpu_band_from_base_across / _down.
	// Not wired into a pass yet (consumers keep their own pass structure); the text is the contract.
	// The same text from explicit taps -r..r (odd length): Glsl(Params) is exactly GlslFromTaps(Taps<double>(...)). The band memo (BandMemo.h,
	// P30) also feeds it the taps of Bill's low-band law (GrainPreserve::LowWeight), so ONE emitter serves both laws.
	inline std::string GlslFromTaps(const std::vector<double>& taps)
	{
		const int r = static_cast<int>(taps.size() / 2);
		std::string s = "#define VPU_BAND_FROM_BASE_VERSION " + std::to_string(kUnitVersion) + "\n";
		s += "#define VPU_BAND_FROM_BASE_R " + std::to_string(r) + "\n";
		s += "const float vpu_band_from_base_tab[" + std::to_string(2 * r + 1) + "] = float[" + std::to_string(2 * r + 1) + "](";
		for (int i = -r; i <= r; ++i)
		{
			s += GlslNum(taps[static_cast<size_t>(i + r)]);
			if (i < r) s += ", ";
		}
		s += ");\n";
		s += "float vpu_band_from_base_w(int k) { return vpu_band_from_base_tab[k + VPU_BAND_FROM_BASE_R]; }\n";
		s += "vec4 vpu_band_from_base_across(sampler2D src, ivec2 q)\n{\n    ivec2 hi = textureSize(src, 0) - ivec2(1);\n    vec4 acc = vec4(0.0);\n"
			"    for (int i = -VPU_BAND_FROM_BASE_R; i <= VPU_BAND_FROM_BASE_R; i++)\n"
			"        acc += vpu_band_from_base_w(i) * texelFetch(src, clamp(q + ivec2(i, 0), ivec2(0), hi), 0);\n    return acc;\n}\n";
		s += "vec4 vpu_band_from_base_down(sampler2D src, ivec2 q)\n{\n    ivec2 hi = textureSize(src, 0) - ivec2(1);\n    vec4 acc = vec4(0.0);\n"
			"    for (int i = -VPU_BAND_FROM_BASE_R; i <= VPU_BAND_FROM_BASE_R; i++)\n"
			"        acc += vpu_band_from_base_w(i) * texelFetch(src, clamp(q + ivec2(0, i), ivec2(0), hi), 0);\n    return acc;\n}\n";
		return s;
	}
	inline std::string Glsl(const Params& p)
	{
		return GlslFromTaps(Taps<double>(p.SigmaPx(), p.factor, p.minOne, p.eps));
	}
	// CPU reference of the shared low band (B3). Input is the HALF-resolution plane (P1, the shared half_luma_downsample
	// product, acquired from the skeleton; this unit holds no 2x2 box of its own). Applies Bill's Gaussian law
	// (GrainPreserve::LowWeight / LowRadius at the FULL-resolution sigma) across then down at half resolution, edges replicated.
	// Oracle of the skeleton band memo's GPU fill and of every consumer that read a private copy of it.
	inline std::vector<double> BandFromHalf(const std::vector<double>& box, int hw, int hh, double sigma)
	{
		std::vector<double> t(box.size()), o(box.size());
		const int r = GrainPreserve::LowRadius(sigma);
		std::vector<double> k(static_cast<size_t>(2 * r + 1));
		for (int i = -r; i <= r; ++i) k[static_cast<size_t>(i + r)] = GrainPreserve::LowWeight(i, sigma);
		for (int y = 0; y < hh; ++y)
			for (int x = 0; x < hw; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i) a += k[static_cast<size_t>(i + r)] * box[static_cast<size_t>(y) * hw + (std::max)(0, (std::min)(hw - 1, x + i))];
				t[static_cast<size_t>(y) * hw + x] = a;
			}
		for (int y = 0; y < hh; ++y)
			for (int x = 0; x < hw; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i) a += k[static_cast<size_t>(i + r)] * t[static_cast<size_t>((std::max)(0, (std::min)(hh - 1, y + i))) * hw + x];
				o[static_cast<size_t>(y) * hw + x] = a;
			}
		return o;
	}
}
}
