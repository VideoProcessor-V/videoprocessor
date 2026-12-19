// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Deep-Dive Adversarial Audit (Track M1: Motion, De-judder, Camera Model, Fast Objects & Cadence)
// Additive CPU Red-Team regression tests targeting commit 13bd75b8b fixes.
// NOTE: Not registered in VideoProcessor-Test.vcxproj.items.props to avoid parallel .props conflicts;
//       add <ClCompile Include="..\\tests\\DeepDiveM1MotionDejudderCameraRedTests.cpp" /> locally on integrate.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/input/queue_timing/WindowedRate.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/consumers/InterpolationTimeline.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelMeasurement.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelSearchHints.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitStatus.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceGovernor.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceScheduler.h>
#include <VP-V/modules/motion/estimation/longpair/SeededSearch.h>

#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(DeepDiveM1MotionDejudderCameraRedTests)
	{
	public:
		// SD3-06: GuidanceGovernor must ignore +inf pairSeconds instead of recovering immediately.
		BEGIN_TEST_METHOD_ATTRIBUTE(GuidanceGovernor_InfPairSeconds_DoesNotRecover)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GuidanceGovernor_InfPairSeconds_DoesNotRecover)
		{
			CameraLink::GuidanceGovernor gov;
			CameraLink::GuidedPairResult trip;
			trip.guided = true;
			trip.plannedNarrow = 1000;
			trip.escalated = 200;
			trip.pairSeconds = 1.0 / 24.0;
			Assert::IsTrue(gov.OnPair(trip));
			Assert::IsTrue(gov.Tripped());
			const double before = gov.CooldownRemaining();

			const double posInf = std::numeric_limits<double>::infinity();
			gov.Elapse(posInf);
			Assert::IsTrue(gov.Tripped(), L"Elapse(+inf) must not clear cooldown");
			Assert::AreEqual(before, gov.CooldownRemaining(), 1e-12);

			CameraLink::GuidedPairResult infPair;
			infPair.guided = true;
			infPair.pairSeconds = posInf;
			Assert::IsFalse(gov.OnPair(infPair));
			Assert::IsTrue(gov.Tripped(), L"OnPair(+inf) must not clear cooldown");
			Assert::AreEqual(before, gov.CooldownRemaining(), 1e-12);
		}

		// SD3-08: AmbiguousTracker must not engage instantly on a single +inf pairSeconds record.
		BEGIN_TEST_METHOD_ATTRIBUTE(AmbiguousTracker_InfPairSeconds_DoesNotEngage)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AmbiguousTracker_InfPairSeconds_DoesNotEngage)
		{
			CameraLink::AmbiguousTracker tracker;
			const double posInf = std::numeric_limits<double>::infinity();
			Assert::IsFalse(tracker.Observe(CameraModel::Reason::Ambiguous, posInf));
			Assert::IsFalse(tracker.Engaged(), L"Single +inf Ambiguous must not engage");
			Assert::AreEqual(0.0, tracker.Seconds(), 1e-12);
		}

		// SD3-10: SameCameraPair must treat non-finite pairSeconds as unknown (accepted).
		BEGIN_TEST_METHOD_ATTRIBUTE(SameCameraPair_InfPairSeconds_TreatedAsUnknown)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SameCameraPair_InfPairSeconds_TreatedAsUnknown)
		{
			CameraModel::CameraMotion rec;
			rec.pairFrom = 10;
			rec.pairSeconds = 1.0 / 24.0;
			const double posInf = std::numeric_limits<double>::infinity();
			Assert::IsTrue(CameraLink::SameCameraPair(rec, 0, posInf));
			rec.pairSeconds = posInf;
			Assert::IsTrue(CameraLink::SameCameraPair(rec, 0, 1.0 / 24.0));
		}

		// SD3-11: TemporalFilter::Predict must ignore +inf dtSeconds and produce finite output.
		BEGIN_TEST_METHOD_ATTRIBUTE(TemporalFilter_PredictInfDt_StaysFinite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TemporalFilter_PredictInfDt_StaysFinite)
		{
			CameraModel::TemporalFilter filter;
			CameraModel::SimilarityRates m;
			m.tx = 10.0;
			m.ty = -5.0;
			m.logScale = 0.0;
			m.angle = 0.0;
			filter.Update(1.0 / 24.0, m, nullptr);
			m.tx = 20.0;
			filter.Update(1.0 / 24.0, m, nullptr);

			CameraModel::SimilarityRates predInf;
			CameraModel::SimilarityRates predZero;
			Assert::IsTrue(filter.Predict(std::numeric_limits<double>::infinity(), predInf));
			Assert::IsTrue(filter.Predict(0.0, predZero));
			Assert::IsTrue(std::isfinite(predInf.tx));
			Assert::IsTrue(std::isfinite(predInf.ty));
			Assert::AreEqual(predZero.tx, predInf.tx, 1e-12);
			Assert::AreEqual(predZero.ty, predInf.ty, 1e-12);
		}

		// SD3-04: BuildMeasurementPlan must reject NaN confidence.
		BEGIN_TEST_METHOD_ATTRIBUTE(GlobalModelMeasurement_NanConfidenceRejected)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GlobalModelMeasurement_NanConfidenceRejected)
		{
			CameraModel::CameraMotion prev;
			prev.valid = true;
			prev.reason = CameraModel::Reason::Ok;
			prev.confidence = std::numeric_limits<double>::quiet_NaN();
			prev.pairSeconds = 1.0 / 24.0;
			prev.picture = { 0, 0, 1920, 1080 };

			CameraModel::MeasurementSwitches sw;
			sw.modelGlobal = true;
			CameraModel::MeasurementConfig cfg;
			CameraModel::MeasurementInput in;
			in.prev = &prev;
			in.nextPairSeconds = 1.0 / 24.0;

			const CameraModel::MeasurementPlan plan = CameraModel::BuildMeasurementPlan(sw, cfg, in);
			Assert::IsFalse(plan.Active(), L"NaN confidence must fail confidence gate");
			Assert::IsTrue(plan.fallbackReason != nullptr);
		}

		// SD3-05: BuildHints must keep unscaled finite model vectors when nextPairSeconds is +inf.
		BEGIN_TEST_METHOD_ATTRIBUTE(GlobalModelSearchHints_InfPairSeconds_FallsBackToUnitScale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GlobalModelSearchHints_InfPairSeconds_FallsBackToUnitScale)
		{
			CameraModel::CameraMotion prev;
			prev.valid = true;
			prev.reason = CameraModel::Reason::Ok;
			prev.confidence = 0.9;
			prev.pairSeconds = 1.0 / 24.0;
			prev.picture = { 0, 0, 32, 32 };
			auto blocks = std::make_shared<CameraModel::BlockData>();
			blocks->gridW = 2;
			blocks->gridH = 2;
			blocks->blockSize = 16;
			blocks->label.assign(4, static_cast<uint8_t>(CameraModel::Label::Camera));
			blocks->modelX.assign(4, 3.0f);
			blocks->modelY.assign(4, -2.0f);
			prev.blocks = blocks;

			CameraModel::HintConfig cfg;
			const CameraModel::SearchHints hints = CameraModel::BuildHints(
				cfg, &prev, nullptr, nullptr, nullptr, nullptr,
				false, false, false, 1.0, 0.0, 0.0,
				std::numeric_limits<double>::infinity());
			Assert::AreEqual(size_t(4), hints.seedX.size());
			Assert::IsTrue(std::isfinite(hints.seedX[0]));
			Assert::AreEqual(3.0f, hints.seedX[0], 1e-6f);
			Assert::AreEqual(-2.0f, hints.seedY[0], 1e-6f);
		}

		// SD2-F02: InterpolationTimeline::Plan must sanitize non-finite pts on guard exit.
		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationTimeline_NanPts_SanitizedToFinite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationTimeline_NanPts_SanitizedToFinite)
		{
			InterpolationTimeline::Timeline tl;
			const auto& out = tl.Plan(1, 1, std::numeric_limits<double>::quiet_NaN(), 0.0, 24.0, 60.0, false);
			Assert::IsTrue(out.size() == 1);
			Assert::IsTrue(std::isfinite(out[0].pts), L"Plan output pts must be finite");
			Assert::AreEqual(0.0, out[0].phase, 1e-12);
		}

		// SD2-F03: StandaloneGap must store clamped strength matching phaseScale.
		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationTimeline_StandaloneGap_ClampsStrength)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationTimeline_StandaloneGap_ClampsStrength)
		{
			const auto dNan = InterpolationTimeline::StandaloneGap(true, std::numeric_limits<float>::quiet_NaN());
			Assert::IsTrue(dNan.keepActive);
			Assert::IsTrue(std::isfinite(dNan.strength));
			Assert::AreEqual(dNan.phaseScale, dNan.strength, 1e-6f);

			const auto dOver = InterpolationTimeline::StandaloneGap(true, 1.75f);
			Assert::AreEqual(1.0f, dOver.strength, 1e-6f);
			Assert::AreEqual(dOver.phaseScale, dOver.strength, 1e-6f);
		}

		// SD2-F07: MainPresentFor must wrap cleanly across UINT32_MAX -> 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderPolicy_MainPresentFor_WrapSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderPolicy_MainPresentFor_WrapSafe)
		{
			const uint32_t maxId = std::numeric_limits<uint32_t>::max();
			std::deque<uint32_t> extras = { maxId, 0u, 1u };
			std::deque<std::pair<uint32_t, uint32_t>> mainRefresh = { { maxId - 1u, 42u } };
			uint32_t presentCount = 1u;
			uint32_t presentRefresh = 0u;
			Assert::IsTrue(DejudderPolicy::MainPresentFor(extras, mainRefresh, presentCount, presentRefresh));
			Assert::AreEqual(maxId - 1u, presentCount);
			Assert::AreEqual(42u, presentRefresh);
		}

		// SD1-F04: SeededSearchPair must reject negative radius cleanly without OOB.
		BEGIN_TEST_METHOD_ATTRIBUTE(SeededSearch_NegativeRadius_ReturnsFalse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SeededSearch_NegativeRadius_ReturnsFalse)
		{
			std::vector<uint8_t> img(32 * 32, 128);
			VpLongPair::Field field;
			Assert::IsFalse(VpLongPair::SeededSearchPair(img.data(), img.data(), 32, 32, nullptr, field, -1));
			Assert::IsFalse(VpLongPair::SeededSearchPair(img.data(), img.data(), 32, 32, nullptr, field, -2));
		}

		// SD1-F14: SustainFramesUnreported must clamp overflow to UINT_MAX instead of UB.
		BEGIN_TEST_METHOD_ATTRIBUTE(MotionAhead_SustainFramesUnreported_ClampsOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionAhead_SustainFramesUnreported_ClampsOverflow)
		{
			const unsigned frames = MotionAhead::SustainFramesUnreported(10u, 1e-20);
			Assert::AreEqual(std::numeric_limits<unsigned>::max(), frames);
		}

		// SD4-F4: WindowedRate::RateHz must return 0.0 instead of +inf on subnormal period.
		BEGIN_TEST_METHOD_ATTRIBUTE(WindowedRate_SubnormalTimestamps_ReturnsFiniteZero)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WindowedRate_SubnormalTimestamps_ReturnsFiniteZero)
		{
			VpTiming::WindowedRate wr;
			wr.Observe(1e-310);
			wr.Observe(2e-310);
			wr.Observe(3e-310);
			const double hz = wr.RateHz();
			Assert::IsTrue(std::isfinite(hz), L"RateHz must be finite");
			Assert::AreEqual(0.0, hz, 0.0);
		}
	};
}
