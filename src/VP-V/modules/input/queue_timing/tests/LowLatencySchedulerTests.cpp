// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Blueprint 1 Section 1.5 (Wave A T-A3 Red Team): adversarial CPU unit tests with mandatory
// same-input negative controls covering Game/Competitive LatencyMode, source-timestamp vsync
// scheduling, immediate counted drift slip, AVR-safe 200 ms ceiling + floor rounding, and
// Original pathway isolation. Pure CPU, deterministic.

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>
#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>
#include <VP-V/modules/input/queue_timing/LowLatencySlip.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/motion/consumers/InterpolationTimeline.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using VpSkeleton::Admission::LatencyMode;
		using namespace VpQueueTiming;
		using namespace VpQueueTiming::LowLatency;

		constexpr double kFpTol = 1e-9;

		void Require(bool cond, const std::string& msg)
		{
			if (!cond)
			{
				Logger::WriteMessage(("FAILED: " + msg + "\n").c_str());
				const std::wstring w(msg.begin(), msg.end());
				Assert::IsTrue(false, w.c_str());
			}
		}

		bool Contains(const std::string& haystack, const std::string& needle)
		{
			return haystack.find(needle) != std::string::npos;
		}

		// Builds a representative VectorDemand input with active starter + reuse-only + synthesis wants
		// and non-zero queueAheadCapacity so Competitive/Games overrides are genuinely tested.
		VectorDemand::Input MakeActiveVectorDemandInput(LatencyMode mode, int queueAheadCapacity)
		{
			VectorDemand::Input in;
			in.enabled = true;
			in.slotsRun = true;
			in.lowLatency = false;
			in.queueAheadCapacity = queueAheadCapacity;
			in.smoothMotion = false;
			in.interlaced = false;
			in.pairsExpected = true;
			in.pairsDeliberatelyOff = false;
			in.synthesisRunsProducer = false;
			in.latencyMode = mode;
			in.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)] = true;
			in.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)] = true;
			in.wants[static_cast<int>(VectorDemand::Consumer::CameraFit)] = true;
			in.wants[static_cast<int>(VectorDemand::Consumer::HiccupRepair)] = true;
			return in;
		}

		TdV2::QueuePriorityInput MakeTdQueuePriorityInput(LatencyMode mode, bool tdGamesMode)
		{
			TdV2::QueuePriorityInput in;
			in.tdEnabled = true;
			in.queueBudgetMs = 250.0;
			in.sourceHz = 60.0;
			in.motionLatencyMs = 0.0;
			in.queuedAheadFrames = 4;
			in.renderAheadCreditRequested = 2;
			in.latencyMode = mode;
			in.tdGamesMode = tdGamesMode;
			return in;
		}

		QueueTimingPolicy::HoldContext MakeHoldContext(int budgetMs, double sourceHz, double displayHz)
		{
			QueueTimingPolicy::HoldContext h;
			h.budgetMs = budgetMs;
			h.sourceRateHz = sourceHz;
			h.signalRateHz = sourceHz;
			h.displayHz = displayHz;
			h.lowLatency = false;
			h.renderAheadActive = false;
			h.queueCapacity = 16;
			h.presentationFrames = 2;
			return h;
		}

		QueueTimingPolicy::TargetContext MakeTargetContext(size_t configuredDepth, size_t capacity)
		{
			QueueTimingPolicy::TargetContext t;
			t.useFrameQueue = true;
			t.configuredDepth = configuredDepth;
			t.capacity = capacity;
			t.cadenceScaledDepth = AlphaQueuePolicy::ClampDesiredDepthToCapacity(configuredDepth, capacity);
			t.renderAheadCreditFrames = 2;
			t.lookaheadFloor = 4;
			return t;
		}

		bool HoldPlansEqual(const QueueTimingPolicy::HoldPlan& a, const QueueTimingPolicy::HoldPlan& b)
		{
			return a.active == b.active &&
				a.holdMs == b.holdMs &&
				a.transferMs == b.transferMs &&
				a.fraction == b.fraction &&
				a.targetFrames == b.targetFrames &&
				a.queueFrames == b.queueFrames &&
				a.degraded == b.degraded &&
				a.fixedMs == b.fixedMs &&
				a.paddingMs == b.paddingMs &&
				a.note == b.note;
		}

		// Shared arrival/vsync-drain FIFO simulator used identically by both the scheduler-driven
		// Competitive path (applying d.dropFrame / d.presentCount == 0) and the non-slipping negative
		// control (drop == false) on the exact same source timestamps and display vsync grid.
		struct VsyncFifoSim
		{
			double nextVsync = 0.0;
			double tDisp = 0.0;
			size_t depth = 0;
			size_t maxInFlightDepth = 0;
			size_t maxPostVsyncBacklog = 0;

			void Init(double firstVsyncSeconds, double displayPeriodSeconds)
			{
				nextVsync = firstVsyncSeconds;
				tDisp = displayPeriodSeconds;
				depth = 0;
				maxInFlightDepth = 0;
				maxPostVsyncBacklog = 0;
			}

			void DrainUpTo(double nowSeconds)
			{
				while (nextVsync <= nowSeconds + kFpTol)
				{
					if (depth > 0)
						--depth;
					maxPostVsyncBacklog = (std::max)(maxPostVsyncBacklog, depth);
					nextVsync += tDisp;
				}
			}

			void EnqueueUnlessDropped(bool drop)
			{
				if (!drop)
				{
					++depth;
					maxInFlightDepth = (std::max)(maxInFlightDepth, depth);
				}
			}
		};
	}

	TEST_CLASS(LowLatencySchedulerTests)
	{
	public:
		// Blueprint 1.5 #1: Source-timestamp scheduling must resist deterministic +/- 0.35 * T_disp
		// arrival jitter with 100% 1:1 cadence, 0 drops, 0 repeats, hold <= 1 * T_disp.
		// Negative control: naive arrival-time snapping on the exact same jittered arrival times
		// produces double-presents / drops (> 0 cadence errors).
		TEST_METHOD(SourceTimestampResistsArrivalJitter)
		{
			const double rateHz = 60.0;
			const double tDisp = 1.0 / rateHz;
			const double tOrigin = 100.0; // Non-zero epoch catches hidden zero-origin assumptions
			const int totalFrames = 600;

			std::vector<double> sourceTimes(static_cast<size_t>(totalFrames));
			std::vector<double> jitteredArrivalTimes(static_cast<size_t>(totalFrames));
			for (int k = 0; k < totalFrames; ++k)
			{
				const double tSrc = tOrigin + static_cast<double>(k) * tDisp;
				// Deterministic +/- 0.35 * T_disp arrival jitter (within < 0.4 * T_disp immunity bound)
				const double sign = ((k % 2) == 0) ? -1.0 : 1.0;
				sourceTimes[static_cast<size_t>(k)] = tSrc;
				jitteredArrivalTimes[static_cast<size_t>(k)] = tSrc + sign * 0.35 * tDisp;
			}

			// Run production LowLatencyScheduler with jittered arrivals AND a reference zero-jitter run
			// on identical source timestamps to verify arrival time NEVER perturbs vsync assignment.
			LowLatencyScheduler jitteredSched;
			LowLatencyScheduler cleanSched;

			for (int k = 0; k < totalFrames; ++k)
			{
				FrameInput inJ;
				inJ.sourceTimeSeconds = sourceTimes[static_cast<size_t>(k)];
				inJ.arrivalTimeSeconds = jitteredArrivalTimes[static_cast<size_t>(k)];
				inJ.hasArrivalTime = true;
				inJ.sourceRateHz = rateHz;
				inJ.displayRateHz = rateHz;
				inJ.mode = LatencyMode::Competitive;

				FrameInput inC = inJ;
				inC.arrivalTimeSeconds = sourceTimes[static_cast<size_t>(k)];

				const ScheduleDecision dj = jitteredSched.ScheduleFrame(inJ);
				const ScheduleDecision dc = cleanSched.ScheduleFrame(inC);

				Require(dj.valid, "frame " + std::to_string(k) + ": decision must be valid");
				Require(dj.targetVsyncIndex == static_cast<int64_t>(k),
					"frame " + std::to_string(k) + ": expected 1:1 vsync index");
				Require(dj.vsyncDelta == 1,
					"frame " + std::to_string(k) + ": expected vsyncDelta == 1");
				Require(!dj.dropFrame && dj.presentCount == 1 && dj.repeatPriorVsyncs == 0,
					"frame " + std::to_string(k) + ": expected zero drops and zero repeats");
				Require(dj.slip.action == SlipAction::None && !dj.slip.deferredForCut,
					"frame " + std::to_string(k) + ": expected zero slip and zero cut deferral");
				Require(!dj.arrivedLate,
					"frame " + std::to_string(k) + ": +/-0.35*T_disp jitter must still arrive before target vsync");
				Require(dj.schedulingHoldSeconds >= -kFpTol && dj.schedulingHoldSeconds <= tDisp + kFpTol,
					"frame " + std::to_string(k) + ": scheduling hold must stay in [0, 1*T_disp]");
				Require(dj.holdFromArrivalSeconds <= tDisp + kFpTol,
					"frame " + std::to_string(k) + ": arrival hold must stay <= 1*T_disp");
				Require(std::fabs(dj.maxHoldBoundSeconds - tDisp) <= kFpTol,
					"Competitive maxHoldBoundSeconds must equal 1*T_disp");

				// Strict arrival-time immunity: target vsync index & time must be bit-identical to zero-jitter run.
				Require(dj.targetVsyncIndex == dc.targetVsyncIndex &&
					dj.targetVsyncTimeSeconds == dc.targetVsyncTimeSeconds,
					"frame " + std::to_string(k) + ": arrival jitter must never alter target vsync");
			}

			Require(jitteredSched.Counters().drops == 0, "total drops must be 0");
			Require(jitteredSched.Counters().repeats == 0, "total repeats must be 0");
			Require(jitteredSched.Counters().totalSlips == 0, "total slips must be 0");
			Require(jitteredSched.Counters().framesEvaluated == static_cast<uint64_t>(totalFrames),
				"framesEvaluated must match total frames");
			Require(!jitteredSched.SlipFallback().engaged,
				"SlipFallback must remain released when 0 slips occurred");

			// Rule 4 visibility guard: non-finite / non-positive input must visibly fail (never silent).
			{
				FrameInput bad;
				bad.sourceTimeSeconds = std::numeric_limits<double>::quiet_NaN();
				bad.sourceRateHz = rateHz;
				bad.displayRateHz = rateHz;
				const ScheduleDecision badDec = jitteredSched.ScheduleFrame(bad);
				Require(!badDec.valid && !badDec.diagnosticNote.empty(),
					"non-finite input must fail visibly with diagnosticNote");
			}

			// Mandatory in-test negative control: naive arrival-time snapping on the EXACT SAME
			// jitteredArrivalTimes array produces drops (delta <= 0) and double-presents/repeats (delta >= 2).
			int naiveDrops = 0;
			int naiveRepeats = 0;
			int64_t prevNaiveIdx = 0;
			const double naiveAnchor = jitteredArrivalTimes[0];
			for (int k = 1; k < totalFrames; ++k)
			{
				const int64_t idx = static_cast<int64_t>(std::llround((jitteredArrivalTimes[static_cast<size_t>(k)] - naiveAnchor) / tDisp));
				const int64_t delta = idx - prevNaiveIdx;
				if (delta <= 0)
					++naiveDrops;
				else if (delta >= 2)
					++naiveRepeats;
				prevNaiveIdx = idx;
			}
			const int naiveCadenceErrors = naiveDrops + naiveRepeats;
			Require(naiveDrops > 0, "negative control: naive arrival-time snapping must produce > 0 drops");
			Require(naiveRepeats > 0, "negative control: naive arrival-time snapping must produce > 0 repeats");
			Require(naiveCadenceErrors > 0, "negative control: naive arrival-time snapping must produce > 0 cadence errors");
		}

		// Blueprint 1.5 #2: 3,500 synthetic 60000/1001 Hz frames onto 60.0 Hz display -> exactly 3
		// immediate repeats spaced by 1001 +/- 1 frames, 0 drops, deferredForCut == false, every slip
		// counted and surfaced in SlipFallback() + CtrlILine().
		// Negative control: cut-aligned deferrer with zero cuts accumulates unbounded phase drift
		// (> 1.5 * T_disp) and violates the latency bound.
		TEST_METHOD(NearMatch5994On60EmitsExactPeriodicImmediateSlip)
		{
			const double fSrc = 60000.0 / 1001.0;
			const double fDisp = 60.0;
			const double tSrc = 1.0 / fSrc;
			const double tDisp = 1.0 / fDisp;
			const int totalFrames = 3500;

			std::vector<double> sourceTimes(static_cast<size_t>(totalFrames));
			for (int k = 0; k < totalFrames; ++k)
				sourceTimes[static_cast<size_t>(k)] = static_cast<double>(k) * tSrc;

			LowLatencyScheduler sched;
			std::vector<int> repeatSourceFrames;
			std::vector<int64_t> repeatVsyncIndices;
			double maxAbsPhaseResidual = 0.0;
			double maxSchedulingHold = 0.0;

			for (int k = 0; k < totalFrames; ++k)
			{
				FrameInput in;
				in.sourceTimeSeconds = sourceTimes[static_cast<size_t>(k)];
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = LatencyMode::Competitive;

				const ScheduleDecision d = sched.ScheduleFrame(in);
				Require(d.valid, "frame " + std::to_string(k) + ": decision must be valid");
				Require(!d.slip.deferredForCut, "deferredForCut must ALWAYS be false");
				Require(!d.dropFrame && d.presentCount == 1, "59.94 on 60 must produce 0 drops");

				maxAbsPhaseResidual = (std::max)(maxAbsPhaseResidual, std::fabs(d.phaseResidualRefreshes));
				maxSchedulingHold = (std::max)(maxSchedulingHold, d.schedulingHoldSeconds);

				Require(std::fabs(d.phaseResidualRefreshes) <= kSlipTriggerRefreshes + 1e-6,
					"phase residual must stay bounded within +/- kSlipTriggerRefreshes (0.55 * T_disp)");
				Require(d.schedulingHoldSeconds >= -kSlipHysteresisRefreshes * tDisp - 1e-6 &&
					d.schedulingHoldSeconds <= tDisp + 1e-6,
					"Competitive scheduling hold must stay within [-0.05*T_disp, 1*T_disp]");

				if (k == 100)
				{
					// Prior to first slip (at ~500 frames), SlipFallback must remain released.
					const FallbackCatalog::Decision preFb = sched.SlipFallback();
					Require(!preFb.engaged && preFb.id == kSlipFallbackId,
						"SlipFallback must stay released before first slip");
				}

				if (d.slip.action != SlipAction::None)
				{
					Require(d.slip.action == SlipAction::Repeat, "slip action must be Repeat");
					Require(d.slip.reason == SlipReason::SourceSlowerThanDisplay,
						"slip reason must be SourceSlowerThanDisplay");
					Require(d.slip.count == 1 && d.repeatPriorVsyncs == 1 && d.vsyncDelta == 2,
						"single near-match slip must repeat exactly 1 vsync (vsyncDelta == 2)");
					Require(!d.diagnosticNote.empty(), "slip must populate diagnosticNote");
					repeatSourceFrames.push_back(k);
					repeatVsyncIndices.push_back(d.targetVsyncIndex);
				}
			}

			Require(repeatSourceFrames.size() == 3,
				"3,500 frames of 60000/1001 Hz on 60 Hz must emit exactly 3 repeats, got " +
				std::to_string(repeatSourceFrames.size()));
			Require(sched.Counters().repeats == 3, "Counters().repeats must be 3");
			Require(sched.Counters().drops == 0, "Counters().drops must be 0");
			Require(sched.Counters().totalSlips == 3, "Counters().totalSlips must be 3");
			Require(sched.Counters().slipEvents == 3, "Counters().slipEvents must be 3");
			Require(sched.Counters().framesEvaluated == static_cast<uint64_t>(totalFrames),
				"Counters().framesEvaluated must be 3500");
			Require(sched.Counters().lastAction == SlipAction::Repeat, "lastAction must be Repeat");
			Require(sched.Counters().lastReason == SlipReason::SourceSlowerThanDisplay,
				"lastReason must be SourceSlowerThanDisplay");

			for (size_t i = 1; i < repeatSourceFrames.size(); ++i)
			{
				const int frameSpacing = repeatSourceFrames[i] - repeatSourceFrames[i - 1];
				Require(frameSpacing >= 999 && frameSpacing <= 1001,
					"repeat source-frame spacing must be 1000 +/- 1 (1000 frames @ 60000/1001 Hz = 1001 vsyncs @ 60 Hz), got " + std::to_string(frameSpacing));
				const int64_t vsyncSpacing = repeatVsyncIndices[i] - repeatVsyncIndices[i - 1];
				Require(vsyncSpacing >= 1000 && vsyncSpacing <= 1002,
					"repeat display-vsync spacing must be 1001 +/- 1, got " + std::to_string(vsyncSpacing));
			}

			// Visibility checks: SlipFallback() and CtrlILine() must surface every slip cleanly.
			const FallbackCatalog::Decision fb = sched.SlipFallback();
			Require(fb.engaged, "SlipFallback must be engaged after slips");
			Require(fb.id == kSlipFallbackId, "SlipFallback id must be low_latency_slip");
			Require(Contains(fb.reason, "0 dropped") && Contains(fb.reason, "3 repeated") &&
				Contains(fb.reason, "no cut deferral"),
				"SlipFallback reason must surface drop/repeat counts and immediate policy: " + fb.reason);

			const std::string ctrlI = sched.CtrlILine(LatencyMode::Competitive);
			Require(Contains(ctrlI, "competitive") && Contains(ctrlI, "target 0") &&
				Contains(ctrlI, "0 drop / 3 repeat") && Contains(ctrlI, "immediate"),
				"CtrlILine must surface mode, target, slip counts, and immediate policy: " + ctrlI);

			// OnDiscontinuity must preserve monotonic slip counters while incrementing ResyncCount.
			sched.OnDiscontinuity();
			Require(!sched.IsAnchored(), "OnDiscontinuity must clear anchor");
			Require(sched.ResyncCount() == 1, "OnDiscontinuity must increment ResyncCount");
			Require(sched.Counters().repeats == 3 && sched.Counters().totalSlips == 3,
				"OnDiscontinuity must preserve monotonic slip counters");

			// Mandatory in-test negative control: cut-aligned deferrer with zero scene cuts on the
			// EXACT SAME 3,500 source timestamps never slips and accumulates unbounded phase drift.
			const double deferredAnchorVsync = sourceTimes[0] + kHalfRefreshBoundary * tDisp;
			double deferredMaxAbsDriftRefreshes = 0.0;
			bool deferredViolatedLatencyBound = false;
			for (int k = 0; k < totalFrames; ++k)
			{
				// Cut-aligned deferrer holds strict 1:1 vsync index waiting for a scene cut that never comes.
				const double deferredVsync = deferredAnchorVsync + static_cast<double>(k) * tDisp;
				const double driftRefreshes = (sourceTimes[static_cast<size_t>(k)] - (deferredVsync - kHalfRefreshBoundary * tDisp)) / tDisp;
				deferredMaxAbsDriftRefreshes = (std::max)(deferredMaxAbsDriftRefreshes, std::fabs(driftRefreshes));
				const double holdSec = deferredVsync - sourceTimes[static_cast<size_t>(k)];
				if (holdSec < 0.0 || holdSec > tDisp)
					deferredViolatedLatencyBound = true;
			}
			Require(deferredMaxAbsDriftRefreshes > 1.5,
				"negative control: cut-aligned deferrer with 0 cuts must accumulate > 1.5 * T_disp phase drift (got " +
				std::to_string(deferredMaxAbsDriftRefreshes) + ")");
			Require(deferredViolatedLatencyBound,
				"negative control: cut-aligned deferrer with 0 cuts must violate the Competitive latency bound");
			Require(maxAbsPhaseResidual <= kSlipTriggerRefreshes + 1e-6 && maxSchedulingHold <= tDisp + 1e-6,
				"LowLatencyScheduler must stay bounded while cut-aligned deferrer diverges");
		}

		// Blueprint 1.5 #3: Symmetric reverse (3,500 synthetic 60.0 Hz frames onto 60000/1001 Hz
		// display) -> 3 immediate drops spaced by 1001 +/- 1 frames, 0 repeats, queue depth stays 0
		// in Competitive. Negative control: non-slipping FIFO queue on the exact same timestamps grows
		// depth >= 2.
		TEST_METHOD(NearMatch60On5994EmitsExactPeriodicImmediateDrop)
		{
			const double fSrc = 60.0;
			const double fDisp = 60000.0 / 1001.0;
			const double tSrc = 1.0 / fSrc;
			const double tDisp = 1.0 / fDisp;
			const int totalFrames = 3500;

			std::vector<double> sourceTimes(static_cast<size_t>(totalFrames));
			for (int k = 0; k < totalFrames; ++k)
				sourceTimes[static_cast<size_t>(k)] = static_cast<double>(k) * tSrc;

			LowLatencyScheduler sched;
			std::vector<int> dropSourceFrames;
			const double firstVsync = sourceTimes[0] + kHalfRefreshBoundary * tDisp;

			// Run BOTH the scheduler-driven Competitive path and the non-slipping negative control
			// through the EXACT SAME VsyncFifoSim on identical arrival times and vsync grid.
			VsyncFifoSim compSim;
			VsyncFifoSim nonSlippingSim;
			compSim.Init(firstVsync, tDisp);
			nonSlippingSim.Init(firstVsync, tDisp);

			for (int k = 0; k < totalFrames; ++k)
			{
				const double arrival = sourceTimes[static_cast<size_t>(k)];
				compSim.DrainUpTo(arrival);
				nonSlippingSim.DrainUpTo(arrival);

				FrameInput in;
				in.sourceTimeSeconds = arrival;
				in.sourceRateHz = fSrc;
				in.displayRateHz = fDisp;
				in.mode = LatencyMode::Competitive;
				in.currentQueueDepth = compSim.depth;

				const ScheduleDecision d = sched.ScheduleFrame(in);
				Require(d.valid, "frame " + std::to_string(k) + ": decision must be valid");
				Require(!d.slip.deferredForCut, "deferredForCut must ALWAYS be false");
				Require(d.targetQueueDepth == 0, "Competitive targetQueueDepth must be 0");
				Require(d.repeatPriorVsyncs == 0, "60 on 59.94 must produce 0 repeats");

				if (d.dropFrame)
				{
					Require(d.presentCount == 0 && d.vsyncDelta == 0,
						"immediate drop must have presentCount == 0 and vsyncDelta == 0");
					Require(d.slip.action == SlipAction::Drop &&
						d.slip.reason == SlipReason::SourceFasterThanDisplay &&
						d.slip.count == 1,
						"immediate drop must record SlipAction::Drop / SourceFasterThanDisplay / count 1");
					Require(!d.diagnosticNote.empty(), "drop must populate diagnosticNote");
					dropSourceFrames.push_back(k);
				}
				else
				{
					Require(d.presentCount == 1 && d.vsyncDelta == 1,
						"non-drop frame must advance exactly 1 vsync");
					Require(d.schedulingHoldSeconds >= -1e-6 &&
						d.schedulingHoldSeconds <= (1.0 + kSlipHysteresisRefreshes) * tDisp + 1e-6,
						"presented frame hold must stay in [0, (1 + kSlipHysteresis)*T_disp]");
					const double expectedGridTime = firstVsync + static_cast<double>(d.targetVsyncIndex) * tDisp;
					Require(std::fabs(d.targetVsyncTimeSeconds - expectedGridTime) <= 1e-6,
						"presented frame targetVsyncTimeSeconds must align with the display vsync grid");
				}

				compSim.EnqueueUnlessDropped(d.dropFrame || d.presentCount == 0);
				nonSlippingSim.EnqueueUnlessDropped(false);
			}
			compSim.DrainUpTo(sourceTimes.back() + tDisp);
			nonSlippingSim.DrainUpTo(sourceTimes.back() + tDisp);

			Require(dropSourceFrames.size() == 3,
				"3,500 frames of 60 Hz on 60000/1001 Hz must emit exactly 3 drops, got " +
				std::to_string(dropSourceFrames.size()));
			Require(sched.Counters().drops == 3, "Counters().drops must be 3");
			Require(sched.Counters().repeats == 0, "Counters().repeats must be 0");
			Require(sched.Counters().totalSlips == 3, "Counters().totalSlips must be 3");
			Require(sched.Counters().slipEvents == 3, "Counters().slipEvents must be 3");
			// Inside the 0.05 * T_disp anti-chatter hysteresis window immediately before a drop,
			// the FIFO may transiently carry 1 frame awaiting its vsync < 0.05 * T_disp away, then
			// returns immediately to 0 backlog upon the drop (never growing >= 2 across 3,500 frames).
			Require(compSim.maxPostVsyncBacklog <= 1,
				"Competitive FIFO carried backlog must stay bounded <= 1 (never growing >= 2; got " +
				std::to_string(compSim.maxPostVsyncBacklog) + ")");
			Require(compSim.maxInFlightDepth <= 2,
				"Competitive FIFO in-flight depth must stay bounded <= 2 (got " +
				std::to_string(compSim.maxInFlightDepth) + ")");
			Require(compSim.depth == 0, "Competitive FIFO must drain cleanly to 0 after final vsync");
			Require(nonSlippingSim.depth >= 2,
				"negative control: non-slipping FIFO must still retain >= 2 queued frames at stream end (got " +
				std::to_string(nonSlippingSim.depth) + ")");

			for (size_t i = 1; i < dropSourceFrames.size(); ++i)
			{
				const int spacing = dropSourceFrames[i] - dropSourceFrames[i - 1];
				Require(spacing >= 1000 && spacing <= 1002,
					"drop spacing must be 1001 +/- 1 frames, got " + std::to_string(spacing));
			}

			const FallbackCatalog::Decision fb = sched.SlipFallback();
			Require(fb.engaged && fb.id == kSlipFallbackId &&
				Contains(fb.reason, "3 dropped") && Contains(fb.reason, "0 repeated"),
				"SlipFallback must report 3 dropped / 0 repeated: " + fb.reason);
			const std::string ctrlI = sched.CtrlILine(LatencyMode::Competitive);
			Require(Contains(ctrlI, "3 drop / 0 repeat"),
				"CtrlILine must report 3 drop / 0 repeat: " + ctrlI);

			// Verify VpFixedBudgetPolicy + SlipPolicy also immediately shed any excess depth > 0 in Competitive.
			{
				VpFixedBudgetPolicy policy;
				policy.SetLatencyMode(LatencyMode::Competitive);
				QueueTimingPolicy::BacklogContext bctx;
				bctx.queueBefore = 2;
				bctx.target = 0;
				bctx.captureRateHz = fSrc;
				bctx.measuredSignalRateHz = fSrc;
				bctx.fileSource = false;
				QueueTimingPolicy::BacklogRunState run;
				const QueueTimingPolicy::BacklogDecision bd = policy.EvaluateBacklog(bctx, run);
				Require(bd.recover && bd.maxDrop == 2 && !bd.restartsTiming,
					"Competitive EvaluateBacklog must shed excess depth immediately without timing restart");

				SlipPolicy excessPolicy;
				const SlipEvent ev = excessPolicy.EvaluateQueueExcess(2, 0);
				Require(ev.action == SlipAction::Drop && ev.reason == SlipReason::QueueDepthExceeded &&
					ev.count == 2 && !ev.deferredForCut,
					"SlipPolicy::EvaluateQueueExcess must immediately drop excess frames above depth 0");
			}

			// Mandatory in-test negative control: omitting scheduler drops in the EXACT SAME VsyncFifoSim
			// on the exact same 3,500 source timestamps grows carried backlog >= 2 and in-flight depth >= 3.
			Require(nonSlippingSim.maxPostVsyncBacklog >= 2,
				"negative control: non-slipping FIFO on 60 Hz -> 59.94 Hz must grow carried backlog >= 2 (got " +
				std::to_string(nonSlippingSim.maxPostVsyncBacklog) + ")");
			Require(nonSlippingSim.maxInFlightDepth >= 3,
				"negative control: non-slipping FIFO on 60 Hz -> 59.94 Hz must grow in-flight depth >= 3 (got " +
				std::to_string(nonSlippingSim.maxInFlightDepth) + ")");
		}

		// Blueprint 1.5 #4: LatencyMode::Competitive blocks queue depth, motion vectors, and TD
		// visibly across LowLatencyScheduler, VpFixedBudgetPolicy, VectorDemand, and TdV2Scheduler.
		// Negative control: LatencyMode::Standard on identical demand admits motion & TD.
		TEST_METHOD(CompetitiveModeBlocksMotionAndTdVisibly)
		{
			// 1. Scheduler & queue policy: 0-ahead (TargetQueueDepthFor == 0, LowLatencyQueueFrames == 0,
			//    HoldPlan::queueFrames == 0, EvaluateBacklog targetDepth == 0), while pre-dequeue
			//    QueueTarget (PrefillTargetLocked) is ahead + 1 == 1 so queueAheadCapacity == 0.
			Require(LowLatencyScheduler::TargetQueueDepthFor(LatencyMode::Competitive) == 0,
				"TargetQueueDepthFor(Competitive) must be 0");
			Require(LowLatencyQueueFrames(LatencyMode::Competitive) == 0,
				"LowLatencyQueueFrames(Competitive) must be 0");
			Require(LowLatencyPrefillTargetFrames(LatencyMode::Competitive) == 1,
				"LowLatencyPrefillTargetFrames(Competitive) must be 1 (0-ahead + 1)");
			Require(EffectiveBudgetMsForMode(LatencyMode::Competitive, 250, false) == 0,
				"EffectiveBudgetMsForMode(Competitive) must be 0");

			VpFixedBudgetPolicy policy;
			policy.SetRaiseQueueForAnalysis(true); // Low latency must ignore RaiseQueueForAnalysis
			const QueueTimingPolicy::TargetContext tctx = MakeTargetContext(6, 8);
			const QueueTimingPolicy::HoldContext hctx = MakeHoldContext(250, 60.0, 60.0);

			const size_t compPrefillTarget = policy.QueueTargetForMode(tctx, LatencyMode::Competitive);
			Require(compPrefillTarget == 1,
				"Pre-dequeue QueueTargetForMode(Competitive) must be 1 (0-ahead) even with lookaheadFloor=4, credit=2, and RaiseQueueForAnalysis");
			const size_t compDerivedAhead = compPrefillTarget > 1 ? (compPrefillTarget - 1) : 0;
			Require(compDerivedAhead == 0,
				"Competitive host-derived queueAheadCapacity (target - 1) must be 0");
			const QueueTimingPolicy::HoldPlan compHold = policy.PlanHoldForMode(hctx, LatencyMode::Competitive);
			Require(!compHold.active && compHold.queueFrames == 0 && compHold.targetFrames == 0 && !compHold.note.empty(),
				"PlanHoldForMode(Competitive) must disable delay hold, set 0 frames, and provide a visible note");

			// EvaluateBacklog targetDepth in Competitive must be 0 (shedding queueBefore == 1 immediately).
			{
				VpFixedBudgetPolicy compPolicy;
				compPolicy.SetLatencyMode(LatencyMode::Competitive);
				QueueTimingPolicy::BacklogContext bctx;
				bctx.queueBefore = 1;
				bctx.target = compPrefillTarget;
				bctx.captureRateHz = 60.0;
				bctx.measuredSignalRateHz = 60.0;
				QueueTimingPolicy::BacklogRunState run;
				const QueueTimingPolicy::BacklogDecision bd = compPolicy.EvaluateBacklog(bctx, run);
				Require(bd.recover && bd.maxDrop == 1 && !bd.restartsTiming,
					"Competitive EvaluateBacklog targetDepth must be 0 (shed queueBefore=1 -> maxDrop=1)");
			}

			// 2. VectorDemand: Mode::Off / Reason::LowLatency EVEN when queueAheadCapacity > 0.
			const VectorDemand::Input compVecIn = MakeActiveVectorDemandInput(LatencyMode::Competitive, 4);
			const VectorDemand::Decision compVec = VectorDemand::DecideForHost(compVecIn);
			Require(compVec.mode == VectorDemand::Mode::Off,
				"Competitive VectorDemand must return Mode::Off even when queueAheadCapacity > 0");
			Require(compVec.reason == VectorDemand::Reason::LowLatency,
				"Competitive VectorDemand must return Reason::LowLatency");
			Require(compVec.served == 0 && compVec.unserved != 0 && !compVec.producer && !compVec.estimate && !compVec.lowLatencyAllowed,
				"Competitive VectorDemand must leave all consumers unserved with no producer/estimate");
			Require(compVec.hiccupDisabledByLowLatency,
				"Competitive VectorDemand must visibly flag hiccupDisabledByLowLatency");
			Require(VectorDemand::EngageAhead(4, 4, LatencyMode::Competitive) == 0,
				"EngageAhead(Competitive) must be 0");
			Require(!VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, false, LatencyMode::Competitive),
				"SynthesisRunsProducer(Competitive) must be false");

			const std::string compStatus = VectorDemand::StatusLine(compVec);
			Require(Contains(compStatus, "competitive low latency") && Contains(compStatus, "hiccup repair off"),
				"Competitive VectorDemand::StatusLine must visibly explain motion-free and hiccup off: " + compStatus);

			VectorDemand::EngineFacts compFacts;
			compFacts.vectorDemand = true;
			compFacts.decision = compVec;
			compFacts.opticalFlow = true;
			compFacts.producerRunning = true;
			compFacts.latencyMode = LatencyMode::Competitive;
			const VectorDemand::MotionEngineStatus compEngSt = VectorDemand::DeriveEngineStatus(compFacts);
			Require(compEngSt.state == VectorDemand::MotionEngineState::Off &&
				compEngSt.Has(VectorDemand::MotionEngineReason::LowLatency) &&
				compEngSt.affected != 0,
				"DeriveEngineStatus(Competitive) must report Off / LowLatency with affected consumers");

			// Reuse-only consumers in Competitive must also report Reason::LowLatency (not ReuseOnly).
			{
				VectorDemand::Input reuseOnlyComp;
				reuseOnlyComp.enabled = true;
				reuseOnlyComp.slotsRun = true;
				reuseOnlyComp.queueAheadCapacity = 4;
				reuseOnlyComp.latencyMode = LatencyMode::Competitive;
				reuseOnlyComp.wants[static_cast<int>(VectorDemand::Consumer::DebandHold)] = true;
				const VectorDemand::Decision dReuse = VectorDemand::DecideForHost(reuseOnlyComp);
				Require(dReuse.mode == VectorDemand::Mode::Off && dReuse.reason == VectorDemand::Reason::LowLatency,
					"Competitive reuse-only demand must still report Mode::Off / Reason::LowLatency");
			}

			// 3. TdV2Scheduler: zero TD products, TdTier::OffBudget, visible tdLatencyFallback
			//    (even if tdGamesMode is mistakenly passed as true!).
			Require(!TdV2::ShouldProduceTdProducts(true, LatencyMode::Competitive, false),
				"ShouldProduceTdProducts(Competitive, tdGamesMode=false) must be false");
			Require(!TdV2::ShouldProduceTdProducts(true, LatencyMode::Competitive, true),
				"ShouldProduceTdProducts(Competitive, tdGamesMode=true) must still be false");

			TdV2::StandInRegistry compStandIns;
			const TdV2::QueuePriorityInput compTdIn = MakeTdQueuePriorityInput(LatencyMode::Competitive, true);
			const TdV2::QueuePriorityDecision compTd = TdV2::EvaluateQueuePriority(compTdIn, &compStandIns);
			Require(!compTd.tdProductsAllowed && !compTd.tdBackwardOnly && compTd.tdRefusedByLatencyMode,
				"Competitive EvaluateQueuePriority must refuse TD products visibly");
			Require(compTd.usableLeadE == 0, "Competitive usableLeadE must be 0");
			Require(compTd.tdLatencyFallback.engaged &&
				compTd.tdLatencyFallback.id == "product.temporal_detail" &&
				!compTd.tdLatencyFallback.reason.empty(),
				"Competitive tdLatencyFallback must be visibly engaged on product.temporal_detail");
			Require(compStandIns.IsActive(TdV2::StandInKind::TierSteppedDown),
				"Competitive EvaluateQueuePriority must record TierSteppedDown in StandInRegistry");

			TdV2::StandInRegistry compTierStandIns;
			const TdV2::TdTier compTier = TdV2::SelectInitialTierForLatencyMode(
				1920, 1080, 6.0, 2.0, 4.0, false, LatencyMode::Competitive, true, &compTierStandIns);
			Require(compTier == TdV2::TdTier::OffBudget,
				"SelectInitialTierForLatencyMode(Competitive) must return OffBudget");
			Require(compTierStandIns.IsActive(TdV2::StandInKind::TierSteppedDown),
				"SelectInitialTierForLatencyMode(Competitive) must visibly engage TierSteppedDown");

			const FallbackCatalog::Decision modeFb = ModeFallbackDecision(LatencyMode::Competitive, true, true, true);
			Require(modeFb.engaged && modeFb.id == kModeFallbackId &&
				Contains(modeFb.reason, "0-frame queue") && Contains(modeFb.reason, "motion-free") &&
				Contains(modeFb.reason, "zero TD products"),
				"ModeFallbackDecision(Competitive) must visibly report 0-frame queue, motion-free, zero TD: " + modeFb.reason);

			// 4. Mandatory in-test negative control: identical demand under LatencyMode::Standard
			//    admits motion vectors, TD products, full tier, and non-zero queue depth.
			const VectorDemand::Input stdVecIn = MakeActiveVectorDemandInput(LatencyMode::Standard, 4);
			const VectorDemand::Decision stdVec = VectorDemand::DecideForHost(stdVecIn);
			Require(stdVec.mode == VectorDemand::Mode::Forward && stdVec.reason == VectorDemand::Reason::Forward,
				"negative control: Standard mode must admit Forward motion vectors");
			Require(stdVec.producer &&
				stdVec.Serves(VectorDemand::Consumer::SigmaDelta) &&
				stdVec.Serves(VectorDemand::Consumer::TemporalDetail) &&
				!stdVec.hiccupDisabledByLowLatency,
				"negative control: Standard mode must serve motion consumers without low-latency hiccup block");

			const TdV2::QueuePriorityInput stdTdIn = MakeTdQueuePriorityInput(LatencyMode::Standard, false);
			const TdV2::QueuePriorityDecision stdTd = TdV2::EvaluateQueuePriority(stdTdIn);
			Require(stdTd.tdProductsAllowed && !stdTd.tdRefusedByLatencyMode && stdTd.usableLeadE >= 2 &&
				!stdTd.tdLatencyFallback.engaged,
				"negative control: Standard mode must admit TD with look-ahead lead >= 2 and no latency fallback");
			const TdV2::TdTier stdTier = TdV2::SelectInitialTierForLatencyMode(
				1920, 1080, 6.0, 2.0, 4.0, false, LatencyMode::Standard, false);
			Require(stdTier == TdV2::TdTier::Full,
				"negative control: Standard mode with abundant slice budget must select TdTier::Full");
			Require(policy.QueueTargetForMode(tctx, LatencyMode::Standard) > compPrefillTarget,
				"negative control: Standard mode queue target must exceed Competitive prefill target (1)");
			Require(!ModeFallbackDecision(LatencyMode::Standard, false, false, false).engaged,
				"negative control: ModeFallbackDecision(Standard) must be released");
		}

		// Blueprint 1.5 #5: LatencyMode::Games holds depth 1, hiccup repair OFF visibly,
		// VectorDemand ForwardShallow, and TdV2Scheduler refuses TD by default (tdGamesMode == false)
		// while allowing backward-only (tdBackwardOnly == true, usableLeadE == 0) ONLY when
		// tdGamesMode == true. Negative control: identical demand in Standard admits full look-ahead
		// TD & non-shallow motion even with tdGamesMode == false; Competitive ignores tdGamesMode == true.
		TEST_METHOD(GamesModeHoldsDepthOneHiccupOffTdOptional)
		{
			const double rateHz = 60.0;
			const double tSrc = 1.0 / rateHz;
			const double tDisp = 1.0 / rateHz;

			// 1. 1-ahead depth (TargetQueueDepthFor == 1, LowLatencyQueueFrames == 1, HoldPlan::queueFrames == 1,
			//    EvaluateBacklog targetDepth == 1), while pre-dequeue QueueTarget == 2 (LowLatencyPrefillTargetFrames == 2,
			//    matching MotionAhead::QueueFramesFor(1) so host queueAheadCapacity == 1 feeds ForwardShallow vectors).
			Require(LowLatencyScheduler::TargetQueueDepthFor(LatencyMode::Games) == 1,
				"TargetQueueDepthFor(Games) must be 1");
			Require(LowLatencyQueueFrames(LatencyMode::Games) == 1,
				"LowLatencyQueueFrames(Games) must be 1");
			Require(LowLatencyPrefillTargetFrames(LatencyMode::Games) == 2 &&
				LowLatencyPrefillTargetFrames(LatencyMode::Games) == MotionAhead::QueueFramesFor(1),
				"LowLatencyPrefillTargetFrames(Games) must equal 2 (MotionAhead::QueueFramesFor(1))");
			Require(std::fabs(LowLatencyScheduler::MaxHoldBoundSeconds(LatencyMode::Games, rateHz, rateHz) - (tSrc + tDisp)) <= kFpTol,
				"Games MaxHoldBoundSeconds must equal T_src + T_disp");
			Require(EffectiveBudgetMsForMode(LatencyMode::Games, 250, false) == 0,
				"EffectiveBudgetMsForMode(Games) must be 0");

			{
				LowLatencyScheduler sched;
				FrameInput in;
				in.sourceTimeSeconds = 10.0;
				in.sourceRateHz = rateHz;
				in.displayRateHz = rateHz;
				in.mode = LatencyMode::Games;
				const ScheduleDecision d = sched.ScheduleFrame(in);
				Require(d.valid && d.targetQueueDepth == 1, "Games ScheduleFrame must report targetQueueDepth == 1");
				Require(d.schedulingHoldSeconds >= tSrc - kFpTol &&
					d.schedulingHoldSeconds <= (tSrc + tDisp) + kFpTol,
					"Games scheduling hold must stay within [T_src, T_src + T_disp]");
			}

			VpFixedBudgetPolicy policy;
			policy.SetRaiseQueueForAnalysis(true); // Low latency must ignore RaiseQueueForAnalysis
			const QueueTimingPolicy::TargetContext tctx = MakeTargetContext(6, 8);
			const QueueTimingPolicy::HoldContext hctx = MakeHoldContext(250, rateHz, rateHz);
			const size_t gamesPrefillTarget = policy.QueueTargetForMode(tctx, LatencyMode::Games);
			Require(gamesPrefillTarget == 2,
				"Pre-dequeue QueueTargetForMode(Games) must be 2 (1-ahead) even with lookaheadFloor=4, credit=2, and RaiseQueueForAnalysis");
			const size_t gamesDerivedAhead = gamesPrefillTarget > 1 ? (gamesPrefillTarget - 1) : 0;
			Require(gamesDerivedAhead == 1,
				"Games host-derived queueAheadCapacity (target - 1) must be 1 for ForwardShallow vectors");

			// Capacity clamp check: capacity == 1 must clamp Games prefill target to 1; useFrameQueue == false -> 1.
			{
				QueueTimingPolicy::TargetContext cap1 = tctx;
				cap1.capacity = 1;
				Require(policy.QueueTargetForMode(cap1, LatencyMode::Games) == 1,
					"Games prefill target must respect capacity == 1 clamp");
				QueueTimingPolicy::TargetContext noQ = tctx;
				noQ.useFrameQueue = false;
				Require(policy.QueueTargetForMode(noQ, LatencyMode::Games) == 1,
					"Games QueueTarget with useFrameQueue == false must return 1");
			}

			const QueueTimingPolicy::HoldPlan gamesHold = policy.PlanHoldForMode(hctx, LatencyMode::Games);
			Require(!gamesHold.active && gamesHold.queueFrames == 1 && gamesHold.targetFrames == 1 && !gamesHold.note.empty(),
				"PlanHoldForMode(Games) must disable delay hold, set 1 frame, and populate visible note");

			// EvaluateBacklog targetDepth in Games must stay 1 (queueBefore == 1 does NOT shed; queueBefore == 2 sheds 1).
			{
				VpFixedBudgetPolicy gamesPolicy;
				gamesPolicy.SetLatencyMode(LatencyMode::Games);
				QueueTimingPolicy::BacklogContext bctx;
				bctx.target = gamesPrefillTarget;
				bctx.captureRateHz = rateHz;
				bctx.measuredSignalRateHz = rateHz;
				QueueTimingPolicy::BacklogRunState run;

				bctx.queueBefore = 1;
				const QueueTimingPolicy::BacklogDecision bdAtTarget = gamesPolicy.EvaluateBacklog(bctx, run);
				Require(!bdAtTarget.recover,
					"Games EvaluateBacklog must NOT shed when queueBefore == 1 (targetDepth == 1)");

				bctx.queueBefore = 2;
				const QueueTimingPolicy::BacklogDecision bdOver = gamesPolicy.EvaluateBacklog(bctx, run);
				Require(bdOver.recover && bdOver.maxDrop == 1 && !bdOver.restartsTiming,
					"Games EvaluateBacklog must shed exactly queueBefore - 1 == 1 when queueBefore == 2");
			}

			// 2. VectorDemand: ForwardShallow + hiccupDisabledByLowLatency == true + visible status.
			const VectorDemand::Input gamesVecIn = MakeActiveVectorDemandInput(LatencyMode::Games, 1);
			const VectorDemand::Decision gamesVec = VectorDemand::DecideForHost(gamesVecIn);
			Require(gamesVec.mode == VectorDemand::Mode::Forward,
				"Games VectorDemand must run Mode::Forward");
			Require(gamesVec.reason == VectorDemand::Reason::ForwardShallow,
				"Games VectorDemand must report Reason::ForwardShallow");
			Require(gamesVec.lowLatencyAllowed,
				"Games VectorDemand must set lowLatencyAllowed == true");
			Require(gamesVec.Serves(VectorDemand::Consumer::SigmaDelta) &&
				gamesVec.Serves(VectorDemand::Consumer::TemporalDetail),
				"Games VectorDemand must serve SigmaDelta and TemporalDetail on its 1 queued frame");
			Require(gamesVec.hiccupDisabledByLowLatency,
				"Games VectorDemand must set hiccupDisabledByLowLatency == true");
			Require(VectorDemand::EngageAhead(4, 4, LatencyMode::Games) == 1,
				"EngageAhead(Games) must cap at 1");
			Require(!VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, false, LatencyMode::Games),
				"SynthesisRunsProducer(Games) must be false (no synthesis look-ahead)");

			const std::string gamesStatus = VectorDemand::StatusLine(gamesVec);
			Require(Contains(gamesStatus, "hiccup repair off"),
				"Games VectorDemand::StatusLine must visibly report hiccup repair off: " + gamesStatus);

			// Blueprint 1.5 #5 (OD:474, CR:IN-L12): InterpolationTimeline::GapFillPair must be false
			// in Games low-latency mode, while Standard on the exact same gap inputs allows gap fill.
			Require(IsLowLatencyMode(LatencyMode::Games),
				"IsLowLatencyMode(Games) must be true");
			Require(!InterpolationTimeline::GapFillPair(true, true, 1, true, IsLowLatencyMode(LatencyMode::Games)),
				"InterpolationTimeline::GapFillPair must return false in Games mode");
			Require(InterpolationTimeline::GapFillPair(true, true, 1, true, IsLowLatencyMode(LatencyMode::Standard)),
				"negative control: InterpolationTimeline::GapFillPair must return true in Standard mode on identical gap inputs");

			VectorDemand::EngineFacts gamesFacts;
			gamesFacts.vectorDemand = true;
			gamesFacts.decision = gamesVec;
			gamesFacts.opticalFlow = true;
			gamesFacts.producerRunning = true;
			gamesFacts.latencyMode = LatencyMode::Games;
			const VectorDemand::MotionEngineStatus gamesEngSt = VectorDemand::DeriveEngineStatus(gamesFacts);
			Require(gamesEngSt.state == VectorDemand::MotionEngineState::Degraded &&
				gamesEngSt.Has(VectorDemand::MotionEngineReason::LowLatency),
				"DeriveEngineStatus(Games) must report Degraded / LowLatency");

			// 3. TdV2Scheduler in Games: default OFF (tdGamesMode == false), optional backward-only when true.
			Require(!TdV2::ShouldProduceTdProducts(true, LatencyMode::Games, false),
				"ShouldProduceTdProducts(Games, tdGamesMode=false) must be false");
			Require(TdV2::ShouldProduceTdProducts(true, LatencyMode::Games, true),
				"ShouldProduceTdProducts(Games, tdGamesMode=true) must be true");

			TdV2::StandInRegistry gamesOffStandIns;
			const TdV2::QueuePriorityInput gamesTdOffIn = MakeTdQueuePriorityInput(LatencyMode::Games, false);
			const TdV2::QueuePriorityDecision gamesTdOff = TdV2::EvaluateQueuePriority(gamesTdOffIn, &gamesOffStandIns);
			Require(!gamesTdOff.tdProductsAllowed && !gamesTdOff.tdBackwardOnly && gamesTdOff.tdRefusedByLatencyMode,
				"Games default (tdGamesMode=false) must refuse TD products visibly");
			Require(gamesTdOff.usableLeadE == 0, "Games default usableLeadE must be 0");
			Require(gamesTdOff.tdLatencyFallback.engaged && gamesTdOff.tdLatencyFallback.id == "product.temporal_detail",
				"Games default TD refusal must visibly engage tdLatencyFallback");
			Require(gamesOffStandIns.IsActive(TdV2::StandInKind::TierSteppedDown),
				"Games default TD refusal must engage TierSteppedDown");
			Require(TdV2::SelectInitialTierForLatencyMode(1920, 1080, 6.0, 2.0, 4.0, false, LatencyMode::Games, false) == TdV2::TdTier::OffBudget,
				"SelectInitialTierForLatencyMode(Games, tdGamesMode=false) must return OffBudget");

			TdV2::StandInRegistry gamesOnStandIns;
			const TdV2::QueuePriorityInput gamesTdOnIn = MakeTdQueuePriorityInput(LatencyMode::Games, true);
			const TdV2::QueuePriorityDecision gamesTdOn = TdV2::EvaluateQueuePriority(gamesTdOnIn, &gamesOnStandIns);
			Require(gamesTdOn.tdProductsAllowed && gamesTdOn.tdBackwardOnly && !gamesTdOn.tdRefusedByLatencyMode,
				"Games with tdGamesMode=true must allow backward-only TD");
			Require(gamesTdOn.usableLeadE == 0,
				"Games backward-only TD must enforce usableLeadE == 0 (no look-ahead)");
			Require(gamesTdOn.tdLatencyFallback.engaged && Contains(gamesTdOn.tdLatencyFallback.reason, "backward-only"),
				"Games backward-only TD must remain visibly surfaced in tdLatencyFallback: " + gamesTdOn.tdLatencyFallback.reason);
			Require(gamesOnStandIns.IsActive(TdV2::StandInKind::LeadReduced),
				"Games backward-only TD must engage LeadReduced in StandInRegistry");

			TdV2::StandInRegistry gamesTierOnStandIns;
			const TdV2::TdTier gamesTierOn = TdV2::SelectInitialTierForLatencyMode(
				1920, 1080, 6.0, 2.0, 4.0, false, LatencyMode::Games, true, &gamesTierOnStandIns);
			Require(gamesTierOn == TdV2::TdTier::LocalPeaksOnly,
				"SelectInitialTierForLatencyMode(Games, tdGamesMode=true) must cap at LocalPeaksOnly (backward-only)");
			Require(gamesTierOnStandIns.IsActive(TdV2::StandInKind::TierSteppedDown),
				"SelectInitialTierForLatencyMode(Games, tdGamesMode=true) must visibly engage TierSteppedDown");

			const FallbackCatalog::Decision fbGamesOff = ModeFallbackDecision(LatencyMode::Games, true, true, false);
			const FallbackCatalog::Decision fbGamesOn = ModeFallbackDecision(LatencyMode::Games, true, false, false);
			Require(fbGamesOff.engaged && Contains(fbGamesOff.reason, "1-frame queue") && Contains(fbGamesOff.reason, "TD off"),
				"ModeFallbackDecision(Games, TD off) must visibly state 1-frame queue and TD off");
			Require(fbGamesOn.engaged && Contains(fbGamesOn.reason, "1-frame queue") && Contains(fbGamesOn.reason, "TD backward-only"),
				"ModeFallbackDecision(Games, TD on) must visibly state 1-frame queue and TD backward-only");

			// 4. Mandatory in-test negative controls on identical inputs:
			//    (a) Standard mode with tdGamesMode=false still admits full look-ahead TD and full Forward vectors.
			VectorDemand::Input stdVecIn = gamesVecIn;
			stdVecIn.latencyMode = LatencyMode::Standard;
			const VectorDemand::Decision stdVec = VectorDemand::DecideForHost(stdVecIn);
			Require(stdVec.reason == VectorDemand::Reason::Forward && !stdVec.hiccupDisabledByLowLatency,
				"negative control: Standard on same input must yield non-shallow Forward without hiccup disable");

			TdV2::QueuePriorityInput stdTdIn = gamesTdOffIn;
			stdTdIn.latencyMode = LatencyMode::Standard;
			const TdV2::QueuePriorityDecision stdTd = TdV2::EvaluateQueuePriority(stdTdIn);
			Require(stdTd.tdProductsAllowed && !stdTd.tdBackwardOnly && stdTd.usableLeadE >= 2,
				"negative control: Standard with tdGamesMode=false must still admit full look-ahead TD");

			//    (b) Competitive mode with tdGamesMode=true still refuses TD (tdGamesMode never unlocks Competitive).
			TdV2::QueuePriorityInput compTdIn = gamesTdOnIn;
			compTdIn.latencyMode = LatencyMode::Competitive;
			const TdV2::QueuePriorityDecision compTd = TdV2::EvaluateQueuePriority(compTdIn);
			Require(!compTd.tdProductsAllowed && !compTd.tdBackwardOnly && compTd.tdRefusedByLatencyMode,
				"negative control: Competitive with tdGamesMode=true must still refuse TD completely");
		}

		// Blueprint 1.5 #6: AvrSafe enforces a strict 200 ms ceiling (never a floor) across
		// non-standard synthetic rates, and QueueLatency::FramesForBudget / Rounding::Floor rounds
		// down so EffectiveLatencyMs <= budgetMs.
		// Negative control: Rounding::Ceil on the exact same 24000/1001 Hz / 200 ms input exceeds 200 ms!
		TEST_METHOD(AvrSafe200MsCeilingAndFloorRounding)
		{
			constexpr int kAvrCeilingMs = Vpv::QueueDefaults::kAvrSafeDelayMs;
			Require(kAvrCeilingMs == 200, "kAvrSafeDelayMs contract must equal 200 ms");

			// Ceiling, never a floor:
			Require(EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 0, false) == 200,
				"AvrSafe unset budget must resolve to 200 ms");
			Require(EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 250, false) == 200,
				"AvrSafe must cap 250 ms at 200 ms");
			Require(EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 320, false) == 200,
				"AvrSafe must cap 320 ms at 200 ms");
			Require(EffectiveBudgetMsForMode(LatencyMode::AvrSafe, 150, false) == 150,
				"AvrSafe is a ceiling, never a floor: 150 ms must remain 150 ms");

			// Non-standard & fractional synthetic rates (no hard-coded single-rate assumption):
			const double rates[] = {
				24000.0 / 1001.0,
				25.0,
				37.3,
				48000.0 / 1001.0,
				53.7,
				60000.0 / 1001.0,
				72000.0 / 1001.0,
				90.0
			};

			VpFixedBudgetPolicy policy;
			for (double rateHz : rates)
			{
				const size_t budgetFrames = QueueLatency::FramesForBudget(kAvrCeilingMs, rateHz);
				const size_t floorFrames = QueueLatency::FramesForLatency(kAvrCeilingMs, rateHz, true, QueueLatency::Rounding::Floor);
				Require(budgetFrames == floorFrames,
					"FramesForBudget must match FramesForLatency(..., Rounding::Floor)");

				const double effMs = QueueLatency::EffectiveLatencyMs(budgetFrames, rateHz);
				Require(effMs <= static_cast<double>(kAvrCeilingMs) + kFpTol,
					"FramesForBudget EffectiveLatencyMs must never exceed 200 ms at rate " + std::to_string(rateHz) +
					" (got " + std::to_string(effMs) + " ms)");

				// Verify floor isn't arbitrarily over-under-estimating by a full frame (unless capped at MaxFramesForLatency).
				const size_t maxCap = QueueLatency::MaxFramesForLatency(rateHz, true);
				if (budgetFrames < maxCap)
				{
					const double nextFrameMs = QueueLatency::EffectiveLatencyMs(budgetFrames + 1, rateHz);
					Require(nextFrameMs > static_cast<double>(kAvrCeilingMs) - 1e-6,
						"Floor rounding must pick the largest whole frame count within budget");
				}

				// ResolveTargetFrames with Rounding::Floor must also obey <= 200 ms.
				const QueueLatency::TargetDecision resolved = QueueLatency::ResolveTargetFrames(
					true, kAvrCeilingMs, false, 0, 0, 4, rateHz, true, QueueLatency::Rounding::Floor);
				Require(resolved.fromLatency && resolved.rounding == QueueLatency::Rounding::Floor &&
					resolved.frames == budgetFrames && resolved.effectiveMs <= static_cast<double>(kAvrCeilingMs) + kFpTol,
					"ResolveTargetFrames(Rounding::Floor) must stay <= 200 ms");

				// VpFixedBudgetPolicy::PlanHoldForMode(AvrSafe) with 250 ms configured must stay active and cap total at <= 200 ms.
				const double displayHz = (std::max)(rateHz, 60.0);
				const QueueTimingPolicy::HoldContext hctx = MakeHoldContext(250, rateHz, displayHz);
				const QueueTimingPolicy::HoldPlan avrPlan = policy.PlanHoldForMode(hctx, LatencyMode::AvrSafe);
				Require(avrPlan.active,
					"PlanHoldForMode(AvrSafe) must be active (feasible) at rate " + std::to_string(rateHz) + " Hz");
				const double totalDelayMs = avrPlan.fixedMs + avrPlan.holdMs;
				const double queuePlusFixedMs = avrPlan.fixedMs + static_cast<double>(avrPlan.queueFrames) * (1000.0 / rateHz);
				Require(totalDelayMs <= static_cast<double>(kAvrCeilingMs) + 1e-6,
					"PlanHoldForMode(AvrSafe) total delay must stay <= 200 ms at " + std::to_string(rateHz) + " Hz");
				Require(queuePlusFixedMs <= static_cast<double>(kAvrCeilingMs) + 1e-6,
					"PlanHoldForMode(AvrSafe) fixed + queueFrames delay must stay <= 200 ms");

				// TdV2::EvaluateQueuePriority with AvrSafe & 250 ms input must enforce 200 ms ceiling.
				TdV2::QueuePriorityInput tdIn;
				tdIn.tdEnabled = true;
				tdIn.queueBudgetMs = 250.0;
				tdIn.sourceHz = rateHz;
				tdIn.queuedAheadFrames = -1;
				tdIn.latencyMode = LatencyMode::AvrSafe;
				const TdV2::QueuePriorityDecision tdDec = TdV2::EvaluateQueuePriority(tdIn);
				Require(tdDec.effectiveQueueBudgetMs <= static_cast<double>(kAvrCeilingMs) + kFpTol,
					"TdV2 AvrSafe effectiveQueueBudgetMs must be <= 200 ms");
				Require(static_cast<double>(tdDec.totalQueuedAhead) * (1000.0 / rateHz) <= static_cast<double>(kAvrCeilingMs) + 1e-6,
					"TdV2 AvrSafe derived queued frames must not exceed 200 ms");
			}

			// Sub-1-frame budget edge case: Floor returns 0 (<= budget), while Ceil returns 1 (> budget).
			{
				const double rateFilm = 24000.0 / 1001.0;
				const size_t subFloor = QueueLatency::FramesForBudget(10, rateFilm);
				const size_t subCeil = QueueLatency::FramesForLatency(10, rateFilm, true, QueueLatency::Rounding::Ceil);
				Require(subFloor == 0 && QueueLatency::EffectiveLatencyMs(subFloor, rateFilm) <= 10.0,
					"FramesForBudget(10 ms, 24000/1001 Hz) must return 0 frames");
				Require(subCeil == 1 && QueueLatency::EffectiveLatencyMs(subCeil, rateFilm) > 10.0,
					"negative control: Rounding::Ceil(10 ms, 24000/1001 Hz) exceeds 10 ms");
			}

			// Mandatory in-test negative controls on the EXACT SAME 24000/1001 Hz / 200 ms input:
			// (a) Legacy Rounding::Ceil returns 5 frames = 208.54 ms > 200 ms, whereas Floor returns 4 frames = 166.83 ms <= 200 ms.
			const double rate23976 = 24000.0 / 1001.0;
			const size_t floor23976 = QueueLatency::FramesForBudget(kAvrCeilingMs, rate23976);
			const size_t ceil23976 = QueueLatency::FramesForLatency(kAvrCeilingMs, rate23976, true, QueueLatency::Rounding::Ceil);
			const double floorMs = QueueLatency::EffectiveLatencyMs(floor23976, rate23976);
			const double ceilMs = QueueLatency::EffectiveLatencyMs(ceil23976, rate23976);

			Require(floor23976 == 4 && floorMs <= 200.0,
				"Rounding::Floor at 24000/1001 Hz / 200 ms must give 4 frames (<= 200 ms)");
			Require(ceil23976 == 5 && ceilMs > 200.0,
				"negative control: Rounding::Ceil at 24000/1001 Hz / 200 ms must exceed 200 ms (got " +
				std::to_string(ceilMs) + " ms)");

			// (b) Standard mode on identical 250 ms HoldContext produces total delay 250 ms > 200 ms
			//     (proving AvrSafe actively clamps the 250 ms plan down to 200 ms).
			const QueueTimingPolicy::HoldContext hctx60 = MakeHoldContext(250, 60.0, 60.0);
			const QueueTimingPolicy::HoldPlan stdPlan60 = policy.PlanHoldForMode(hctx60, LatencyMode::Standard);
			const QueueTimingPolicy::HoldPlan avrPlan60 = policy.PlanHoldForMode(hctx60, LatencyMode::AvrSafe);
			Require(stdPlan60.active && (stdPlan60.fixedMs + stdPlan60.holdMs) > 200.0 + 1.0,
				"negative control: Standard 250 ms plan at 60 Hz must exceed 200 ms");
			Require(avrPlan60.active && (avrPlan60.fixedMs + avrPlan60.holdMs) <= 200.0 + kFpTol,
				"AvrSafe 250 ms plan at 60 Hz must clamp total delay to <= 200 ms");
		}

		// Blueprint 1.5 #7: Original pathway with LatencyMode::Competitive (and all other modes)
		// produces bit-identical policy output to Bill's default.
		// Negative control: identical policy with originalPathway == false is actively transformed by
		// LatencyMode (Competitive depth 0, Games depth 1, Standard hold active, immediate backlog shed).
		TEST_METHOD(OriginalPathwayIgnoresLatencyMode)
		{
			const LatencyMode allModes[] = {
				LatencyMode::Standard,
				LatencyMode::AvrSafe,
				LatencyMode::Games,
				LatencyMode::Competitive
			};
			const int budgets[] = { 0, 150, 200, 250, 300 };

			// 1. EffectiveBudgetMsForMode is ALWAYS 0 on Original pathway across every mode and budget.
			for (LatencyMode mode : allModes)
			{
				for (int budget : budgets)
				{
					Require(EffectiveBudgetMsForMode(mode, budget, /*originalPathway=*/true) == 0,
						"Original pathway EffectiveBudgetMsForMode must always be 0");
				}
			}

			// 2. Compare Original + Competitive against Bill's default (originalPathway=true, no LatencyMode)
			//    AND upstream BillQueuePolicy across PlanHold, QueueTarget, TicksUntilDue, EvaluateBacklog.
			Options billDefaultOpts;
			billDefaultOpts.originalPathway = true;
			billDefaultOpts.queueTimingFixes = false;
			billDefaultOpts.lowLatency = false;
			billDefaultOpts.latencyMode = LatencyMode::Standard;
			billDefaultOpts.latencyModeActive = false;

			Options origCompOpts = billDefaultOpts;
			origCompOpts.latencyMode = LatencyMode::Competitive;
			origCompOpts.latencyModeActive = true;

			VpFixedBudgetPolicy billDefault(billDefaultOpts);
			VpFixedBudgetPolicy origWithCompetitive(origCompOpts);
			origWithCompetitive.SetLatencyMode(LatencyMode::Competitive);
			QueueTimingPolicy::BillQueuePolicy upstreamBill;

			Require(std::string(origWithCompetitive.Name()) == std::string(billDefault.Name()),
				"Original pathway Name() must ignore LatencyMode");

			const QueueTimingPolicy::HoldContext hctx = MakeHoldContext(250, 60.0, 60.0);
			const QueueTimingPolicy::TargetContext tctx = MakeTargetContext(4, 8);

			const QueueTimingPolicy::HoldPlan billHold = billDefault.PlanHold(hctx);
			const QueueTimingPolicy::HoldPlan upstreamHold = upstreamBill.PlanHold(hctx);
			const QueueTimingPolicy::HoldPlan origHold = origWithCompetitive.PlanHold(hctx);
			Require(HoldPlansEqual(origHold, billHold) && HoldPlansEqual(origHold, upstreamHold),
				"Original PlanHold with Competitive active must be bit-identical to Bill's default");

			const size_t billTarget = billDefault.QueueTarget(tctx);
			const size_t upstreamTarget = upstreamBill.QueueTarget(tctx);
			Require(billTarget == 2 && upstreamTarget == 4,
				"Original VpFixedBudgetPolicy target on configured=4/credit=2/capacity=8 must be 2 (upstream BillQueuePolicy stays 4)");
			Require(origWithCompetitive.QueueTarget(tctx) == billTarget,
				"Original QueueTarget with Competitive active must equal Bill's default (2)");

			for (LatencyMode mode : allModes)
			{
				const QueueTimingPolicy::HoldPlan modeHold = origWithCompetitive.PlanHoldForMode(hctx, mode);
				Require(HoldPlansEqual(modeHold, billHold),
					"Original PlanHoldForMode must ignore LatencyMode and stay bit-identical to Bill");
				Require(origWithCompetitive.QueueTargetForMode(tctx, mode) == billTarget,
					"Original QueueTargetForMode must ignore LatencyMode and equal Bill's target (2)");
			}

			// TicksUntilDue parity on Original + Competitive vs Bill's default and BillQueuePolicy.
			QueueTimingPolicy::DueContext dctx;
			dctx.hold = origHold;
			dctx.timelineActive = false;
			dctx.fileFrame = false;
			dctx.arrivalQpc = 1000000;
			dctx.arrivalIsFrameStart = true;
			dctx.enqueueQpc = 1000000;
			dctx.nowQpc = 1050000;
			dctx.qpcFrequency = 10000000;
			const int64_t dueOrig = origWithCompetitive.TicksUntilDue(dctx);
			const int64_t dueBill = billDefault.TicksUntilDue(dctx);
			const int64_t dueUpstream = upstreamBill.TicksUntilDue(dctx);
			Require(dueOrig == 0 && dueOrig == dueBill && dueOrig == dueUpstream,
				"Original TicksUntilDue with Competitive active must match Bill's default and upstream (0)");

			// EvaluateBacklog on Original + Competitive must NOT shed depth=2 down to 0.
			QueueTimingPolicy::BacklogContext bctx;
			bctx.queueBefore = 2;
			bctx.target = 4;
			bctx.oldestQueuedAgeMs = 15.0;
			bctx.renderCycleMs = 4.0;
			bctx.captureRateHz = 60.0;
			bctx.measuredSignalRateHz = 60.0;
			bctx.fileSource = false;

			QueueTimingPolicy::BacklogRunState runBill;
			QueueTimingPolicy::BacklogRunState runOrig;
			QueueTimingPolicy::BacklogRunState runUpstream;
			const QueueTimingPolicy::BacklogDecision bdBill = billDefault.EvaluateBacklog(bctx, runBill);
			const QueueTimingPolicy::BacklogDecision bdOrig = origWithCompetitive.EvaluateBacklog(bctx, runOrig);
			const QueueTimingPolicy::BacklogDecision bdUp = upstreamBill.EvaluateBacklog(bctx, runUpstream);
			Require(bdOrig.recover == bdBill.recover && bdOrig.trigger == bdBill.trigger &&
				bdOrig.maxDrop == bdBill.maxDrop && bdOrig.restartsTiming == bdBill.restartsTiming &&
				bdOrig.queueRateHz == bdBill.queueRateHz,
				"Original EvaluateBacklog with Competitive active must be bit-identical to Bill's default");
			Require(!bdOrig.recover && !bdUp.recover,
				"Original EvaluateBacklog must not shed healthy depth=2 queue");

			// 3. Mandatory in-test negative control: flip ONLY originalPathway = false on the EXACT
			//    SAME options & contexts -> LatencyMode actively transforms every decision!
			Options vpvCompOpts = origCompOpts;
			vpvCompOpts.originalPathway = false;
			VpFixedBudgetPolicy vpvWithCompetitive(vpvCompOpts);
			vpvWithCompetitive.SetLatencyMode(LatencyMode::Competitive);

			Require(EffectiveBudgetMsForMode(LatencyMode::Standard, 250, /*originalPathway=*/false) == 250,
				"negative control: VP-V Standard EffectiveBudgetMsForMode must be 250 (not 0)");
			Require(vpvWithCompetitive.QueueTarget(tctx) == 1,
				"negative control: VP-V Competitive pre-dequeue QueueTarget must drop from 4 to 1 (0-ahead)");
			Require(vpvWithCompetitive.QueueTargetForMode(tctx, LatencyMode::Games) == 2,
				"negative control: VP-V Games pre-dequeue QueueTargetForMode must drop from 4 to 2 (1-ahead)");
			const QueueTimingPolicy::HoldPlan vpvStdHold = vpvWithCompetitive.PlanHoldForMode(hctx, LatencyMode::Standard);
			Require(vpvStdHold.active,
				"negative control: VP-V Standard PlanHoldForMode must activate delay hold");
			QueueTimingPolicy::DueContext vpvDctx = dctx;
			vpvDctx.hold = vpvStdHold;
			Require(vpvWithCompetitive.TicksUntilDue(vpvDctx) > 0,
				"negative control: VP-V active delay hold must yield TicksUntilDue > 0 on identical timing context");

			QueueTimingPolicy::BacklogRunState runVpv;
			const QueueTimingPolicy::BacklogDecision bdVpv = vpvWithCompetitive.EvaluateBacklog(bctx, runVpv);
			Require(bdVpv.recover && bdVpv.maxDrop == 2 && !bdVpv.restartsTiming,
				"negative control: VP-V Competitive EvaluateBacklog must immediately shed depth=2 -> 0");
		}

		// Pass-2 HIGH-1 Red test: matched-rate hasVsyncGridOrigin rounding cliff (t_src0 == vsyncGridOrigin == 0.0),
		// SetAnchor half-integer alignment, and near-match 59.94 <-> 60 with realistic +/-50 us source-PTS jitter
		// must emit zero spurious slips and zero reverse-direction Drop<->Repeat chatter.
		// Negative controls on the exact same +/-50 us jittered PTS arrays prove a zero-hysteresis / un-clamped
		// +/-0.5 snapper chatters with spurious drops & repeats on both matched and near-match streams.
		TEST_METHOD(VsyncGridOriginCliffAndPtsJitterResistSpuriousSlips)
		{
			constexpr double kPtsJitterSec = 50.0e-6; // Realistic +/-50 us capture PTS jitter

			// 1. Matched-rate rounding cliff: 60.0 Hz on 60.0 Hz AND 60000/1001 Hz on 60000/1001 Hz
			//    with hasVsyncGridOrigin = true, vsyncGridOriginSeconds = 0.0, t_src0 = 0.0 + +/-50 us PTS jitter.
			const double matchedRates[] = { 60.0, 60000.0 / 1001.0 };
			for (double rateHz : matchedRates)
			{
				const double tPeriod = 1.0 / rateHz;
				const int totalFrames = 600;

				std::vector<double> jitteredPts(static_cast<size_t>(totalFrames));
				jitteredPts[0] = 0.0; // Exact t_src0 == vsyncGridOrigin == 0.0 (old phi0 = -0.5 cliff)
				for (int k = 1; k < totalFrames; ++k)
				{
					const double sign = ((k % 2) == 1) ? 1.0 : -1.0;
					jitteredPts[static_cast<size_t>(k)] = static_cast<double>(k) * tPeriod + sign * kPtsJitterSec;
				}

				LowLatencyScheduler sched;
				for (int k = 0; k < totalFrames; ++k)
				{
					FrameInput in;
					in.sourceTimeSeconds = jitteredPts[static_cast<size_t>(k)];
					in.sourceRateHz = rateHz;
					in.displayRateHz = rateHz;
					in.mode = LatencyMode::Competitive;
					in.hasVsyncGridOrigin = true;
					in.vsyncGridOriginSeconds = 0.0;

					const ScheduleDecision d = sched.ScheduleFrame(in);
					Require(d.valid, "matched cliff frame " + std::to_string(k) + ": decision must be valid");
					if (k == 0)
					{
						Require(d.anchored && std::fabs(d.phaseResidualRefreshes) <= kAnchorPhaseClampRefreshes + kFpTol,
							"matched cliff frame 0: initial phase residual must be clamped inside [-0.45, +0.45]");
					}
					Require(d.vsyncDelta == 1 && !d.dropFrame && d.presentCount == 1 && d.repeatPriorVsyncs == 0,
						"matched cliff frame " + std::to_string(k) + ": must hold strict 1:1 cadence with 0 slips");
					Require(d.slip.action == SlipAction::None && !d.slip.deferredForCut,
						"matched cliff frame " + std::to_string(k) + ": zero spurious slips");
				}
				Require(sched.Counters().drops == 0 && sched.Counters().repeats == 0 && sched.Counters().totalSlips == 0,
					"matched rate with vsyncGridOrigin cliff + +/-50 us PTS jitter must have 0 drops and 0 repeats");
				Require(!sched.SlipFallback().engaged,
					"matched rate with vsyncGridOrigin cliff must keep SlipFallback released");

				// Same-input negative control: naive unclamped phi0 = -0.5 snapper (old rounding cliff, zero hysteresis)
				// on the EXACT SAME jitteredPts array chatters across +/-0.5 with spurious drops and repeats.
				int cliffDrops = 0;
				int cliffRepeats = 0;
				double naivePhi = -kHalfRefreshBoundary; // Exact old cliff at t_src0 == vsyncGridOrigin == 0.0
				for (int k = 1; k < totalFrames; ++k)
				{
					const double acc = naivePhi + (jitteredPts[static_cast<size_t>(k)] - jitteredPts[static_cast<size_t>(k - 1)]) / tPeriod;
					const int64_t delta = static_cast<int64_t>(std::llround(acc));
					naivePhi = acc - static_cast<double>(delta);
					if (delta <= 0)
						++cliffDrops;
					else if (delta >= 2)
						++cliffRepeats;
				}
				Require(cliffDrops > 0 && cliffRepeats > 0,
					"negative control: unclamped phi0=-0.5 rounding cliff on exact same +/-50 us PTS must chatter with spurious drops and repeats");
			}

			// 2. Near-match 59.94 -> 60.0 Hz and 60.0 -> 59.94 Hz over 3,500 frames with +/-50 us source-PTS jitter:
			//    exact periodic 1-direction slips (3 repeats / 0 drops and 3 drops / 0 repeats), spacing 1000..1002,
			//    and ZERO reverse-direction chatter.
			{
				const double f5994 = 60000.0 / 1001.0;
				const double f60 = 60.0;
				const int totalFrames = 3500;

				// 2a. 59.94 -> 60.0 Hz with +/-50 us PTS jitter
				std::vector<double> ptsSlow(static_cast<size_t>(totalFrames));
				ptsSlow[0] = 0.0;
				for (int k = 1; k < totalFrames; ++k)
				{
					const double sign = ((k % 2) == 1) ? 1.0 : -1.0;
					ptsSlow[static_cast<size_t>(k)] = static_cast<double>(k) / f5994 + sign * kPtsJitterSec;
				}

				LowLatencyScheduler slowSched;
				std::vector<int> repeatFrames;
				for (int k = 0; k < totalFrames; ++k)
				{
					FrameInput in;
					in.sourceTimeSeconds = ptsSlow[static_cast<size_t>(k)];
					in.sourceRateHz = f5994;
					in.displayRateHz = f60;
					in.mode = LatencyMode::Competitive;
					const ScheduleDecision d = slowSched.ScheduleFrame(in);
					Require(d.valid && !d.dropFrame && !d.slip.deferredForCut,
						"59.94->60 with +/-50 us jitter must never emit a reverse-direction drop");
					if (d.slip.action == SlipAction::Repeat)
						repeatFrames.push_back(k);
				}
				Require(slowSched.Counters().repeats == 3 && slowSched.Counters().drops == 0 && repeatFrames.size() == 3,
					"59.94->60 with +/-50 us PTS jitter must emit exactly 3 repeats and 0 drops (got " +
					std::to_string(slowSched.Counters().repeats) + " repeats, " +
					std::to_string(slowSched.Counters().drops) + " drops)");
				for (size_t i = 1; i < repeatFrames.size(); ++i)
				{
					const int spacing = repeatFrames[i] - repeatFrames[i - 1];
					Require(spacing >= 997 && spacing <= 1003,
						"59.94->60 jittered repeat spacing must be 997..1003 (1000 +/- 3 frames from +/-50 us jitter; got " + std::to_string(spacing) + ")");
				}

				// Same-input negative control: zero-hysteresis llround snapper on the EXACT SAME ptsSlow array
				// chatters into reverse-direction drops right after repeats because +/-50 us jitter crosses -0.50!
				int zeroHystRepeats = 0;
				int zeroHystReverseDrops = 0;
				double zeroHystPhi = 0.0;
				const double tDisp60 = 1.0 / f60;
				for (int k = 1; k < totalFrames; ++k)
				{
					const double acc = zeroHystPhi + (ptsSlow[static_cast<size_t>(k)] - ptsSlow[static_cast<size_t>(k - 1)]) / tDisp60;
					const int64_t delta = static_cast<int64_t>(std::llround(acc));
					zeroHystPhi = acc - static_cast<double>(delta);
					if (delta <= 0)
						++zeroHystReverseDrops;
					else if (delta >= 2)
						++zeroHystRepeats;
				}
				Require(zeroHystRepeats >= 3 && zeroHystReverseDrops > 0,
					"negative control: zero-hysteresis llround on exact same +/-50 us 59.94->60 PTS must chatter with reverse-direction drops");

				// 2b. 60.0 -> 59.94 Hz with +/-50 us PTS jitter
				std::vector<double> ptsFast(static_cast<size_t>(totalFrames));
				ptsFast[0] = 0.0;
				for (int k = 1; k < totalFrames; ++k)
				{
					const double sign = ((k % 2) == 1) ? 1.0 : -1.0;
					ptsFast[static_cast<size_t>(k)] = static_cast<double>(k) / f60 + sign * kPtsJitterSec;
				}

				LowLatencyScheduler fastSched;
				std::vector<int> dropFrames;
				for (int k = 0; k < totalFrames; ++k)
				{
					FrameInput in;
					in.sourceTimeSeconds = ptsFast[static_cast<size_t>(k)];
					in.sourceRateHz = f60;
					in.displayRateHz = f5994;
					in.mode = LatencyMode::Competitive;
					const ScheduleDecision d = fastSched.ScheduleFrame(in);
					Require(d.valid && d.repeatPriorVsyncs == 0 && !d.slip.deferredForCut,
						"60->59.94 with +/-50 us jitter must never emit a reverse-direction repeat");
					if (d.slip.action == SlipAction::Drop)
						dropFrames.push_back(k);
				}
				Require(fastSched.Counters().drops == 3 && fastSched.Counters().repeats == 0 && dropFrames.size() == 3,
					"60->59.94 with +/-50 us PTS jitter must emit exactly 3 drops and 0 repeats (got " +
					std::to_string(fastSched.Counters().drops) + " drops, " +
					std::to_string(fastSched.Counters().repeats) + " repeats)");
				for (size_t i = 1; i < dropFrames.size(); ++i)
				{
					const int spacing = dropFrames[i] - dropFrames[i - 1];
					Require(spacing >= 997 && spacing <= 1003,
						"60->59.94 jittered drop spacing must be 997..1003 (got " + std::to_string(spacing) + ")");
				}
			}

			// 3. Explicit SetAnchor with half-integer alignment + +/-50 us PTS jitter -> 0 spurious drops/repeats.
			{
				const double rateHz = 60.0;
				const double tDisp = 1.0 / rateHz;
				const int totalFrames = 600;

				LowLatencyScheduler sched;
				Require(sched.SetAnchor(0.0, 0.0), "SetAnchor(0.0, 0.0) must succeed");

				for (int k = 0; k < totalFrames; ++k)
				{
					const double sign = (k == 0) ? 0.0 : (((k % 2) == 1) ? 1.0 : -1.0);
					FrameInput in;
					// k = 0 sits at exact +0.5 * T_disp (half-integer tie against anchor 0.0)
					in.sourceTimeSeconds = (static_cast<double>(k) + kHalfRefreshBoundary) * tDisp + sign * kPtsJitterSec;
					in.sourceRateHz = rateHz;
					in.displayRateHz = rateHz;
					in.mode = LatencyMode::Competitive;

					const ScheduleDecision d = sched.ScheduleFrame(in);
					Require(d.valid && d.vsyncDelta == 1 && !d.dropFrame && d.repeatPriorVsyncs == 0,
						"SetAnchor half-integer frame " + std::to_string(k) + ": must hold 1:1 cadence with 0 slips");
					if (k == 0)
					{
						Require(d.anchored && std::fabs(d.phaseResidualRefreshes) <= kAnchorPhaseClampRefreshes + kFpTol,
							"SetAnchor half-integer frame 0: initial phi must be clamped inside [-0.45, +0.45]");
					}
				}
				Require(sched.Counters().drops == 0 && sched.Counters().repeats == 0 && sched.Counters().totalSlips == 0,
					"SetAnchor half-integer alignment + +/-50 us PTS jitter must emit 0 drops and 0 repeats");
			}
		}

		// Pass-2 MED-1 & LOW-1 Red test:
		//  - Live Games <-> Competitive mode switching re-anchors cleanly without manual OnDiscontinuity(),
		//    visibly increments ResyncCount(), and adjusts schedulingHoldSeconds between 1-frame Games and 0-frame Competitive.
		//  - TdV2::EvaluateQueuePriority clears stale StandInRegistry bits (TierSteppedDown / LeadReduced) across
		//    Games(off) -> Games(on) -> Competitive -> Standard transitions.
		//  - VectorDemand::DecideForHost reports Reason::LowLatency even for synthesis-only demand in Competitive,
		//    keeps Competitive ahead of noPairs/reuseOnly, and never collapses explicit Games to Competitive.
		// Negative controls on identical timestamps/inputs prove each behavior is genuinely mode-driven.
		TEST_METHOD(LiveModeSwitchReanchorsAndClearsStaleState)
		{
			const double rateHz = 60.0;
			const double tSrc = 1.0 / rateHz;
			const double tDisp = 1.0 / rateHz;

			// 1. Live Games -> Competitive -> Games mode switching (MED-1).
			LowLatencyScheduler switchingSched;
			LowLatencyScheduler steadyGamesSched; // Negative control: stays in Games on identical timestamps

			for (int k = 0; k < 20; ++k)
			{
				FrameInput in;
				in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
				in.sourceRateHz = rateHz;
				in.displayRateHz = rateHz;
				in.mode = LatencyMode::Games;

				const ScheduleDecision d = switchingSched.ScheduleFrame(in);
				const ScheduleDecision dSteady = steadyGamesSched.ScheduleFrame(in);
				Require(d.valid && dSteady.valid, "pre-switch Games frame must be valid");
				Require(d.anchored == (k == 0), "pre-switch Games must anchor only on frame 0");
				Require(d.targetQueueDepth == 1 && d.schedulingHoldSeconds >= tSrc - kFpTol &&
					d.schedulingHoldSeconds <= (tSrc + tDisp) + kFpTol,
					"pre-switch Games hold must reflect 1-frame queue lead");
			}
			Require(switchingSched.ResyncCount() == 0, "ResyncCount must be 0 before live mode switch");

			// Switch live to Competitive at k = 20 (same monotonic timestamp, NO manual OnDiscontinuity).
			{
				FrameInput inComp;
				inComp.sourceTimeSeconds = 20.0 * tSrc;
				inComp.sourceRateHz = rateHz;
				inComp.displayRateHz = rateHz;
				inComp.mode = LatencyMode::Competitive;

				const ScheduleDecision dSwitch = switchingSched.ScheduleFrame(inComp);
				Require(dSwitch.valid && dSwitch.anchored,
					"live Games -> Competitive switch must automatically re-anchor");
				Require(switchingSched.ResyncCount() == 1,
					"live Games -> Competitive switch must increment ResyncCount to 1");
				Require(dSwitch.targetQueueDepth == 0 && dSwitch.schedulingHoldSeconds <= tDisp + kFpTol,
					"live switch to Competitive must immediately reduce hold to <= 1*T_disp");
				Require(!dSwitch.dropFrame && dSwitch.presentCount == 1 && dSwitch.repeatPriorVsyncs == 0,
					"live mode switch re-anchor must not emit a spurious drop or repeat");
				Require(!dSwitch.diagnosticNote.empty() && Contains(dSwitch.diagnosticNote, "latency mode changed"),
					"live mode switch must emit visible diagnosticNote: " + dSwitch.diagnosticNote);

				// Negative control: staying in Games at the EXACT same frame k = 20 does NOT re-anchor or drop hold.
				FrameInput inSteady = inComp;
				inSteady.mode = LatencyMode::Games;
				const ScheduleDecision dSteady = steadyGamesSched.ScheduleFrame(inSteady);
				Require(!dSteady.anchored && steadyGamesSched.ResyncCount() == 0 && dSteady.schedulingHoldSeconds > tDisp + kFpTol,
					"negative control: steady Games at k=20 must not re-anchor and keeps > 1*T_disp hold");
			}

			for (int k = 21; k <= 40; ++k)
			{
				FrameInput in;
				in.sourceTimeSeconds = static_cast<double>(k) * tSrc;
				in.sourceRateHz = rateHz;
				in.displayRateHz = rateHz;
				in.mode = LatencyMode::Competitive;
				const ScheduleDecision d = switchingSched.ScheduleFrame(in);
				Require(d.valid && !d.anchored && d.vsyncDelta == 1 && d.schedulingHoldSeconds <= tDisp + kFpTol,
					"post-switch Competitive frames must run 1:1 within 1*T_disp");
			}

			// Switch live back to Games at k = 41.
			{
				FrameInput inGames;
				inGames.sourceTimeSeconds = 41.0 * tSrc;
				inGames.sourceRateHz = rateHz;
				inGames.displayRateHz = rateHz;
				inGames.mode = LatencyMode::Games;

				const ScheduleDecision dBack = switchingSched.ScheduleFrame(inGames);
				Require(dBack.valid && dBack.anchored && switchingSched.ResyncCount() == 2,
					"live Competitive -> Games switch must automatically re-anchor (ResyncCount == 2)");
				Require(dBack.targetQueueDepth == 1 && dBack.schedulingHoldSeconds >= tSrc - kFpTol &&
					dBack.schedulingHoldSeconds <= (tSrc + tDisp) + kFpTol,
					"live switch back to Games must restore 1-frame queue lead");
				Require(!dBack.diagnosticNote.empty() && Contains(dBack.diagnosticNote, "latency mode changed"),
					"live Competitive -> Games switch must emit visible diagnosticNote");
			}
			Require(switchingSched.Counters().totalSlips == 0,
				"live Games <-> Competitive switches on matched 60 Hz must produce 0 spurious slips");

			// 2. TdV2::StandInRegistry stale-bit clearing across mode transitions (LOW-1).
			{
				TdV2::StandInRegistry standIns;

				// Games default (tdGamesMode = false): TierSteppedDown active, LeadReduced inactive.
				TdV2::EvaluateQueuePriority(MakeTdQueuePriorityInput(LatencyMode::Games, false), &standIns);
				Require(standIns.IsActive(TdV2::StandInKind::TierSteppedDown) &&
					!standIns.IsActive(TdV2::StandInKind::LeadReduced),
					"Games(tdGamesMode=false) must engage TierSteppedDown and leave LeadReduced clear");

				// Transition to Games(tdGamesMode = true): must CLEAR TierSteppedDown and engage LeadReduced.
				TdV2::EvaluateQueuePriority(MakeTdQueuePriorityInput(LatencyMode::Games, true), &standIns);
				Require(!standIns.IsActive(TdV2::StandInKind::TierSteppedDown) &&
					standIns.IsActive(TdV2::StandInKind::LeadReduced),
					"Games(tdGamesMode=true) must clear stale TierSteppedDown and engage LeadReduced");

				// Transition to Competitive: must CLEAR LeadReduced and engage TierSteppedDown.
				TdV2::EvaluateQueuePriority(MakeTdQueuePriorityInput(LatencyMode::Competitive, true), &standIns);
				Require(standIns.IsActive(TdV2::StandInKind::TierSteppedDown) &&
					!standIns.IsActive(TdV2::StandInKind::LeadReduced),
					"Competitive must clear stale LeadReduced and engage TierSteppedDown");

				// Transition back to Standard: must CLEAR BOTH stand-in bits.
				const TdV2::QueuePriorityDecision stdDec =
					TdV2::EvaluateQueuePriority(MakeTdQueuePriorityInput(LatencyMode::Standard, false), &standIns);
				Require(stdDec.tdProductsAllowed &&
					!standIns.IsActive(TdV2::StandInKind::TierSteppedDown) &&
					!standIns.IsActive(TdV2::StandInKind::LeadReduced),
					"returning to Standard must clear both TierSteppedDown and LeadReduced stand-ins");

				// Competitive with tdEnabled == false must also leave both stand-in bits clear.
				TdV2::EvaluateQueuePriority(MakeTdQueuePriorityInput(LatencyMode::Competitive, false), &standIns);
				Require(standIns.IsActive(TdV2::StandInKind::TierSteppedDown),
					"negative control: Competitive with tdEnabled=true keeps TierSteppedDown active");
				TdV2::QueuePriorityInput compOff = MakeTdQueuePriorityInput(LatencyMode::Competitive, false);
				compOff.tdEnabled = false;
				TdV2::EvaluateQueuePriority(compOff, &standIns);
				Require(!standIns.IsActive(TdV2::StandInKind::TierSteppedDown) &&
					!standIns.IsActive(TdV2::StandInKind::LeadReduced),
					"Competitive with tdEnabled=false must clear stale low-latency stand-in bits");
			}

			// 3. VectorDemand synthesis-only Competitive -> Reason::LowLatency, noPairs/reuseOnly precedence,
			//    and explicit Games never collapsing to Competitive (LOW-1).
			{
				VectorDemand::Input synthOnlyComp;
				synthOnlyComp.enabled = true;
				synthOnlyComp.slotsRun = true;
				synthOnlyComp.queueAheadCapacity = 4;
				synthOnlyComp.latencyMode = LatencyMode::Competitive;
				synthOnlyComp.wants[static_cast<int>(VectorDemand::Consumer::HiccupRepair)] = true;
				synthOnlyComp.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = true;

				const VectorDemand::Decision dComp = VectorDemand::DecideForHost(synthOnlyComp);
				Require(dComp.synthesisOnly && dComp.mode == VectorDemand::Mode::Off &&
					dComp.reason == VectorDemand::Reason::LowLatency && dComp.hiccupDisabledByLowLatency,
					"synthesis-only demand in Competitive must report synthesisOnly + Reason::LowLatency + hiccupDisabledByLowLatency");

				// Negative control on identical synthesis-only demand under Standard: Reason::NoConsumer, hiccup not disabled.
				VectorDemand::Input synthOnlyStd = synthOnlyComp;
				synthOnlyStd.latencyMode = LatencyMode::Standard;
				const VectorDemand::Decision dStd = VectorDemand::DecideForHost(synthOnlyStd);
				Require(dStd.synthesisOnly && dStd.reason == VectorDemand::Reason::NoConsumer && !dStd.hiccupDisabledByLowLatency,
					"negative control: synthesis-only demand in Standard must report Reason::NoConsumer without low-latency hiccup disable");

				// Competitive must take precedence ahead of noPairs and reuseOnly.
				VectorDemand::Input compNoPairs;
				compNoPairs.enabled = true;
				compNoPairs.slotsRun = true;
				compNoPairs.queueAheadCapacity = 4;
				compNoPairs.pairsExpected = false;
				compNoPairs.latencyMode = LatencyMode::Competitive;
				compNoPairs.wants[static_cast<int>(VectorDemand::Consumer::SourceMonitorPan)] = true;
				compNoPairs.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)] = true;
				const VectorDemand::Decision dCompNoPairs = VectorDemand::DecideForHost(compNoPairs);
				Require(dCompNoPairs.mode == VectorDemand::Mode::Off &&
					dCompNoPairs.reason == VectorDemand::Reason::LowLatency &&
					dCompNoPairs.noPairs == 0 && dCompNoPairs.reuseOnly == 0,
					"Competitive must take precedence ahead of noPairs and reuseOnly");

				// Explicit LatencyMode::Games must NEVER collapse to Competitive even when lowLatency=true & queueAheadCapacity=0.
				VectorDemand::Input explicitGamesZeroCap = MakeActiveVectorDemandInput(LatencyMode::Games, 0);
				explicitGamesZeroCap.lowLatency = true;
				const VectorDemand::Decision dGames = VectorDemand::DecideForHost(explicitGamesZeroCap);
				Require(dGames.mode == VectorDemand::Mode::Forward && dGames.reason == VectorDemand::Reason::ForwardShallow &&
					dGames.lowLatencyAllowed,
					"explicit Games mode must never collapse to Competitive even if lowLatency=true & queueAheadCapacity=0");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DuplicateSourceTimestampDropsWithoutMovingAnchorOrPhase)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DuplicateSourceTimestampDropsWithoutMovingAnchorOrPhase)
		{
			LowLatencyScheduler sched;
			constexpr double kHz = 60.0;
			constexpr double kPeriod = 1.0 / kHz;

			FrameInput in;
			in.sourceRateHz = kHz;
			in.displayRateHz = kHz;
			in.mode = LatencyMode::Competitive;
			in.hasVsyncGridOrigin = true;
			in.vsyncGridOriginSeconds = 0.0;
			in.sourceTimeSeconds = 1.0;

			const ScheduleDecision d0 = sched.ScheduleFrame(in);
			Require(d0.valid && d0.anchored, "initial frame must anchor");
			const int64_t idx0 = d0.targetVsyncIndex;

			ScheduleDecision d5 = d0;
			for (int k = 1; k <= 5; ++k)
			{
				in.sourceTimeSeconds = 1.0 + static_cast<double>(k) * kPeriod;
				d5 = sched.ScheduleFrame(in);
				Require(d5.valid && !d5.dropFrame && d5.presentCount == 1 && d5.vsyncDelta == 1,
					"advance frames 1..5 must run 1:1");
			}
			Require(d5.targetVsyncIndex == idx0 + 5, "frame 5 must land at idx0 + 5");
			const double phiBefore = d5.phaseResidualRefreshes;
			Require(sched.ResyncCount() == 0ull, "no resyncs before duplicates");

			// Inject 3 duplicate source timestamps (dtSrc == 0.0).
			for (int dup = 0; dup < 3; ++dup)
			{
				const ScheduleDecision dDup = sched.ScheduleFrame(in);
				Require(dDup.valid && !dDup.anchored, "duplicate frame must remain valid without re-anchoring");
				Require(dDup.dropFrame && dDup.presentCount == 0 && dDup.vsyncDelta == 0,
					"duplicate timestamp must drop immediately with presentCount=0 and vsyncDelta=0");
				Require(dDup.targetVsyncIndex == idx0 + 5, "duplicate timestamp must not move targetVsyncIndex");
				Require(dDup.slip.action == SlipAction::Drop, "duplicate timestamp must record SlipAction::Drop");
				Require(sched.ResyncCount() == 0ull, "duplicate timestamp must not increment ResyncCount()");
				Require(std::fabs(dDup.phaseResidualRefreshes - phiBefore) < kFpTol,
					"duplicate timestamp must preserve phaseResidualRefreshes");
			}

			// First advance +1/60 s while keeping LatencyMode::Competitive: must land at exact idx0 + 6 without resync.
			in.sourceTimeSeconds = 1.0 + 6.0 * kPeriod;
			const ScheduleDecision d6 = sched.ScheduleFrame(in);
			Require(d6.valid && !d6.dropFrame && !d6.anchored && d6.presentCount == 1 &&
				d6.targetVsyncIndex == idx0 + 6 && sched.ResyncCount() == 0ull,
				"post-duplicate +1/60 s in Competitive must land at idx0 + 6 with ResyncCount() == 0");

			// Then test a live Competitive -> Games switch on +1/60 s: re-anchors cleanly at targetVsyncIndex == 0, ResyncCount() == 1.
			in.sourceTimeSeconds = 1.0 + 7.0 * kPeriod;
			in.mode = LatencyMode::Games;
			const ScheduleDecision d7 = sched.ScheduleFrame(in);
			Require(d7.valid && d7.anchored && d7.targetVsyncIndex == 0 && sched.ResyncCount() == 1ull,
				"live Competitive -> Games switch must re-anchor at targetVsyncIndex == 0 and increment ResyncCount() to 1");

			// Negative control: backward timestamp step (-1/60 s) must trigger resync #2.
			in.sourceTimeSeconds = 1.0 + 6.0 * kPeriod;
			const ScheduleDecision dBack = sched.ScheduleFrame(in);
			Require(dBack.valid && dBack.anchored && sched.ResyncCount() == 2ull,
				"negative control: backward -1/60 s step must increment ResyncCount() to 2");
		}
	};
}
