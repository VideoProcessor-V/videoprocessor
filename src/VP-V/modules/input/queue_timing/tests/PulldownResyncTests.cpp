// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Q0-A: the pulldown's resync policy (PulldownResync.h). Pure helpers; no Indicator method beyond
// Advance is needed (the cause is passed as an argument).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/queue_timing/PulldownResync.h>
#include <VP-V/modules/input/queue_timing/WindowedRate.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpResync;
using VpIndicator::Bit;

namespace Tests
{
	namespace PulldownResyncQ0
	{
		constexpr VpIndicator::CounterMask F = Bit(VpIndicator::kFull);
		constexpr VpIndicator::CounterMask M = Bit(VpIndicator::kContinuity);
		constexpr VpIndicator::CounterMask T = Bit(VpIndicator::kTiming);

		// A test-only cadence class: below 40 Hz, below 80 Hz, above (the policy has no rates of its own).
		int ClassOf(double hz) { return hz < 40.0 ? 0 : (hz < 80.0 ? 1 : 2); }

		PulldownResyncPolicy::Input In(VpIndicator::CounterMask changed, Cause full = Cause::None,
			double oldHz = 59.94, double newHz = 59.94, bool edge = false)
		{
			PulldownResyncPolicy::Input i;
			i.changed = changed;
			i.fullCause = full;
			i.oldHz = oldHz;
			i.newHz = newHz;
			i.modeWasOnNowOff = edge;
			return i;
		}

		PulldownResyncAction Decide(const PulldownResyncPolicy::Input& i)
		{
			return PulldownResyncPolicy::Decide(i, PulldownResyncPolicy::ClassFn(ClassOf));
		}
	}

	TEST_CLASS(PulldownResyncTests)
	{
	public:
		TEST_METHOD(NothingChangedDoesNothing)
		{
			Assert::IsTrue(PulldownResyncQ0::Decide(PulldownResyncQ0::In(0)).None());
			// A continuity-only change is not the pulldown's reader row.
			Assert::IsTrue(PulldownResyncQ0::Decide(PulldownResyncQ0::In(PulldownResyncQ0::M)).None());
		}

		TEST_METHOD(FullLiveQueueResetIsAbsorbed)
		{
			const PulldownResyncAction a = PulldownResyncQ0::Decide(
				PulldownResyncQ0::In(PulldownResyncQ0::F, Cause::LiveQueueReset));
			Assert::IsTrue(a.absorb);
			Assert::IsFalse(a.reset);
			Assert::IsFalse(a.rederiveHz);
		}

		TEST_METHOD(AnyOtherFullResets)
		{
			const Cause causes[] = { Cause::Start, Cause::StartAfterSourceChange, Cause::InPlaceSourceChange,
				Cause::RendererReset, Cause::CalibrationStart, Cause::QueueGenerationOther, Cause::FileDiscontinuity,
				Cause::CounterBackwards, Cause::TimestampBreakLarge, Cause::SourceFormatChanged };
			for (Cause c : causes)
			{
				const PulldownResyncAction a = PulldownResyncQ0::Decide(PulldownResyncQ0::In(PulldownResyncQ0::F, c));
				Assert::IsTrue(a.reset);
				Assert::IsFalse(a.absorb);
			}
		}

		TEST_METHOD(UnknownFullCauseResets)
		{
			const PulldownResyncAction a = PulldownResyncQ0::Decide(PulldownResyncQ0::In(PulldownResyncQ0::F, Cause::None));
			Assert::IsTrue(a.reset);
			Assert::IsFalse(a.absorb);
		}

		TEST_METHOD(FullWinsOverTiming)
		{
			// FULL + timing together: a seek with a rate step is absorbed (no rederive, no class reset)...
			const PulldownResyncAction seek = PulldownResyncQ0::Decide(PulldownResyncQ0::In(
				PulldownResyncQ0::F | PulldownResyncQ0::T, Cause::LiveQueueReset, 59.94, 24.0));
			Assert::IsTrue(seek.absorb);
			Assert::IsFalse(seek.reset || seek.rederiveHz || seek.resetOnClassChange);
			// ... and any other FULL with timing is one reset.
			const PulldownResyncAction other = PulldownResyncQ0::Decide(PulldownResyncQ0::In(
				PulldownResyncQ0::F | PulldownResyncQ0::T, Cause::InPlaceSourceChange, 59.94, 59.94));
			Assert::IsTrue(other.reset);
			Assert::IsFalse(other.absorb || other.rederiveHz);
		}

		TEST_METHOD(TimingOnlyRederivesHzAndKeepsTheLock)
		{
			// 59.94 -> 59.96: the same class.
			const PulldownResyncAction a = PulldownResyncQ0::Decide(
				PulldownResyncQ0::In(PulldownResyncQ0::T, Cause::None, 59.94, 59.96));
			Assert::IsTrue(a.rederiveHz);
			Assert::IsFalse(a.reset || a.absorb || a.resetOnClassChange);
		}

		TEST_METHOD(TimingClassChangeResets)
		{
			const PulldownResyncAction a = PulldownResyncQ0::Decide(
				PulldownResyncQ0::In(PulldownResyncQ0::T, Cause::None, 59.94, 29.97));
			Assert::IsTrue(a.rederiveHz);
			Assert::IsTrue(a.resetOnClassChange);
			Assert::IsTrue(a.reset);
		}

		TEST_METHOD(TimingWithUnknownRateOnlyRederives)
		{
			const PulldownResyncAction zeroOld = PulldownResyncQ0::Decide(
				PulldownResyncQ0::In(PulldownResyncQ0::T, Cause::None, 0.0, 29.97));
			Assert::IsTrue(zeroOld.rederiveHz);
			Assert::IsFalse(zeroOld.reset);
			const PulldownResyncAction noFn = PulldownResyncPolicy::Decide(
				PulldownResyncQ0::In(PulldownResyncQ0::T, Cause::None, 59.94, 29.97), PulldownResyncPolicy::ClassFn());
			Assert::IsTrue(noFn.rederiveHz);
			Assert::IsFalse(noFn.reset);
		}

		TEST_METHOD(ModeOnToOffResetsOnceViaTheLatch)
		{
			ModeEdgeLatch latch;
			Assert::IsFalse(latch.Consume(false), L"starts off: no edge");
			Assert::IsFalse(latch.Consume(true), L"off -> on is not the edge");
			Assert::IsFalse(latch.Consume(true));
			const bool edge = latch.Consume(false);
			Assert::IsTrue(edge, L"on -> off");
			Assert::IsFalse(latch.Consume(false), L"consumed once");
			const PulldownResyncAction a = PulldownResyncQ0::Decide(PulldownResyncQ0::In(0, Cause::None, 59.94, 59.94, edge));
			Assert::IsTrue(a.reset);
			Assert::IsFalse(a.absorb);
		}

		TEST_METHOD(ModeEdgeWinsOverAbsorb)
		{
			const PulldownResyncAction a = PulldownResyncQ0::Decide(PulldownResyncQ0::In(
				PulldownResyncQ0::F, Cause::LiveQueueReset, 59.94, 59.94, true));
			Assert::IsTrue(a.reset);
			Assert::IsFalse(a.absorb);
		}

		TEST_METHOD(SignalHzUsesTheWindowedRateOnlyWhenDriving)
		{
			Shadow shadow;
			Assert::AreEqual(23.976, PulldownSignalHz(shadow, 23.976), 1e-12, L"off: Bill's value");
			shadow.Configure(Shadow::Mode::Shadow, 32);
			Assert::AreEqual(50.0, PulldownSignalHz(shadow, 50.0), 1e-12, L"shadow does not drive");
			shadow.Configure(Shadow::Mode::On, 32);
			Assert::AreEqual(50.0, PulldownSignalHz(shadow, 50.0), 1e-12, L"driving but the window has not filled (0)");

			// Populate the 10 s windowed rate at 59.94 Hz (60000/1001) while in Shadow mode.
			shadow.Configure(Shadow::Mode::Shadow, 32);
			for (uint64_t i = 1; i <= 620; ++i)
			{
				EnqueueFacts f;
				f.sequence = i;
				f.queueGeneration = 1;
				f.stateKey = 0x1000;
				f.formatKey = 1;
				f.frameCounter = i;
				f.timestampTicks = static_cast<int64_t>(i * 1001);
				f.ticksPerSecond = 60000;
				f.measuredRateHz = 59.94;
				shadow.OnEnqueue(f, static_cast<double>(i) * 1001.0 / 60000.0);
			}
			constexpr double kExactNtscHz = 60000.0 / 1001.0;
			Assert::AreEqual(kExactNtscHz, shadow.WindowedRateHz(), 1e-9, L"windowed rate populated at exact 60000/1001 Hz");
			Assert::AreEqual(50.0, PulldownSignalHz(shadow, 50.0), 1e-12, L"shadow still returns fallback even when window is full");
			shadow.Configure(Shadow::Mode::On, 32);
			Assert::AreEqual(kExactNtscHz, PulldownSignalHz(shadow, 50.0), 1e-9, L"driving uses the populated exact 60000/1001 Hz windowed rate");
		}

		// AUD02-G12: WindowedRate::Observe m_count==2 startup outlier trimming, multi-sample stale head eviction,
		// and dtNow > 1.5 * dtPrev negative control reset.
		BEGIN_TEST_METHOD_ATTRIBUTE(WindowedRateTrimsStartupOutlierEvictsStaleHeadAndResetsOnGap)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WindowedRateTrimsStartupOutlierEvictsStaleHeadAndResetsOnGap)
		{
			// 1. Startup outlier trimming: 0.0, 0.5, 0.52 (dtPrev = 0.5 > 1.5 * 0.02) trims 0.0 and converges to 50 Hz.
			{
				VpTiming::WindowedRate wr(2.0);
				wr.Observe(0.0);
				wr.Observe(0.5);
				wr.Observe(0.52);
				Assert::AreEqual<size_t>(2u, wr.Samples(), L"startup outlier 0.0 trimmed leaving 0.5 and 0.52");
				for (int i = 2; i <= 110; ++i)
					wr.Observe(0.5 + 0.02 * static_cast<double>(i));
				Assert::IsTrue(wr.Valid(), L"window fills after startup outlier trim");
				Assert::AreEqual(50.0, wr.RateHz(), 1e-6, L"trimmed window converges to 50.0 Hz");
			}

			// 2. Multi-sample stale head eviction: 0.0, 0.02, 0.04, 5.0 evicts all 3 stale samples in one pass.
			{
				VpTiming::WindowedRate wr(2.0);
				wr.Observe(0.0);
				wr.Observe(0.02);
				wr.Observe(0.04);
				Assert::AreEqual<size_t>(3u, wr.Samples());
				wr.Observe(5.0);
				Assert::AreEqual<size_t>(1u, wr.Samples(), L"all 3 stale samples evicted, keeping only 5.0");
				Assert::IsFalse(wr.Valid(), L"single sample after eviction is not Valid");
			}

			// 3. Negative control: 0.0, 0.02, 0.10 (dtNow = 0.08 > 1.5 * 0.02) resets to Samples()==1, !Valid().
			{
				VpTiming::WindowedRate wr(2.0);
				wr.Observe(0.0);
				wr.Observe(0.02);
				wr.Observe(0.10);
				Assert::AreEqual<size_t>(1u, wr.Samples(), L"negative control: dtNow > 1.5 * dtPrev resets window to 1 sample");
				Assert::IsFalse(wr.Valid(), L"negative control: reset window is not Valid");
			}
		}
	};
}
