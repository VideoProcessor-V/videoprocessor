// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP's queue rules, MOVED VERBATIM (2026-10-24 draft, commit a) out of upstream's
// vprenderer/AlphaQueuePolicy.h, where VP had added them since 83b7ffea. VP-ONLY.
// With this move AlphaQueuePolicy.h returns byte-for-byte to upstream's file, so an upstream merge
// takes his version without conflict (the forecast's 2 hunks / 212 lines there go away).
//
// Function bodies are unchanged text; the only additions are this header, the namespace, the two
// using-declarations for upstream's depth/rate helpers and VP's OWN copy of the two thresholds
// the VP backlog rule uses (so upstream's later threshold changes - e.g. v1.4.02's depth-scaled
// stale age - change only the upstream policy, never VP's).

#include <VP-V/core/OnePole.h>
#include <VP-V/core/RateBounds.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <DisplayRefreshRatePolicy.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Single tested queue-target convention constant (verified against Bill's AlphaQueuePolicy.h:96-118
// and LibplaceboVideoRenderer.cpp:28004-28041): CanDequeue checks queueDepth >= desired (startup)
// and queueDepth > HealthyLowWater(desired) = desired - 1 (steady state), which compares
// m_frameQueue.size() BEFORE a frame leaves (depth_before_leave).
namespace VpQueueTiming
{
	constexpr bool kBillCountsTargetBeforeLeave = true;
	constexpr int kBillTargetToVpvPreLeaveOffset = kBillCountsTargetBeforeLeave ? 0 : 1;
}

namespace VpQueueRules
{
	inline constexpr int ToVpvQueueTarget(int billTargetFrames)
	{
		return billTargetFrames > 0 ? (billTargetFrames + VpQueueTiming::kBillTargetToVpvPreLeaveOffset) : 0;
	}
	inline constexpr int RemainingAfterLeave(int vpvQueueTarget)
	{
		return vpvQueueTarget > 0 ? (vpvQueueTarget - 1) : 0;
	}
	// Owner 2026-12-25 (F34 point 4): When the delay-budget hold is active, DelayBudget::Compute defines
	// hold.targetFrames as the whole frames held AFTER dequeue (ahead of the frame being taken), so
	// subtracting 1 is one frame too strict. When the hold is inactive (Bill's pre-leave frame-count queue
	// or LowLatencyPrefillTargetFrames = ahead + 1), target - 1 remains exact.
	inline size_t QueueAheadCapacityForTarget(size_t target, bool holdActive, size_t capacity = 0)
	{
		if (holdActive)
		{
			if (capacity > 1)
				return (std::min)(target, capacity - 1);
			return target;
		}
		return target > 1 ? (target - 1) : 0;
	}
	// Owner 2026-12-25 (F34 point 4): Start motion look-ahead work when a newer frame arrives or finishes
	// conversion during the delay hold wait, rather than waiting until the previous frame is taken.
	inline bool ShouldTriggerArrivalMotionWalk(
		uint64_t newestQueuedSeq,
		uint64_t lastSubmittedSeq,
		size_t readyCount,
		uint64_t lastWalkedSeq,
		size_t lastWalkedReadyCount)
	{
		if (newestQueuedSeq == 0 || newestQueuedSeq <= lastSubmittedSeq)
			return false;
		return newestQueuedSeq > lastWalkedSeq || readyCount > lastWalkedReadyCount;
	}
	using AlphaQueuePolicy::NormalizeDesiredDepth;
	using AlphaQueuePolicy::ValidFrameRateOrDefault;
	using AlphaQueuePolicy::ActivePicturePreviewWindow;
	using AlphaQueuePolicy::SelectActivePicturePreview;
	constexpr double MINIMUM_RENDER_STALL_MS = 50.0;          // = upstream's at 83b7ffea
	constexpr double MINIMUM_STALE_BACKLOG_AGE_MS = 100.0;    // = upstream's at 83b7ffea

	// VP's copies of the 83b7ffea thresholds (identical text).
	inline double RenderStallThresholdMs(double frameRateHz)
	{
		const double framePeriodMs =
			1000.0 / ValidFrameRateOrDefault(frameRateHz);
		return (std::max)(MINIMUM_RENDER_STALL_MS, framePeriodMs * 2.0);
	}

	inline double StaleBacklogAgeThresholdMs(double frameRateHz)
	{
		const double framePeriodMs =
			1000.0 / ValidFrameRateOrDefault(frameRateHz);
		return (std::max)(MINIMUM_STALE_BACKLOG_AGE_MS, framePeriodMs * 3.0);
	}

	// led_lookahead_ms (2026-10-17): the queued-frame walk visits
	// max(active_picture_lookahead_frames, the LED's wanted depth) future frames,
	// bounded by what is queued. Only the first active-picture count (the current
	// frame and its configured look-ahead) goes to the active-picture decision; the
	// statistics observer (the LED) sees every frame walked. The walk runs for the
	// LED alone when the active-picture look-ahead is 0. With the LED wanting no
	// more than the active picture, this is exactly SelectActivePicturePreview.
	struct LookaheadWalk
	{
		ActivePicturePreviewWindow window;   // every frame walked (indices), current first
		size_t activePictureFrames = 0;      // the leading frames of window for the active picture
	};

	template<typename Queue>
	LookaheadWalk SelectLookaheadWalk(const Queue& queue, size_t activePictureConfigured,
		size_t ledWanted, size_t maxActivePicture)
	{
		LookaheadWalk walk;
		const size_t activePicture = (std::min)(activePictureConfigured, maxActivePicture);
		const size_t depth = (std::max)(activePicture, ledWanted);
		walk.window = SelectActivePicturePreview(queue, depth, (std::max)(maxActivePicture, ledWanted));
		walk.activePictureFrames = activePicture == 0 ? 0 :
			(std::min)(walk.window.indices.size(), activePicture + 1);
		return walk;
	}
	// The queue target the renderer steers to (PrefillTargetLocked; the stress harness uses the
	// same function, so the delay gate tests the real rule). desired = the delay budget's whole
	// hold frames when a budget is active (time-based already), else the (film-scaled) frame-count
	// target. render_ahead_queue_credit gives back frames, never below 2; with queue_timing_fixes the
	// credit never takes the target below the look-ahead floor - but never above `desired`, so a
	// short delay budget is never exceeded (the look-ahead uses what is queued).
	inline size_t CombineQueueTarget(size_t desired, size_t credit, size_t lookaheadFloor, bool queueTimingFixes)
	{
		const size_t target = credit > 0 && desired > 2 ? desired - (std::min)(credit, desired - 2) : desired;
		const size_t floor = queueTimingFixes ? (std::min)(desired, lookaheadFloor) : 0;
		return (std::max)(target, floor);
	}

	// P6 rest S1 (TD-readiness audit 93 (a)2): the analysis floor - the frames the queue keeps
	// for its look-ahead users: the motion look-ahead's (MotionAhead::QueueFramesFor) and an
	// analysis product's largest DECLARED lead + 2 (A shown, the lead's frames, one arriving;
	// declared, not measured, so it cannot ratchet). No declared lead: the motion floor alone.
	inline size_t AnalysisFloorFrames(size_t motionFloor, unsigned declaredLead)
	{
		return declaredLead > 0 ? (std::max)(motionFloor, static_cast<size_t>(declaredLead) + 2) : motionFloor;
	}

	// S1 amendment (TD design (a)4 / (b)6): the floor is capped at the desired queue - a short
	// queue (200 ms at 24p: 4 frames, 3 ahead) gives the look-ahead what it holds and is never
	// vetoed by it. raiseAboveDesired (RenderAhead::FloorPolicy::RaiseQueue: TD on, default off)
	// leaves the floor uncapped so the queue target may rise above the desired setting.
	// desiredQueue 0 = not known: no cap.
	inline size_t AnalysisFloorFrames(size_t motionFloor, unsigned declaredLead, size_t desiredQueue, bool raiseAboveDesired)
	{
		const size_t floor = AnalysisFloorFrames(motionFloor, declaredLead);
		return raiseAboveDesired || desiredQueue == 0 ? floor : (std::min)(floor, desiredQueue);
	}

	// CombineQueueTarget with the RaiseQueue choice: off, exactly CombineQueueTarget (the floor
	// never above desired); on (queue_timing_fixes only), the floor may take the target above
	// desired, never above the queue's capacity (0 = not known: no limit).
	inline size_t CombineQueueTarget(size_t desired, size_t credit, size_t lookaheadFloor, bool queueTimingFixes,
		bool raiseAboveDesired, size_t capacity)
	{
		if (!raiseAboveDesired || !queueTimingFixes)
			return CombineQueueTarget(desired, credit, lookaheadFloor, queueTimingFixes);
		// Never below today's rule (a capacity under the desired queue must not undo the capped floor).
		const size_t today = CombineQueueTarget(desired, credit, lookaheadFloor, queueTimingFixes);
		const size_t floor = capacity > 0 ? (std::min)(lookaheadFloor, capacity) : lookaheadFloor;
		return (std::max)(today, floor);
	}

	// Hunt 2 13-timing H1 (queue_timing_fixes): the front frame of a queue that
	// holds its target has already waited about target periods; that wait is the
	// queue doing its job, not staleness. With staleBeyondTarget the age is measured
	// beyond the target's own wait, so target+1 and target+2 (arrival jitter, the
	// timeline steering's margin, a ppm step) are left to the steering and the
	// cadence correction, and only a real backlog (about 3 periods or 100 ms more
	// than the target holds) is flushed. Off: upstream's rule (see ShouldRecoverBacklog; its old
	// 83b7ffea form flushed every depth above the target at 24-50 Hz).
	inline double StaleBacklogExcessAgeMs(double oldestQueuedAgeMs,
		size_t desiredDepth, double frameRateHz)
	{
		const double framePeriodMs =
			1000.0 / ValidFrameRateOrDefault(frameRateHz);
		return oldestQueuedAgeMs -
			static_cast<double>(NormalizeDesiredDepth(desiredDepth)) * framePeriodMs;
	}

	// F43: Planned gap-repair drawing time for `gapFrames` missed source frames at `frameRateHz`.
	inline double PlannedGapRepairMs(uint32_t gapFrames, double frameRateHz)
	{
		if (gapFrames == 0u || !std::isfinite(frameRateHz) || !(frameRateHz > 0.0))
			return 0.0;
		return static_cast<double>(gapFrames) * (1000.0 / frameRateHz);
	}

	// F43: Subtract planned repair drawing time from measured render cycle time before comparing
	// against RenderStallThresholdMs so a planned 2- or 3-frame gap repair at 24p does not falsely
	// trigger a render_stall flush.
	inline double StallTimeWithoutPlannedRepairMs(double elapsedRenderMs, double plannedRepairMs)
	{
		if (!std::isfinite(elapsedRenderMs) || elapsedRenderMs <= 0.0)
			return 0.0;
		if (!std::isfinite(plannedRepairMs) || plannedRepairMs <= 0.0)
			return elapsedRenderMs;
		return (std::max)(0.0, elapsedRenderMs - plannedRepairMs);
	}

	// F43: True when a planned gap repair fits within the queue's recovery budget (desiredDepth * T).
	inline bool CanAffordGapRepair(
		uint32_t gapFrames, size_t desiredDepth, double frameRateHz, double baseDrawMs = 0.0)
	{
		if (gapFrames == 0u || !std::isfinite(frameRateHz) || !(frameRateHz > 0.0))
			return false;
		const double periodMs = 1000.0 / frameRateHz;
		const double recoveryBudgetMs = static_cast<double>(NormalizeDesiredDepth(desiredDepth)) * periodMs;
		const double plannedMs = PlannedGapRepairMs(gapFrames, frameRateHz);
		const double extraMs = (std::isfinite(baseDrawMs) && baseDrawMs > 0.0) ? baseDrawMs : 0.0;
		return (plannedMs + extraMs) <= recoveryBudgetMs;
	}

	// F43: Decide whether a stale backlog should trigger a visible skip rather than letting an
	// unaffordable draw stall the queue. Strict excessAgeMs > 0.0 ensures non-stale frames never
	// emit a skip; all inputs are guarded with std::isfinite.
	inline bool ShouldSkipUnaffordableRecovery(
		double oldestQueuedAgeMs, size_t desiredDepth, double frameRateHz, double plannedDrawMs)
	{
		if (!std::isfinite(oldestQueuedAgeMs) || !std::isfinite(frameRateHz) ||
			!(frameRateHz > 0.0) || !std::isfinite(plannedDrawMs) || plannedDrawMs < 0.0)
			return false;
		const double excessAgeMs = StaleBacklogExcessAgeMs(oldestQueuedAgeMs, desiredDepth, frameRateHz);
		if (!(excessAgeMs > 0.0))
			return false;
		const double framePeriodMs = 1000.0 / frameRateHz;
		const double recoveryBudgetMs = static_cast<double>(NormalizeDesiredDepth(desiredDepth)) * framePeriodMs;
		return (recoveryBudgetMs - plannedDrawMs) < 0.0;
	}

	// The rate of the frames the queue holds (hunt 2 13-timing H1): while a pulldown
	// lock holds they are film frames (frontFilmHz, ~41.7 ms apart at 3:2 on a 60 Hz
	// signal); otherwise the signal's frames. Judging a film queue with the signal's
	// period would call target+1 stale again.
	inline double QueueFrameRateHz(double frontFilmHz, double signalRateHz)
	{
		return frontFilmHz > 0.0 && std::isfinite(frontFilmHz) ? frontFilmHz : signalRateHz;
	}

	inline bool ShouldRecoverBacklog(size_t queueDepth, size_t desiredDepth,
		double oldestQueuedAgeMs, double renderCycleMs, double frameRateHz,
		bool staleBeyondTarget = false)
	{
		// queue_timing_fixes off (and the Original pathway): upstream's own rule, whatever its
		// current thresholds are (v1.4.02: the stale age scales with the target depth). The merge
		// of v1.4.02 changed this branch from VP's 83b7ffea copy to the call, so the Original
		// pathway decides exactly like BillQueuePolicy (OriginalPathwayDecidesLikeUpstream...).
		if (!staleBeyondTarget)
			return AlphaQueuePolicy::ShouldRecoverBacklog(queueDepth, desiredDepth, oldestQueuedAgeMs,
				renderCycleMs, frameRateHz);
		if (queueDepth <= NormalizeDesiredDepth(desiredDepth))
			return false;
		// With the fixes the age is measured beyond the target's own wait. That is never
		// stricter than upstream's depth-scaled threshold, so the fixes only ever flush less.
		const double staleAgeMs =
			StaleBacklogExcessAgeMs(oldestQueuedAgeMs, desiredDepth, frameRateHz);
		return renderCycleMs >= RenderStallThresholdMs(frameRateHz) ||
			staleAgeMs >= StaleBacklogAgeThresholdMs(frameRateHz);
	}

	// VP-V delay budget (gate 5, 2026-10-24): with a time hold the head waits holdMs by design, so
	// the stale-age rule above (100 ms beyond the frame-count target) left up to ~100 ms of backlog
	// in place after a start-up or render stall - the total delay stayed above the budget. With a
	// hold, a backlog is a head older than the hold by more than two frames; it is shed to target.
	// F45: When a drift drop is pending outside a scene cut, wait a bounded window (at most 1.0 s)
	// for a scene cut to hide the drop before falling back visibly to an immediate drop.
	constexpr double kMaxCutHideWaitSeconds = 1.0;
	inline bool ShouldDeferDropForSceneCut(bool sceneCutDetected, double waitSeconds, double maxWaitSeconds = kMaxCutHideWaitSeconds)
	{
		if (sceneCutDetected)
			return false;
		return waitSeconds >= 0.0 && maxWaitSeconds > 0.0 && waitSeconds < maxWaitSeconds;
	}

	inline bool ShouldShedHeldBacklog(size_t queueDepth, size_t desiredDepth, double headAgeMs, double holdMs,
		double frameRateHz)
	{
		if (!(holdMs > 0.0) || queueDepth <= NormalizeDesiredDepth(desiredDepth))
			return false;
		const double periodMs = 1000.0 / ValidFrameRateOrDefault(frameRateHz);
		return headAgeMs > holdMs + 2.0 * periodMs;
	}

	// One frame behind for good (gate 7): when the source rate equals the display's (60p on 60 Hz)
	// a frame the queue gained (an early burst, a stall) never drains: the total stays a frame above
	// the budget. A head older than the hold by more than 1.25 frames for half a second in a row
	// (jitter never lasts) is that frame: shed it too. `run` counts the consecutive late heads.
	// Audit MED 6: also by depth - at a locked 60p on 60 Hz with a small vblank phase the head's age
	// cannot tell an extra frame (it is due at once); the queue then holds a frame more than the
	// hold's own frames (ceil(hold / period)) plus the one arriving.
	// queueHoldMs: the part of holdMs the frames wait IN the queue (after their transfer; < 0: all).
	inline bool ShouldShedHeldExcess(size_t queueDepth, size_t desiredDepth, double headAgeMs, double holdMs,
		double frameRateHz, unsigned& run, double queueHoldMs = -1.0)
	{
		const double periodMs = 1000.0 / ValidFrameRateOrDefault(frameRateHz);
		const double inQueueMs = queueHoldMs >= 0.0 ? queueHoldMs : holdMs;
		const size_t holdFrames = inQueueMs > 0.0 ? static_cast<size_t>(std::ceil(inQueueMs / periodMs - 1e-9)) : 0;
		const bool deep = holdMs > 0.0 && queueDepth > holdFrames + 1;
		const bool late = holdMs > 0.0 && queueDepth > NormalizeDesiredDepth(desiredDepth) &&
			(headAgeMs > holdMs + 1.25 * periodMs || deep);
		run = late ? run + 1 : 0;
		const unsigned needed = (std::max)(8u, static_cast<unsigned>(std::lround(0.5 * ValidFrameRateOrDefault(frameRateHz))));
		if (run < needed)
			return false;
		run = 0;
		return true;
	}

	// How many frames a held shed drops (audit MED 6): the frames the head is late by (at least
	// one), never below the hold's whole frames - not the flush-to-target of a frame-count queue,
	// which would undershoot the budget and stutter.
	inline size_t HeldShedFrames(size_t queueDepth, size_t desiredDepth, double headAgeMs, double holdMs, double frameRateHz)
	{
		const double periodMs = 1000.0 / ValidFrameRateOrDefault(frameRateHz);
		const double lateFrames = (headAgeMs - holdMs) / periodMs;
		const size_t want = lateFrames >= 2.0 ? static_cast<size_t>(std::floor(lateFrames)) : 1;
		const size_t target = NormalizeDesiredDepth(desiredDepth);
		const size_t room = queueDepth > target ? queueDepth - target : 0;
		return (std::min)(want, room);
	}

	// R30: low-latency excess-depth shed using the exact same derived 0.5 s sustained window
	// (minimum 8 frames) as ShouldShedHeldExcess. In low-latency mode PlanHold disables the delay
	// hold, so a transient 17-49 ms vsync slip (< MINIMUM_RENDER_STALL_MS) at matched rate
	// (e.g. 60p/60Hz, queue_size=4, target=2) would otherwise latch the queue permanently at
	// depth 3 because ShouldRecoverBacklog requires 100 ms of excess age.
	inline bool ShouldShedLowLatencyExcess(size_t queueDepth, size_t desiredDepth, double frameRateHz, unsigned& run)
	{
		const bool excess = queueDepth > NormalizeDesiredDepth(desiredDepth);
		run = excess ? run + 1 : 0;
		const unsigned needed = (std::max)(8u, static_cast<unsigned>(std::lround(0.5 * ValidFrameRateOrDefault(frameRateHz))));
		if (run < needed)
			return false;
		run = 0;
		return true;
	}

	// The VP timeline's queue steering (hunt 2 13-timing H2, L3). The refresh
	// spacing is trimmed by the smoothed distance of the queue (after the dequeue)
	// from its target, at most 0.3%. The target after the dequeue keeps one frame of
	// margin above the dequeue gate (HealthyLowWater), so arrival jitter never
	// reaches the gate; H1's beyond-target staleness keeps that margin from being
	// flushed. With timeConstant the smoothing is a time constant in seconds
	// converted with the source rate (the old weight, 0.05 per frame, was 0.8 s at
	// 24p and 0.17 s at 120p); off, the old per-frame weight.
	class TimelineQueueSteering
	{
	public:
		static constexpr double kSmoothingSeconds = 0.8;   // the old weight at 24p
		static constexpr double kLegacyWeight = 0.05;
		static constexpr double kGain = 0.0005;            // trim per frame of error
		static constexpr double kMaximumTrim = 0.003;

		void Reset() { m_error = 0.0; }

		static double Weight(double sourceRateHz, bool timeConstant)
		{
			if (!timeConstant || !CaptureRateBounds::Accepts(sourceRateHz))
				return kLegacyWeight;
			return OnePole::AlphaPerFrame(kSmoothingSeconds, sourceRateHz);   // core/OnePole.h (ND05)
		}

		// targetFraction (VP-V delay budget, ADR-0020): the sub-frame part of the queue's time
		// hold (DelayBudget::Plan::holdFraction), so the queue settles at desired + fraction
		// frames on average and the total delay equals the budget at every rate. 0 = as before.
		// allowZeroDepth: true when the active delay budget deliberately targets 0 look-ahead
		// frames (F8 0-ahead padded hold), steering to 0 + targetFraction instead of 1 + targetFraction.
		double Update(size_t queueDepthAfterDequeue, size_t desiredDepth,
			double sourceRateHz, bool timeConstant, double targetFraction = 0.0,
			bool allowZeroDepth = false)
		{
			const double targetDepth = allowZeroDepth
				? static_cast<double>(desiredDepth)
				: static_cast<double>(NormalizeDesiredDepth(desiredDepth));
			const double sample = static_cast<double>(queueDepthAfterDequeue) -
				(targetDepth + targetFraction);
			m_error += Weight(sourceRateHz, timeConstant) * (sample - m_error);
			return m_error;
		}

		double Error() const { return m_error; }

		// Below 1: more refreshes per source frame, so the queue fills.
		double RateTrim() const
		{
			return 1.0 + (std::max)(-kMaximumTrim, (std::min)(kMaximumTrim, kGain * m_error));
		}

	private:
		double m_error = 0.0;
	};

	// A queue-overflow drop hands its gap to the next frame (hunt 2 13-timing L1).
	// gapFrames 0 with gapBefore is a no-fill gap (a timestamp break, a pulldown
	// lock change, a backlog flush): it must survive the drop, so no gap-fill pair
	// spans it. Otherwise the missed frames add up: the dropped frame's own missed
	// frames, the dropped frame itself and the successor's missed frames. Without
	// mergeDroppedGap: the old rule (only +1, the dropped frame's own state ignored).
	struct GapState
	{
		bool gapBefore = false;
		uint32_t gapFrames = 0;
	};

	inline GapState MergeDroppedGap(const GapState& dropped, const GapState& next,
		bool mergeDroppedGap)
	{
		GapState merged = next;
		if (!mergeDroppedGap)
		{
			if (!next.gapBefore || next.gapFrames > 0)
				merged.gapFrames = next.gapFrames + 1;
			merged.gapBefore = true;
			return merged;
		}
		const bool noFill = (dropped.gapBefore && dropped.gapFrames == 0) ||
			(next.gapBefore && next.gapFrames == 0);
		merged.gapBefore = true;
		merged.gapFrames = noFill ? 0 :
			(dropped.gapBefore ? dropped.gapFrames : 0) + (next.gapBefore ? next.gapFrames : 0) + 1;
		return merged;
	}

	// The early-upload pool's slots (hunt 2 13-timing L4): the frames in flight
	// follow the queue target (target_frames up to 16), not a fixed 8. In flight: the
	// queue at its target plus the backlog it tolerates before a flush (3), and next,
	// ahead and the frame being filled (3); a margin of 3 (owner 2026-10-15). At the
	// default target (5) this is the old 8 + 3.
	// In low-latency mode (Competitive target=1 -> 4 slots, Games target=2 -> 5 slots),
	// there is no motion ahead or held backlog tolerance, so in-flight frames are strictly
	// queued(NormalizeDesiredDepth(desiredDepth)) + rendering(1) + uploading(1) + releaseFenceMargin(1).
	inline int EarlyUploadSlots(size_t desiredDepth, bool lowLatency = false)
	{
		const size_t depth = NormalizeDesiredDepth(desiredDepth);
		if (lowLatency)
			return static_cast<int>((std::min)(depth, size_t{ 64 })) + 3;
		const size_t inFlight = (std::max)(size_t{ 8 }, depth + 3);
		return static_cast<int>((std::min)(inFlight, size_t{ 64 })) + 3;
	}

	// Consecutive failures that mark the renderer failed (hunt 2 13-timing L3): a
	// time, converted with the source rate (300 frames was 12.5 s at 24p and 2.5 s
	// at 120p); 300 without the fixes or without a valid rate.
	constexpr double RENDER_FAILURE_SECONDS = 5.0;
	inline uint32_t ConsecutiveFailureLimit(double frameRateHz, bool timeBased)
	{
		if (!timeBased || !CaptureRateBounds::Accepts(frameRateHz))
			return 300;
		return static_cast<uint32_t>((std::max)(1.0, std::ceil(RENDER_FAILURE_SECONDS * frameRateHz)));
	}

	// Frames for a time at a source rate (at least 1); legacy when not time based.
	inline size_t FramesForSeconds(double seconds, double frameRateHz, size_t legacy, bool timeBased)
	{
		if (!timeBased || !CaptureRateBounds::Accepts(frameRateHz))
			return legacy;
		return static_cast<size_t>((std::max)(1.0, std::ceil(seconds * frameRateHz)));
	}

}

namespace VpQueueTiming
{
	using VpQueueRules::kMaxCutHideWaitSeconds;
	using VpQueueRules::ShouldDeferDropForSceneCut;
}
