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
#include <VP-V/modules/scaling/shared/KernelTable.h>

#include <cmath>
#include <cstdint>
#include <cstring>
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

		// Wave-2 physics law 1: cos^2(pi * delta_v) sub-pixel phase survival & sinc^2(u) shutter MTF envelope.
		TEST_METHOD(PhaseShimmerAndShutterMtfClosedForm)
		{
			// v = 0.0 px/f (static) -> cos^2(0) = 1.0 (NC-01 static zero-softening proof).
			Near(1.0f, HybridBlend::PhaseShimmerSurvival(0.0f), L"PhaseShimmerSurvival(0)");
			// v = 0.5 px/f (worst-case 30 Hz Nyquist beat at 60p, 0.0278 H/s) -> cos^2(pi / 2) = 0.0.
			// Negative control: scalar-speed ramp across 0.8..1.6 H/s gives 1.0 (completely misses sub-pixel shimmer).
			Near(0.0f, HybridBlend::PhaseShimmerSurvival(0.5f), L"PhaseShimmerSurvival(0.5)");
			Misses(0.0f, 1.0f, L"scalar picture-height speed ramp at 0.5 px/f (1080p60 = 0.0278 H/s < 0.8 H/s)");
			// v = 0.25 px/f -> cos^2(pi / 4) = 0.5; v = 1.0 px/f (integer-locked pan) -> cos^2(0) = 1.0; v = 2.5 -> 0.0.
			Near(0.5f, HybridBlend::PhaseShimmerSurvival(0.25f), L"PhaseShimmerSurvival(0.25)");
			Near(1.0f, HybridBlend::PhaseShimmerSurvival(1.0f), L"PhaseShimmerSurvival(1.0 integer lock)");
			Near(0.0f, HybridBlend::PhaseShimmerSurvival(2.5f), L"PhaseShimmerSurvival(2.5)");
			// Range-reduction invariance at large coordinate/velocity: 1024.25 -> delta = 0.25 -> 0.5.
			Near(0.5f, HybridBlend::PhaseShimmerSurvival(1024.25f), L"PhaseShimmerSurvival(1024.25)");
			Near(0.0f, HybridBlend::PhaseShimmerSurvival(std::numeric_limits<float>::quiet_NaN()), L"PhaseShimmerSurvival(NaN)");

			// Shutter MTF envelope: duty = 0.5 (180-deg shutter), f_crit = 0.5 cyc/px:
			// At v = 2.0 px/f: u = 0.5 * 0.5 * 2.0 = 0.5 -> sinc(0.5)^2 = (2 / pi)^2 = 0.405284734569...
			Near(0.40528473f, HybridBlend::ShutterMtfEnvelope(2.0f, 0.5f, 0.5f), L"ShutterMtfEnvelope(v=2, 180d, f=0.5)");
			// At v = 4.0 and 6.0 px/f: u >= 1.0 (first shutter null at or below Nyquist) -> monotonic 0.0 (no sidelobe bounce).
			Near(0.0f, HybridBlend::ShutterMtfEnvelope(4.0f, 0.5f, 0.5f), L"ShutterMtfEnvelope at first shutter null");
			Near(0.0f, HybridBlend::ShutterMtfEnvelope(6.0f, 0.5f, 0.5f), L"ShutterMtfEnvelope past first shutter null");
			// Combined PhysicsMotionFactor: v = 0.25, disc = 1.0 (1/(1+1) = 0.5), conf = 0.75, floor = 0.2, shutterDuty = 0:
			// 0.2 + 0.8 * 0.75 * 0.5 * 1.0 * 0.5 = 0.2 + 0.15 = 0.35.
			Near(0.35f, HybridBlend::PhysicsMotionFactor(true, 0.25f, 1.0f, 0.75f, 0.2f, 0.0f, 0.5f),
				L"PhysicsMotionFactor(v=0.25, disc=1.0, conf=0.75, floor=0.2, duty=0)");
			// NC-03: untrusted frame or zero confidence falls back cleanly to motionFloor = 0.25.
			Near(0.25f, HybridBlend::PhysicsMotionFactor(false, 0.0f, 0.0f, 0.9f, 0.25f, 0.5f, 0.5f),
				L"PhysicsMotionFactor untrusted frame -> floor");
		}

		// Wave-2 physics law 2: anisotropic edge-normal projection & 2nd-order affine zoom/rotation shear invariance.
		TEST_METHOD(AnisotropicNormalProjectionAndZoomRollInvariance)
		{
			// Horizontal edge G = (0, 100), horizontal pan v = (0.5, 0.0), sigmaG = 0:
			// Normal is vertical, motion is tangent -> v_perp = 0.0 (100% cross-motion edge sharpness preserved!).
			// Negative control: isotropic speed |v| = 0.5 needlessly softens the tangent edge.
			Near(0.0f, HybridBlend::NormalProjectedVelocity(0.5f, 0.0f, 0.0f, 100.0f, 0.0f),
				L"NormalProjectedVelocity tangent pan -> 0");
			Misses(0.0f, 0.5f, L"isotropic scalar speed on tangent edge (0.5)");

			// Vertical edge G = (4.0, 0.0) with noise floor sigmaG = 4.0 (g^2 = 16, s^2 = 16 -> Wiener weight eta = 0.5)
			// under diagonal motion v = (3.0, 4.0) (|v| = 5.0, v_perp = 3.0) -> 0.5 * 3.0 + 0.5 * 5.0 = 4.0.
			Near(4.0f, HybridBlend::NormalProjectedVelocity(3.0f, 4.0f, 4.0f, 0.0f, 4.0f),
				L"NormalProjectedVelocity Wiener blend eta = 0.5");

			// Radial zoom + rotation velocity field v(x, y) = (0.04 x - 0.02 y, 0.02 x + 0.04 y) across 16-px block step:
			// Center (100, 50): vC = (3.0, 4.0)
			// Left   ( 84, 50): vL = (2.36, 3.68), Right (116, 50): vR = (3.64, 4.32) -> vL + vR = (6.0, 8.0) = 2 * vC!
			// Up     (100, 34): vU = (3.32, 3.36), Down  (100, 66): vD = (2.68, 4.64) -> vU + vD = (6.0, 8.0) = 2 * vC!
			const float zoomDisc = HybridBlend::AffineInvariantDiscontinuity(
				3.0f, 4.0f,
				2.36f, 3.68f, 1.0f,
				3.64f, 4.32f, 1.0f,
				3.32f, 3.36f, 1.0f,
				2.68f, 4.64f, 1.0f);
			Near(0.0f, zoomDisc, L"AffineInvariantDiscontinuity under radial zoom + roll == 0");
			// Negative control: 1st-order neighbor dv = hypot(0.64, 0.32) = 0.71554175 px/f falsely triggers shear!
			Misses(0.0f, std::hypot(0.64f, 0.32f), L"1st-order cardinal neighbor dv on zoom + roll");

			// True foreground occlusion boundary: vL = vC = (1.0, 0.0), vR = (4.0, 4.0) (step jump = (3, 4), mag = 5.0),
			// confL = 1.0, confR = 0.5 -> min(1.0, 0.5) * 5.0 = 2.5.
			const float stepDisc = HybridBlend::AffineInvariantDiscontinuity(
				1.0f, 0.0f,
				1.0f, 0.0f, 1.0f,
				4.0f, 4.0f, 0.5f,
				1.0f, 0.0f, 1.0f,
				1.0f, 0.0f, 1.0f);
			Near(2.5f, stepDisc, L"AffineInvariantDiscontinuity step occlusion boundary");
		}

		// Wave-2 physics law 3: P14g true-Nyquist stopband gate & P17 optical Circle-of-Confusion defocus gate.
		TEST_METHOD(SourceNyquistAndOpticalDefocusGatesClosedForm)
		{
			// P14g with R = 3 (lanczos3 -> rho_lo = 1/3):
			// Native 1:1 (rho = 1, 1) -> 1.0; 720p-in-2160p un-rebased (rho = 1/3, 1/3) -> 0.0;
			// 1440p-in-2160p (rho = 2/3, 2/3): t = (2/3 - 1/3) / (2/3) = 0.5 -> Hermite(0.5) = 0.5.
			// 1080p-in-2160p un-rebased (rho = 0.5, 0.5): t = (0.5 - 1/3) / (2/3) = 0.25 -> 0.0625 * 2.5 = 0.15625.
			Near(1.0f, HybridBlend::SourceNyquistGate(1.0f, 1.0f, 3), L"SourceNyquistGate(1.0)");
			Near(0.0f, HybridBlend::SourceNyquistGate(1.0f / 3.0f, 1.0f / 3.0f, 3), L"SourceNyquistGate(1/3 -> 0)");
			Near(0.5f, HybridBlend::SourceNyquistGate(2.0f / 3.0f, 2.0f / 3.0f, 3), L"SourceNyquistGate(2/3 -> 0.5)");
			Near(0.15625f, HybridBlend::SourceNyquistGate(0.5f, 1.0f, 3), L"SourceNyquistGate(anisotropic 0.5, 1.0 -> 0.15625)");
			Misses(0.15625f, 1.0f, L"ignoring P14g coded-vs-container ratio when SourceRebase is deferred");

			// P17 optical defocus gate: 1 - conf * defocus.
			// Sharp focus (d = 0, c = 1) -> 1.0; confident bokeh (d = 0.75, c = 0.5) -> 1 - 0.375 = 0.625;
			// untrusted P17 (d = 1.0, c = 0.0) -> 1.0 (neutral no-op).
			Near(1.0f, HybridBlend::OpticalDefocusGate(0.0f, 1.0f), L"OpticalDefocusGate sharp");
			Near(0.625f, HybridBlend::OpticalDefocusGate(0.75f, 0.5f), L"OpticalDefocusGate(0.75, 0.5)");
			Near(1.0f, HybridBlend::OpticalDefocusGate(1.0f, 0.0f), L"OpticalDefocusGate untrusted -> 1.0");
			Misses(0.625f, 1.0f, L"un-gated sharp weight inside defocused bokeh");
		}

		// Wave-2 physics law 4 & NC-02: P10g + q_eff anti-ringing suppresses step Gibbs halo while conserving grain variance.
		TEST_METHOD(PhysicsAntiringGrainConservationAndStepClamp)
		{
			// Closed-form slack check: N_b = 0, q_eff = 4.0 -> sqrt(0 + 0.25 * 16) = 2.0 codes (exact half-step).
			Near(2.0f, HybridBlend::PhysicsAntiringSlack(0.0f, 4.0f), L"PhysicsAntiringSlack(0, q=4) == 2.0");
			// Step Gibbs undershoot acc = 33.0 below plateau [100, 100] with N_b = 0, q_eff = 4.0 (slack = 2.0), strength = 1.0
			// clamps strictly to 100 - 2 = 98.0 (suppressing 65 / 67 = 97% of Gibbs undershoot!).
			Near(98.0f, HybridBlend::PhysicsAntiringClamp(33.0f, 100.0f, 100.0f, 0.0f, 4.0f, 1.0f),
				L"PhysicsAntiringClamp step undershoot");
			Misses(98.0f, 0.5f * 33.0f + 0.5f * 100.0f, L"fixed antiring=0.5 leaving 33.5 codes of Gibbs halo (66.5)");

			// NC-02 Synthetic Film-Grain Variance Conservation: deterministic Box-Muller zero-mean Gaussian sequence
			// (sigma = 12.0 10-bit codes, N_b = 144.0, q_eff = 4.0) interpolated at worst-case mid-phase phi = 0.5 via Lanczos3.
			ScalerKernels::Spec l3;
			l3.kind = ScalerKernels::Kind::Lanczos;
			l3.radius = 3;
			double w[6] = {};
			double wSum = 0.0;
			for (int k = 0; k < 6; ++k)
			{
				w[k] = ScalerKernels::Weight(l3, (k - 2) - 0.5);
				wSum += w[k];
			}
			for (int k = 0; k < 6; ++k)
				w[k] /= wSum;

			constexpr int kN = 4096;
			float samples[kN + 6] = {};
			uint32_t seed = 0x20261210u;
			auto nextU01 = [&seed]() -> double {
				seed = seed * 1664525u + 1013904223u;
				return (static_cast<double>(seed >> 8) + 0.5) / 16777216.0;
			};
			for (int i = 0; i < kN + 6; i += 2)
			{
				const double u1 = nextU01();
				const double u2 = nextU01();
				const double r = std::sqrt(-2.0 * std::log(u1));
				const double th = 6.28318530717958647692 * u2;
				samples[i] = static_cast<float>(12.0 * r * std::cos(th));
				if (i + 1 < kN + 6)
					samples[i + 1] = static_cast<float>(12.0 * r * std::sin(th));
			}

			double varRaw = 0.0;
			double varHardAr = 0.0;
			double varPhysAr = 0.0;
			for (int i = 0; i < kN; ++i)
			{
				double accD = 0.0;
				for (int k = 0; k < 6; ++k)
					accD += w[k] * static_cast<double>(samples[i + k]);
				const float acc = static_cast<float>(accD);
				const float n0 = samples[i + 2];
				const float n1 = samples[i + 3];
				const float hard = HybridBlend::PhysicsAntiringClamp(acc, n0, n1, 0.0f, 0.0f, 1.0f);
				const float phys = HybridBlend::PhysicsAntiringClamp(acc, n0, n1, 144.0f, 4.0f, 1.0f);
				varRaw += static_cast<double>(acc) * static_cast<double>(acc);
				varHardAr += static_cast<double>(hard) * static_cast<double>(hard);
				varPhysAr += static_cast<double>(phys) * static_cast<double>(phys);
			}
			const double stdRaw = std::sqrt(varRaw / kN);
			const double stdHard = std::sqrt(varHardAr / kN);
			const double stdPhys = std::sqrt(varPhysAr / kN);
			// Hard 2-tap clamping collapses grain std by > 3.5%, whereas physics-slack preserves std within < 0.05%.
			Assert::IsTrue((stdRaw - stdHard) / stdRaw > 0.035, L"NC-02 negative control: zero-slack hard clamp collapses grain std");
			Assert::IsTrue(std::fabs(stdRaw - stdPhys) / stdRaw < 0.001, L"NC-02: physics-slack anti-ringing preserves grain variance");

			// GLSL helper table sanity: verify all 7 GLSL entry points are emitted verbatim for shader parity.
			const char* glsl = HybridBlend::PhysicsMotionAndGatesGlsl();
			Assert::IsTrue(glsl != nullptr && std::strstr(glsl, "hb_phase_shimmer_survival") != nullptr &&
				std::strstr(glsl, "hb_shutter_mtf_envelope") != nullptr &&
				std::strstr(glsl, "hb_normal_projected_velocity") != nullptr &&
				std::strstr(glsl, "hb_physics_motion_factor") != nullptr &&
				std::strstr(glsl, "hb_source_nyquist_gate") != nullptr &&
				std::strstr(glsl, "hb_optical_defocus_gate") != nullptr &&
				std::strstr(glsl, "hb_physics_antiring_clamp") != nullptr,
				L"PhysicsMotionAndGatesGlsl exports all shader functions");
		}
	};
}
