// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Blueprint 1 (Wave A T-A3; 115:INPUT 19/20, CR:IN-L3, CR:IN-L11):
// Pure C++14/17 source-timestamp vsync phase scheduler + near-match phase accumulator for low-latency
// presentation (Competitive depth 0, Games depth 1).
//
// Physics & invariants (Rule 1, zero hard-coded frame/refresh rates):
//  - All periods derive strictly from measured f_src (T_src = 1 / f_src) and f_disp (T_disp = 1 / f_disp).
//  - Target vsync is computed strictly from source timestamp t_src(k) relative to the active anchor,
//    NEVER from arrival time t_arr(k): arrival jitter |t_arr(k) - t_src(k)| < 0.4 * T_disp yields zero
//    vsync mis-assignments and 100% 1:1 cadence for matched rates.
//  - Near-match clock drift (e.g. 60000/1001 vs 60) accumulates continuously against the active vsync
//    sequence and triggers an immediate counted Drop or Repeat with a derived anti-chatter hysteresis
//    band (kSlipTriggerRefreshes = 0.5 + 0.05 = 0.55 T_disp), genuinely rebasing the anchor by -/+ T_disp
//    on each slip (zero cut-aligned deferral, zero Drop<->Repeat chatter under realistic PTS jitter).
//  - Delay bounds:
//      Competitive (queue depth 0): nominal scheduling hold <= 1.0 * T_disp (centered at 0.5 * T_disp).
//      Games       (queue depth 1): nominal scheduling hold <= 1.0 * T_src + 1.0 * T_disp.
//
// Bodies in LowLatencyScheduler.cpp (VideoProcessor-Lib; no Windows headers, no pch.h).

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/queue_timing/LowLatencySlip.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace VpQueueTiming
{
namespace LowLatency
{
	// Derived anti-chatter hysteresis half-band (Rule 1: elementary dimensionless ratio 1/20 = 1/10 of
	// the half-refresh interval kHalfRefreshBoundary = 0.5). Yields 0.10 * T_disp hysteresis width
	// between opposite slip directions (~1.67 ms at 60 Hz, ~417 us at 240 Hz >> +/-50 us capture PTS jitter)
	// so post-slip phase lands at -/+0.45 * T_disp, eliminating Drop<->Repeat chatter while keeping exact
	// periodic 1-slip-per-1001 cadence on 59.94 <-> 60 and zero spurious slips on matched rates.
	constexpr double kSlipHysteresisRefreshes = 0.05;
	constexpr double kSlipTriggerRefreshes = kHalfRefreshBoundary + kSlipHysteresisRefreshes;
	constexpr double kAnchorPhaseClampRefreshes = kHalfRefreshBoundary - kSlipHysteresisRefreshes;

	struct FrameInput
	{
		double sourceTimeSeconds = 0.0;       // Authoritative source timestamp t_src(k)
		double arrivalTimeSeconds = 0.0;      // Optional host arrival timestamp t_arr(k) (diagnostic hold only; NEVER steers vsync)
		bool hasArrivalTime = false;
		double sourceRateHz = 0.0;            // Measured source rate f_src (> 0)
		double displayRateHz = 0.0;           // Measured display refresh f_disp (> 0)
		VpSkeleton::Admission::LatencyMode mode = VpSkeleton::Admission::LatencyMode::Competitive;
		bool hasVsyncGridOrigin = false;      // Optional display vsync grid reference for initial anchor alignment
		double vsyncGridOriginSeconds = 0.0;
		size_t currentQueueDepth = 0;         // Optional observed queue depth for immediate excess reporting
	};

	struct ScheduleDecision
	{
		bool valid = false;                   // False on non-finite / non-positive inputs (visible via diagnosticNote)
		bool anchored = false;                // True on initial anchor, mode transition, or discontinuity re-anchor
		int64_t targetVsyncIndex = 0;         // Assigned vsync grid index n(k) relative to anchor
		int64_t vsyncDelta = 0;               // n(k) - n(k-1): 1 = 1:1, 0 = immediate drop, >= 2 = immediate repeat
		double idealDisplayTimeSeconds = 0.0; // t_ideal(k) = t_ideal0 + (t_src(k) - t_src0)
		double targetVsyncTimeSeconds = 0.0;  // Grid-aligned vsync target time
		double phaseResidualRefreshes = 0.0;  // phi(k) in (-kSlipTriggerRefreshes, +kSlipTriggerRefreshes)
		double schedulingHoldSeconds = 0.0;   // targetVsyncTimeSeconds - sourceTimeSeconds
		double holdFromArrivalSeconds = 0.0;  // max(0, targetVsyncTimeSeconds - arrivalTimeSeconds) when hasArrivalTime
		bool arrivedLate = false;             // True if hasArrivalTime && arrivalTimeSeconds > targetVsyncTimeSeconds
		bool dropFrame = false;               // True when vsyncDelta == 0 (immediate drop)
		int presentCount = 0;                 // 0 = drop immediately, 1 = present at targetVsyncTimeSeconds
		uint32_t repeatPriorVsyncs = 0;       // Number of extra vsyncs repeating the prior frame before this frame (vsyncDelta - 1 when >= 2)
		size_t targetQueueDepth = 0;          // 0 for Competitive, 1 for Games
		size_t queueExcessFrames = 0;         // max(0, currentQueueDepth - targetQueueDepth)
		double maxHoldBoundSeconds = 0.0;     // T_disp for Competitive, T_src + T_disp for Games
		SlipEvent slip;                       // Immediate slip event (deferredForCut is ALWAYS false)
		std::string diagnosticNote;           // Non-empty on error, re-anchor, or slip (Rule 4)
	};

	class LowLatencyScheduler
	{
	public:
		LowLatencyScheduler() = default;

		// Full session reset (clears anchor, phase residual, resync count, and monotonic slip counters).
		void Reset();

		// Discontinuity / seek / refresh-switch reset: clears anchor and phase residual while preserving
		// monotonic slip counters and visibly incrementing ResyncCount().
		void OnDiscontinuity();

		// F13: records that the host physically displayed the drop-triggering frame and dropped one
		// following source frame (+1 sourcePeriodSeconds, +1 display refresh), advancing the active
		// segment cleanly while preserving exact phase residual (never resets phase or increments ResyncCount).
		void OnDroppedSourceFrame(double sourcePeriodSeconds);

		// F13 (thread-safe Capture -> Render handoff for Competitive deferred drops): records a
		// dropped arriving source frame without triggering OnDiscontinuity() or remapping PTS->QPC.
		void NoteDeferredDrop() noexcept;
		uint32_t ConsumeDeferredDrops(double sourcePeriodSeconds);

		// Establishes an explicit (t_src0, t_vsync0) anchor prior to the first ScheduleFrame call.
		// Returns false if either timestamp is non-finite.
		bool SetAnchor(double sourceTimeSeconds, double vsyncTimeSeconds);

		// Schedules one source frame onto the display vsync grid strictly from sourceTimeSeconds.
		ScheduleDecision ScheduleFrame(const FrameInput& in);

		bool IsAnchored() const { return hasAnchor_; }
		double AnchorSourceTimeSeconds() const { return anchorSourceTimeSeconds_; }
		double AnchorVsyncTimeSeconds() const { return anchorVsyncTimeSeconds_; }
		double PhaseResidualRefreshes() const { return phaseResidualRefreshes_; }
		int64_t LastVsyncIndex() const { return lastVsyncIndex_; }
		uint64_t ResyncCount() const { return resyncs_; }

		const SlipCounters& Counters() const { return slipPolicy_.Counters(); }
		const SlipPolicy& Policy() const { return slipPolicy_; }
		FallbackCatalog::Decision SlipFallback() const { return slipPolicy_.FallbackDecision(); }
		std::string CtrlILine(VpSkeleton::Admission::LatencyMode mode) const
		{
			return slipPolicy_.CtrlILine(mode, phaseResidualRefreshes_);
		}

		// Target queue depth owned by low-latency modes (0 Competitive, 1 Games).
		static size_t TargetQueueDepthFor(VpSkeleton::Admission::LatencyMode mode);

		// Maximum scheduling hold bound derived from measured source and display periods:
		// Competitive: 1.0 * T_disp; Games: 1.0 * T_src + 1.0 * T_disp.
		static double MaxHoldBoundSeconds(
			VpSkeleton::Admission::LatencyMode mode,
			double sourceRateHz,
			double displayRateHz);

	private:
		void ClearAnchorState();

		bool hasAnchor_ = false;
		bool hasScheduledFrame_ = false;
		VpSkeleton::Admission::LatencyMode lastMode_ = VpSkeleton::Admission::LatencyMode::Competitive;
		double anchorSourceTimeSeconds_ = 0.0;
		double anchorVsyncTimeSeconds_ = 0.0;         // Active vsync anchor; genuinely rebased by -/+ T_disp on slips
		double anchorIdealDisplayTimeSeconds_ = 0.0;  // Fixed initial ideal time t_ideal0 (never double-shifted on slips)
		double segmentSourceTimeSeconds_ = 0.0;       // Source timestamp at start of current slip-free, constant-rate segment
		double segmentVsyncTimeSeconds_ = 0.0;        // Target vsync time at start of current segment
		int64_t segmentVsyncIndex_ = 0;               // Vsync index at start of current segment
		double segmentResidualSeconds_ = 0.0;         // Phase residual in SECONDS at start of segment (unit-safe across rate switches)
		double segmentPeriodSeconds_ = 0.0;           // Display period T_disp of current segment
		double lastSourceTimeSeconds_ = 0.0;
		double lastIdealDisplayTimeSeconds_ = 0.0;
		double lastTargetVsyncTimeSeconds_ = 0.0;
		double phaseResidualRefreshes_ = 0.0;
		int64_t lastVsyncIndex_ = 0;
		int64_t lastVsyncDelta_ = 0;
		uint64_t resyncs_ = 0;
		std::atomic<uint32_t> pendingDeferredDrops_{ 0u };
		SlipPolicy slipPolicy_;
	};
}
}
