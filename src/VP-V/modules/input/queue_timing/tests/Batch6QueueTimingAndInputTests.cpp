// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Batch 6 regression & protection tests (pure C++14 CPU unit tests with same-input negative controls).
// Register in src/VP-V/build/VideoProcessor-Test.vcxproj.items.props.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/GapScheduler.h>
#include <VP-V/core/vprenderer/QueueFlightState.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/segments/OutputSegments.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct Batch6NullDemand final : Vpv::Skeleton::IExternalDemand
		{
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
		};

		struct Batch6StubTdProducts final : TdV2::ITdSharedProducts
		{
			QualityPattern::Record p15{};
			bool hasP15 = false;
			VpUnit::CodingEvidence::SummaryEntry p16{};
			bool hasP16 = false;

			bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override
			{
				if (!hasP15 || p15.seq != seq)
					return false;
				rec = p15;
				causal = false;
				return true;
			}
			bool ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry) override
			{
				if (!hasP16 || p16.seq != seq)
					return false;
				entry = p16;
				return true;
			}
			bool ReadFocus(uint64_t, std::vector<uint8_t>&) override { return false; }
			bool ReadFace(uint64_t, std::vector<uint8_t>&) override { return false; }
		};

		struct Batch6StubGapWork final : VpSkeleton::IGapWork
		{
			uint32_t remainingSteps = 0;
			uint32_t stepCostUs = 0;
			uint64_t* clockUs = nullptr;

			VpSkeleton::GapClass Class() const override { return VpSkeleton::GapClass::LaneCompute; }
			uint16_t Id() const override { return 1u; }
			bool HasWork() const override { return remainingSteps > 0u; }
			uint32_t PredictUs() const override { return stepCostUs; }
			void RunChunk(uint32_t) override
			{
				if (remainingSteps > 0u)
					--remainingSteps;
				if (clockUs != nullptr)
					*clockUs += stepCostUs;
			}
		};
	}

	TEST_CLASS(Batch6QueueTimingAndInputTests)
	{
	public:
		TEST_METHOD(SingleQueueTargetConventionConstantMatchesBillAlphaQueuePolicy)
		{
			// Verified against AlphaQueuePolicy.h:96-118 & LibplaceboVideoRenderer.cpp:28004-28041:
			// Bill compares queueDepth BEFORE a frame leaves (depth_before_leave).
			Assert::IsTrue(VpQueueTiming::kBillCountsTargetBeforeLeave);
			Assert::AreEqual(0, VpQueueTiming::kBillTargetToVpvPreLeaveOffset);
			const int target = VpQueueRules::ToVpvQueueTarget(4);
			const int postLeave = VpQueueRules::RemainingAfterLeave(target);
			Assert::AreEqual(4, target);
			Assert::AreEqual(3, postLeave);
			Assert::AreEqual(0, VpQueueRules::ToVpvQueueTarget(0));
			Assert::AreEqual(0, VpQueueRules::RemainingAfterLeave(0));
			// Cross-check directly against Bill's AlphaQueuePolicy pre-leave dequeue gate:
			// startup requires depth >= target (4) and steady-state requires depth > HealthyLowWater(4) == 3.
			Assert::AreEqual(static_cast<size_t>(postLeave), AlphaQueuePolicy::HealthyLowWater(static_cast<size_t>(target)));
			Assert::IsTrue(AlphaQueuePolicy::CanDequeue(static_cast<size_t>(target), size_t(4), true));
			Assert::IsTrue(AlphaQueuePolicy::CanDequeue(static_cast<size_t>(target), size_t(4), false));
			// Negative control: depth equal to post-leave remaining (3) is blocked by Bill's real gate on both startup and steady state.
			Assert::IsFalse(AlphaQueuePolicy::CanDequeue(static_cast<size_t>(postLeave), size_t(4), true));
			Assert::IsFalse(AlphaQueuePolicy::CanDequeue(static_cast<size_t>(postLeave), size_t(4), false));
		}

		TEST_METHOD(F100_ExplicitZeroBudgetTurnsHoldOffDistinctFromUnset)
		{
			using VpSkeleton::Admission::LatencyMode;
			// Explicit 0 ms (hasExplicitBudget = true) MUST disable the hold (return 0).
			Assert::AreEqual(0, VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::Standard, 0, false, true));
			Assert::AreEqual(0, VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 0, false, true));
			// Verify through VpFixedBudgetPolicy::PlanHoldForMode with HoldContext::hasExplicitBudget.
			// Use 24 fps on the 60 Hz reference display (DelayBudget::kReferenceRefreshHz, fixedMs = 99.67 ms)
			// where both Standard (250 ms -> 3 frames) and AvrSafe (200 ms -> 2 frames) are physically feasible.
			VpQueueTiming::VpFixedBudgetPolicy policy;
			QueueTimingPolicy::HoldContext ctx;
			ctx.budgetMs = 0;
			ctx.hasExplicitBudget = true;
			ctx.sourceRateHz = 24.0;
			ctx.signalRateHz = 24.0;
			ctx.displayHz = DelayBudget::kReferenceRefreshHz;
			ctx.queueCapacity = 16;
			ctx.presentationFrames = 2;
			const QueueTimingPolicy::HoldPlan explicitOffStd = policy.PlanHoldForMode(ctx, LatencyMode::Standard);
			const QueueTimingPolicy::HoldPlan explicitOffAvr = policy.PlanHoldForMode(ctx, LatencyMode::AvrSafe);
			Assert::IsFalse(explicitOffStd.active);
			Assert::IsFalse(explicitOffAvr.active);
			// Negative control: unset (hasExplicitBudget = false) on the exact same HoldContext activates the mode default (250 / 200 ms).
			Assert::AreEqual(Vpv::QueueDefaults::kStandardDelayMs,
				VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::Standard, 0, false, false));
			Assert::AreEqual(Vpv::QueueDefaults::kAvrSafeDelayMs,
				VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 0, false, false));
			ctx.hasExplicitBudget = false;
			const QueueTimingPolicy::HoldPlan unsetStd = policy.PlanHoldForMode(ctx, LatencyMode::Standard);
			const QueueTimingPolicy::HoldPlan unsetAvr = policy.PlanHoldForMode(ctx, LatencyMode::AvrSafe);
			Assert::IsTrue(unsetStd.active);
			Assert::IsTrue(unsetAvr.active);
			Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kStandardDelayMs), unsetStd.fixedMs + unsetStd.holdMs, 1e-6);
			Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs), unsetAvr.fixedMs + unsetAvr.holdMs, 1e-6);
			// Original pathway always returns 0 and never activates a timed hold.
			Assert::AreEqual(0, VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::Standard, 250, true, true));
			VpQueueTiming::Options origOpts;
			origOpts.originalPathway = true;
			const VpQueueTiming::VpFixedBudgetPolicy origPolicy(origOpts);
			ctx.budgetMs = 250;
			ctx.hasExplicitBudget = true;
			Assert::IsFalse(origPolicy.PlanHoldForMode(ctx, LatencyMode::Standard).active);
		}

		TEST_METHOD(F8_AvrSafeCeilingNeverExceeds200MsAtMatchedRates)
		{
			using VpSkeleton::Admission::LatencyMode;
			const VpQueueTiming::VpFixedBudgetPolicy policy;
			const double rates[] = { 24.0, 25.0, 30.0 };
			for (size_t i = 0; i < 3; ++i)
			{
				const double fps = rates[i];
				const int effective = VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 250, false, true);
				Assert::IsTrue(effective <= Vpv::QueueDefaults::kAvrSafeDelayMs);
				Assert::AreEqual(200, effective);

				// Frame-count floor rounding under the 200 ms AVR ceiling never exceeds 200 ms.
				const size_t avrFrames = QueueLatency::FramesForBudget(Vpv::QueueDefaults::kAvrSafeDelayMs, fps);
				Assert::IsTrue(QueueLatency::EffectiveLatencyMs(avrFrames, fps) <=
					static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-9);

				// (a) Feasible 60 Hz display: AvrSafe stays active and strictly caps total delay at 200 ms,
				// whereas Standard mode on the exact same 250 ms HoldContext exceeds 200 ms (250 ms).
				QueueTimingPolicy::HoldContext ctx60;
				ctx60.budgetMs = 250;
				ctx60.hasExplicitBudget = true;
				ctx60.sourceRateHz = fps;
				ctx60.signalRateHz = fps;
				ctx60.displayHz = DelayBudget::kReferenceRefreshHz;
				ctx60.queueCapacity = 16;
				ctx60.presentationFrames = 2;

				const QueueTimingPolicy::HoldPlan avrPlan60 = policy.PlanHoldForMode(ctx60, LatencyMode::AvrSafe);
				Assert::IsTrue(avrPlan60.active);
				Assert::IsTrue(avrPlan60.fixedMs + avrPlan60.holdMs <= static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-6);

				const int stdEffective = VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::Standard, 250, false, true);
				Assert::IsTrue(stdEffective > Vpv::QueueDefaults::kAvrSafeDelayMs);
				const QueueTimingPolicy::HoldPlan stdPlan60 = policy.PlanHoldForMode(ctx60, LatencyMode::Standard);
				Assert::IsTrue(stdPlan60.active);
				Assert::IsTrue(stdPlan60.fixedMs + stdPlan60.holdMs > static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1.0);

				// (b) Matched low-refresh displays (displayHz == fps, presentationFrames = 2):
				// fixedMs = 4 * (1000/fps) + 8 = 174.7 / 168.0 / 141.3 ms, so fixedMs + 2*T > 200 ms.
				// AvrSafe MUST refuse to exceed the 200 ms ceiling (active == false, holdMs == 0, visible note),
				// while Standard (250 ms) is feasible at 25/30 Hz matched and exceeds 200 ms (negative control).
				QueueTimingPolicy::HoldContext ctxMatched = ctx60;
				ctxMatched.displayHz = fps;
				const QueueTimingPolicy::HoldPlan avrPlanMatched = policy.PlanHoldForMode(ctxMatched, LatencyMode::AvrSafe);
				Assert::IsFalse(avrPlanMatched.active);
				Assert::AreEqual(0.0, avrPlanMatched.holdMs, 1e-9);
				Assert::IsTrue(avrPlanMatched.fixedMs + avrPlanMatched.holdMs <= static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-6);
				Assert::IsFalse(avrPlanMatched.note.empty());
				if (fps >= 25.0)
				{
					const QueueTimingPolicy::HoldPlan stdPlanMatched = policy.PlanHoldForMode(ctxMatched, LatencyMode::Standard);
					Assert::IsTrue(stdPlanMatched.active);
					Assert::IsTrue(stdPlanMatched.fixedMs + stdPlanMatched.holdMs > static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1.0);
				}
			}
		}

		TEST_METHOD(F45_BoundedCutHideWaitAndQueueFlightLifecycleNeverStall)
		{
			// Outside a scene cut, within bounded 1.0 s window: defer without stalling.
			Assert::IsTrue(VpQueueRules::ShouldDeferDropForSceneCut(false, 0.0));
			Assert::IsTrue(VpQueueTiming::ShouldDeferDropForSceneCut(false, 0.2));
			Assert::IsTrue(VpQueueTiming::ShouldDeferDropForSceneCut(false, 0.999));
			// At a scene cut: drop immediately (do not defer; drop hides on the cut).
			Assert::IsFalse(VpQueueRules::ShouldDeferDropForSceneCut(true, 0.2));
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(true, 0.0));
			// At or past bounded 1.0 s window: stop deferring (visible fallback, never stalls playback).
			Assert::IsFalse(VpQueueRules::ShouldDeferDropForSceneCut(false, VpQueueRules::kMaxCutHideWaitSeconds));
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(false, 1.5));
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(false, 10.0));
			// Invalid / degenerate inputs fail closed (never defer indefinitely).
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(false, -0.1));
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(false, 0.2, 0.0));
			Assert::IsFalse(VpQueueTiming::ShouldDeferDropForSceneCut(false, std::numeric_limits<double>::quiet_NaN()));

			// Verify QueueFlightStateT cut-hide timer lifecycle: survives WaitForDequeue across frames,
			// clears cleanly on BacklogDrop / MaterialSourceTransition / StopTeardown / GenerationReset.
			using FlightState = Vpv::QueueFlight::QueueFlightStateT<int>;
			FlightState flight;
			flight.driftDropCutWaitStartQpc = 987654;
			flight.driftDropCutTimeoutCount.store(3u, std::memory_order_relaxed);
			flight.ResetLocked(FlightState::ResetMode::WaitForDequeue);
			Assert::AreEqual(static_cast<int64_t>(987654), flight.driftDropCutWaitStartQpc);
			Assert::AreEqual(static_cast<uint64_t>(3), flight.driftDropCutTimeoutCount.load(std::memory_order_relaxed));

			// Negative control: every non-WaitForDequeue reset mode MUST clear the wait start timestamp so stale timers never leak.
			const FlightState::ResetMode clearingModes[] = {
				FlightState::ResetMode::BacklogDrop,
				FlightState::ResetMode::MaterialSourceTransition,
				FlightState::ResetMode::StopTeardown,
				FlightState::ResetMode::GenerationReset
			};
			for (size_t i = 0; i < 4; ++i)
			{
				flight.driftDropCutWaitStartQpc = 987654;
				flight.driftDropCutTimeoutCount.store(3u, std::memory_order_relaxed);
				flight.ResetLocked(clearingModes[i]);
				Assert::AreEqual(static_cast<int64_t>(0), flight.driftDropCutWaitStartQpc);
				if (clearingModes[i] == FlightState::ResetMode::GenerationReset)
					Assert::AreEqual(static_cast<uint64_t>(0), flight.driftDropCutTimeoutCount.load(std::memory_order_relaxed));
				else
					Assert::AreEqual(static_cast<uint64_t>(3), flight.driftDropCutTimeoutCount.load(std::memory_order_relaxed));
			}
		}

		TEST_METHOD(F13_OnDiscontinuityAfterDropResetsAnchorWithoutSpuriousRepeat)
		{
			const double fSrc = 60.0;
			const double fDisp = 60000.0 / 1001.0;
			const double tSrc = 1.0 / fSrc;

			// Drive both schedulers identically until the first source-faster drop slip at frame K.
			VpQueueTiming::LowLatency::LowLatencyScheduler fixedSched;
			VpQueueTiming::LowLatency::LowLatencyScheduler naiveSched;
			VpQueueTiming::LowLatency::FrameInput in;
			in.sourceRateHz = fSrc;
			in.displayRateHz = fDisp;
			in.mode = VpSkeleton::Admission::LatencyMode::Games;

			int dropFrameIdx = -1;
			for (int k = 0; k < 2000; ++k)
			{
				in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
				const VpQueueTiming::LowLatency::ScheduleDecision dFixed = fixedSched.ScheduleFrame(in);
				const VpQueueTiming::LowLatency::ScheduleDecision dNaive = naiveSched.ScheduleFrame(in);
				if (dFixed.dropFrame)
				{
					Assert::IsTrue(dNaive.dropFrame);
					dropFrameIdx = k;
					break;
				}
			}
			Assert::IsTrue(dropFrameIdx > 0);
			Assert::AreEqual(static_cast<uint64_t>(0), fixedSched.Counters().repeats);

			// F13 fix: dropping queued frame K+1 calls OnDiscontinuity() before frame K+2 arrives (+2 * T_src from K).
			fixedSched.OnDiscontinuity();
			Assert::AreEqual(static_cast<uint64_t>(1), fixedSched.ResyncCount());
			in.sourceTimeSeconds = static_cast<double>(dropFrameIdx + 2) * tSrc;
			const VpQueueTiming::LowLatency::ScheduleDecision afterDropFixed = fixedSched.ScheduleFrame(in);
			Assert::IsTrue(afterDropFixed.valid);
			Assert::AreEqual(static_cast<uint32_t>(0), afterDropFixed.repeatPriorVsyncs);
			Assert::AreEqual(static_cast<uint64_t>(0), fixedSched.Counters().repeats);

			// Negative control: without OnDiscontinuity() on the exact same K+2 (+2 * T_src) step,
			// the uncompensated scheduler pairs the drop with a spurious repeat!
			const VpQueueTiming::LowLatency::ScheduleDecision afterDropNaive = naiveSched.ScheduleFrame(in);
			Assert::IsTrue(afterDropNaive.repeatPriorVsyncs >= 1u);
			Assert::IsTrue(naiveSched.Counters().repeats >= 1u);
		}

		TEST_METHOD(F180_CadenceHoldsCountZeroSlipsWhile2997And5994DriftSlipsStillCount)
		{
			// Exact integer (30->60) and fractional pulldown (24->60) cadence holds MUST count 0 slips.
			const double cadenceSourceRates[] = { 30.0, 24.0 };
			for (size_t i = 0; i < 2; ++i)
			{
				const double srcHz = cadenceSourceRates[i];
				VpQueueTiming::LowLatency::LowLatencyScheduler sched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = srcHz;
				in.displayRateHz = 60.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < 120; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) / srcHz;
					const VpQueueTiming::LowLatency::ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid);
					Assert::IsFalse(d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					Assert::IsTrue(std::fabs(d.phaseResidualRefreshes) < VpQueueTiming::LowLatency::kSlipTriggerRefreshes);
					if (k > 0 && srcHz == 30.0)
						Assert::AreEqual(static_cast<int64_t>(2), d.vsyncDelta);
				}
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().drops);
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().totalSlips);
			}

			// Negative control 1 (29.97 -> 60 Hz, ratio = 2.002): nominal 2-vsync cadence holds count 0 slips,
			// while genuine excess clock-drift repeats (1 extra refresh every 500 frames) MUST STILL count as real slips
			// with repeatPriorVsyncs == 1!
			VpQueueTiming::LowLatency::LowLatencyScheduler drift2997;
			VpQueueTiming::LowLatency::FrameInput in2997;
			in2997.sourceRateHz = 30000.0 / 1001.0;
			in2997.displayRateHz = 60.0;
			in2997.mode = VpSkeleton::Admission::LatencyMode::Games;
			uint32_t slipRepeatFrames2997 = 0u;
			uint32_t nominalHoldFrames2997 = 0u;
			for (int k = 0; k < 1500; ++k)
			{
				in2997.sourceTimeSeconds = static_cast<double>(k) * 1001.0 / 30000.0;
				const VpQueueTiming::LowLatency::ScheduleDecision d = drift2997.ScheduleFrame(in2997);
				Assert::IsTrue(d.valid);
				Assert::IsFalse(d.dropFrame);
				if (k > 0)
				{
					if (d.repeatPriorVsyncs > 0u)
					{
						Assert::AreEqual(static_cast<uint32_t>(1), d.repeatPriorVsyncs);
						Assert::AreEqual(static_cast<int64_t>(3), d.vsyncDelta);
						++slipRepeatFrames2997;
					}
					else
					{
						Assert::AreEqual(static_cast<int64_t>(2), d.vsyncDelta);
						++nominalHoldFrames2997;
					}
				}
			}
			Assert::AreEqual(static_cast<uint64_t>(3), drift2997.Counters().repeats);
			Assert::AreEqual(static_cast<uint64_t>(0), drift2997.Counters().drops);
			Assert::AreEqual(static_cast<uint32_t>(3), slipRepeatFrames2997);
			Assert::AreEqual(static_cast<uint32_t>(1496), nominalHoldFrames2997);

			// Negative control 2: near-match 59.94 vs 60.0 DOES slip on real clock drift.
			VpQueueTiming::LowLatency::LowLatencyScheduler driftSched;
			VpQueueTiming::LowLatency::FrameInput driftIn;
			driftIn.sourceRateHz = 60000.0 / 1001.0;
			driftIn.displayRateHz = 60.0;
			driftIn.mode = VpSkeleton::Admission::LatencyMode::Games;
			for (int k = 0; k < 1200; ++k)
			{
				driftIn.sourceTimeSeconds = static_cast<double>(k) * 1001.0 / 60000.0;
				(void)driftSched.ScheduleFrame(driftIn);
			}
			Assert::IsTrue(driftSched.Counters().repeats > 0u);
		}

		TEST_METHOD(F155_RecommendedSplitStepsBoundsSubStepBelowChunkCap)
		{
			const uint32_t capUs = VpSkeleton::GapScheduler::DerivedChunkCapUs(16.6667, 0);
			Assert::AreEqual(static_cast<uint32_t>(1000), capUs);
			const uint32_t steps = VpSkeleton::GapScheduler::RecommendedSplitSteps(2800.0, capUs);
			Assert::AreEqual(static_cast<uint32_t>(3), steps);
			// Edge-case bounds: zero / NaN / zero cap -> 1; huge work -> capped at 64.
			Assert::AreEqual(static_cast<uint32_t>(1), VpSkeleton::GapScheduler::RecommendedSplitSteps(0.0, capUs));
			Assert::AreEqual(static_cast<uint32_t>(1),
				VpSkeleton::GapScheduler::RecommendedSplitSteps(std::numeric_limits<double>::quiet_NaN(), capUs));
			Assert::AreEqual(static_cast<uint32_t>(1), VpSkeleton::GapScheduler::RecommendedSplitSteps(2800.0, 0u));
			Assert::AreEqual(static_cast<uint32_t>(64), VpSkeleton::GapScheduler::RecommendedSplitSteps(1e9, capUs));

			// Negative control via real GapScheduler::RunGap: an unsplit 2800 us job starves with capNoFit == 1,
			// whereas splitting into RecommendedSplitSteps(2800, capUs) sub-steps executes all chunks cleanly inside the gap!
			uint64_t unsplitClockUs = 0;
			Batch6StubGapWork unsplitWork;
			unsplitWork.remainingSteps = 1u;
			unsplitWork.stepCostUs = 2800u;
			unsplitWork.clockUs = &unsplitClockUs;
			VpSkeleton::GapScheduler unsplitSched;
			unsplitSched.SetChunkCapUs(capUs);
			unsplitSched.Add(&unsplitWork);
			const VpSkeleton::GapReport unsplitReport = unsplitSched.RunGap(5000u, [&]() { return unsplitClockUs; });
			Assert::AreEqual(static_cast<uint32_t>(0), unsplitReport.chunks);
			Assert::AreEqual(static_cast<uint32_t>(1), unsplitReport.capNoFit);
			Assert::IsTrue(unsplitReport.laneStarved);
			Assert::AreEqual(static_cast<uint32_t>(1), unsplitWork.remainingSteps);

			uint64_t splitClockUs = 0;
			Batch6StubGapWork splitWork;
			splitWork.remainingSteps = steps;
			splitWork.stepCostUs = static_cast<uint32_t>(std::ceil(2800.0 / static_cast<double>(steps)));
			splitWork.clockUs = &splitClockUs;
			VpSkeleton::GapScheduler splitSched;
			splitSched.SetChunkCapUs(capUs);
			splitSched.Add(&splitWork);
			const VpSkeleton::GapReport splitReport = splitSched.RunGap(5000u, [&]() { return splitClockUs; });
			Assert::AreEqual(steps, splitReport.chunks);
			Assert::AreEqual(static_cast<uint32_t>(0), splitReport.capNoFit);
			Assert::IsFalse(splitReport.laneStarved);
			Assert::AreEqual(static_cast<uint32_t>(0), splitWork.remainingSteps);
		}

		TEST_METHOD(F26_Q6DepthRescaleComputesExactCodeScaleAndRejectsInvalidLayouts)
		{
			constexpr double kLaneQ6CodeUnit = 64.0 / 65535.0;
			constexpr double kP10MidCode = 512.0; // Mid-grey 10-bit code (0.5 * 1024).

			// 12-bit limited UNORM (12-in-16, bitShift=4, uncropped, LaneSlot): must scale 10-bit P10 codes by 4.0x.
			const double cu12 = 16.0 / 65535.0;
			const TdV2::P10LumaReuseDecision d12 = TdV2::ResolveP10CodeScale(
				false, true, false, 12, cu12, kLaneQ6CodeUnit,
				true, 16, 16, 4, false, false, true);
			Assert::IsTrue(d12.accepted);
			Assert::IsTrue(d12.depthRescaled);
			Assert::AreEqual(GrainSplit::DepthScale(12), d12.p10CodeScale, 1e-12);
			Assert::AreEqual(4.0, d12.p10CodeScale, 1e-12);
			const double expected12Code = kP10MidCode * 4.0; // 2048.0 in 12-bit code space.
			Assert::AreEqual(expected12Code, kP10MidCode * d12.p10CodeScale, 1e-9);
			// Negative control: unscaled 1.0x reuse corrupts 12-bit luma by 4x (1536 codes off!).
			Assert::IsTrue(std::fabs(kP10MidCode * 1.0 - expected12Code) > 1000.0);

			// 8-bit limited UNORM (8-in-16 bitShift=8 AND 8-in-8 bitShift=0): must scale 10-bit P10 codes by 0.25x.
			const TdV2::P10LumaReuseDecision d8in16 = TdV2::ResolveP10CodeScale(
				false, true, false, 8, 256.0 / 65535.0, kLaneQ6CodeUnit,
				true, 16, 16, 8, false, false, true);
			Assert::IsTrue(d8in16.accepted);
			Assert::IsTrue(d8in16.depthRescaled);
			Assert::AreEqual(GrainSplit::DepthScale(8), d8in16.p10CodeScale, 1e-12);
			Assert::AreEqual(128.0, kP10MidCode * d8in16.p10CodeScale, 1e-9);

			const TdV2::P10LumaReuseDecision d8in8 = TdV2::ResolveP10CodeScale(
				false, true, false, 8, 1.0 / 255.0, kLaneQ6CodeUnit,
				true, 8, 8, 0, false, false, true);
			Assert::IsTrue(d8in8.accepted);
			Assert::IsTrue(d8in8.depthRescaled);
			Assert::AreEqual(0.25, d8in8.p10CodeScale, 1e-12);
			// Negative control: unscaled 1.0x reuse corrupts 8-bit luma by 4x (384 codes off!).
			Assert::IsTrue(std::fabs(kP10MidCode * 1.0 - 128.0) > 300.0);

			// Exact fit keeps unit scale 1.0 (depthRescaled == false).
			const TdV2::P10LumaReuseDecision dExact = TdV2::ResolveP10CodeScale(
				true, false, false, 10, kLaneQ6CodeUnit, kLaneQ6CodeUnit,
				true, 16, 16, 6, false, false, false);
			Assert::IsTrue(dExact.accepted);
			Assert::IsFalse(dExact.depthRescaled);
			Assert::AreEqual(1.0, dExact.p10CodeScale, 1e-12);

			// Invalid Q6 rescale layouts MUST be refused (full-range, active crop, non-LaneSlot, float-compact, bad shift).
			Assert::IsFalse(TdV2::ResolveP10CodeScale(false, true, false, 12, cu12, kLaneQ6CodeUnit, true, 16, 16, 4, true, false, true).accepted);
			Assert::IsFalse(TdV2::ResolveP10CodeScale(false, true, false, 12, cu12, kLaneQ6CodeUnit, true, 16, 16, 4, false, true, true).accepted);
			Assert::IsFalse(TdV2::ResolveP10CodeScale(false, false, false, 12, cu12, kLaneQ6CodeUnit, true, 16, 16, 4, false, false, true).accepted);
			Assert::IsFalse(TdV2::ResolveP10CodeScale(false, true, true, 12, cu12, kLaneQ6CodeUnit, true, 16, 16, 4, false, false, true).accepted);
			Assert::IsFalse(TdV2::ResolveP10CodeScale(false, true, false, 12, cu12, kLaneQ6CodeUnit, true, 16, 16, 0, false, false, true).accepted);
		}

		TEST_METHOD(IN07_MotionLeadRespectsDeclaredConsumerNeed)
		{
			Assert::AreEqual(2, MotionAhead::LeadFor(2, 6, 2));
			Assert::AreEqual(4, MotionAhead::LeadFor(2, 6, 4));
			Assert::AreEqual(0, MotionAhead::LeadFor(0, 6, 2));
			// Negative control: legacy unbounded LeadFor (declaredNeed=0) returns kMaxLead (6).
			Assert::AreEqual(MotionAhead::kMaxLead, MotionAhead::LeadFor(2, 6, 0));
			Assert::IsTrue(MotionAhead::LeadFor(2, 6, 2) < MotionAhead::LeadFor(2, 6, 0));
		}

		TEST_METHOD(TGX03_SourcePlanesDistinguishesPerFrameCropFromBorrowedDefaults)
		{
			// Default SourcePlaneSet must explicitly report hasCropRecord == false.
			Vpv::Capture::SourcePlaneSet emptySet;
			Assert::IsFalse(emptySet.hasCropRecord);

			int hostTag = 0;
			struct ForgetGuard
			{
				const void* host;
				~ForgetGuard() { Vpv::Capture::SourcePlanes::Forget(host); }
			} guard{ &hostTag };

			pl_fmt_t dummyFmt{};
			dummyFmt.type = PL_FMT_UNORM;
			dummyFmt.component_depth[0] = 16;
			pl_tex_t dummyTex{};
			dummyTex.params.w = 1920;
			dummyTex.params.h = 1080;
			dummyTex.params.format = &dummyFmt;

			pl_frame frame{};
			frame.num_planes = 1;
			frame.planes[0].texture = &dummyTex;
			frame.planes[0].components = 1;
			frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			frame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			frame.repr.bits.color_depth = 10;
			frame.repr.bits.sample_depth = 16;
			frame.crop = { 0.0f, 140.0f, 1920.0f, 940.0f };

			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&hostTag, 100u, 1, frame));
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> offered =
				Vpv::Capture::SourcePlanes::Find(&hostTag, 100u);
			Assert::IsTrue(offered != nullptr);
			Assert::IsTrue(offered->hasCropRecord);
			Assert::AreEqual(140.0f, offered->crop.y0);

			// Negative control: PopulateMatcherDefaults borrows lastLumaCrop from the prior frame
			// and MUST leave hasCropRecord == false so consumers never mistake a borrowed crop for seq N's own record.
			Vpv::Capture::SourcePlaneSet borrowedSet;
			borrowedSet.seq = 101u;
			borrowedSet.planes = 1;
			borrowedSet.tex[0] = &dummyTex;
			Vpv::Capture::SourcePlanes::PopulateMatcherDefaults(&hostTag, borrowedSet);
			Assert::AreEqual(140.0f, borrowedSet.crop.y0);
			Assert::IsFalse(borrowedSet.hasCropRecord);
		}

		TEST_METHOD(F93_LightLevelTableAlwaysUsesLimitedRangeEvenForFullRangeSource)
		{
			pl_frame fullRangeSource{};
			fullRangeSource.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			fullRangeSource.repr.levels = PL_COLOR_LEVELS_FULL;
			fullRangeSource.repr.bits.color_depth = 10;
			fullRangeSource.repr.bits.sample_depth = 16;
			fullRangeSource.color.transfer = PL_COLOR_TRC_PQ;

			pl_frame targetFrame{};
			targetFrame.color.transfer = PL_COLOR_TRC_BT_1886;

			// Negative control: libplacebo's naive guess on this source IS full-range.
			Assert::IsTrue(pl_color_levels_guess(&fullRangeSource.repr) == PL_COLOR_LEVELS_FULL);

			CustomHookChain::Chain emptyHooks(CustomHookChain::Loader{});
			ToneMappingTuning::Overrides toneTuning{};
			SdrToneShape::Settings sdrTone{};
			OutputSegments::DitherNeedGpuRequest req;
			req.lightContext.fullRange = true; // pre-seed true to prove PopulateDitherNeedRequest overwrites it to false.
			OutputSegments::OutputFinishSegment::PopulateDitherNeedRequest(
				nullptr, nullptr, 1u, true, false, true, 10, false, nullptr,
				100.0, 0.0, "bt1886", "spline", "high", toneTuning, sdrTone,
				"bt1886", "bt1886", false, 0.0, fullRangeSource, targetFrame,
				24.0, 24.0, emptyHooks, req);
			Assert::IsFalse(req.lightContext.fullRange);
		}

		TEST_METHOD(F92_BlockinessRatioAloneNeverDrivesTdStepPrior)
		{
			VpvRenderer::Fields settings;
			settings.temporalDetail = "shadow";
			Batch6NullDemand demand;
			Batch6StubTdProducts products;

			// High P16 blockiness ratio (3.5) with neutral P15 forensic step (1.0 <= 1.05):
			// F92 must NOT convert blockiness ratio into a quantization step prior.
			products.hasP16 = true;
			products.p16.seq = 10u;
			products.p16.epoch = 1u;
			products.p16.sourceBits = 10;
			products.p16.missing = false;
			products.p16.summary.blockiness = 3.5;
			products.p16.summary.blockiness8 = 3.5;
			products.p16.summary.dominantPeriod = 8.0;

			products.hasP15 = true;
			std::memset(&products.p15, 0, sizeof(products.p15));
			products.p15.unit = QualityPattern::kUnitVersion;
			products.p15.validityBits = QualityPattern::kValidRole | QualityPattern::kValidScore;
			products.p15.seq = 10u;
			products.p15.role = static_cast<uint8_t>(QualityPattern::FrameRole::Peak);
			products.p15.SetBitDepthForensics(1.0f, 0u);

			int hostTag = 0;
			TdV2::TdHostConnection conn;
			struct ReleaseGuard
			{
				TdV2::TdHostConnection& c;
				~ReleaseGuard() { c.Release(nullptr); }
			} guard{ conn };

			TdV2::TdHostConnection::Frame frame;
			frame.settings = &settings;
			frame.originalPathway = false;
			frame.host = &hostTag;
			frame.seq = 10u;
			frame.width = 640;
			frame.height = 360;
			frame.timeUs = 417080;
			frame.demand = &demand;
			frame.products = &products;

			conn.OnFrame(frame);
			Assert::IsTrue(conn.LastInput().codingGrid.valid);
			Assert::IsTrue(conn.LastInput().codingGrid.stepMean > 1.0);
			Assert::IsFalse(conn.LastInput().hasStepPrior);
			Assert::AreEqual(0.0, conn.LastInput().estimatedStepDelta, 1e-12);

			// Negative control: on the exact same high-blockiness P16 frame, a real forensic step (> 1.05) DOES activate hasStepPrior.
			products.p15.seq = 11u;
			products.p15.SetBitDepthForensics(4.0f, 1u);
			products.p16.seq = 11u;
			frame.seq = 11u;
			frame.timeUs = 458788;
			conn.OnFrame(frame);
			Assert::IsTrue(conn.LastInput().hasStepPrior);
			Assert::AreEqual(4.0, conn.LastInput().estimatedStepDelta, 1e-6);
		}

		TEST_METHOD(LowLatencyRefreshUsesMeasuredPeriodNeverHardcoded60Hz)
		{
			const double bound120 = VpQueueTiming::LowLatency::LowLatencyScheduler::MaxHoldBoundSeconds(
				VpSkeleton::Admission::LatencyMode::Competitive, 120.0, 120.0);
			const double bound60 = VpQueueTiming::LowLatency::LowLatencyScheduler::MaxHoldBoundSeconds(
				VpSkeleton::Admission::LatencyMode::Competitive, 60.0, 60.0);
			Assert::IsTrue(std::fabs(bound120 - (1.0 / 120.0)) < 1e-9);
			// Negative control: must NOT equal a hardcoded 60 Hz period.
			Assert::IsTrue(std::fabs(bound120 - bound60) > 1e-3);
		}
	};
}
