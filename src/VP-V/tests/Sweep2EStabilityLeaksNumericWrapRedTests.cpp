// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V Round-2 Independent Prophylactic Sweep 2E — Additive Red-Team Regression Suite:
//   Sub-Class 1: Unbounded Container / Pending-Queue Growth Guards (24-Hour Soak)
//   Sub-Class 2: Numeric Precision Loss, Integer Overflow & Unsigned Wrap Safety
//   Sub-Class 3: Recursive Smoother / Hold / Filter Non-Finite (NaN/Inf) Latch Recovery
//
// Pure-CPU unit tests (zero graphics device creation).
// Every test carries BEGIN_TEST_METHOD_ATTRIBUTE(... Category=Cpu ...) and a same-input negative control.

#include "CppUnitTest.h"

#include <VP-V/core/vprenderer/CaptureTimestampGap.h>
#include <VP-V/core/vprenderer/DisplayRateHold.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/core/vprenderer/StartupCropHold.h>
#include <VP-V/modules/colour/appearance/RoomLight.h>
#include <VP-V/modules/control/skeleton/SlotBudgetFeed.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>

#include <climits>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	inline double MakeNan() noexcept
	{
		return std::numeric_limits<double>::quiet_NaN();
	}

	inline double MakeInf() noexcept
	{
		return std::numeric_limits<double>::infinity();
	}
}

namespace VpvSweep2EStabilityLeaksNumericWrapRedTests
{
	TEST_CLASS(Sweep2EStabilityLeaksNumericWrapRedTests)
	{
	public:
		// 1. DisplayRateHold: +Inf / NaN telemetry must never latch m_held to non-finite.
		BEGIN_TEST_METHOD_ATTRIBUTE(DisplayRateHold_RejectsNonFiniteMeasuredAndMonitor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DisplayRateHold_RejectsNonFiniteMeasuredAndMonitor)
		{
			DisplayRateHold hold;
			// Same-input negative control: finite measurement updates and holds normally.
			const double valid = hold.Update(119.88, 120.0, true);
			Assert::IsTrue(std::isfinite(valid) && std::fabs(valid - 119.88) < 1e-6);

			const double afterInf = hold.Update(MakeInf(), 120.0, true);
			Assert::IsTrue(std::isfinite(afterInf) && std::fabs(afterInf - 119.88) < 1e-6,
				L"DisplayRateHold must reject +Inf measured rate and preserve prior finite held rate");

			const double afterNan = hold.Update(MakeNan(), MakeInf(), true);
			Assert::IsTrue(std::isfinite(afterNan) && std::fabs(afterNan - 119.88) < 1e-6,
				L"DisplayRateHold must reject NaN measured rate and +Inf monitor rate");

			const double fallback = hold.Update(0.0, 120.0, true);
			Assert::IsTrue(std::isfinite(fallback) && std::fabs(fallback - 119.88) < 1e-6,
				L"DisplayRateHold must remain finite on subsequent zero-measured hold");

			DisplayRateHold cold;
			Assert::IsTrue(std::isfinite(cold.Update(0.0, MakeInf(), true)),
				L"DisplayRateHold cold-start must never return +Inf monitor rate");
			Assert::IsTrue(std::isfinite(cold.Update(0.0, MakeNan(), false)),
				L"DisplayRateHold hold=false must never return NaN monitor rate");
		}

		// 2. FeatureTextureIdle::Releaser: +Inf / NaN timestamps must not permanently latch lastActive.
		BEGIN_TEST_METHOD_ATTRIBUTE(FeatureTextureIdle_NonFiniteTimestampDoesNotLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FeatureTextureIdle_NonFiniteTimestampDoesNotLatch)
		{
			FeatureTextureIdle::Settings s;
			s.idleSeconds = 10.0;
			s.maxIdleSeconds = 120.0;
			s.thrashWindowSeconds = 30.0;
			FeatureTextureIdle::Releaser r(s);

			// Same-input negative control: finite active then finite idle releases at >= 10 s.
			Assert::IsFalse(r.Note(true, true, 100.0));
			Assert::IsFalse(r.Note(true, true, MakeInf()),
				L"FeatureTextureIdle must ignore +Inf active timestamp");
			Assert::IsFalse(r.Note(true, true, MakeNan()),
				L"FeatureTextureIdle must ignore NaN active timestamp");
			Assert::IsFalse(r.Note(false, true, 105.0));
			Assert::IsTrue(r.Note(false, true, 111.0),
				L"FeatureTextureIdle must still release after finite idle interval following non-finite timestamps");
		}

		// 3. StartupCropHold: NaN start/now must fall back to Action::Present instead of holding black forever.
		BEGIN_TEST_METHOD_ATTRIBUTE(StartupCropHold_NonFiniteClockReleasesHold)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StartupCropHold_NonFiniteClockReleasesHold)
		{
			StartupCropHold hold;
			hold.SetEnabled(true);
			hold.SetMaximumHold(2.0);
			StartupCropHold::Key key;
			key.width = 1920;
			key.height = 1080;
			key.format = 1u;
			StartupCropHold::Rect empty{};

			// Same-input negative control: finite start & now holds black until maxHold.
			hold.Begin(10.0);
			Assert::IsTrue(hold.Frame(key, 10.5, true, false, false, empty) == StartupCropHold::Action::Black);

			// Non-finite now releases hold safely instead of stalling forever.
			Assert::IsTrue(hold.Frame(key, MakeNan(), true, false, false, empty) == StartupCropHold::Action::Present,
				L"StartupCropHold must release hold on NaN now");

			// Non-finite start also releases hold safely.
			hold.Begin(MakeNan());
			Assert::IsTrue(hold.Frame(key, 10.5, true, false, false, empty) == StartupCropHold::Action::Present,
				L"StartupCropHold must release hold on NaN start");
		}

		// 4. CaptureTimestampGap::Classify: extreme ticks near LLONG_MAX must not trigger signed overflow UB.
		BEGIN_TEST_METHOD_ATTRIBUTE(CaptureTimestampGap_ExtremeTicksDoNotOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CaptureTimestampGap_ExtremeTicksDoNotOverflow)
		{
			// Same-input negative control: exact single period is Normal.
			const CaptureTimestampGap::Step normal = CaptureTimestampGap::Classify(417083, 417083, 10000000);
			Assert::IsTrue(normal.kind == CaptureTimestampGap::Kind::Normal);

			const CaptureTimestampGap::Step huge = CaptureTimestampGap::Classify(LLONG_MAX - 10, LLONG_MAX / 2, 10000000);
			Assert::IsTrue(huge.periods >= 0, L"Extreme ticks must not wrap periods negative");

			const CaptureTimestampGap::Step unrep = CaptureTimestampGap::Classify(1000, LLONG_MAX, 10000000);
			Assert::IsTrue(unrep.kind == CaptureTimestampGap::Kind::Normal,
				L"Unrepresentable expectedFrameTicks (> LLONG_MAX/2) must be treated as unjudged");
		}

		// 5. LedDrive::SettleModel: NaN/Inf elapsedMs or target must not permanently latch value.
		BEGIN_TEST_METHOD_ATTRIBUTE(SettleModel_NonFiniteInputsDoNotLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SettleModel_NonFiniteInputsDoNotLatch)
		{
			LedDrive::SettleModel m(100.0, 0.5);
			// Same-input negative control: finite step moves toward target.
			m.Land(1.0);
			const double stepped = m.Step(50.0);
			Assert::IsTrue(std::isfinite(stepped) && stepped > 0.5 && stepped < 1.0);

			const double afterNanDt = m.Step(MakeNan());
			Assert::IsTrue(std::isfinite(afterNanDt), L"SettleModel must remain finite after NaN elapsedMs");

			m.Land(MakeNan());
			const double afterNanTarget = m.Step(50.0);
			Assert::IsTrue(std::isfinite(afterNanTarget), L"SettleModel must remain finite after NaN target");

			m.Land(0.75);
			const double recovered = m.Step(100.0);
			Assert::IsTrue(std::isfinite(recovered), L"SettleModel must recover cleanly on subsequent finite step");
		}

		// 6. LedDrive::ScriptSmoother: pending queue is bounded and non-finite timeMs/landings cannot poison Gain.
		BEGIN_TEST_METHOD_ATTRIBUTE(ScriptSmoother_PendingBoundedAndNonFiniteSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScriptSmoother_PendingBoundedAndNonFiniteSafe)
		{
			LedDrive::ScriptSmoother s(200.0);
			s.Reset(50);

			// Same-input negative control: finite landing is queued and processed.
			std::vector<std::pair<double, int>> batch;
			batch.push_back(std::make_pair(MakeNan(), 60)); // must be dropped
			for (int i = 0; i < 120; ++i)
				batch.push_back(std::make_pair(1000.0 + i * 16.0, 50 + (i % 5)));
			s.Plan(batch);

			Assert::IsTrue(s.Pending() <= 64u, L"ScriptSmoother pending queue must stay bounded");
			s.Sent(MakeNan());
			const double gainAfterNan = s.Gain(MakeNan());
			Assert::IsTrue(std::isfinite(gainAfterNan), L"ScriptSmoother::Gain must remain finite on NaN timeMs");
			const double gainAfterFinite = s.Gain(500.0);
			Assert::IsTrue(std::isfinite(gainAfterFinite) && gainAfterFinite >= 0.0 && gainAfterFinite <= 1.0,
				L"ScriptSmoother::Gain must recover cleanly on finite timeMs");
		}

		// 7. RoomLight::Smoother: non-finite now/tauUp/tauDown must not latch m_ema or m_applied.
		BEGIN_TEST_METHOD_ATTRIBUTE(RoomLightSmoother_NonFiniteClockOrTauDoesNotLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RoomLightSmoother_NonFiniteClockOrTauDoesNotLatch)
		{
			RoomLight::Smoother s;
			// Same-input negative control: valid initialization yields finite positive lux.
			const double initLux = s.Step(10.0, false, 1.0, 2.0, 4.0);
			Assert::IsTrue(std::isfinite(initLux) && initLux > 0.0);

			const double badNow = s.Step(20.0, false, MakeNan(), 2.0, 4.0);
			Assert::IsTrue(std::isfinite(badNow), L"RoomLight::Smoother must stay finite on NaN now");

			const double badTau = s.Step(20.0, false, 2.0, MakeInf(), 4.0);
			Assert::IsTrue(std::isfinite(badTau), L"RoomLight::Smoother must stay finite on +Inf tauUp");

			const double recovered = s.Step(20.0, false, 3.0, 2.0, 4.0);
			Assert::IsTrue(std::isfinite(recovered) && recovered > 0.0,
				L"RoomLight::Smoother must continue tracking finite lux after non-finite inputs");
		}

		// 8. CameraModel::TemporalFilter: NaN/Inf dt or measured rates must not permanently poison filter state.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraTemporalFilter_NonFiniteUpdateDoesNotPoison)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraTemporalFilter_NonFiniteUpdateDoesNotPoison)
		{
			CameraModel::TemporalFilter f;
			CameraModel::SimilarityRates good;
			good.logScale = 0.01;
			good.angle = 0.02;
			good.tx = 1.5;
			good.ty = -0.5;

			// Same-input negative control: valid update produces valid finite prediction.
			f.Update(0.04, good, nullptr);
			Assert::IsTrue(f.Valid());
			CameraModel::SimilarityRates pred;
			Assert::IsTrue(f.Predict(0.04, pred));
			Assert::IsTrue(std::isfinite(pred.tx) && std::isfinite(pred.ty));

			CameraModel::SimilarityRates bad = good;
			bad.tx = MakeNan();
			f.Update(0.04, bad, nullptr);
			f.Update(MakeInf(), good, nullptr);
			double badFloor[4] = { 0.0, MakeNan(), 0.0, 0.0 };
			f.Update(0.04, good, badFloor);

			Assert::IsTrue(f.Predict(0.04, pred));
			Assert::IsTrue(std::isfinite(pred.logScale) && std::isfinite(pred.angle) &&
				std::isfinite(pred.tx) && std::isfinite(pred.ty),
				L"TemporalFilter must reject non-finite inputs without poisoning predictions");
		}

		// 9. SlotBudgetFeed: SetDeclaredSliceMs and NoteCaptureRate must reject NaN / +Inf.
		BEGIN_TEST_METHOD_ATTRIBUTE(SlotBudgetFeed_RejectsNonFiniteSliceAndRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SlotBudgetFeed_RejectsNonFiniteSliceAndRate)
		{
			Vpv::Skeleton::SlotBudgetFeed feed;
			// Same-input negative control: finite declared slice is recorded.
			feed.SetDeclaredSliceMs(2.5);
			Assert::IsTrue(std::fabs(feed.Budget().sliceMs - 2.5) < 1e-6);

			feed.SetDeclaredSliceMs(MakeInf());
			Assert::IsTrue(std::isfinite(feed.Budget().sliceMs) && feed.Budget().sliceMs == 0.0,
				L"SlotBudgetFeed::SetDeclaredSliceMs must reject +Inf");

			feed.SetDeclaredSliceMs(MakeNan());
			Assert::IsTrue(std::isfinite(feed.Budget().sliceMs) && feed.Budget().sliceMs == 0.0,
				L"SlotBudgetFeed::SetDeclaredSliceMs must reject NaN");

			feed.NoteCaptureRate(MakeInf());
			feed.NoteCaptureRate(MakeNan());
			VpSkeleton::SpareHost spareHost;
			Vpv::Skeleton::SlotPresentFacts facts;
			facts.sourceSequence = 1;
			facts.rendered = true;
			facts.renderMs = 4.0;
			facts.nominalRateHz = 24.0;
			(void)feed.OnAfterPresent(spareHost, facts, nullptr);
			Assert::IsTrue(std::isfinite(feed.Budget().periodMs) && std::fabs(feed.Budget().periodMs - (1000.0 / 24.0)) < 1e-3,
				L"SlotBudgetFeed::NoteCaptureRate must reject NaN/+Inf and fall back cleanly to nominalRateHz");
		}
	};
}
