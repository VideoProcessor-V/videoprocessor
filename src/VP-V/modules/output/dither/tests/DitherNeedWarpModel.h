// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The CPU model of the DitherNeedWarp GPU tests, shared by the native run (SigmaDeltaHookTests.cpp) and the Beta-host port
// (BetaGpuTests.cpp, RunBetaDitherNeedWarpForkTests): one model, no private copy. Pure C++; depends only on SigmaDeltaDomain.h.
#pragma once

#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

namespace DitherNeedWarpModel
{
	// ---- CodeLimits::black (P6-DITHERMODEL) ----
	// The tests set the black code through these helpers so the test project still compiles against a CodeLimits without the
	// member (c9a7edae8): there the black code is simply not applied, QuantiseStep keeps its old clamp, and the tests that need
	// the shader's black clamp fail on behaviour (a code below black), not on a compile error that would stop every other test.
	template <class...> struct VoidOf { typedef void type; };
	template <class L, class = void> struct HasBlack : std::false_type {};
	template <class L> struct HasBlack<L, typename VoidOf<decltype(std::declval<L&>().black)>::type> : std::true_type {};

	template <class L> void AssignBlack(L& l, double black, std::true_type) { l.black = black; }
	template <class L> void AssignBlack(L&, double, std::false_type) {}
	template <class L> double ReadBlack(const L& l, std::true_type) { return l.black; }
	template <class L> double ReadBlack(const L& l, std::false_type) { return l.min; }

	inline bool CodeLimitsHaveBlack() { return HasBlack<SigmaDeltaDomain::CodeLimits>::value; }

	inline SigmaDeltaDomain::CodeLimits WithBlack(SigmaDeltaDomain::CodeLimits l, double black)
	{
		AssignBlack(l, black, HasBlack<SigmaDeltaDomain::CodeLimits>());
		return l;
	}

	// The black code of `l` (its min where CodeLimits has no black member: the old model's only lower clamp).
	inline double BlackOf(const SigmaDeltaDomain::CodeLimits& l) { return ReadBlack(l, HasBlack<SigmaDeltaDomain::CodeLimits>()); }

	// The shader's black_code (`Temporal sigma-delta.glsl` :566-568): limited range 16 * 2^(n-8) (8-bit 16, 10-bit 64), full
	// range 0 (= the full-range timing minimum). Derived from the depth and range independently of the production header.
	inline double ShaderBlackCode(int colorBits, bool full)
	{
		const int bits = (std::min)((std::max)(colorBits, 8), 16);
		return full ? 0.0 : 16.0 * std::ldexp(1.0, bits - 8);
	}

	// The code limits of the shader's quantiser: timing min/max from SigmaDeltaDomain::Limits, black from the shader's formula.
	inline SigmaDeltaDomain::CodeLimits ShaderLimits(int colorBits, bool full)
	{
		return WithBlack(SigmaDeltaDomain::Limits(colorBits, full), ShaderBlackCode(colorBits, full));
	}

	// ---- the quantiser's input ----

	// Greys that are exact in the rgba16f OUTPUT texture (m / 2048, m in [1024, 2047]): the OUTPUT texel is then the grey itself
	// (full range, true 10-bit) and x = grey * 1023 before the shader's whole-code snap. Only the first stays off-code after the
	// snap (549.46); the other three arrive inside the snap window of a whole code (678, 800, 999) and are exact codes.
	inline std::vector<float> Greys() { return { 1100.0f / 2048.0f, 1357.0f / 2048.0f, 1601.0f / 2048.0f, 1999.0f / 2048.0f }; }

	// A grey exactly on a code (full range): the texel 0.25 (rgba16f-exact) is x = 255.75, which the shader's snap (from one
	// store step below a code to half a step above it, the step 0.2498 code in this octave) takes as the exact code 256.
	inline float ExactCodeTexel() { return 0.25f; }

	// A near-black level (limited range, 10-bit): the rgba16f-exact OUTPUT texel 1027 / 2^14 (octave [1/16, 1/8), step 2^-14) is
	// x = 64.1248, an eighth of a code above black 64 (one store step lower, 64.0624, if the store truncates). The carried
	// residual takes x + r + d + 0.5 below 64 within 16 refreshes, where the shader clamps k at black (GEM-026) and a model that
	// clamps only at the timing minimum emits 63 (the in-test negative control asserts this at the fitted phase).
	inline float NearBlackTexel() { return 1027.0f / 16384.0f; }

	// The full-range RGB grey that libplacebo renders to the limited-range 10-bit OUTPUT texel `texel`: code = 64 + 876 * grey.
	inline float LimitedGreyFor(float texel)
	{
		const double black = ShaderBlackCode(10, false);
		const double white = 235.0 * std::ldexp(1.0, 2);
		return static_cast<float>((static_cast<double>(texel) * 1023.0 - black) / (white - black));
	}

	// One rgba16f store step at `v` (normal range): 2^(floor(log2 v) - 10).
	inline float HalfStep(float v)
	{
		const float a = (std::max)(std::fabs(v), 6.103515625e-05f);
		return std::ldexp(1.0f, static_cast<int>(std::floor(std::log2(a))) - 10);
	}

	// The quantiser's x for an OUTPUT texel `v` (true 10-bit, in_scale 1023, rgba16f OUTPUT): `Temporal sigma-delta.glsl`
	// :570-602, x = v * in_scale (float) and the whole-code snap from one store step below a code to half a step above it.
	inline double ArrivalX(float v)
	{
		const float inScale = 1023.0f;
		const float x = v * inScale;
		const float whole = std::floor(x + 0.5f);
		const float step16 = HalfStep(v) * inScale;
		const float below = (std::max)(1e-3f, step16 * 1.04f);
		const float above = (std::max)(1e-3f, step16 * 0.52f);
		const float offset = x - whole;
		return static_cast<double>((offset < above && offset > -below) ? whole : x);
	}

	// The x values the shader may see for an exact texel `v`: the texel itself, or the next lower rgba16f value (a truncating
	// store, WARP; shader comment :573-582), each moved by dx for colour-math error (a few float32 ulps). One is chosen per grey.
	inline std::vector<double> ArrivalCandidates(float v)
	{
		const float lower = v - HalfStep(v * 0.9999f);
		std::vector<double> xs;
		for (const float t : { v, lower })
			for (const double dx : { 0.0, 1e-4, -1e-4, 3e-4, -3e-4 })
				xs.push_back(ArrivalX(t) + dx);
		return xs;
	}

	// ---- the model ----

	// The CPU model of `frames` refreshes of the quantiser at pixel (0, 0) from a fresh state: SigmaDeltaDomain::QuantiseStep
	// with the shader's dither (frame / 5 = firstFrame + j) at amplitude `amp` (float, as the shader's). Codes go to `out`.
	inline void ModelCodes(int* out, int frames, double x, const SigmaDeltaDomain::CodeLimits& limits, int firstFrame, float amp)
	{
		double r = 0.0;
		for (int j = 0; j < frames; ++j)
		{
			const double d = static_cast<double>((SigmaDeltaDomain::Ign(0.0f, 0.0f, firstFrame + j) - 0.5f) * 2.0f * amp);
			out[j] = static_cast<int>(SigmaDeltaDomain::QuantiseStep(x, r, d, limits, amp));
		}
	}

	// True when every one of `frames` codes equals the model's (exact equality).
	inline bool ModelMatchesAt(const int* got, int frames, double x, const SigmaDeltaDomain::CodeLimits& limits, int firstFrame,
		float amp)
	{
		std::vector<int> want(static_cast<size_t>(frames));
		ModelCodes(want.data(), frames, x, limits, firstFrame, amp);
		for (int j = 0; j < frames; ++j)
			if (want[static_cast<size_t>(j)] != got[j]) return false;
		return true;
	}

	struct Fit
	{
		int phase = -1;    // the dither's frame offset (it repeats every 64); -1 = none
		double x = 0.0;    // the quantiser input (an ArrivalCandidates entry)
	};

	// Every (phase, x) at which the model reproduces the plain run of one grey exactly.
	inline std::vector<Fit> PlainFits(const int* plain, int frames, float plainAmp, const std::vector<double>& xs,
		const SigmaDeltaDomain::CodeLimits& limits)
	{
		std::vector<Fit> fits;
		for (int o = 0; o < 64; ++o)
			for (const double x : xs)
				if (ModelMatchesAt(plain, frames, x, limits, o, plainAmp))
				{
					Fit f;
					f.phase = o;
					f.x = x;
					fits.push_back(f);
				}
		return fits;
	}

	// A run of one grey: its codes and the total amplitude the shader used.
	struct Run
	{
		const int* codes = nullptr;
		float amp = 0.0f;
	};

	// The first (phase, x) of `fits` (from the plain run) at which the model also reproduces every run exactly; phase -1 if none.
	// One phase and one x for all runs of the grey: no per-run re-fit, no tolerance.
	inline Fit FitForAllRuns(const std::vector<Fit>& fits, const std::vector<Run>& runs, int frames,
		const SigmaDeltaDomain::CodeLimits& limits)
	{
		for (const Fit& f : fits)
		{
			bool all = true;
			for (const Run& run : runs)
				all = all && ModelMatchesAt(run.codes, frames, f.x, limits, f.phase, run.amp);
			if (all) return f;
		}
		return Fit{};
	}

	inline std::vector<float> ConstantMap(int w, int h, float e)
	{
		std::vector<float> m(static_cast<size_t>(w) * h * 4, 0.0f);
		for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) m[i * 4] = e;
		return m;
	}
}
