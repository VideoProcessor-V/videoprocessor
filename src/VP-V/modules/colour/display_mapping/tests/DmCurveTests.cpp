// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#pragma warning(push)
#pragma warning(disable: 4244)
#include <libplacebo/colorspace.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#pragma warning(pop)
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>

#include <cmath>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-1 P4: DmCurve picks the tone LUT size from a measured interpolation error and takes the contrast-recovery
// need from the P14 view. CPU only; the GPU ramp row (no step > 1 code at PRE_OUTPUT) is P6.
namespace Tests
{
	namespace
	{
		DvDolbyStyle::Curve SceneCurve(double sMaxNits, double sAvgNits, double tMaxNits)
		{
			return DvDolbyStyle::Build(DvMath::PqFromNits(0.005), DvMath::PqFromNits(sAvgNits), DvMath::PqFromNits(sMaxNits),
				DvMath::PqFromNits(0.05), DvMath::PqFromNits(tMaxNits));
		}
	}

	TEST_CLASS(DmCurveLutSizeTests)
	{
	public:
		TEST_METHOD(ErrorFallsAsTheLutGrowsAndIsZeroForIdentity)
		{
			const DvDolbyStyle::Curve c = SceneCurve(4000.0, 200.0, 600.0);
			Assert::IsFalse(c.identity, L"a 4000-nit scene on a 600-nit screen is compressed");
			double previous = 1e9;
			for (size_t size : DmCurve::Candidates())
			{
				const double e = DmCurve::LutInterpolationError(c, size);
				Assert::IsTrue(e <= previous + 1e-9, L"the error never rises with the size");
				previous = e;
			}
			const DvDolbyStyle::Curve fits = SceneCurve(500.0, 100.0, 1000.0);
			Assert::IsTrue(fits.identity || DmCurve::LutInterpolationError(fits, 256) < 1.0);
			Assert::AreEqual(0.0, DmCurve::LutInterpolationError(DvDolbyStyle::Curve(), 256));
		}

		TEST_METHOD(ChoosesTheSmallestCandidateUnderTheBudget)
		{
			for (double target : { 120.0, 300.0, 600.0, 1000.0 })
			{
				const DvDolbyStyle::Curve c = SceneCurve(4000.0, 150.0, target);
				const DmCurve::LutChoice r = DmCurve::ChooseLutSize(c);
				Assert::IsTrue(r.size > 0);
				if (!r.withinBudget)
				{
					Assert::AreEqual(DmCurve::Candidates().back(), r.size, L"no candidate passed: the largest is kept and reported");
					continue;
				}
				Assert::IsTrue(r.errorCodes <= DmCurve::kMaxErrorCodes, L"within budget");
				Assert::IsTrue(DmCurve::LutInterpolationError(c, r.size) == r.errorCodes);
				// Smallest: the candidate below it (if any) misses the budget.
				const auto& ladder = DmCurve::Candidates();
				for (size_t i = 1; i < ladder.size(); ++i)
					if (ladder[i] == r.size)
						Assert::IsTrue(DmCurve::LutInterpolationError(c, ladder[i - 1]) > DmCurve::kMaxErrorCodes, L"the smaller size fails");
			}
		}

		TEST_METHOD(ABudgetNoCandidateMeetsKeepsTheLargestAndSaysSo)
		{
			const DvDolbyStyle::Curve c = SceneCurve(4000.0, 150.0, 300.0);
			const DmCurve::LutChoice r = DmCurve::ChooseLutSize(c, 0.0);
			Assert::IsFalse(r.withinBudget);
			Assert::AreEqual(DmCurve::Candidates().back(), r.size);
		}

		TEST_METHOD(IdentityOrNoRangeLeavesLibplaceboSize)
		{
			Assert::AreEqual<size_t>(0, DmCurve::ChooseLutSize(DvDolbyStyle::Curve()).size);
			Assert::AreEqual<size_t>(0, DmCurve::ChooseLutSize(DvDolbyStyle::Build(0.5, 0.5, 0.5, 0.0, 1.0)).size);
		}

		TEST_METHOD(TheBudgetIsStatedInTwelveBitCodes)
		{
			Assert::AreEqual(4095.0, DmCurve::kCodeScale);
			Assert::AreEqual(12, DmCurve::kCodeBits);
		}

		TEST_METHOD(NonFiniteAndOutOfUnitRangeCurvesAreBoundedInLutInterpolationError)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			DvDolbyStyle::Curve nanCurve = SceneCurve(4000.0, 200.0, 600.0);
			Assert::IsFalse(nanCurve.identity);
			// Positive control: valid curve has measurable positive error at 256 samples.
			Assert::IsTrue(DmCurve::LutInterpolationError(nanCurve, 256) > 0.0);

			nanCurve.c2 = nan;
			Assert::AreEqual(0.0, DmCurve::LutInterpolationError(nanCurve, 256), 0.0);
			Assert::AreEqual<size_t>(0, DmCurve::ChooseLutSize(nanCurve).size);

			DvDolbyStyle::Curve infRange = SceneCurve(4000.0, 200.0, 600.0);
			infRange.sMin = -inf;
			infRange.sMax = inf;
			Assert::AreEqual(0.0, DmCurve::LutInterpolationError(infRange, 256), 0.0);
			Assert::AreEqual<size_t>(0, DmCurve::ChooseLutSize(infRange).size);

			// Huge finite [sMin, sMax] clamps code walk safely to [0, 4095] without long overflow or hang.
			DvDolbyStyle::Curve hugeRange = SceneCurve(4000.0, 200.0, 600.0);
			hugeRange.sMin = -1e20;
			hugeRange.sMax = 1e20;
			const double hugeErr = DmCurve::LutInterpolationError(hugeRange, 256);
			Assert::IsTrue(std::isfinite(hugeErr) && hugeErr >= 0.0);

			// Range completely outside [0, 1] evaluates zero 12-bit codes cleanly.
			DvDolbyStyle::Curve aboveOne = SceneCurve(4000.0, 200.0, 600.0);
			aboveOne.sMin = 1.5;
			aboveOne.sMax = 2.5;
			Assert::AreEqual(0.0, DmCurve::LutInterpolationError(aboveOne, 256), 0.0);
		}
	};

	TEST_CLASS(DmContrastNeedTests)
	{
	public:
		static SourceIdentity::QualityView View(double quality, bool consensusOn)
		{
			SourceIdentity::ClassicalQuality c;
			c.reading = true;
			c.bitrateQuality = quality;
			return SourceIdentity::View(nullptr, c, consensusOn, 0);
		}

		TEST_METHOD(AStrugglingSourceKeepsTheConfiguredRecovery)
		{
			const DmCurve::Recovery r = DmCurve::RecoveryFromNeed(View(0.2, false), 0.35);
			Assert::IsTrue(r.needed);
			Assert::AreEqual(0.35, r.value);
			Assert::IsTrue(r.status.empty(), L"consensus off is not a fallback");
		}

		TEST_METHOD(ACleanSourceGetsNoRecovery)
		{
			const DmCurve::Recovery r = DmCurve::RecoveryFromNeed(View(0.99, false), 0.35);
			Assert::IsFalse(r.needed);
			Assert::AreEqual(0.0, r.value);
		}

		TEST_METHOD(NeedAbsentUsesTheExistingClassicalQualityLine)
		{
			// Consensus requested but no record: the classical value stands in and the line is the existing wording.
			const DmCurve::Recovery r = DmCurve::RecoveryFromNeed(View(0.2, true), 0.35);
			Assert::IsTrue(r.status.find("contrast recovery: classical quality") == 0, L"the existing wording");
			Assert::IsTrue(r.needed, L"the classical value still decides");
			Assert::AreEqual(0.35, r.value);
		}

		TEST_METHOD(TheNeedComesFromTheSharedHelperOnly)
		{
			for (double q : { 0.0, 0.3, 0.6, 0.9, 1.0 })
			{
				const SourceIdentity::QualityView v = View(q, false);
				Assert::AreEqual(SourceIdentity::ContrastRecoveryActive(v), DmCurve::RecoveryFromNeed(v, 1.0).needed);
			}
		}
	};

	// H2 / W23-NEON-M2: behavioral coverage of DmCurve::MapSwitch across active LUT/recovery overrides,
	// active identity/unmeasured transitions (lutSize == 0, !setRecovery), inactive restore, and Reset().
	TEST_CLASS(DmCurveMapSwitchTests)
	{
	public:
		TEST_METHOD(ActiveIdentitySceneRestoresConfiguredLutAndRecoveryWithoutStaleLeak)
		{
			pl_color_map_params params = pl_color_map_default_params;
			params.lut_size = 256;
			params.contrast_recovery = 0.35f;

			DmCurve::MapSwitch sw;
			Assert::AreEqual(0.35f, sw.ConfiguredRecovery(params), 1e-6f);

			// 1. Non-identity Dolby-style scene overrides both lut_size (1024) and contrast_recovery (0.0f).
			sw.Apply(params, /*active=*/true, /*lutSize=*/1024, /*setRecovery=*/true, /*recovery=*/0.0);
			Assert::AreEqual(1024, params.lut_size);
			Assert::AreEqual(0.0f, params.contrast_recovery, 1e-6f);
			Assert::AreEqual(0.35f, sw.ConfiguredRecovery(params), 1e-6f,
				L"ConfiguredRecovery must still report the user's configured 0.35f while overridden");

			// 2. W23-NEON-M2: next scene stays active == true, but curve is identity (lutSize == 0) and
			//    P14 quality is absent (!setRecovery). Both fields MUST immediately restore to configured baseline
			//    (256 and 0.35f) instead of leaking 1024 / 0.0f from frame 1.
			sw.Apply(params, /*active=*/true, /*lutSize=*/0, /*setRecovery=*/false, /*recovery=*/0.9);
			Assert::AreEqual(256, params.lut_size,
				L"W23-NEON-M2: active lutSize==0 must restore m_configuredLut instead of leaking 1024");
			Assert::AreEqual(0.35f, params.contrast_recovery, 1e-6f,
				L"W23-NEON-M2: active !setRecovery must restore m_configuredRecovery instead of leaking 0.0f");

			// 3. Partial override cases: (lutSize > 0, !setRecovery) and (lutSize == 0, setRecovery).
			sw.Apply(params, /*active=*/true, /*lutSize=*/512, /*setRecovery=*/true, /*recovery=*/0.15);
			Assert::AreEqual(512, params.lut_size);
			Assert::AreEqual(0.15f, params.contrast_recovery, 1e-6f);

			sw.Apply(params, /*active=*/true, /*lutSize=*/512, /*setRecovery=*/false, /*recovery=*/0.9);
			Assert::AreEqual(512, params.lut_size);
			Assert::AreEqual(0.35f, params.contrast_recovery, 1e-6f, L"!setRecovery restores 0.35f while keeping lut=512");

			sw.Apply(params, /*active=*/true, /*lutSize=*/0, /*setRecovery=*/true, /*recovery=*/0.20);
			Assert::AreEqual(256, params.lut_size, L"lutSize==0 restores 256 while setting recovery=0.20f");
			Assert::AreEqual(0.20f, params.contrast_recovery, 1e-6f);

			// 4. Transition to inactive (Original / libplacebo / non-DV) restores both configured values.
			sw.Apply(params, /*active=*/false, /*lutSize=*/1024, /*setRecovery=*/true, /*recovery=*/0.80);
			Assert::AreEqual(256, params.lut_size);
			Assert::AreEqual(0.35f, params.contrast_recovery, 1e-6f);
		}

		TEST_METHOD(ResetClearsOverrideLatchWhenLiveReapplyMatchesPreviousAppliedValue)
		{
			pl_color_map_params base = pl_color_map_default_params;
			base.lut_size = 256;
			base.contrast_recovery = 0.45f;

			DmCurve::MapSwitch resetSw;
			resetSw.Apply(base, /*active=*/true, /*lutSize=*/1024, /*setRecovery=*/true, /*recovery=*/0.0);
			Assert::AreEqual(1024, base.lut_size);
			Assert::AreEqual(0.0f, base.contrast_recovery, 1e-6f);

			// Copy state BEFORE Reset() as the mandatory same-input negative control:
			DmCurve::MapSwitch staleSw = resetSw;

			// Simulate ConfigureRenderParams replacing params with a new user profile whose lut_size == 1024
			// and contrast_recovery == 0.0f (matching m_appliedLut / m_appliedRecovery!).
			pl_color_map_params userUpdated = pl_color_map_default_params;
			userUpdated.lut_size = 1024;
			userUpdated.contrast_recovery = 0.0f;
			pl_color_map_params staleParams = userUpdated;

			// Negative control: without Reset(), MapSwitch mistakes 1024 / 0.0f for its own override and clobbers
			// them back to the old 256 / 0.45f when DV mode turns off!
			staleSw.Apply(staleParams, /*active=*/false, 0, false, 0.0);
			Assert::AreEqual(256, staleParams.lut_size,
				L"negative control: un-reset MapSwitch clobbers user's new 1024 back to stale 256");
			Assert::AreEqual(0.45f, staleParams.contrast_recovery, 1e-6f,
				L"negative control: un-reset MapSwitch clobbers user's new 0.0f back to stale 0.45f");

			// Protected path: Reset() clears m_overridden so the new user baseline is preserved intact.
			resetSw.Reset();
			Assert::AreEqual(0.0f, resetSw.ConfiguredRecovery(userUpdated), 1e-6f);
			resetSw.Apply(userUpdated, /*active=*/false, 0, false, 0.0);
			Assert::AreEqual(1024, userUpdated.lut_size, L"Reset() must preserve user's new lut_size=1024");
			Assert::AreEqual(0.0f, userUpdated.contrast_recovery, 1e-6f, L"Reset() must preserve user's new contrast_recovery=0.0f");
		}
	};
}
