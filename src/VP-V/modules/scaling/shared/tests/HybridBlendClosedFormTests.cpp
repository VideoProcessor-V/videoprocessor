// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-SCALE S04 N6 (CPU): one closed-form case per law of the hybrid blend (scaling/shared/HybridBlend.h).
//
// Mirror design (why this file exists). The GPU parity tests of the blend - MeasureTile in AdaptiveScalingHookTests.cpp
// and the Route4k parity tests in Route4kTests.cpp - compare the shaders against a CPU mirror, and that mirror is
// HybridBlend.h itself (or a test-side copy of it). HybridBlend.h holds BOTH the CPU law and the GLSL text the shaders
// are built from, so a law change made in HybridBlend.h alone moves both sides of every parity test together and passes
// them. The chain is closed here: each law below is evaluated at fixed inputs (fixed e / g / m, fixed codes) and compared
// with a value worked out BY HAND from the law as specified (HybridBlend.h header, owner-confirmed H4 polarity); the
// expected numbers are literals with their arithmetic in a comment, never computed through HybridBlend.h, its GLSL, the
// test-side HybridWeightOracle.h or any other mirror. HybridBlend.h is included only as the unit under test.
// So: GLSL == CPU (the parity tests) and CPU == hand value (this file).
//
// Inputs are chosen so that every intermediate is exact in binary32 (multiples of 1/32 or so); the one non-dyadic case
// says so. Tolerance kTol = 1e-6: the CPU laws are a handful of fp32 operations on values in [0, 1] (<= 8 roundings of
// at most 2^-24 relative each = 4.8e-7 absolute), so 1e-6 bounds the rounding and is far below every mutant's distance.
//
// GREEN-first GAP test (rule 14): the law is unchanged by SW-SCALE, so these pass at e25669215. The negative control of
// each case is a plausible law mutant (motion before the clamp, the opposite polarity, a linear ramp, a per-channel
// blend, ...), written here as a local function and evaluated at the same inputs: it must miss the literal by more than
// kTol, which shows the literal pins the law and not just any nearby formula.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/scaling/shared/HybridBlend.h>

#include <cmath>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace HybridBlendClosedFormTest
{
	namespace
	{
		const float kTol = 1e-6f;

		void Near(float expected, float got, const wchar_t* what)
		{
			Assert::IsTrue(std::fabs(expected - got) <= kTol,
				(std::wstring(what) + L": expected " + std::to_wstring(expected) + L", got " + std::to_wstring(got)).c_str());
		}

		// The mutant must miss the hand value: a negative control of the literal itself.
		void Misses(float literal, float mutant, const wchar_t* what)
		{
			Assert::IsTrue(std::fabs(literal - mutant) > 10.0f * kTol,
				(std::wstring(L"negative control: ") + what + L" lands on the literal " + std::to_wstring(literal)).c_str());
		}

		float Clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
		float Hermite(float t) { return t * t * (3.0f - 2.0f * t); }
	}

	TEST_CLASS(HybridBlendClosedFormTests)
	{
	public:
		// w = clamp(w_base x eg, 0, 1) x clamp(m, 0, 1), eg = 1 - (1 - e)(1 - g).
		TEST_METHOD(WeightLawClosedForm)
		{
			HybridBlend::Terms t;
			// w_base 0.75, e 0.25, g 0.5, m 0.5: eg = 1 - 0.75 x 0.5 = 0.625; 0.75 x 0.625 = 0.46875; x 0.5 = 0.234375.
			t.wBase = 0.75f;
			t.edge = 0.25f;
			t.grain = 0.5f;
			t.motion = 0.5f;
			Near(0.234375f, HybridBlend::Weight(t), L"Weight(0.75, 0.25, 0.5, 0.5)");
			Misses(0.234375f, 0.75f * (0.25f * 0.5f) * 0.5f, L"eg = e x g (wrong combination)");
			Misses(0.234375f, 0.75f * (1.0f - 0.25f) * 0.5f, L"eg = 1 - e (grain term dropped)");
			// Over-unity base: w_base 1.5, e 0.5, g 0.5, m 0.5: eg = 0.75; 1.5 x 0.75 = 1.125 -> clamp 1; x 0.5 = 0.5.
			t.wBase = 1.5f;
			t.edge = 0.5f;
			Near(0.5f, HybridBlend::Weight(t), L"Weight(1.5, 0.5, 0.5, 0.5): the clamp before the motion term");
			Misses(0.5f, Clamp01(1.5f * 0.75f * 0.5f), L"motion inside the clamp (0.5625)");
		}

		// e = smoothstep(lo, hi, grad) (Hermite), a step at lo when hi <= lo, non-finite grad -> 1 (alias-safe).
		TEST_METHOD(EdgeRampLawClosedForm)
		{
			// grad 16 on 8..40: t = 8 / 32 = 0.25; t^2 (3 - 2t) = 0.0625 x 2.5 = 0.15625.
			Near(0.15625f, HybridBlend::EdgeRamp(16.0f, 8.0f, 40.0f), L"EdgeRamp(16; 8, 40)");
			Misses(0.15625f, Clamp01((16.0f - 8.0f) / 32.0f), L"a linear ramp (0.25)");
			// grad 24: t = 0.5 -> 0.25 x 2 = 0.5; at or past the ends: 0 and 1.
			Near(0.5f, HybridBlend::EdgeRamp(24.0f, 8.0f, 40.0f), L"EdgeRamp(24; 8, 40)");
			Near(0.0f, HybridBlend::EdgeRamp(4.0f, 8.0f, 40.0f), L"EdgeRamp below lo");
			Near(1.0f, HybridBlend::EdgeRamp(48.0f, 8.0f, 40.0f), L"EdgeRamp above hi");
			// Degenerate ramp (hi <= lo): a step at lo.
			Near(0.0f, HybridBlend::EdgeRamp(7.5f, 8.0f, 8.0f), L"EdgeRamp step below lo");
			Near(1.0f, HybridBlend::EdgeRamp(8.0f, 8.0f, 8.0f), L"EdgeRamp step at lo");
			// Non-finite gradient: 1 (the alias-safe lean of the edge term).
			Near(1.0f, HybridBlend::EdgeRamp(std::numeric_limits<float>::quiet_NaN(), 8.0f, 40.0f), L"EdgeRamp(NaN)");
			Misses(1.0f, 0.0f, L"NaN mapped to 0");
		}

		// g = floor + (1 - floor)(1 - smoothstep(lo, hi, sqrt(N_b) x scale)); negative / non-finite N_b -> floor.
		TEST_METHOD(GrainBlockTermLawClosedForm)
		{
			// N_b 4, scale 2: energy = 2 x 2 = 4; on 2..8: t = 2 / 6 = 1/3; smoothstep = (1/9)(3 - 2/3) = 7/27;
			// g = 0.25 + 0.75 x (20/27) = 0.25 + 15/27 = 29/36 = 0.8055555... (not dyadic: within kTol of the fp32 result).
			const float g = HybridBlend::GrainBlockTerm(4.0f, 2.0f, 8.0f, 0.25f, 2.0f);
			Near(29.0f / 36.0f, g, L"GrainBlockTerm(4; 2, 8, floor 0.25, scale 2)");
			Misses(29.0f / 36.0f, 0.25f + 0.75f * Hermite(1.0f / 3.0f), L"the opposite polarity (more grain -> sharper)");
			Misses(29.0f / 36.0f, 0.25f, L"energy = N_b x scale without the sqrt (8 -> floor)");
			// N_b 6.25, scale 2: energy = 2.5 x 2 = 5; t = 0.5 -> 0.5; g = 0.25 + 0.75 x 0.5 = 0.625.
			Near(0.625f, HybridBlend::GrainBlockTerm(6.25f, 2.0f, 8.0f, 0.25f, 2.0f), L"GrainBlockTerm(6.25; ...)");
			// Clean (energy <= lo) -> 1; heavy grain (energy >= hi) -> floor; fail-closed inputs -> floor.
			Near(1.0f, HybridBlend::GrainBlockTerm(0.25f, 2.0f, 8.0f, 0.25f, 2.0f), L"GrainBlockTerm clean");
			Near(0.25f, HybridBlend::GrainBlockTerm(100.0f, 2.0f, 8.0f, 0.25f, 2.0f), L"GrainBlockTerm heavy grain");
			Near(0.25f, HybridBlend::GrainBlockTerm(-1.0f, 2.0f, 8.0f, 0.25f, 2.0f), L"GrainBlockTerm(negative N_b)");
			Near(0.25f, HybridBlend::GrainBlockTerm(std::numeric_limits<float>::quiet_NaN(), 2.0f, 8.0f, 0.25f, 2.0f),
				L"GrainBlockTerm(NaN)");
			Misses(0.25f, 1.0f, L"a fail-open grain term (1)");
		}

		// m = 1 - s (1 - raw), raw = the map's factor with valid vectors, else the floor.
		TEST_METHOD(MotionTermLawClosedForm)
		{
			// Valid vectors, factor 0.25, strength 0.5: 1 - 0.5 x 0.75 = 0.625.
			Near(0.625f, HybridBlend::MotionTerm(true, 0.25f, 0.75f, 0.5f), L"MotionTerm(valid, 0.25, s 0.5)");
			Misses(0.625f, 0.25f, L"the strength ignored (raw factor)");
			Misses(0.625f, 1.0f - 0.5f * (1.0f - 0.75f), L"the floor used with valid vectors (0.875)");
			// Invalid vectors, floor 0.25, strength 1: 0.25; strength 0: 1 (no adaptation).
			Near(0.25f, HybridBlend::MotionTerm(false, 0.9f, 0.25f, 1.0f), L"MotionTerm(invalid, floor 0.25)");
			Near(1.0f, HybridBlend::MotionTerm(false, 0.9f, 0.25f, 0.0f), L"MotionTerm(strength 0)");
		}

		// out = sharp + (1 - w)(safe - sharp) on luma, no clamp (BTB / WTW pass).
		TEST_METHOD(BlendLumaLawClosedForm)
		{
			// sharp 0.75, safe 0.25, w 0.25: 0.75 + 0.75 x (-0.5) = 0.375.
			Near(0.375f, HybridBlend::BlendLuma(0.75f, 0.25f, 0.25f), L"BlendLuma(0.75, 0.25, w 0.25)");
			Misses(0.375f, 0.75f + 0.25f * (0.25f - 0.75f), L"w and 1 - w swapped (0.625)");
			// Below black and above white pass unclamped: sharp -0.0625, safe 1.0625, w 0.5 -> -0.0625 + 0.5 x 1.125 = 0.5;
			// both branches at -0.0625 -> -0.0625.
			Near(0.5f, HybridBlend::BlendLuma(-0.0625f, 1.0625f, 0.5f), L"BlendLuma across BTB / WTW");
			Near(-0.0625f, HybridBlend::BlendLuma(-0.0625f, -0.0625f, 0.3f), L"BlendLuma keeps BTB");
			Misses(-0.0625f, Clamp01(-0.0625f), L"a [0, 1] clamp of the output (BTB lost)");
		}

		// The RGB form: every channel moves by the same luma difference d = (1 - w)(Y_safe - Y_sharp).
		TEST_METHOD(BlendRgbLawClosedForm)
		{
			// kw (0.25, 0.5, 0.25) (exact), sharp (0.5, 0.25, 0.75), safe (0.25, 0.25, 0.25), w 0.5:
			// Y_sharp = 0.125 + 0.125 + 0.1875 = 0.4375; Y_safe = 0.25; d = 0.5 x (-0.1875) = -0.09375;
			// out = (0.40625, 0.15625, 0.65625).
			const float sharp[3] = { 0.5f, 0.25f, 0.75f };
			const float safe[3] = { 0.25f, 0.25f, 0.25f };
			const float kw[3] = { 0.25f, 0.5f, 0.25f };
			float out[3] = {};
			HybridBlend::BlendRgb(sharp, safe, kw, 0.5f, out);
			Near(0.40625f, out[0], L"BlendRgb R");
			Near(0.15625f, out[1], L"BlendRgb G");
			Near(0.65625f, out[2], L"BlendRgb B");
			// Mutant: a per-channel blend (sharp + 0.5 (safe - sharp)) gives (0.375, 0.25, 0.5).
			Misses(0.40625f, 0.5f + 0.5f * (0.25f - 0.5f), L"a per-channel blend (R)");
			Misses(0.15625f, 0.25f + 0.5f * (0.25f - 0.25f), L"a per-channel blend (G)");
		}
	};
}
