// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Track M3 Deep-Dive Adversarial Audit — Additive Red-Team Regression Tests.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/colour/appearance/Cam16.h>
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/colour/sdr_tone_shape/SdrToneShape.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_measure/SourceStatsDisplay.h>
#include <VP-V/modules/output/calibration_lut/pattern_lib/ColorMath.h>
#include <VP-V/modules/output/presentation/OpenLoopDisplayRate.h>
#include <VP-V/modules/output/presentation/PresenterAfterPresent.h>
#include <VP-V/modules/output/presentation/PresentVsyncHistogram.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(DeepDiveM3ColourHdrDriveOutputRedTests)
	{
	public:
		// [S1-01] Hdr10PlusCurve::LutInterpolationError must model PL_HDR_NITS uniform linear-nit spacing.
		BEGIN_TEST_METHOD_ATTRIBUTE(Hdr10PlusLutError_ReflectsLinearNitsShadowBin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Hdr10PlusLutError_ReflectsLinearNitsShadowBin)
		{
			const Hdr10PlusCurve::Curve curve = Hdr10PlusCurve::Build(0.0, 4000.0, nullptr, 0.0, 100.0);
			Assert::IsFalse(curve.identity, L"4000->100 nit HDR10+ curve must not be identity");

			const double err256 = Hdr10PlusCurve::LutInterpolationError(curve, 256);
			Assert::IsTrue(std::isfinite(err256), L"LUT interpolation error must be finite");
			// Linear-nit spacing on 0..4000 nits with 256 entries puts ~15.69 nits in bin 0;
			// PQ shadow interpolation error must be non-trivial (> 5 codes).
			Assert::IsTrue(err256 > 5.0, L"Expected large linear-nits first-bin interpolation error in shadows");
		}

		// [S1-02] DolbyVisionTrims::ApplyPixel must guard invalid peakNits (0 or NaN) using 100-nit fallback.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvApplyPixel_GuardsZeroAndNanPeakNits)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvApplyPixel_GuardsZeroAndNanPeakNits)
		{
			DolbyVisionTrims::Params p;
			DolbyVisionTrims::Signal sZero;
			sZero.peakNits = 0.0;
			DolbyVisionTrims::Signal sNan;
			sNan.peakNits = std::numeric_limits<double>::quiet_NaN();
			DolbyVisionTrims::Signal sRef;
			sRef.peakNits = 100.0;

			double rgbZero[3] = { 0.5, 0.5, 0.5 };
			double rgbNan[3] = { 0.5, 0.5, 0.5 };
			double rgbRef[3] = { 0.5, 0.5, 0.5 };
			DolbyVisionTrims::ApplyPixel(rgbZero, p, sZero);
			DolbyVisionTrims::ApplyPixel(rgbNan, p, sNan);
			DolbyVisionTrims::ApplyPixel(rgbRef, p, sRef);

			for (int c = 0; c < 3; ++c)
			{
				Assert::IsTrue(std::isfinite(rgbZero[c]), L"peakNits=0 must produce finite output");
				Assert::IsTrue(std::isfinite(rgbNan[c]), L"peakNits=NaN must produce finite output");
				Assert::AreEqual(rgbRef[c], rgbZero[c], 1e-12, L"peakNits=0 must match 100-nit fallback");
				Assert::AreEqual(rgbRef[c], rgbNan[c], 1e-12, L"peakNits=NaN must match 100-nit fallback");
			}
		}

		// [S2-04] ExtendedRange ToLinear/FromLinear must not return NaN on negative BT.1886 black offset.
		BEGIN_TEST_METHOD_ATTRIBUTE(ExtendedRangeBt1886_GuardsNegativeBlackOffset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExtendedRangeBt1886_GuardsNegativeBlackOffset)
		{
			ExtendedRange::Transfer neg;
			neg.kind = ExtendedRange::TransferKind::Bt1886;
			neg.param = -0.05f;

			ExtendedRange::Transfer pure;
			pure.kind = ExtendedRange::TransferKind::Bt1886;
			pure.param = 0.0f;

			const double lin = ExtendedRange::ToLinear(neg, 0.5);
			const double enc = ExtendedRange::FromLinear(neg, 0.5);
			Assert::IsTrue(std::isfinite(lin), L"ToLinear must be finite for negative BT.1886 b");
			Assert::IsTrue(std::isfinite(enc), L"FromLinear must be finite for negative BT.1886 b");
			Assert::AreEqual(ExtendedRange::ToLinear(pure, 0.5), lin, 1e-12);
			Assert::AreEqual(ExtendedRange::FromLinear(pure, 0.5), enc, 1e-12);
		}

		// [S2-05] Cam16::Prepare and Cam16::Inverse must not propagate NaN through std::max.
		BEGIN_TEST_METHOD_ATTRIBUTE(Cam16_GuardsNanInputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Cam16_GuardsNanInputs)
		{
			Cam16::Conditions cond;
			cond.adaptingNits = std::numeric_limits<double>::quiet_NaN();
			const Cam16::Prepared p = Cam16::Prepare(cond);
			Assert::IsTrue(std::isfinite(p.fl), L"Prepared.fl must be finite when adaptingNits is NaN");
			Assert::IsTrue(std::isfinite(p.aw), L"Prepared.aw must be finite when adaptingNits is NaN");

			const Cam16::Vec3 inv = Cam16::Inverse(p, std::numeric_limits<double>::quiet_NaN(), 10.0, 45.0);
			Assert::IsTrue(std::isfinite(inv[0]) && std::isfinite(inv[1]) && std::isfinite(inv[2]),
				L"Cam16::Inverse must produce finite XYZ when J is NaN");
		}

		// [S2-06] SdrToneShape::Map must clamp negative headroom to 0.0 instead of amplifying above 1.0.
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShapeMap_ClampsNegativeHeadroom)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShapeMap_ClampsNegativeHeadroom)
		{
			const double out = SdrToneShape::Map(1.0, 2.4, -0.25, 0.0, 0.0);
			Assert::AreEqual(1.0, out, 1e-12, L"Negative headroom must clamp to 0.0 (identity at 1.0)");
		}

		// [S2-08] Calibration::CctMcCamy must not produce +/-Inf on denominator singularity c.y == 0.1858.
		BEGIN_TEST_METHOD_ATTRIBUTE(CctMcCamy_GuardsSingularDenominator)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CctMcCamy_GuardsSingularDenominator)
		{
			const Calibration::Chromaticity cOff{ 0.4, 0.1858 };
			const double cct = Calibration::CctMcCamy(cOff);
			Assert::IsTrue(std::isnan(cct) && !std::isinf(cct), L"CctMcCamy must return quiet NaN (never +/-Inf or bogus finite K) at c.y == 0.1858");
			// Positive control: D65 chromaticity must map near 6504 K.
			const double cctD65 = Calibration::CctMcCamy(Calibration::Chromaticity{ 0.3127, 0.3290 });
			Assert::IsTrue(std::isfinite(cctD65) && std::fabs(cctD65 - 6504.0) <= 15.0,
				L"CctMcCamy positive control: D65 must evaluate near 6504 K");
		}

		// [S3-01] LedDrive::FluxModel::Flux must guard duplicate x knots and NaN inputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(FluxModel_GuardsDuplicateXAndNan)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FluxModel_GuardsDuplicateXAndNan)
		{
			std::vector<std::pair<double, double>> tbl;
			tbl.push_back(std::make_pair(60.0, 0.5));
			tbl.push_back(std::make_pair(100.0, 0.5));
			tbl.push_back(std::make_pair(100.0, 0.8));
			tbl.push_back(std::make_pair(200.0, 1.0));
			const LedDrive::FluxModel model(tbl);

			Assert::IsTrue(std::isfinite(model.Flux(100.0)), L"Duplicate x-knot must not produce NaN");
			Assert::IsTrue(std::isfinite(model.Flux(std::numeric_limits<double>::quiet_NaN())),
				L"NaN input to Flux must return finite boundary value");
		}

		// [S4-02] RenderAhead::PlanFrame must not overflow signed int on infinite/extreme in.lead.
		BEGIN_TEST_METHOD_ATTRIBUTE(RenderAheadPlanFrame_GuardsInfiniteLead)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RenderAheadPlanFrame_GuardsInfiniteLead)
		{
			RenderAhead::FrameInput in;
			in.sourcePeriod = 1.0 / 24.0;
			in.displayPeriod = 1.0 / 60.0;
			in.firstVsync = 10.0;
			in.filmTime = 10.0;
			in.lead = std::numeric_limits<double>::infinity();

			const RenderAhead::FramePlan plan = RenderAhead::PlanFrame(in);
			Assert::IsTrue(plan.valid, L"PlanFrame must remain valid with infinite lead");
			Assert::IsTrue(plan.refreshes >= 1 && plan.refreshes <= 32, L"Owned refreshes must remain bounded");
		}

		// [S4-06] OpenLoopDisplayRate::LateRefreshes must saturate instead of overflowing int.
		BEGIN_TEST_METHOD_ATTRIBUTE(OpenLoopLateRefreshes_SaturatesOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpenLoopLateRefreshes_SaturatesOverflow)
		{
			const int lateHuge = OpenLoopDisplayRate::LateRefreshes(1e12, 1.0, 1.0 / 60.0);
			Assert::AreEqual(std::numeric_limits<int>::max(), lateHuge, L"Huge delta must saturate to INT_MAX");

			const int lateInf = OpenLoopDisplayRate::LateRefreshes(
				std::numeric_limits<double>::infinity(), 1.0, 1.0 / 60.0);
			Assert::AreEqual(0, lateInf, L"Non-finite ratio must return 0");
		}

		// [S4-07] CommitMatchedRate must skip sentinel 0 when mainPresentId wraps past UINT32_MAX.
		BEGIN_TEST_METHOD_ATTRIBUTE(CommitMatchedRate_SkipsZeroSentinelOnWrap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CommitMatchedRate_SkipsZeroSentinelOnWrap)
		{
			RenderAhead::Presenter p;
			RenderAhead::MatchedRatePlan plan;
			plan.valid = true;
			plan.plannedFirstVsync = 1.0;
			plan.syncInterval = 1;
			RenderAhead::MatchedRateInput in;
			in.renderAheadOn = true;
			in.mainPresentId = std::numeric_limits<uint32_t>::max();
			in.displayPeriod = 1.0 / 60.0;
			in.sourcePeriod = 1.0 / 60.0;

			Assert::IsTrue(RenderAhead::CommitMatchedRate(p, plan, in),
				L"CommitMatchedRate must succeed when plan.valid and renderAheadOn are true");
			Assert::AreEqual(static_cast<uint32_t>(1u), p.expectedPresent,
				L"Wraparound from UINT32_MAX must yield 1, never sentinel 0");
		}
	};
}
