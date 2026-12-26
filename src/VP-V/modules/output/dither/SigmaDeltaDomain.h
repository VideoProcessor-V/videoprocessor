// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/colorspace.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

// Delta 5 (D5-1): the code domain the temporal sigma-delta quantises to,
// from the frame's target representation. The shader works in 8- or 10-bit
// codes only; a float or 16-bit target (R16G16B16A16_FLOAT, scRGB) is not
// a domain it can serve: quantising it to 10-bit codes would clip values
// above 1.0 and throw away the float precision (audit delta5-beta.md), so
// the renderer leaves the sigma-delta out for such a frame.
namespace SigmaDeltaDomain
{
	struct Domain
	{
		bool full = false;
		int sample = 8;      // swapchain sample depth
		int color = 8;       // colour depth quantised to
		bool supported = true;
	};

	// F55 / F74: optional linkDepthOverride honours real queried 8-bit link format (F55) or explicit
	// 8-bit user setting when link bit-depth query fails (F74). 0 = use target repr bit depth.
	inline Domain FromTarget(const pl_color_repr& repr, int linkDepthOverride = 0)
	{
		Domain d;
		d.full = pl_color_levels_guess(&repr) == PL_COLOR_LEVELS_FULL;
		d.sample = repr.bits.sample_depth > 0 ? repr.bits.sample_depth : 8;
		d.color = repr.bits.color_depth > 0 ? repr.bits.color_depth : d.sample;
		if (linkDepthOverride == 8 || linkDepthOverride == 10 || linkDepthOverride == 12)
			d.color = (std::min)(d.sample, linkDepthOverride);
		// GEM-029: only the 8- and 10-bit domains the sigma-delta shader quantises (no 9-bit).
		d.supported = (d.sample == 8 || d.sample == 10) && (d.color == 8 || d.color == 10) && d.color <= d.sample;
		return d;
	}

	// Hunt 2 L2: the output codes that survive libplacebo-beta's final clamp
	// (fork patch 0002, after every user hook), in the domain the shader
	// quantises to (`color` bits). Limited range reserves only the timing
	// reference codes, 2^(n-8) codes at each end (8-bit 0 and 255, 10-bit 0-3
	// and 1020-1023), so BTB/WTW stay; full range uses every code. Derived
	// from the bit depth, as the patch does, and mirrored by the shader.
	struct CodeLimits
	{
		double min = 0.0;
		double max = 255.0;
		// Nominal black code, same units (shader black_code, GEM-026). A pixel at or above it is never
		// quantised below it; one below it (BTB) may go down to min. The default 0.0 equals the default
		// min; a caller that sets only min is never clamped below min (see Black()).
		double black = 0.0;
		// M4-04: symmetric nominal studio-white code (235 * 2^(n-8) in limited range: 235 at 8-bit, 940 at 10-bit;
		// max in full range; 0.0 = unset so callers setting only min/max keep max). Legal pixels x <= white never
		// dither into WTW (> white), while true WTW pixels x > white may use headroom up to max.
		double white = 0.0;
		double Black() const { return (std::max)(black, min); }
		double White() const { return white > 0.0 ? (std::min)((std::max)(white, min), max) : max; }
	};

	inline CodeLimits Limits(int colorBits, bool full)
	{
		const int bits = (std::min)((std::max)(colorBits, 8), 16);
		const double unit = std::ldexp(1.0, bits - 8);
		CodeLimits l;
		l.min = full ? 0.0 : unit;
		l.max = full ? std::ldexp(1.0, bits) - 1.0 : 255.0 * unit - 1.0;
		// Same as the shader's black_code: 16 * 2^(n-8) in limited range (8-bit 16, 10-bit 64), 0 in full range.
		l.black = full ? 0.0 : 16.0 * unit;
		l.white = full ? l.max : 235.0 * unit;
		return l;
	}

	// Hunt 2 L1: the carried residual's bound. The dither d is not fed back,
	// so |x + r - k| reaches 0.5 + amplitude in normal operation; only the
	// code-limit clamp needs the bound (anti-windup).
	inline double ResidualBound(double noiseAmplitude)
	{
		return 0.5 + (std::max)(0.0, noiseAmplitude);
	}

	// CPU model of one quantiser step of `Temporal sigma-delta.glsl` (one channel, same pixel, gate passed):
	// x and r in output codes, d the decorrelation dither. Returns the emitted code; r is updated in place.
	// Mirrors the shader's enabled branch (shader lines 612-638 and 685-687):
	// - code_min = black for x >= black (GEM-026: no dithering below studio black), else timing min (BTB kept);
	// - an exact code (x == floor(x + 0.5), GEM-W1B V1 MUST-1) takes no dither and no carried residual in and
	//   carries none out, so with amplitude <= 0.5 it is emitted unchanged (black 16 stays 16).
	// The input-side whole-code snap (shader 585-602) happens before the step and is not part of it.
	inline double QuantiseStep(double x, double& r, double d, const CodeLimits& limits, double noiseAmplitude)
	{
		if (!std::isfinite(x)) x = limits.black;
		if (!std::isfinite(r)) r = 0.0;
		if (!std::isfinite(d)) d = 0.0;
		const bool exact = x == std::floor(x + 0.5);
		if (exact)
		{
			r = 0.0;
			d = 0.0;
		}
		const double codeMin = x >= limits.black ? limits.Black() : limits.min;
		const double codeMax = (limits.white > 0.0 && x <= limits.white) ? limits.White() : limits.max;
		const double k = (std::min)((std::max)(std::floor(x + r + d + 0.5), codeMin), codeMax);
		const double bound = ResidualBound(noiseAmplitude);
		r = exact ? 0.0 : (std::min)((std::max)(x + r - k, -bound), bound);
		return k;
	}

	// The shader's disabled branch (shader line 697): no carried residual, k = clamp(floor(x + d + 0.5)),
	// the same code_min and exact-code dither rule as QuantiseStep.
	inline double QuantiseStepDisabled(double x, double d, const CodeLimits& limits)
	{
		double r = 0.0;
		return QuantiseStep(x, r, d, limits, 0.0);
	}

	// The shader's interleaved gradient noise (Jimenez 2014) with its
	// golden-ratio temporal shift, for the CPU model (float, as on the GPU).
	inline float Ign(float px, float py, int frame)
	{
		const float shift = 5.588238f * static_cast<float>(frame & 63);
		px += shift;
		py += shift;
		const float inner = 0.06711056f * px + 0.00583715f * py;
		const float v = 52.9829189f * (inner - std::floor(inner));
		return v - std::floor(v);
	}

	// F56: derived 6-sigma flat-patch mean-code quantization bound.
	// Worst-case Bernoulli variance f(1-f) <= 1/4 at f = 0.5 => sigma = sqrt(0.25 / N).
	// For N = 128 x 128 = 16384 pixels, 6 * sigma = 0.0234375 < 0.03 code.
	constexpr int kFlatPatchMinSidePx = 128;
	constexpr double kFlatPatchMaxMeanErrorCodes = 0.03;

	inline double FlatPatchSixSigmaBoundCodes(size_t pixelCount)
	{
		if (pixelCount == 0u)
			return 0.0;
		return 6.0 * std::sqrt(0.25 / static_cast<double>(pixelCount));
	}

	// R2 (fix-answers-4.md:16): captured bar measurement spread (min/max/median/mean/stddev)
	// so driver dither hidden inside an unchanged median is always exposed.
	struct BarSpreadStats
	{
		size_t count = 0;
		double minVal = 0.0;
		double maxVal = 0.0;
		double median = 0.0;
		double mean = 0.0;
		double stddev = 0.0;
		double Spread() const { return maxVal - minVal; }
	};

	inline BarSpreadStats ComputeBarSpreadStats(const double* samples, size_t count)
	{
		BarSpreadStats s;
		if (samples == nullptr || count == 0u)
			return s;
		std::vector<double> finite;
		finite.reserve(count);
		for (size_t i = 0; i < count; ++i)
			if (std::isfinite(samples[i]))
				finite.push_back(samples[i]);
		if (finite.empty())
			return s;
		std::sort(finite.begin(), finite.end());
		s.count = finite.size();
		s.minVal = finite.front();
		s.maxVal = finite.back();
		const size_t mid = s.count / 2u;
		s.median = (s.count % 2u == 1u) ? finite[mid] : 0.5 * (finite[mid - 1u] + finite[mid]);
		double sum = 0.0;
		for (size_t i = 0; i < s.count; ++i)
			sum += finite[i];
		s.mean = sum / static_cast<double>(s.count);
		double var = 0.0;
		for (size_t i = 0; i < s.count; ++i)
		{
			const double d = finite[i] - s.mean;
			var += d * d;
		}
		s.stddev = std::sqrt(var / static_cast<double>(s.count));
		return s;
	}
}
