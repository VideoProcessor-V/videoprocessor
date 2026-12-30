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
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/motion/consumers/InterpolationTimeline.h>
#include <VP-V/modules/motion/consumers/TimelinePlanner.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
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

		TEST_METHOD(F8_MatchedDisplaysKeepTimedHoldActiveWithOneOrZeroAheadAndExactBudget)
		{
			using VpSkeleton::Admission::LatencyMode;
			const VpQueueTiming::VpFixedBudgetPolicy policy;
			const double rates[] = { 24000.0 / 1001.0, 24.0, 25.0, 30.0 };
			for (size_t i = 0; i < 4; ++i)
			{
				const double fps = rates[i];
				const int effective = VpQueueTiming::EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 250, false, true);
				Assert::IsTrue(effective <= Vpv::QueueDefaults::kAvrSafeDelayMs);
				Assert::AreEqual(200, effective);

				// Frame-count floor rounding under the 200 ms AVR ceiling never exceeds 200 ms.
				const size_t avrFrames = QueueLatency::FramesForBudget(Vpv::QueueDefaults::kAvrSafeDelayMs, fps);
				Assert::IsTrue(QueueLatency::EffectiveLatencyMs(avrFrames, fps) <=
					static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-9);

				// (a) 60 Hz display: both AvrSafe (200 ms) and Standard (250 ms) stay active and exact.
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
				Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs),
					avrPlan60.fixedMs + avrPlan60.holdMs, 1e-6);

				const QueueTimingPolicy::HoldPlan stdPlan60 = policy.PlanHoldForMode(ctx60, LatencyMode::Standard);
				Assert::IsTrue(stdPlan60.active);
				Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kStandardDelayMs),
					stdPlan60.fixedMs + stdPlan60.holdMs, 1e-6);

				// (b) Matched low-refresh displays (displayHz == fps, presentationFrames = 2):
				// F8 (Owner 2026-12-25): budget - fixedCosts > 0 MUST keep the timed hold ACTIVE with 1 or 0
				// look-ahead frames (remainder as padding, marked degraded) across ALL matched rates
				// 23.976 / 24 / 25 / 30 in BOTH AvrSafe (<= 200 ms) and Standard (<= 250 ms).
				QueueTimingPolicy::HoldContext ctxMatched = ctx60;
				ctxMatched.displayHz = fps;

				const QueueTimingPolicy::HoldPlan avrPlanMatched = policy.PlanHoldForMode(ctxMatched, LatencyMode::AvrSafe);
				Assert::IsTrue(avrPlanMatched.active);
				Assert::IsTrue(avrPlanMatched.degraded);
				Assert::IsTrue(avrPlanMatched.holdMs > 0.0);
				Assert::IsTrue(avrPlanMatched.queueFrames >= 0 && avrPlanMatched.queueFrames <= 1);
				Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs),
					avrPlanMatched.fixedMs + avrPlanMatched.holdMs, 1e-6);
				Assert::IsTrue(avrPlanMatched.fixedMs + avrPlanMatched.holdMs <=
					static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-6);
				Assert::IsTrue(avrPlanMatched.paddingMs >= 0.0);
				Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs),
					avrPlanMatched.fixedMs + avrPlanMatched.queueFrames * (1000.0 / fps) + avrPlanMatched.paddingMs, 1e-6);

				const QueueTimingPolicy::HoldPlan stdPlanMatched = policy.PlanHoldForMode(ctxMatched, LatencyMode::Standard);
				Assert::IsTrue(stdPlanMatched.active);
				Assert::IsTrue(stdPlanMatched.degraded);
				Assert::IsTrue(stdPlanMatched.holdMs > 0.0);
				Assert::IsTrue(stdPlanMatched.queueFrames >= 1 && stdPlanMatched.queueFrames <= 3);
				Assert::AreEqual(static_cast<double>(Vpv::QueueDefaults::kStandardDelayMs),
					stdPlanMatched.fixedMs + stdPlanMatched.holdMs, 1e-6);
				Assert::IsTrue(stdPlanMatched.fixedMs + stdPlanMatched.holdMs <=
					static_cast<double>(Vpv::QueueDefaults::kStandardDelayMs) + 1e-6);

				// Target 0 (0 look-ahead frames, e.g. 23.976 / 24 / 25 matched AVR) MUST still dequeue cleanly:
				// QueueTarget normalizes to 1 so AlphaQueuePolicy::CanDequeue admits the single held frame.
				QueueTimingPolicy::TargetContext tctx;
				tctx.useFrameQueue = true;
				tctx.configuredDepth = 5;
				tctx.capacity = 16;
				tctx.cadenceScaledDepth = 5;
				tctx.hold = avrPlanMatched;
				const size_t qTarget = policy.QueueTargetForMode(tctx, LatencyMode::AvrSafe);
				Assert::AreEqual(size_t{ 1 }, qTarget);
				Assert::IsTrue(AlphaQueuePolicy::CanDequeue(1, qTarget, true));
				Assert::IsTrue(AlphaQueuePolicy::CanDequeue(1, qTarget, false));

				// (c) Only when budget <= fixedCosts (nothing left): switch hold OFF, use smallest queue (1),
				// and emit a visible notice naming the shortest possible delay (ceil(fixedCosts) ms).
				QueueTimingPolicy::HoldContext ctxImpossible = ctxMatched;
				ctxImpossible.budgetMs = static_cast<int>(std::floor(avrPlanMatched.fixedMs));
				const QueueTimingPolicy::HoldPlan impossible = policy.PlanHoldForMode(ctxImpossible, LatencyMode::Standard);
				Assert::IsFalse(impossible.active);
				Assert::AreEqual(0.0, impossible.holdMs, 1e-9);
				Assert::IsFalse(impossible.note.empty());
				const int shortestMs = static_cast<int>(std::ceil(impossible.fixedMs - DelayBudget::kExactFitTolerance));
				Assert::IsTrue(impossible.note.find(std::to_string(shortestMs)) != std::string::npos);
				QueueTimingPolicy::TargetContext tctxImp = tctx;
				tctxImp.hold = impossible;
				Assert::AreEqual(size_t{ 1 }, policy.QueueTargetForMode(tctxImp, LatencyMode::Standard));
			}

			// Memory ladder floor invariant: DelayBudget::NextLowerQueueFrames MUST still stop at kMinimumDepth (2).
			DelayBudget::Inputs ladderIn = DelayBudget::InputsFor(250.0, 24.0);
			DelayBudget::Plan lower;
			Assert::IsTrue(DelayBudget::NextLowerQueueFrames(ladderIn, 3, &lower));
			Assert::AreEqual(DelayBudget::kMinimumDepth, lower.queueFrames);
			Assert::IsFalse(DelayBudget::NextLowerQueueFrames(ladderIn, DelayBudget::kMinimumDepth, &lower));
		}

		TEST_METHOD(F8_ZeroAheadTimelineSteeringTargetsZeroPlusFractionAcrossMatchedRates)
		{
			using VpSkeleton::Admission::LatencyMode;
			const VpQueueTiming::VpFixedBudgetPolicy policy;
			const double rates[] = { 24000.0 / 1001.0, 24.0, 25.0, 30.0 };
			for (size_t i = 0; i < 4; ++i)
			{
				const double fps = rates[i];
				const double periodMs = 1000.0 / fps;
				QueueTimingPolicy::HoldContext hctx;
				hctx.budgetMs = 200;
				hctx.hasExplicitBudget = true;
				hctx.sourceRateHz = fps;
				hctx.signalRateHz = fps;
				hctx.displayHz = fps;
				hctx.queueCapacity = 16;
				hctx.presentationFrames = 2;

				const QueueTimingPolicy::HoldPlan hold = policy.PlanHoldForMode(hctx, LatencyMode::AvrSafe);
				Assert::IsTrue(hold.active, L"F8 matched AVR hold must be active");
				Assert::IsTrue(hold.fixedMs + hold.holdMs <= static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + 1e-6);

				// Exercise REAL TimelinePlanner / OutputPlan allowZeroDesiredDepth wiring (including 0-ahead),
				// keeping allowZeroDesiredDepth = false as the negative control.
				struct DummyTimelineSettings { bool generalRateFixes = true; } tlSettings;
				struct DummyTimelineHost
				{
					double displayHz = 24.0;
					bool TakeReanchor() { return false; }
					bool TemporalActive() const { return false; }
					bool VpTimelineWanted() const { return true; }
					double QpcFrequency() const { return 10000000.0; }
					uint64_t ReaderGeneration(uint64_t gen, uint64_t) const { return gen; }
					double TimelineDisplayHz() const { return displayHz; }
					void LogVpTimeline(const char*) {}
				} tlHost;
				tlHost.displayHz = fps;

				VpMotion::DejudderPolicyState fixedState;
				VpMotion::DejudderPolicyState legacyState;
				std::vector<double> fixedOuts, fixedPhases, legacyOuts, legacyPhases;
				RendererExtension::OutputPlan fixedPlan;
				fixedPlan.generation = 1;
				fixedPlan.filmHz = fps;
				fixedPlan.captureHz = fps;
				fixedPlan.displayHz = fps;
				fixedPlan.queueDepthAfterDequeue = hold.targetFrames;
				fixedPlan.desiredDepth = hold.targetFrames;
				fixedPlan.holdFraction = hold.fraction;
				fixedPlan.queueTimingFixes = true;
				fixedPlan.allowZeroDesiredDepth = hold.active && (hold.targetFrames == 0);
				fixedPlan.outputs = &fixedOuts;
				fixedPlan.phases = &fixedPhases;

				RendererExtension::OutputPlan legacyPlan = fixedPlan;
				legacyPlan.allowZeroDesiredDepth = false;
				legacyPlan.outputs = &legacyOuts;
				legacyPlan.phases = &legacyPhases;

				for (int f = 0; f < 400; ++f)
				{
					fixedPlan.seq = f + 1;
					fixedPlan.nextSeq = f + 2;
					fixedPlan.ptsA = static_cast<double>(f) / fps;
					fixedPlan.ptsB = static_cast<double>(f + 1) / fps;
					fixedPlan.arrivalQpc = static_cast<int64_t>((static_cast<double>(f) / fps) * 10000000.0);
					VpMotion::PlanVpTimeline(tlSettings, fixedState, fixedPlan, tlHost);

					legacyPlan.seq = fixedPlan.seq;
					legacyPlan.nextSeq = fixedPlan.nextSeq;
					legacyPlan.ptsA = fixedPlan.ptsA;
					legacyPlan.ptsB = fixedPlan.ptsB;
					legacyPlan.arrivalQpc = fixedPlan.arrivalQpc;
					VpMotion::PlanVpTimeline(tlSettings, legacyState, legacyPlan, tlHost);
				}
				if (hold.targetFrames == 0)
				{
					// Expected steady error at depth 0 is -(0 + fraction) = -fraction (NOT -(1 + fraction)!).
					Assert::AreEqual(-hold.fraction, fixedState.vpQueueSteering.Error(), 1e-3,
						L"F8: 0-ahead TimelinePlanner steering must target 0 + fraction, not 1 + fraction");
					// Negative control: allowZeroDesiredDepth=false normalizes 0 -> 1, biasing error by an extra -1.0 full frame!
					Assert::AreEqual(-(1.0 + hold.fraction), legacyState.vpQueueSteering.Error(), 1e-3,
						L"F8 negative control: allowZeroDesiredDepth=false targets 1 + fraction (one full frame too high)");
				}
				else
				{
					Assert::AreEqual(-hold.fraction, fixedState.vpQueueSteering.Error(), 1e-3,
						L"F8: non-zero TimelinePlanner steering must target target + fraction");
				}

				// Verify matched-display delay over 2 hours with +500 ppm clock offset stays steady without creep
				// and never exceeds the 200 ms AVR budget across 23.976, 24, 25, and 30 Hz.
				const double srcHz = fps * 1.0005;
				const double srcPeriodMs = 1000.0 / srcHz;
				constexpr int64_t kQpcFreq = 10000000LL;
				const int totalVsyncs = static_cast<int>(std::ceil(fps * 7200.0));
				DelayBudget::Model trueModel;
				trueModel.refreshHz = fps;
				trueModel.swapchainFrames = 2;
				trueModel.processingMs = DelayBudget::kProcessingAllowanceMs;
				trueModel.captureTransfer = true;
				const double downstreamFixedMs = DelayBudget::FixedCostsMs(
					DelayBudget::InputsFor(200.0, fps, trueModel)) - periodMs;
				QueueTimingPolicy::TargetContext tctx;
				tctx.useFrameQueue = true;
				tctx.configuredDepth = 5;
				tctx.capacity = 16;
				tctx.cadenceScaledDepth = 5;
				tctx.hold = hold;
				const size_t target = policy.QueueTargetForMode(tctx, LatencyMode::AvrSafe);

				struct SimFrame { double arrivalMs; double enqueueMs; };
				std::deque<SimFrame> q;
				QueueTimingPolicy::BacklogRunState run;
				bool startup = true;
				int64_t nextSrcIdx = 0;
				double firstSum = 0.0, lastSum = 0.0;
				int firstN = 0, lastN = 0;
				const int settleV = static_cast<int>(fps * 10.0);
				const int winV = static_cast<int>(fps * 600.0);
				for (int v = 0; v < totalVsyncs; ++v)
				{
					const double nowMs = static_cast<double>(v) * periodMs;
					while ((static_cast<double>(nextSrcIdx) + 1.0) * srcPeriodMs <= nowMs)
					{
						const double arrMs = static_cast<double>(nextSrcIdx) * srcPeriodMs;
						q.push_back(SimFrame{ arrMs, arrMs + srcPeriodMs });
						++nextSrcIdx;
					}
					if (!AlphaQueuePolicy::CanDequeue(q.size(), target, startup))
						continue;
					QueueTimingPolicy::DueContext dctx;
					dctx.hold = hold;
					dctx.arrivalQpc = static_cast<int64_t>(q.front().arrivalMs * (static_cast<double>(kQpcFreq) / 1000.0));
					dctx.arrivalIsFrameStart = true;
					dctx.enqueueQpc = static_cast<int64_t>(q.front().enqueueMs * (static_cast<double>(kQpcFreq) / 1000.0));
					dctx.nowQpc = static_cast<int64_t>(nowMs * (static_cast<double>(kQpcFreq) / 1000.0));
					dctx.qpcFrequency = kQpcFreq;
					if (policy.TicksUntilDue(dctx) > 0)
						continue;
					startup = false;
					const SimFrame shown = q.front();
					q.pop_front();
					const double totalDelayMs = (nowMs - shown.arrivalMs) + downstreamFixedMs;
					if (v >= settleV && v < settleV + winV) { firstSum += totalDelayMs; ++firstN; }
					if (v >= totalVsyncs - winV) { lastSum += totalDelayMs; ++lastN; }
					if (!q.empty())
					{
						// Match real host AfterPresent timing (LvrHostRenderEntrance.cpp:1902-1944) and
						// sibling F8_TwoHourClockOffsetMatchedDisplayDelayStaysSteadyWithoutCreep:
						// EvaluateBacklog reads QPC after Present(1) returns on the next display vsync.
						const double afterPresentMs = nowMs + periodMs;
						QueueTimingPolicy::BacklogContext bctx;
						bctx.hold = hold;
						bctx.fileSource = false;
						bctx.qpcAvailable = true;
						bctx.queueBefore = q.size();
						bctx.target = target;
						bctx.oldestQueuedAgeMs = (std::max)(0.0, afterPresentMs - q.front().enqueueMs);
						bctx.headArrivalAgeMs = (std::max)(0.0, afterPresentMs - q.front().arrivalMs);
						bctx.headArrivalIsFrameStart = true;
						bctx.renderCycleMs = 8.0;
						bctx.captureRateHz = fps;
						bctx.measuredSignalRateHz = fps;
						const auto dec = policy.EvaluateBacklog(bctx, run);
						if (dec.recover && dec.maxDrop > 0)
						{
							size_t n = (std::min)(dec.maxDrop, q.size());
							while (n-- > 0) q.pop_front();
						}
					}
				}
				Assert::IsTrue(firstN > 0 && lastN > 0);
				const double firstMean = firstSum / firstN;
				const double lastMean = lastSum / lastN;
				// Zero creep: last 10 min stays within 1 frame period of first 10 min.
				Assert::IsTrue(std::fabs(lastMean - firstMean) <= periodMs + 1.0,
					L"F8: matched-display delay must not creep over 2 hours");
				// Within AVR budget + 1 discrete vsync quantization step.
				Assert::IsTrue(lastMean <= static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + periodMs + 1.0,
					L"F8: matched-display mean delay must stay within AVR budget (+1 vsync quantization)");
			}
		}

		TEST_METHOD(F8_TwoHourClockOffsetMatchedDisplayDelayStaysSteadyWithoutCreep)
		{
			using VpSkeleton::Admission::LatencyMode;
			const VpQueueTiming::VpFixedBudgetPolicy policy;
			constexpr double kDispHz = 24.0;
			constexpr double kDispPeriodMs = 1000.0 / kDispHz;
			// Realistic +500 ppm clock offset (source arrives 0.05% faster than display: +86.4 excess frames in 2h).
			constexpr double kSrcHz = kDispHz * 1.0005;
			constexpr double kSrcPeriodMs = 1000.0 / kSrcHz;
			constexpr int64_t kQpcFreq = 10000000LL; // 10 MHz QPC ticks
			constexpr int kTotalVsyncs = 24 * 7200; // 2 hours @ 24 Hz = 172,800 refreshes

			auto runTwoHourSim = [&](LatencyMode mode, bool forceHoldOffFrameCount,
				double& firstTenMinMeanMs, double& lastTenMinMeanMs, double& maxDelayMs, size_t& shedDrops)
			{
				QueueTimingPolicy::HoldContext hctx;
				hctx.budgetMs = (mode == LatencyMode::AvrSafe) ? 200 : 250;
				hctx.hasExplicitBudget = true;
				hctx.sourceRateHz = kDispHz;
				hctx.signalRateHz = kDispHz;
				hctx.displayHz = kDispHz;
				hctx.queueCapacity = 16;
				hctx.presentationFrames = 2;
				QueueTimingPolicy::HoldPlan hold = policy.PlanHoldForMode(hctx, mode);
				if (forceHoldOffFrameCount)
				{
					hold.active = false;
					hold.holdMs = 0.0;
					hold.targetFrames = 0;
					hold.fixedMs = 0.0;
				}
				DelayBudget::Model trueModel;
				trueModel.refreshHz = kDispHz;
				trueModel.swapchainFrames = 2;
				trueModel.processingMs = DelayBudget::kProcessingAllowanceMs;
				trueModel.captureTransfer = true;
				const double trueFixedMs = DelayBudget::FixedCostsMs(
					DelayBudget::InputsFor(hctx.budgetMs, kDispHz, trueModel));
				const double downstreamFixedMs = trueFixedMs - (1000.0 / kDispHz);

				QueueTimingPolicy::TargetContext tctx;
				tctx.useFrameQueue = true;
				tctx.configuredDepth = 5;
				tctx.capacity = 16;
				tctx.cadenceScaledDepth = 5;
				tctx.hold = hold;
				const size_t target = policy.QueueTargetForMode(tctx, mode);

				struct SimFrame { double arrivalMs; double enqueueMs; };
				std::deque<SimFrame> q;
				QueueTimingPolicy::BacklogRunState run;
				bool startup = true;
				int64_t nextSrcIdx = 0;
				double firstSum = 0.0, lastSum = 0.0;
				int firstN = 0, lastN = 0;
				maxDelayMs = 0.0;
				shedDrops = 0;

				for (int v = 0; v < kTotalVsyncs; ++v)
				{
					const double nowMs = static_cast<double>(v) * kDispPeriodMs;
					while ((static_cast<double>(nextSrcIdx) + 1.0) * kSrcPeriodMs <= nowMs)
					{
						const double arrMs = static_cast<double>(nextSrcIdx) * kSrcPeriodMs;
						q.push_back(SimFrame{ arrMs, arrMs + kSrcPeriodMs });
						++nextSrcIdx;
					}
					if (!AlphaQueuePolicy::CanDequeue(q.size(), target, startup))
						continue;
					if (hold.active)
					{
						QueueTimingPolicy::DueContext dctx;
						dctx.hold = hold;
						dctx.arrivalQpc = static_cast<int64_t>(q.front().arrivalMs * (static_cast<double>(kQpcFreq) / 1000.0));
						dctx.arrivalIsFrameStart = true;
						dctx.enqueueQpc = static_cast<int64_t>(q.front().enqueueMs * (static_cast<double>(kQpcFreq) / 1000.0));
						dctx.nowQpc = static_cast<int64_t>(nowMs * (static_cast<double>(kQpcFreq) / 1000.0));
						dctx.qpcFrequency = kQpcFreq;
						if (policy.TicksUntilDue(dctx) > 0)
							continue;
					}
					startup = false;
					const SimFrame shown = q.front();
					q.pop_front();
					const double totalDelayMs = (nowMs - shown.arrivalMs) + downstreamFixedMs;
					if (v >= 240) // skip 10 s initial settle
					{
						if (totalDelayMs > maxDelayMs)
							maxDelayMs = totalDelayMs;
						if (v < 24 * 600) { firstSum += totalDelayMs; ++firstN; }
						if (v >= kTotalVsyncs - 24 * 600) { lastSum += totalDelayMs; ++lastN; }
					}
					if (!q.empty())
					{
						// Match real host AfterPresent timing (LvrHostRenderEntrance.cpp:1933):
						// EvaluateBacklog reads QPC after Present(1) returns on the next display vsync.
						const double afterPresentMs = nowMs + kDispPeriodMs;
						QueueTimingPolicy::BacklogContext bctx;
						bctx.queueBefore = q.size();
						bctx.target = target;
						bctx.oldestQueuedAgeMs = (std::max)(0.0, afterPresentMs - q.front().enqueueMs);
						bctx.headArrivalAgeMs = (std::max)(0.0, afterPresentMs - q.front().arrivalMs);
						bctx.headArrivalIsFrameStart = true;
						bctx.renderCycleMs = 8.0;
						bctx.captureRateHz = kDispHz;
						bctx.measuredSignalRateHz = kDispHz;
						bctx.qpcAvailable = true;
						bctx.hold = hold;
						const QueueTimingPolicy::BacklogDecision bdec = policy.EvaluateBacklog(bctx, run);
						if (bdec.recover && bdec.maxDrop > 0)
						{
							size_t dropped = 0;
							while (dropped < bdec.maxDrop && q.size() > target)
							{
								q.pop_front();
								++dropped;
								++shedDrops;
							}
						}
					}
				}
				firstTenMinMeanMs = firstN > 0 ? (firstSum / firstN) : 0.0;
				lastTenMinMeanMs = lastN > 0 ? (lastSum / lastN) : 0.0;
			};

			// F8 AvrSafe (200 ms, 0-ahead padded hold): stays steady over 2 hours with zero creep and <= 200 ms nominal!
			double avrFirst = 0.0, avrLast = 0.0, avrMax = 0.0;
			size_t avrDrops = 0;
			runTwoHourSim(LatencyMode::AvrSafe, false, avrFirst, avrLast, avrMax, avrDrops);
			Assert::IsTrue(avrDrops > 50u && avrDrops < 120u);
			// Derived 1/4-frame sawtooth-window tolerance (at 24 Hz, 1 frame = 41.67 ms; 600 s = 7.2 drop cycles).
			Assert::IsTrue(std::fabs(avrLast - avrFirst) < 0.25 * kDispPeriodMs);
			Assert::IsTrue(avrLast < static_cast<double>(Vpv::QueueDefaults::kAvrSafeDelayMs) + kDispPeriodMs + 1.0);

			// F8 Standard (250 ms, 1-ahead padded hold): stays steady over 2 hours with zero creep!
			double stdFirst = 0.0, stdLast = 0.0, stdMax = 0.0;
			size_t stdDrops = 0;
			runTwoHourSim(LatencyMode::Standard, false, stdFirst, stdLast, stdMax, stdDrops);
			Assert::IsTrue(stdDrops > 50u && stdDrops < 120u);
			Assert::IsTrue(std::fabs(stdLast - stdFirst) < 0.25 * kDispPeriodMs);
			Assert::IsTrue(stdLast < static_cast<double>(Vpv::QueueDefaults::kStandardDelayMs) + kDispPeriodMs + 1.0);

			// Negative control (pre-fix hold OFF falling back to 5-frame frame-count queue on 24 on 24 AVR):
			// total delay explodes to ~340-400 ms, violating the 200 ms AVR ceiling by > 130 ms!
			double naiveFirst = 0.0, naiveLast = 0.0, naiveMax = 0.0;
			size_t naiveDrops = 0;
			runTwoHourSim(LatencyMode::AvrSafe, true, naiveFirst, naiveLast, naiveMax, naiveDrops);
			Assert::IsTrue(naiveLast > 330.0);
			Assert::IsTrue(naiveLast - avrLast > 100.0);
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

		TEST_METHOD(F13_OneHourDropSimulationExact216DropsZeroRepeatsPreservingPhase)
		{
			const double fSrc = 60.0;
			const double fDisp = 60000.0 / 1001.0;
			const double tSrc = 1.0 / fSrc;
			constexpr int kOneHourFrames = 60 * 3600; // 216,000 source frames (60.000 on 59.94 -> 216 drops needed)

			// 1. Fixed Games path: OnDroppedSourceFrame(tSrc) advances segment by 1 source period + 1 vsync,
			// preserving phase across every drop -> EXACT 216 drops, 0 repeats, 0 resyncs.
			{
				VpQueueTiming::LowLatency::LowLatencyScheduler gamesSched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < kOneHourFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
					const VpQueueTiming::LowLatency::ScheduleDecision d = gamesSched.ScheduleFrame(in);
					Assert::IsTrue(d.valid);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					if (d.dropFrame)
					{
						// Host displays frame k and drops queued frame k+1 -> skip k+1 and notify scheduler.
						gamesSched.OnDroppedSourceFrame(tSrc);
						++k;
					}
				}
				Assert::AreEqual(static_cast<uint64_t>(216), gamesSched.Counters().drops);
				Assert::AreEqual(static_cast<uint64_t>(0), gamesSched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), gamesSched.ResyncCount());
			}

			// 2. Fixed Competitive deferred-drop path: NoteDeferredDrop() + ConsumeDeferredDrops(tSrc) ->
			// EXACT 216 drops, 0 repeats, 0 resyncs, schedulingHoldSeconds stays non-negative throughout.
			{
				VpQueueTiming::LowLatency::LowLatencyScheduler compSched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = VpSkeleton::Admission::LatencyMode::Competitive;
				for (int k = 0; k < kOneHourFrames; ++k)
				{
					compSched.ConsumeDeferredDrops(tSrc);
					in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
					const VpQueueTiming::LowLatency::ScheduleDecision d = compSched.ScheduleFrame(in);
					Assert::IsTrue(d.valid);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					Assert::IsTrue(d.schedulingHoldSeconds >= -1e-9);
					if (d.dropFrame)
					{
						compSched.NoteDeferredDrop();
						++k;
					}
				}
				Assert::AreEqual(static_cast<uint64_t>(216), compSched.Counters().drops);
				Assert::AreEqual(static_cast<uint64_t>(0), compSched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), compSched.ResyncCount());
			}

			// 3. Negative control A (pre-fix OnDiscontinuity() throwing away phase on every drop):
			// over the exact same 1-hour 60.000 -> 59.94 stream, makes ~390 drops instead of 216!
			{
				VpQueueTiming::LowLatency::LowLatencyScheduler preFixDiscSched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < kOneHourFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
					const VpQueueTiming::LowLatency::ScheduleDecision d = preFixDiscSched.ScheduleFrame(in);
					if (d.dropFrame)
					{
						preFixDiscSched.OnDiscontinuity();
						++k;
					}
				}
				Assert::IsTrue(preFixDiscSched.Counters().drops >= 380u && preFixDiscSched.Counters().drops <= 400u);
				Assert::IsTrue(preFixDiscSched.Counters().drops > 216u + 150u);
			}

			// 4. Negative control B (uncompensated drop: neither OnDroppedSourceFrame nor OnDiscontinuity):
			// pairs the very first drop with a spurious repeat on frame K+2!
			{
				VpQueueTiming::LowLatency::LowLatencyScheduler uncompSched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < 2000; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
					const VpQueueTiming::LowLatency::ScheduleDecision d = uncompSched.ScheduleFrame(in);
					if (d.dropFrame)
					{
						in.sourceTimeSeconds = static_cast<double>(k + 2) * tSrc;
						const VpQueueTiming::LowLatency::ScheduleDecision afterDrop = uncompSched.ScheduleFrame(in);
						Assert::IsTrue(afterDrop.repeatPriorVsyncs >= 1u);
						Assert::IsTrue(uncompSched.Counters().repeats >= 1u);
						break;
					}
				}
			}
		}

		TEST_METHOD(A5_F100_SignedTriStateBridgePropagatesUnsetExplicitOffAndExplicitValue)
		{
			using VpSkeleton::Admission::LatencyMode;
			const VpQueueTiming::VpFixedBudgetPolicy policy;
			auto planThroughBridge = [&](int bridgeTotalMs, LatencyMode mode) -> QueueTimingPolicy::HoldPlan
			{
				int clamped = 0;
				bool configured = false;
				VpQueueTiming::DecodeQueueDelayBudgetSetting(bridgeTotalMs, clamped, configured);
				QueueTimingPolicy::HoldContext ctx;
				ctx.budgetMs = clamped;
				ctx.hasExplicitBudget = configured;
				ctx.sourceRateHz = 24.0;
				ctx.signalRateHz = 24.0;
				ctx.displayHz = DelayBudget::kReferenceRefreshHz;
				ctx.queueCapacity = 16;
				ctx.presentationFrames = 2;
				return policy.PlanHoldForMode(ctx, mode);
			};

			// 1. Unset (-1): neither target_latency_ms nor target_frames nor base latency set ->
			// bridge emits -1 -> Standard = 250 ms active, AvrSafe = 200 ms active.
			const int unsetSent = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(false, false, false, 0, false, 0);
			Assert::AreEqual(VpQueueTiming::kUnsetDelayBudgetMs, unsetSent);
			const QueueTimingPolicy::HoldPlan unsetStd = planThroughBridge(unsetSent, LatencyMode::Standard);
			const QueueTimingPolicy::HoldPlan unsetAvr = planThroughBridge(unsetSent, LatencyMode::AvrSafe);
			Assert::IsTrue(unsetStd.active);
			Assert::IsTrue(unsetAvr.active);
			Assert::AreEqual(250.0, unsetStd.fixedMs + unsetStd.holdMs, 1e-6);
			Assert::AreEqual(200.0, unsetAvr.fixedMs + unsetAvr.holdMs, 1e-6);

			// 2. Explicit 0 (F100): bridge emits 0 -> hold OFF in BOTH Standard and AvrSafe (never coerced to 250!).
			const int explicitOffSent = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(false, false, true, 0, false, 250);
			Assert::AreEqual(0, explicitOffSent);
			Assert::IsFalse(planThroughBridge(explicitOffSent, LatencyMode::Standard).active);
			Assert::IsFalse(planThroughBridge(explicitOffSent, LatencyMode::AvrSafe).active);

			// Explicit target_frames ("By frames"): bridge emits 0 -> hold OFF.
			const int byFramesSent = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(false, false, false, 0, true, 250);
			Assert::AreEqual(0, byFramesSent);
			Assert::IsFalse(planThroughBridge(byFramesSent, LatencyMode::Standard).active);

			// 3. Explicit 300 ms: bridge emits 300 -> Standard = 300 ms, AvrSafe capped at 200 ms.
			const int explicit300Sent = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(false, false, true, 300, false, 0);
			Assert::AreEqual(300, explicit300Sent);
			const QueueTimingPolicy::HoldPlan plan300Std = planThroughBridge(explicit300Sent, LatencyMode::Standard);
			const QueueTimingPolicy::HoldPlan plan300Avr = planThroughBridge(explicit300Sent, LatencyMode::AvrSafe);
			Assert::IsTrue(plan300Std.active);
			Assert::IsTrue(plan300Avr.active);
			Assert::AreEqual(300.0, plan300Std.fixedMs + plan300Std.holdMs, 1e-6);
			Assert::AreEqual(200.0, plan300Avr.fixedMs + plan300Avr.holdMs, 1e-6);

			// 4. Original route sends -1 (unset) rather than explicit 0, so switching back to VP-V never poisons hold OFF.
			const int origSent = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(true, false, true, 300, false, 250);
			Assert::AreEqual(VpQueueTiming::kUnsetDelayBudgetMs, origSent);
			Assert::IsTrue(planThroughBridge(origSent, LatencyMode::Standard).active);

			// Negative control: pre-fix bug that sent 0 instead of -1 when unset disables the hold in Standard & AvrSafe.
			Assert::IsFalse(planThroughBridge(0, LatencyMode::Standard).active);
			Assert::IsFalse(planThroughBridge(0, LatencyMode::AvrSafe).active);
		}

		TEST_METHOD(GrantConversionWindow_ExpandsByOneCappedByQueueOnlyWhenHoldActive)
		{
			// Original pathway or unattached (no RendererState): returns billTarget unchanged.
			Assert::AreEqual(size_t{ 4 }, VpQueueTiming::ConversionWindowTargetFor(true, true, 4, 5));
			Assert::AreEqual(size_t{ 4 }, VpQueueTiming::ConversionWindowTargetFor(true, false, 4, 5));
			// Delay hold OFF: returns billTarget unchanged.
			Assert::AreEqual(size_t{ 4 }, VpQueueTiming::ConversionWindowTargetFor(false, false, 4, 5));
			Assert::AreEqual(size_t{ 4 }, AlphaQueuePolicy::ConversionPreparationDepth(5,
				VpQueueTiming::ConversionWindowTargetFor(false, false, 4, 5)));

			// Delay hold ON: returns min(billTarget + 1, queueSize), converting the newest queued frame while head waits.
			const size_t holdTarget = VpQueueTiming::ConversionWindowTargetFor(false, true, 4, 5);
			Assert::AreEqual(size_t{ 5 }, holdTarget);
			Assert::AreEqual(size_t{ 5 }, AlphaQueuePolicy::ConversionPreparationDepth(5, holdTarget));
			// Capped by queueSize when fewer than billTarget + 1 frames are queued.
			Assert::AreEqual(size_t{ 3 }, VpQueueTiming::ConversionWindowTargetFor(false, true, 4, 3));
			Assert::AreEqual(size_t{ 0 }, VpQueueTiming::ConversionWindowTargetFor(false, true, 4, 0));
			// Overflow-safe at SIZE_MAX.
			const size_t maxSz = (std::numeric_limits<size_t>::max)();
			Assert::AreEqual(size_t{ 6 }, VpQueueTiming::ConversionWindowTargetFor(false, true, maxSz, 6));

			// End-to-end simulated conversion window while head frame waits on delay hold:
			// queue holds 5 frames (index 0 waiting head, index 4 newest arrival), billTarget = 4.
			struct SimQueued { bool converted; };
			auto runConversionPass = [](std::vector<SimQueued>& q, bool holdActive, size_t billTarget) {
				const size_t windowTarget = VpQueueTiming::ConversionWindowTargetFor(
					false, holdActive, billTarget, q.size());
				const size_t depth = AlphaQueuePolicy::ConversionPreparationDepth(q.size(), windowTarget);
				for (size_t i = 0; i < depth && i < q.size(); ++i)
					q[i].converted = true;
			};
			// Negative control (hold OFF): newest frame 4 stays unconverted!
			std::vector<SimQueued> qOff(5, SimQueued{ false });
			runConversionPass(qOff, false, 4);
			Assert::IsTrue(qOff[3].converted);
			Assert::IsFalse(qOff[4].converted,
				L"GRANT-CONVERSION-WINDOW negative control: without hold, newest frame 4 is not converted");
			// Hold ON: newest frame 4 IS converted while head frame 0 waits!
			std::vector<SimQueued> qOn(5, SimQueued{ false });
			runConversionPass(qOn, true, 4);
			Assert::IsTrue(qOn[4].converted,
				L"GRANT-CONVERSION-WINDOW: with hold active, newest queued frame 4 MUST convert while head waits");
		}

		TEST_METHOD(F45_HeldBacklogCutHideDefersUntilCutOrOneSecondAndDS7GuardsArrivalWalk)
		{
			constexpr int64_t kFreq = 10000000LL;
			int64_t waitStart = 0;

			// Trigger at t = 1.0 s mid-scene (no cut): defers non-blockingly and arms single timer.
			const auto d0 = VpQueueTiming::EvaluateHeldBacklogCutHide(
				true, 1, 5, 4, false, true, 1 * kFreq, kFreq, waitStart);
			Assert::IsTrue(d0.deferred);
			Assert::AreEqual(size_t{ 0 }, d0.dropCount);
			Assert::AreEqual(1 * kFreq, waitStart);

			// Subsequent frame at t = 1.2 s after backlogRun reset (freshTrigger == false): stays armed & deferred.
			const auto d1 = VpQueueTiming::EvaluateHeldBacklogCutHide(
				false, 0, 5, 4, false, true, 12 * kFreq / 10, kFreq, waitStart);
			Assert::IsTrue(d1.deferred);
			Assert::AreEqual(size_t{ 0 }, d1.dropCount);

			// Scene cut at t = 1.3 s: drops immediately on the cut and clears timer.
			const auto dCut = VpQueueTiming::EvaluateHeldBacklogCutHide(
				false, 0, 5, 4, true, true, 13 * kFreq / 10, kFreq, waitStart);
			Assert::IsFalse(dCut.deferred);
			Assert::IsFalse(dCut.timedOut);
			Assert::AreEqual(size_t{ 1 }, dCut.dropCount);
			Assert::AreEqual(int64_t{ 0 }, waitStart);

			// No cut within 1.0 s: drops visibly at >= 1.0 s timeout and clears timer.
			const auto dArm = VpQueueTiming::EvaluateHeldBacklogCutHide(
				true, 1, 5, 4, false, true, 2 * kFreq, kFreq, waitStart);
			Assert::IsTrue(dArm.deferred);
			const auto dTimeout = VpQueueTiming::EvaluateHeldBacklogCutHide(
				false, 0, 5, 4, false, true, 3 * kFreq, kFreq, waitStart);
			Assert::IsFalse(dTimeout.deferred);
			Assert::IsTrue(dTimeout.timedOut);
			Assert::AreEqual(size_t{ 1 }, dTimeout.dropCount);
			Assert::AreEqual(int64_t{ 0 }, waitStart);

			// Natural drain back to target clears armed timer with 0 drops.
			(void)VpQueueTiming::EvaluateHeldBacklogCutHide(true, 1, 5, 4, false, true, 4 * kFreq, kFreq, waitStart);
			Assert::IsTrue(waitStart > 0);
			const auto dDrained = VpQueueTiming::EvaluateHeldBacklogCutHide(
				false, 0, 4, 4, false, true, 42 * kFreq / 10, kFreq, waitStart);
			Assert::AreEqual(size_t{ 0 }, dDrained.dropCount);
			Assert::AreEqual(int64_t{ 0 }, waitStart);

			// D-S7: Arrival walk guard rejects walks when time left <= measured walk time (or <= 1 ms unmeasured).
			Assert::IsFalse(VpQueueTiming::ArrivalWalkHasTimeMargin(500, 0.0, 0));
			Assert::IsTrue(VpQueueTiming::ArrivalWalkHasTimeMargin(2000, 0.0, 0));
			Assert::IsFalse(VpQueueTiming::ArrivalWalkHasTimeMargin(500, 1.5, 10));
			Assert::IsFalse(VpQueueTiming::ArrivalWalkHasTimeMargin(1500, 1.5, 10));
			Assert::IsTrue(VpQueueTiming::ArrivalWalkHasTimeMargin(3000, 1.5, 10));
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

		TEST_METHOD(F43_ShouldSkipUnaffordableRecoverySeparatesStalenessFromAffordability)
		{
			const double hz = 23.976;
			const double periodMs = 1000.0 / hz;
			const size_t depth = 3u;
			const double budgetMs = static_cast<double>(depth) * periodMs;

			// Non-stale boundary (excessAgeMs == 0.0 and < 0.0): NEVER emits a skip even when draw exceeds budget.
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs, depth, hz, budgetMs + 10.0));
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs - 5.0, depth, hz, budgetMs + 10.0));

			// Stale (excessAgeMs > 0.0) + affordable draw: does NOT skip.
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs + periodMs, depth, hz, budgetMs - 1.0));

			// Stale (excessAgeMs > 0.0) + unaffordable draw: DOES skip.
			Assert::IsTrue(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs + periodMs, depth, hz, budgetMs + 1.0));

			// Non-finite / invalid inputs fail closed (never emit a spurious skip).
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(std::numeric_limits<double>::quiet_NaN(), depth, hz, budgetMs + 10.0));
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs + periodMs, depth, 0.0, budgetMs + 10.0));
			Assert::IsFalse(VpQueueRules::ShouldSkipUnaffordableRecovery(budgetMs + periodMs, depth, hz, -1.0));
		}

		TEST_METHOD(F43_HostTryResolveQueueTargetSkipsUnaffordableStaleBacklogAndDefersAffordable)
		{
			struct VpvUnaffordableRecoveryOut
			{
				int32_t unaffordableSkipped = 0;
				int32_t unaffordableSkipCountDelta = 0;
				int32_t unaffordableCutTimerCleared = 0;
				int32_t affordableNotSkipped = 0;
				int32_t affordableDeferred = 0;
				int32_t affordableCutTimerArmed = 0;
				int32_t targetObserved = 0;
				int32_t qSizeObserved = 0;
				int32_t gap2NoFlush = 0;
				int32_t gap3NoFlush = 0;
				int32_t gap2NegControlFlushed = 0;
				int32_t gap3NegControlFlushed = 0;
				int32_t gap2RealStallStillFlushed = 0;
				int32_t gap3StaleNoFalseSkip = 0;
				int32_t gap3StaleSkipCountZero = 0;
				int32_t gap3StaleCutTimerArmed = 0;
				int32_t dequeueGap3WithDrawMsSkipped = 0;
				int32_t dequeueGap3ZeroDrawMsAllowed = 0;
				int32_t dequeueGap3At23976Allowed = 0;
				int32_t dequeueGap3HoldDepth4Allowed = 0;
				int32_t dequeueGap3HoldDepth2Skipped = 0;
			};
			using Fn = int(__cdecl*)(VpvUnaffordableRecoveryOut*);
			constexpr const char* kExport = "VideoProcessorLibplaceboUnaffordableRecoveryForTest";

			static const int kModuleAnchor = 0;
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&kModuleAnchor), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			for (const bool beta : { false, true })
			{
				const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
					std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
				HMODULE dll = LoadLibraryExW(pluginPath.c_str(), nullptr,
					LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				Assert::IsNotNull(dll, (L"Build Release renderer DLL before this test: " + pluginPath).c_str());
				struct ScopedLib { HMODULE m; ~ScopedLib() { if (m) FreeLibrary(m); } } libGuard{ dll };

				const auto fn = reinterpret_cast<Fn>(GetProcAddress(dll, kExport));
				Assert::IsNotNull(reinterpret_cast<void*>(fn),
					L"renderer DLL must export VideoProcessorLibplaceboUnaffordableRecoveryForTest");
				VpvUnaffordableRecoveryOut out;
				Assert::AreEqual(1, fn(&out), L"VideoProcessorLibplaceboUnaffordableRecoveryForTest must succeed");
				Assert::IsTrue(out.targetObserved > 0 && out.qSizeObserved == out.targetObserved + 1);
				Assert::AreEqual(1, out.unaffordableSkipped,
					L"F43 host path: unaffordable stale backlog must proceed immediately at target (not defer)");
				Assert::AreEqual(1, out.unaffordableSkipCountDelta,
					L"F43 host path: unaffordable stale backlog must increment m_unaffordableRecoverySkipCount");
				Assert::AreEqual(1, out.unaffordableCutTimerCleared,
					L"F43 host path: unaffordable stale backlog must clear driftDropCutWaitStartQpc");
				// Negative control on the exact same host path: affordable stale backlog must NOT increment
				// the skip counter and must defer via the bounded cut-hide wait timer.
				Assert::AreEqual(1, out.affordableNotSkipped,
					L"F43 negative control: affordable stale backlog must NOT increment m_unaffordableRecoverySkipCount");
				Assert::AreEqual(1, out.affordableDeferred,
					L"F43 negative control: affordable stale backlog must defer recovery (out == qSize)");
				Assert::AreEqual(1, out.affordableCutTimerArmed,
					L"F43 negative control: affordable stale backlog must arm driftDropCutWaitStartQpc");
				// Must-Fix #5 (F43): gaps of 2 and 3 frames at 24p produce NO render_stall flush once
				// planned repair time is subtracted; negative controls without vpFillGapFrames DO flush.
				Assert::AreEqual(1, out.gap2NoFlush,
					L"F43 #5: gap of 2 frames at 24p must NOT trigger render_stall flush");
				Assert::AreEqual(1, out.gap2NegControlFlushed,
					L"F43 #5 negative control: same elapsed render time without planned repair MUST flush");
				Assert::AreEqual(1, out.gap3NoFlush,
					L"F43 #5: gap of 3 frames at 24p must NOT trigger render_stall flush");
				Assert::AreEqual(1, out.gap3NegControlFlushed,
					L"F43 #5 negative control: same elapsed render time without planned repair MUST flush");
				Assert::AreEqual(1, out.gap2RealStallStillFlushed,
					L"F43 #5: real stall (100 ms above planned gap-2 repair) must STILL trigger render_stall flush");
				// F43 line 1490: stale backlog (> budgetMs + 3*T) during 3-frame gap repair must pass
				// stallElapsedMs (not raw elapsedRenderMs) to ShouldSkipUnaffordableRecovery so it defers.
				Assert::AreEqual(1, out.gap3StaleNoFalseSkip,
					L"F43 #5 line 1490: stale backlog during 3-frame gap repair must defer (not falsely skip)");
				Assert::AreEqual(1, out.gap3StaleSkipCountZero,
					L"F43 #5 line 1490: stale backlog during 3-frame gap repair must NOT increment skip count");
				Assert::AreEqual(1, out.gap3StaleCutTimerArmed,
					L"F43 #5 line 1490: stale backlog during 3-frame gap repair must arm cut-hide wait timer");
				// F43 lines 234-252: OnFrameDequeued visible skip when non-zero measured draw time pushes
				// 3-frame gap repair past target-3 budget; zero draw time negative control still allows it.
				Assert::AreEqual(1, out.dequeueGap3WithDrawMsSkipped,
					L"F43 #5 OnFrameDequeued: gap 3 at target 3 with 15 ms draw time must skip visibly");
				Assert::AreEqual(1, out.dequeueGap3ZeroDrawMsAllowed,
					L"F43 #5 OnFrameDequeued negative control: gap 3 at target 3 with 0 ms draw time fits budget");
				Assert::AreEqual(1, out.dequeueGap3At23976Allowed,
					L"Closing R2 follow-up: measured 23.976 Hz must allow gap 3 (MaxSpanFrames == 4, not 3)");
				Assert::AreEqual(1, out.dequeueGap3HoldDepth4Allowed,
					L"Closing R2 follow-up: active time-delay hold target=4 allows gap 3 + 15 ms draw even when configured desiredDepth=3");
				Assert::AreEqual(1, out.dequeueGap3HoldDepth2Skipped,
					L"Closing R2 follow-up: active time-delay hold target=2 skips gap 3 even at 0 ms draw when configured desiredDepth=3");
			}
		}

		TEST_METHOD(F43_GapRepairTimingHelpersAt24p)
		{
			// Closing R2 follow-up: BOTH 24000/1001 and measured 23.976 Hz (plus minor crystal drift 23.970 Hz)
			// must yield MaxSpanFrames == 4, while a genuinely slower rate (23.0 Hz) remains 3.
			Assert::AreEqual(4, InterpolationTimeline::MaxSpanFrames(24000.0 / 1001.0),
				L"Exact 24000/1001 Hz must yield 4-period max gap span");
			Assert::AreEqual(4, InterpolationTimeline::MaxSpanFrames(23.976),
				L"Measured 23.976 Hz must yield 4-period max gap span");
			Assert::AreEqual(4, InterpolationTimeline::MaxSpanFrames(23.970),
				L"Measured 23.970 Hz (-250 ppm drift) must still yield 4-period max gap span");
			Assert::AreEqual(3, InterpolationTimeline::MaxSpanFrames(23.0),
				L"Negative control: truly slower 23.0 Hz must stay at 3-period max gap span");
			Assert::AreEqual(4, InterpolationTimeline::MaxPairSpanFrames(24000.0 / 1001.0, 60000.0 / 1001.0));
			Assert::AreEqual(4, InterpolationTimeline::MaxPairSpanFrames(23.976, 59.94));
			Assert::AreEqual(5, InterpolationTimeline::MaxSpanFrames(29.97));
			Assert::AreEqual(10, InterpolationTimeline::MaxSpanFrames(59.94));

			for (const double hz : { 24000.0 / 1001.0, 23.976 })
			{
				const double periodMs = 1000.0 / hz;
				Assert::AreEqual(0.0, VpQueueRules::PlannedGapRepairMs(0u, hz), 1e-9);
				Assert::AreEqual(2.0 * periodMs, VpQueueRules::PlannedGapRepairMs(2u, hz), 1e-9);
				Assert::AreEqual(3.0 * periodMs, VpQueueRules::PlannedGapRepairMs(3u, hz), 1e-9);
				Assert::AreEqual(15.0, VpQueueRules::StallTimeWithoutPlannedRepairMs(2.0 * periodMs + 15.0, 2.0 * periodMs), 1e-9);
				Assert::AreEqual(15.0, VpQueueRules::StallTimeWithoutPlannedRepairMs(3.0 * periodMs + 15.0, 3.0 * periodMs), 1e-9);
				Assert::AreEqual(0.0, VpQueueRules::StallTimeWithoutPlannedRepairMs(10.0, 2.0 * periodMs), 1e-9);
				Assert::IsFalse(VpQueueRules::ShouldRecoverBacklog(4u, 3u, 4.0 * periodMs,
					VpQueueRules::StallTimeWithoutPlannedRepairMs(2.0 * periodMs + 15.0, 2.0 * periodMs), hz, true));
				Assert::IsFalse(VpQueueRules::ShouldRecoverBacklog(4u, 3u, 4.0 * periodMs,
					VpQueueRules::StallTimeWithoutPlannedRepairMs(3.0 * periodMs + 15.0, 3.0 * periodMs), hz, true));
				Assert::IsTrue(VpQueueRules::ShouldRecoverBacklog(4u, 3u, 4.0 * periodMs, 2.0 * periodMs + 15.0, hz, true),
					L"F43 negative control: unadjusted gap-2 draw time triggers render_stall");
				Assert::IsTrue(VpQueueRules::CanAffordGapRepair(2u, 3u, hz));
				Assert::IsTrue(VpQueueRules::CanAffordGapRepair(3u, 3u, hz));
				Assert::IsFalse(VpQueueRules::CanAffordGapRepair(3u, 2u, hz),
					L"F43: gap of 3 frames does not fit in target-2 recovery budget");
			}
		}

		TEST_METHOD(LowLatency_FractionalCadences_23976To60_24To5994_23976To50_50To60_30To60)
		{
			constexpr int kFrames = 2000;
			using VpQueueTiming::LowLatency::FrameInput;
			using VpQueueTiming::LowLatency::LowLatencyScheduler;
			using VpQueueTiming::LowLatency::ScheduleDecision;
			using VpQueueTiming::LowLatency::SlipAction;
			using VpQueueTiming::LowLatency::SlipReason;

			// 1. 23.976 -> 60 Hz (ratio = 2.5025 = 2.5 + 0.0025): nominal 3:2 pulldown steps {2, 3},
			//    with periodic 3-3 phase-inversion slips (+0.5 vsync every 200 frames -> exact 9 slips in k=0..1999,
			//    adding +5 whole vsyncs over 2000 frames) surfaced via SlipAction::Repeat while repeatPriorVsyncs stays 0.
			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceRateHz = 24000.0 / 1001.0;
				in.displayRateHz = 60.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				int64_t prevDelta = 0;
				uint32_t doubleThreeSlips = 0u;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) * 1001.0 / 24000.0;
					const ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid);
					Assert::IsFalse(d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					if (k > 0)
					{
						Assert::IsTrue(d.vsyncDelta == 2 || d.vsyncDelta == 3,
							L"23.976->60 must stay on {2, 3} refresh cadence steps");
						if (k > 1 && prevDelta == 3 && d.vsyncDelta == 3)
						{
							Assert::IsTrue(d.slip.action == SlipAction::Repeat &&
								d.slip.reason == SlipReason::SourceSlowerThanDisplay &&
								d.slip.count == 1u &&
								!d.diagnosticNote.empty(),
								L"23.976->60 3-3 adjustment must be surfaced and counted as a Repeat slip");
							++doubleThreeSlips;
						}
						prevDelta = d.vsyncDelta;
					}
				}
				Assert::AreEqual(static_cast<uint32_t>(9), doubleThreeSlips,
					L"23.976->60 over 2000 frames (k=0..1999) must produce exactly 9 periodic 3-3 slips (+0.5 vsync every 200 frames)");
				Assert::AreEqual(static_cast<uint64_t>(doubleThreeSlips), sched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().drops);
				Assert::AreEqual(static_cast<uint64_t>(doubleThreeSlips), sched.Counters().totalSlips);
			}

			// Negative control for 3-3 slips: exact 24.0 -> 60.0 (ratio = 2.500000) produces 0 slips.
			{
				LowLatencyScheduler exact24;
				FrameInput in;
				in.sourceRateHz = 24.0;
				in.displayRateHz = 60.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) / 24.0;
					const ScheduleDecision d = exact24.ScheduleFrame(in);
					Assert::IsTrue(d.valid && !d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
				}
				Assert::AreEqual(static_cast<uint64_t>(0), exact24.Counters().totalSlips);
			}

			// 2. 24.0 -> 59.94 Hz (ratio = 2.4975025..., rel -0.001): periodic 2-2 Drop slip adjustments
			//    (M4: symmetric with 23.976->60 3-3 Repeat slips), surfaced via SlipAction::Drop while
			//    repeatPriorVsyncs stays 0.
			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceRateHz = 24.0;
				in.displayRateHz = 60000.0 / 1001.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				int64_t prevDelta = 0;
				uint32_t doubleTwoSteps = 0u;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) / 24.0;
					const ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid && !d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					if (k > 0)
					{
						Assert::IsTrue(d.vsyncDelta == 2 || d.vsyncDelta == 3,
							L"24->59.94 must stay on {2, 3} refresh cadence steps");
						if (k > 1 && prevDelta == 2 && d.vsyncDelta == 2)
						{
							Assert::IsTrue(d.slip.action == SlipAction::Drop &&
								d.slip.reason == SlipReason::SourceFasterThanDisplay &&
								d.slip.count == 1u &&
								!d.diagnosticNote.empty(),
								L"M4: 24->59.94 2-2 adjustment must be surfaced and counted as a Drop slip");
							++doubleTwoSteps;
						}
						prevDelta = d.vsyncDelta;
					}
				}
				Assert::AreEqual(static_cast<uint32_t>(9), doubleTwoSteps,
					L"24->59.94 over 2000 frames (k=0..1999) must produce exactly 9 periodic 2-2 Drop slips (-0.5 vsync every ~200 frames)");
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(doubleTwoSteps), sched.Counters().drops);
				Assert::AreEqual(static_cast<uint64_t>(doubleTwoSteps), sched.Counters().totalSlips);
			}

			// M4 exact half-integer & non-near-half negative controls: 23.976->59.94 (ratio=2.500000)
			// and 24.0->70.0 (rel +0.167 outside kNearHalfPulldownMaxRelDrift) must both emit 0 slips.
			{
				const struct { double src; double disp; const wchar_t* label; } zeroSlipPairs[] = {
					{ 24000.0 / 1001.0, 60000.0 / 1001.0, L"M4: exact 23.976->59.94 must produce 0 slips" },
					{ 24.0, 70.0, L"M4: non-near-half 24->70 must produce 0 slips" }
				};
				for (const auto& pair : zeroSlipPairs)
				{
					LowLatencyScheduler sched;
					FrameInput in;
					in.sourceRateHz = pair.src;
					in.displayRateHz = pair.disp;
					in.mode = VpSkeleton::Admission::LatencyMode::Games;
					for (int k = 0; k < kFrames; ++k)
					{
						in.sourceTimeSeconds = static_cast<double>(k) / pair.src;
						const ScheduleDecision d = sched.ScheduleFrame(in);
						Assert::IsTrue(d.valid && !d.dropFrame);
						Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					}
					Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().totalSlips, pair.label);
				}
			}

			// 3. 23.976 -> 50.0 Hz (ratio = 2.0854...): outside integer cadence hysteresis -> {2, 3} steps, 0 slips.
			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceRateHz = 24000.0 / 1001.0;
				in.displayRateHz = 50.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) * 1001.0 / 24000.0;
					const ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid && !d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					if (k > 0)
						Assert::IsTrue(d.vsyncDelta == 2 || d.vsyncDelta == 3);
				}
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().drops);
			}

			// 4. 50.0 -> 60.0 Hz (ratio = 1.2 < 1.5): {1, 2} steps with 1-refresh repeat counted every 5 frames.
			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceRateHz = 50.0;
				in.displayRateHz = 60.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				uint32_t repeatedFrames = 0u;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) / 50.0;
					const ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid && !d.dropFrame);
					if (k > 0)
					{
						Assert::IsTrue(d.vsyncDelta == 1 || d.vsyncDelta == 2);
						Assert::AreEqual(static_cast<uint32_t>(d.vsyncDelta - 1), d.repeatPriorVsyncs);
						if (d.vsyncDelta == 2)
							++repeatedFrames;
					}
				}
				Assert::IsTrue(repeatedFrames >= 399u && repeatedFrames <= 401u,
					L"50->60 over 2000 frames must repeat ~400 frames");
				Assert::AreEqual(static_cast<uint64_t>(repeatedFrames), sched.Counters().repeats);
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().drops);
			}

			// 5. 30.0 -> 60.0 Hz (exact integer ratio = 2.0): constant 2-vsync cadence, 0 slips.
			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceRateHz = 30.0;
				in.displayRateHz = 60.0;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				for (int k = 0; k < kFrames; ++k)
				{
					in.sourceTimeSeconds = static_cast<double>(k) / 30.0;
					const ScheduleDecision d = sched.ScheduleFrame(in);
					Assert::IsTrue(d.valid && !d.dropFrame);
					Assert::AreEqual(static_cast<uint32_t>(0), d.repeatPriorVsyncs);
					if (k > 0)
						Assert::AreEqual(int64_t{ 2 }, d.vsyncDelta);
				}
				Assert::AreEqual(static_cast<uint64_t>(0), sched.Counters().totalSlips);
			}
		}

		TEST_METHOD(VpFixedBudgetPolicy_RenderStallClassificationUsesQueueRateHz)
		{
			constexpr double kCaptureHz = 60.0;
			constexpr double kFilmHz = 24000.0 / 1001.0;
			const double stallAtCaptureMs = VpQueueRules::RenderStallThresholdMs(kCaptureHz);
			const double stallAtFilmMs = VpQueueRules::RenderStallThresholdMs(kFilmHz);
			Assert::IsTrue(stallAtFilmMs > stallAtCaptureMs + 20.0);
			const double midRenderMs = 0.5 * (stallAtCaptureMs + stallAtFilmMs);

			QueueTimingPolicy::BacklogContext ctx;
			ctx.fileSource = false;
			ctx.qpcAvailable = true;
			ctx.queueBefore = 5u;
			ctx.target = 4u;
			ctx.frontFilmHz = kFilmHz;
			ctx.captureRateHz = kCaptureHz;
			ctx.measuredSignalRateHz = kCaptureHz;
			ctx.oldestQueuedAgeMs = 1000.0; // stale beyond target so EvaluateBacklog recovers
			ctx.renderCycleMs = midRenderMs;

			// Fixed path (queueTimingFixes = true): evaluates against queueRateHz = frontFilmHz (23.976 Hz),
			// so midRenderMs (< stallAtFilmMs) classifies as StaleAge, NOT RenderStall.
			{
				VpQueueTiming::Options fixedOpts;
				fixedOpts.queueTimingFixes = true;
				VpQueueTiming::VpFixedBudgetPolicy fixedPolicy(fixedOpts);
				QueueTimingPolicy::BacklogRunState run;
				const QueueTimingPolicy::BacklogDecision d = fixedPolicy.EvaluateBacklog(ctx, run);
				Assert::IsTrue(d.recover);
				Assert::AreEqual(kFilmHz, d.queueRateHz, 1e-6);
				Assert::IsTrue(d.trigger == QueueTimingPolicy::Trigger::StaleAge,
					L"Mid-range render time at 23.976p film inside 60 Hz capture must classify as StaleAge, not RenderStall");

				// True stall above RenderStallThresholdMs(queueRateHz) STILL classifies as RenderStall.
				QueueTimingPolicy::BacklogContext trueStallCtx = ctx;
				trueStallCtx.renderCycleMs = stallAtFilmMs + 5.0;
				const QueueTimingPolicy::BacklogDecision dStall = fixedPolicy.EvaluateBacklog(trueStallCtx, run);
				Assert::IsTrue(dStall.recover);
				Assert::IsTrue(dStall.trigger == QueueTimingPolicy::Trigger::RenderStall,
					L"Render time above RenderStallThresholdMs(queueRateHz) must classify as RenderStall");
			}

			// Negative control (queueTimingFixes = false): falls back to captureRateHz = 60 Hz,
			// misclassifying the exact same midRenderMs as RenderStall.
			{
				VpQueueTiming::Options legacyOpts;
				legacyOpts.queueTimingFixes = false;
				VpQueueTiming::VpFixedBudgetPolicy legacyPolicy(legacyOpts);
				QueueTimingPolicy::BacklogRunState run;
				const QueueTimingPolicy::BacklogDecision d = legacyPolicy.EvaluateBacklog(ctx, run);
				Assert::IsTrue(d.recover);
				Assert::AreEqual(kCaptureHz, d.queueRateHz, 1e-6);
				Assert::IsTrue(d.trigger == QueueTimingPolicy::Trigger::RenderStall,
					L"Negative control: evaluating against captureRateHz=60 falsely triggers RenderStall");
			}
		}

		TEST_METHOD(PendingDropChunks_DriftDropDoesNotDiscardAdjacentQueueOverflowDrop)
		{
			using Vpv::QueueFlight::BuildDequeueDropActions;
			using Vpv::QueueFlight::DequeueDropAction;

			// H5 / M3 real runtime seam (BuildDequeueDropActions):
			// Adjacent un-dequeued queue drops {101, 102} + driftDropDelta = 1u (prevSourceSequence = 100,
			// sourceSequence = 103, same gen) MUST preserve {101, 102} intact AND target drift drop at
			// live survivor 103 (NOT evicted 101!).
			{
				const std::vector<DequeueDropAction> actions = BuildDequeueDropActions(
					{ 101u, 102u }, 0u, 1u, 103u, 100u, 1u, 1u, false, nullptr);
				Assert::AreEqual(size_t{ 2 }, actions.size(),
					L"H5: adjacent drops {101, 102} + driftDropDelta=1 must emit PendingDropChunk + DriftDrop");
				Assert::IsTrue(actions[0].kind == DequeueDropAction::Kind::PendingDropChunk);
				Assert::AreEqual(uint64_t{ 103u }, actions[0].survivorSeq);
				Assert::AreEqual(uint32_t{ 2u }, actions[0].count);
				Assert::IsTrue(actions[1].kind == DequeueDropAction::Kind::DriftDrop);
				Assert::AreEqual(uint64_t{ 103u }, actions[1].survivorSeq,
					L"M3: evicted prevSourceSequence+1 (101) must NEVER be emitted as the drift survivor");
				Assert::AreEqual(uint32_t{ 1u }, actions[1].count);
			}

			// Negative control (M3): when prevSourceSequence + 1 (101) was NOT evicted, DriftDrop targets 101.
			{
				const std::vector<DequeueDropAction> actions = BuildDequeueDropActions(
					{}, 0u, 1u, 103u, 100u, 1u, 1u, false, nullptr);
				Assert::AreEqual(size_t{ 1 }, actions.size());
				Assert::IsTrue(actions[0].kind == DequeueDropAction::Kind::DriftDrop);
				Assert::AreEqual(uint64_t{ 101u }, actions[0].survivorSeq,
					L"M3 negative control: non-evicted prevSourceSequence+1 (101) remains the drift survivor");
				Assert::AreEqual(uint32_t{ 1u }, actions[0].count);
			}

			// F1-04 defensive overflow regression check: prevSourceSequence == UINT64_MAX must NOT wrap
			// prevSourceSequence + 1u to 0u or treat sequence 0 as a candidate drift survivor.
			{
				constexpr uint64_t kMaxSeq = (std::numeric_limits<uint64_t>::max)();
				const std::vector<DequeueDropAction> actions = BuildDequeueDropActions(
					{ 0u }, 0u, 1u, kMaxSeq, kMaxSeq, 1u, 1u, false, nullptr);
				bool sawDriftDrop = false;
				for (const DequeueDropAction& a : actions)
				{
					if (a.kind == DequeueDropAction::Kind::DriftDrop)
					{
						sawDriftDrop = true;
						Assert::AreNotEqual(uint64_t{ 0u }, a.survivorSeq,
							L"F1-04: prevSourceSequence == UINT64_MAX must not wrap candidateDriftSurvivor to 0u");
						Assert::AreEqual(kMaxSeq, a.survivorSeq,
							L"F1-04: DriftDrop survivor must stay at live sourceSequence when prevSourceSequence == UINT64_MAX");
					}
				}
				Assert::IsTrue(sawDriftDrop,
					L"F1-04: defensive overflow regression check must emit a DriftDrop action");
			}

			// Negative control (H5 pre-fix suffix subtraction): BuildPendingDropChunks(..., driftDropDelta=1u)
			// silently drops adjacent queue drop 102; passing driftDropDelta=0u preserves {101, 102}.
			{
				const auto preFixChunks = Vpv::QueueFlight::BuildPendingDropChunks({ 101u, 102u }, 103u, 1u);
				Assert::AreEqual(size_t{ 1 }, preFixChunks.size());
				Assert::AreEqual(uint64_t{ 102u }, preFixChunks[0].survivorSeq);
				Assert::AreEqual(uint32_t{ 1u }, preFixChunks[0].count);
				const auto preFixSingle = Vpv::QueueFlight::BuildPendingDropChunks({ 102u }, 103u, 1u);
				Assert::AreEqual(size_t{ 0 }, preFixSingle.size(),
					L"Negative control: pre-fix drift-drop suffix subtraction discards adjacent queue drop 102");
			}

			// H5 overflow suppression: pendingDropOverflowCount > 0u emits ONLY OverflowGap and suppresses
			// redundant pre-overflow PendingDropChunk / DriftDrop events.
			{
				const std::vector<DequeueDropAction> ovDefault = BuildDequeueDropActions(
					{ 101u, 102u }, 3u, 1u, 103u, 100u, 1u, 1u, false, nullptr);
				Assert::AreEqual(size_t{ 1 }, ovDefault.size(),
					L"H5: overflow must emit only OverflowGap and suppress pre-overflow chunks/drift drops");
				Assert::IsTrue(ovDefault[0].kind == DequeueDropAction::Kind::OverflowGap);
				Assert::IsTrue(ovDefault[0].dropListOverflow);
				Assert::AreEqual(std::string("queue drop tracker overflow"), std::string(ovDefault[0].gapCause));

				const std::vector<DequeueDropAction> ovCustom = BuildDequeueDropActions(
					{ 101u }, 1u, 1u, 103u, 100u, 1u, 1u, true, "custom gap");
				Assert::AreEqual(size_t{ 1 }, ovCustom.size());
				Assert::IsTrue(ovCustom[0].kind == DequeueDropAction::Kind::OverflowGap);
				Assert::IsTrue(ovCustom[0].dropListOverflow);
				Assert::AreEqual(std::string("custom gap"), std::string(ovCustom[0].gapCause));
			}

			// QueueFlightStateT overflow counter contract: > kMaxPendingDropSeqs records exact overflow count.
			using FlightState = Vpv::QueueFlight::QueueFlightStateT<int>;
			FlightState flight;
			const uint64_t totalDrops = FlightState::kMaxPendingDropSeqs + 4u;
			for (uint64_t s = 1u; s <= totalDrops; ++s)
				flight.RecordPendingDropLocked(s);
			Assert::AreEqual(FlightState::kMaxPendingDropSeqs, flight.pendingDropSeqs.size());
			Assert::AreEqual(uint64_t{ 4u }, flight.pendingDropSeqsOverflowCount);
			flight.ResetLocked(FlightState::ResetMode::GenerationReset);
			Assert::AreEqual(uint64_t{ 0u }, flight.pendingDropSeqsOverflowCount);

			// L3 real runtime seam (IsSteadySubRateStream): requires >= kMinSteadySubRateFrames (3)
			// consecutive non-repeat frames with uniform gapFrames > 0 and gapCause == "missed frames".
			{
				struct SimQueued { bool cadenceRepeat; const int* state; uint64_t sourceSequence; };
				struct SimMeta { bool gapBefore; uint32_t gapFrames; const char* gapCause; };
				const int liveState = 1;
				auto runCheck = [&](const std::deque<SimQueued>& q, const std::unordered_map<uint64_t, SimMeta>& m) {
					return Vpv::QueueFlight::IsSteadySubRateStream(q, m);
				};
				Assert::AreEqual(size_t{ 3 }, Vpv::QueueFlight::kMinSteadySubRateFrames);

				// Negative control 1: shallow queue (< 3 non-repeat frames) returns false.
				std::deque<SimQueued> q2 = {
					{ false, &liveState, 1u }, { false, &liveState, 2u }
				};
				std::unordered_map<uint64_t, SimMeta> m2 = {
					{ 1u, { true, 2u, "missed frames" } },
					{ 2u, { true, 2u, "missed frames" } }
				};
				Assert::IsFalse(runCheck(q2, m2),
					L"L3: 2 consecutive missed-frames gaps (< 3) must NOT be treated as steady sub-rate");

				// Positive: 3 uniform "missed frames" frames returns true (and repeats do not distort count).
				std::deque<SimQueued> q3 = {
					{ false, &liveState, 1u }, { false, &liveState, 2u }, { false, &liveState, 3u }
				};
				std::unordered_map<uint64_t, SimMeta> m3 = {
					{ 1u, { true, 2u, "missed frames" } },
					{ 2u, { true, 2u, "missed frames" } },
					{ 3u, { true, 2u, "missed frames" } }
				};
				Assert::IsTrue(runCheck(q3, m3),
					L"L3: >= 3 uniform 'missed frames' gaps must return true");

				// Negative control 2: mismatched gapFrames returns false.
				m3[2u].gapFrames = 3u;
				Assert::IsFalse(runCheck(q3, m3),
					L"L3: mismatched gapFrames must return false");

				// Negative control 3: non-"missed frames" gapCause returns false.
				m3[2u].gapFrames = 2u;
				m3[2u].gapCause = "queue overflow";
				Assert::IsFalse(runCheck(q3, m3),
					L"L3: non-'missed frames' gapCause must return false");

				// Cadence repeat ignored: 2 real + 1 repeat -> false; 3 real + 1 repeat -> true.
				q2.push_back({ true, &liveState, 2u });
				Assert::IsFalse(runCheck(q2, m2),
					L"L3: cadenceRepeat must not count toward kMinSteadySubRateFrames");
				m3[2u].gapCause = "missed frames";
				q3.push_back({ true, &liveState, 3u });
				Assert::IsTrue(runCheck(q3, m3),
					L"L3: 3 real uniform frames + cadenceRepeat must still return true");
			}
		}

		TEST_METHOD(ArrivalWalkTimeMargin_LedOnlyTriggerAndStaleLedMeanExclusion)
		{
			using VpQueueTiming::ArrivalWalkDecision;
			using VpQueueTiming::ArrivalWalkMarginInput;
			using VpQueueTiming::EvaluateArrivalWalk;

			// 1. H6 real runtime seam (EvaluateArrivalWalk): LED-only walk (ledWanted && !motionRunning)
			//    with producerLastSubmitted == newestSeq still triggers LED walk cleanly!
			{
				ArrivalWalkMarginInput in;
				in.timeLeftMicros = 2000;
				in.requireMargin = true;
				in.motionRunning = false;
				in.ledWanted = true;
				in.ledWalkCount = 0;
				in.ledWalkTotalMs = 0.0;
				in.newestSeq = 5u;
				in.producerLastSubmitted = 5u;
				in.convertedReadyCount = 1u;
				in.lastArrivalWalkedSeq = 4u;
				in.lastArrivalWalkedReady = 1u;
				const ArrivalWalkDecision d = EvaluateArrivalWalk(in);
				Assert::IsTrue(d.allowedByMargin);
				Assert::IsTrue(d.ledShouldWalk,
					L"H6: LED-only walk must trigger even when producerLastSubmitted == newestSeq");
				Assert::IsFalse(d.motionShouldWalk);
				Assert::IsTrue(d.shouldWalk);
				Assert::AreEqual(int64_t{ 1000 }, d.requiredMicros);
			}

			// Negative control: motion-only with producerLastSubmitted == newestSeq is suppressed.
			{
				ArrivalWalkMarginInput in;
				in.timeLeftMicros = 2000;
				in.requireMargin = true;
				in.motionRunning = true;
				in.ledWanted = false;
				in.newestSeq = 5u;
				in.producerLastSubmitted = 5u;
				in.convertedReadyCount = 1u;
				in.lastArrivalWalkedSeq = 4u;
				in.lastArrivalWalkedReady = 1u;
				const ArrivalWalkDecision d = EvaluateArrivalWalk(in);
				Assert::IsTrue(d.allowedByMargin);
				Assert::IsFalse(d.motionShouldWalk,
					L"H6 negative control: motion walk must stay suppressed when producerLastSubmitted == newestSeq");
				Assert::IsFalse(d.shouldWalk);
			}

			// 2. H6 stale meanLedMs exclusion when !ledWanted:
			//    motionRunning=true (0.5 ms mean, 10 samples), stale ledMean=20.0 ms (10 samples), 2.0 ms remaining.
			{
				ArrivalWalkMarginInput in;
				in.timeLeftMicros = 2000;
				in.requireMargin = true;
				in.motionRunning = true;
				in.motionWalkCount = 10u;
				in.motionWalkTotalMs = 5.0; // mean 0.5 ms = 500 us
				in.ledWanted = false;
				in.ledWalkCount = 10u;
				in.ledWalkTotalMs = 200.0; // stale mean 20.0 ms
				in.newestSeq = 6u;
				in.producerLastSubmitted = 4u;
				in.convertedReadyCount = 1u;
				in.lastArrivalWalkedSeq = 4u;
				in.lastArrivalWalkedReady = 1u;
				const ArrivalWalkDecision dNoLed = EvaluateArrivalWalk(in);
				Assert::AreEqual(int64_t{ 500 }, dNoLed.requiredMicros,
					L"H6: stale LED mean must be excluded from requiredMicros when !ledWanted");
				Assert::IsTrue(dNoLed.allowedByMargin && dNoLed.motionShouldWalk && dNoLed.shouldWalk);
				Assert::IsFalse(dNoLed.ledShouldWalk);

				// Negative control: when ledWanted == true, the 20 ms LED mean IS charged and blocks inside 2 ms.
				in.ledWanted = true;
				const ArrivalWalkDecision dWithLed = EvaluateArrivalWalk(in);
				Assert::AreEqual(int64_t{ 20500 }, dWithLed.requiredMicros);
				Assert::IsFalse(dWithLed.allowedByMargin || dWithLed.shouldWalk,
					L"H6 negative control: active 20 ms LED mean blocks the walk inside 2 ms margin");
			}

			// 3. L4: measured motion walk (500 us) + active UNMEASURED LED walk MUST still charge the
			//    1000 us cold-start floor for LED (total requiredMicros == 1500 us).
			{
				ArrivalWalkMarginInput in;
				in.timeLeftMicros = 1200; // covers motion (500 us) alone, NOT motion + LED floor (1500 us)
				in.requireMargin = true;
				in.motionRunning = true;
				in.motionWalkCount = 10u;
				in.motionWalkTotalMs = 5.0; // 500 us
				in.ledWanted = true;
				in.ledWalkCount = 0u;
				in.ledWalkTotalMs = 0.0; // unmeasured -> 1000 us cold-start floor
				in.newestSeq = 6u;
				in.producerLastSubmitted = 4u;
				in.convertedReadyCount = 1u;
				in.lastArrivalWalkedSeq = 4u;
				in.lastArrivalWalkedReady = 1u;
				const ArrivalWalkDecision dTight = EvaluateArrivalWalk(in);
				Assert::AreEqual(int64_t{ 1500 }, dTight.requiredMicros,
					L"L4: unmeasured active LED walk must still charge 1000 us cold-start floor alongside measured motion");
				Assert::IsFalse(dTight.allowedByMargin || dTight.shouldWalk);

				in.timeLeftMicros = 1600;
				const ArrivalWalkDecision dOk = EvaluateArrivalWalk(in);
				Assert::IsTrue(dOk.allowedByMargin && dOk.motionShouldWalk && dOk.ledShouldWalk && dOk.shouldWalk);
			}

			// (d) BH1-6: bounded EWMA update for arrival-walk margin (alpha = 1 / DelayBudget::kDesignDepth = 0.25).
			//     Ignores no-op walks (processedFrames == 0) and non-finite/negative samples; resets on epoch change.
			{
				using namespace VpQueueTiming;
				ArrivalWalkEwmaState ewma;
				const ArrivalWalkEwmaEpoch epoch1 = MakeMotionWalkEpoch(1u, 0u);
				const ArrivalWalkEwmaEpoch epoch2 = MakeMotionWalkEpoch(2u, 0u);
				Assert::IsTrue(MakeLedWalkEpoch(1u, 1u) != MakeLedWalkEpoch(1u, 257u),
					L"BH1-6: MakeLedWalkEpoch must not alias wantedFrames modulo 256");
				Assert::IsFalse(UpdateArrivalWalkEwma(ewma, epoch1, 0u, 5.0),
					L"BH1-6: no-op walk (0 frames) must not initialize or pollute EWMA");
				Assert::IsFalse(ewma.valid);
				Assert::IsFalse(UpdateArrivalWalkEwma(ewma, epoch1, 2u, -1.0),
					L"BH1-6: negative sample must be ignored");
				Assert::IsFalse(UpdateArrivalWalkEwma(ewma, epoch1, 2u, std::numeric_limits<double>::quiet_NaN()),
					L"BH1-6: NaN sample must be ignored");
				Assert::IsTrue(UpdateArrivalWalkEwma(ewma, epoch1, 2u, 4.0));
				Assert::IsTrue(ewma.valid);
				Assert::AreEqual(uint64_t{ 1u }, ewma.epoch.frameGen);
				Assert::AreEqual(uint64_t{ 0u }, ewma.epoch.subkey);
				Assert::AreEqual(4.0, ewma.ms, 1e-9);
				// Second sample with alpha = 1 / DelayBudget::kDesignDepth (0.25): 4.0 + 0.25 * (8.0 - 4.0) = 5.0.
				Assert::IsTrue(UpdateArrivalWalkEwma(ewma, epoch1, 1u, 8.0));
				const double expected = 4.0 + (1.0 / static_cast<double>(DelayBudget::kDesignDepth)) * (8.0 - 4.0);
				Assert::AreEqual(expected, ewma.ms, 1e-9);
				// No-op walk leaves EWMA unchanged.
				Assert::IsFalse(UpdateArrivalWalkEwma(ewma, epoch1, 0u, 99.0));
				Assert::AreEqual(expected, ewma.ms, 1e-9);
				// Epoch change resets immediately without blending stale old-mode timing.
				Assert::IsTrue(UpdateArrivalWalkEwma(ewma, epoch2, 1u, 1.5));
				Assert::AreEqual(uint64_t{ 2u }, ewma.epoch.frameGen);
				Assert::AreEqual(uint64_t{ 0u }, ewma.epoch.subkey);
				Assert::AreEqual(1.5, ewma.ms, 1e-9);
			}
			// F1-01 UBSan-targeted regression test for std::llround(+inf) UB at LowLatencyScheduler.cpp:378:
			// extreme rateRatio (tSrc / tDisp overflowing int64_t / +inf) must be guarded cleanly without UB,
			// negative/wrapped vsyncDelta, or non-finite timestamps.
			{
				VpQueueTiming::LowLatency::LowLatencyScheduler sched;
				VpQueueTiming::LowLatency::FrameInput in;
				in.sourceRateHz = 1e-300;
				in.displayRateHz = 1e30;
				in.mode = VpSkeleton::Admission::LatencyMode::Games;
				in.sourceTimeSeconds = 0.0;
				const VpQueueTiming::LowLatency::ScheduleDecision d0 = sched.ScheduleFrame(in);
				Assert::IsTrue(d0.valid, L"F1-01: initial frame with extreme rateRatio must produce a valid decision");

				in.sourceTimeSeconds = 1.0 / 24.0;
				const VpQueueTiming::LowLatency::ScheduleDecision d1 = sched.ScheduleFrame(in);
				Assert::IsTrue(d1.valid, L"F1-01: subsequent frame with extreme rateRatio must remain valid without UB");
				Assert::IsTrue(std::isfinite(d1.targetVsyncTimeSeconds),
					L"F1-01: targetVsyncTimeSeconds must remain finite under extreme rateRatio");
				Assert::IsTrue(d1.vsyncDelta >= 0,
					L"F1-01: vsyncDelta must not wrap negative under extreme rateRatio");
			}
		}
	};
}
