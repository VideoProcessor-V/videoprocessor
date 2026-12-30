// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line bodies of VpQueueTiming::LowLatency::LowLatencyScheduler (see LowLatencyScheduler.h).

#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace VpQueueTiming
{
namespace LowLatency
{
	namespace
	{
		// Derived safe range ceiling for std::llround and 32-bit slip counts (Rule 1: derived from int32_t max).
		constexpr double kMaxSafeVsyncStep = static_cast<double>((std::numeric_limits<int32_t>::max)());

		// Relative display-period change tolerance before rebasing the constant-rate segment:
		// 1e-4 (100 ppm = 1/10 of the 1000 ppm 1001/1000 near-match beat ratio) ignores sub-ppm QPC EWMA
		// jitter on a steady display while rebasing cleanly on genuine refresh-rate transitions.
		constexpr double kPeriodRebaseRelativeEps = 1.0e-4;
		// M4: upper relative drift band for near-half-integer fractional pulldown (10x the 1000 ppm
		// NTSC 1001/1000 beat ratio = 1% = 0.01): captures 23.976->60 (+1000 ppm, 3-3 repeat slip)
		// and 24.0->59.94 (-1000 ppm, 2-2 drop slip) while excluding distinct cadences such as
		// 25->60 (-40,000 ppm) and 24->70 (+166,667 ppm).
		constexpr double kNearHalfPulldownMaxRelDrift = 100.0 * kPeriodRebaseRelativeEps;

		struct InitialAnchor
		{
			double ideal0 = 0.0;
			double vsync0 = 0.0;
			double phi0 = 0.0;
			bool gridOriginOutOfRange = false;
		};

		// Places ideal0 at the midpoint of one display refresh interval above (t_src0 + queueLead),
		// then snaps ideal0 to the nearest grid point when an external vsync grid origin is supplied.
		// Clamps the initial phase residual phi0 strictly inside [-kAnchorPhaseClampRefreshes, +kAnchorPhaseClampRefreshes]
		// ([-0.45, +0.45]) so an exact half-integer tie (e.g. t_src0 == vsyncGridOrigin) never pins phi0
		// onto a +/-0.5 rounding cliff, guaranteeing >= 0.10 * T_disp margin to both +/-0.55 slip triggers.
		InitialAnchor ComputeInitialAnchor(
			double sourceTimeSeconds,
			double queueLeadSeconds,
			double displayPeriodSeconds,
			bool hasVsyncGridOrigin,
			double vsyncGridOriginSeconds)
		{
			InitialAnchor a;
			const double midpointIdeal = sourceTimeSeconds + queueLeadSeconds + kHalfRefreshBoundary * displayPeriodSeconds;
			if (hasVsyncGridOrigin)
			{
				const double rawGrid = (midpointIdeal - vsyncGridOriginSeconds) / displayPeriodSeconds;
				if (std::isfinite(rawGrid) && std::fabs(rawGrid) <= kMaxSafeVsyncStep)
				{
					const int64_t gridIndex = static_cast<int64_t>(std::llround(rawGrid));
					a.vsync0 = vsyncGridOriginSeconds + static_cast<double>(gridIndex) * displayPeriodSeconds;
					const double rawPhi = (midpointIdeal - a.vsync0) / displayPeriodSeconds;
					a.phi0 = (std::max)(-kAnchorPhaseClampRefreshes, (std::min)(kAnchorPhaseClampRefreshes, rawPhi));
					a.ideal0 = a.vsync0 + a.phi0 * displayPeriodSeconds;
					return a;
				}
				a.gridOriginOutOfRange = true;
			}
			a.vsync0 = midpointIdeal;
			a.phi0 = 0.0;
			a.ideal0 = midpointIdeal;
			return a;
		}
	}

	void LowLatencyScheduler::ClearAnchorState()
	{
		hasAnchor_ = false;
		hasScheduledFrame_ = false;
		anchorSourceTimeSeconds_ = 0.0;
		anchorVsyncTimeSeconds_ = 0.0;
		anchorIdealDisplayTimeSeconds_ = 0.0;
		segmentSourceTimeSeconds_ = 0.0;
		segmentVsyncTimeSeconds_ = 0.0;
		segmentVsyncIndex_ = 0;
		segmentResidualSeconds_ = 0.0;
		segmentPeriodSeconds_ = 0.0;
		lastSourceTimeSeconds_ = 0.0;
		lastIdealDisplayTimeSeconds_ = 0.0;
		lastTargetVsyncTimeSeconds_ = 0.0;
		phaseResidualRefreshes_ = 0.0;
		lastVsyncIndex_ = 0;
		lastVsyncDelta_ = 0;
	}

	void LowLatencyScheduler::Reset()
	{
		ClearAnchorState();
		pendingDeferredDrops_.store(0u, std::memory_order_release);
		lastMode_ = VpSkeleton::Admission::LatencyMode::Competitive;
		resyncs_ = 0;
		slipPolicy_.Reset();
	}

	void LowLatencyScheduler::OnDiscontinuity()
	{
		ClearAnchorState();
		pendingDeferredDrops_.store(0u, std::memory_order_release);
		++resyncs_;
	}

	void LowLatencyScheduler::OnDroppedSourceFrame(double sourcePeriodSeconds)
	{
		if (!hasAnchor_ || !hasScheduledFrame_ ||
		    !std::isfinite(sourcePeriodSeconds) || !(sourcePeriodSeconds > 0.0) ||
		    !std::isfinite(segmentPeriodSeconds_) || !(segmentPeriodSeconds_ > 0.0))
		{
			return;
		}
		// F13: the frame that triggered dropFrame was already dequeued and displayed (+1 vsync),
		// while the following source frame was dropped (+1 sourcePeriodSeconds). Advance the
		// active segment by one source period and one display refresh so the phase residual carries
		// across the drop cleanly (exact 1001-frame drop period on 60.000 -> 59.94, 0 spurious repeats).
		segmentSourceTimeSeconds_ += sourcePeriodSeconds;
		segmentVsyncTimeSeconds_ += segmentPeriodSeconds_;
		++segmentVsyncIndex_;
		segmentResidualSeconds_ += (sourcePeriodSeconds - segmentPeriodSeconds_);
		lastSourceTimeSeconds_ += sourcePeriodSeconds;
		lastTargetVsyncTimeSeconds_ += segmentPeriodSeconds_;
		++lastVsyncIndex_;
		phaseResidualRefreshes_ = segmentResidualSeconds_ / segmentPeriodSeconds_;
		lastIdealDisplayTimeSeconds_ = lastTargetVsyncTimeSeconds_ + segmentResidualSeconds_;
	}

	void LowLatencyScheduler::NoteDeferredDrop() noexcept
	{
		pendingDeferredDrops_.fetch_add(1u, std::memory_order_acq_rel);
	}

	uint32_t LowLatencyScheduler::ConsumeDeferredDrops(double sourcePeriodSeconds)
	{
		const uint32_t count = pendingDeferredDrops_.exchange(0u, std::memory_order_acq_rel);
		if (count == 0u || !std::isfinite(sourcePeriodSeconds) || !(sourcePeriodSeconds > 0.0))
			return count;
		for (uint32_t i = 0; i < count; ++i)
			OnDroppedSourceFrame(sourcePeriodSeconds);
		return count;
	}

	bool LowLatencyScheduler::SetAnchor(double sourceTimeSeconds, double vsyncTimeSeconds)
	{
		if (!std::isfinite(sourceTimeSeconds) || !std::isfinite(vsyncTimeSeconds))
			return false;
		ClearAnchorState();
		anchorSourceTimeSeconds_ = sourceTimeSeconds;
		anchorVsyncTimeSeconds_ = vsyncTimeSeconds;
		anchorIdealDisplayTimeSeconds_ = vsyncTimeSeconds;
		segmentSourceTimeSeconds_ = sourceTimeSeconds;
		segmentVsyncTimeSeconds_ = vsyncTimeSeconds;
		segmentVsyncIndex_ = 0;
		segmentResidualSeconds_ = 0.0;
		hasAnchor_ = true;
		hasScheduledFrame_ = false;
		lastSourceTimeSeconds_ = sourceTimeSeconds;
		lastIdealDisplayTimeSeconds_ = vsyncTimeSeconds;
		lastTargetVsyncTimeSeconds_ = vsyncTimeSeconds;
		phaseResidualRefreshes_ = 0.0;
		lastVsyncIndex_ = 0;
		return true;
	}

	size_t LowLatencyScheduler::TargetQueueDepthFor(VpSkeleton::Admission::LatencyMode mode)
	{
		if (mode == VpSkeleton::Admission::LatencyMode::Games)
			return kGamesQueueDepth;
		return kCompetitiveQueueDepth;
	}

	double LowLatencyScheduler::MaxHoldBoundSeconds(
		VpSkeleton::Admission::LatencyMode mode,
		double sourceRateHz,
		double displayRateHz)
	{
		if (!std::isfinite(sourceRateHz) || !(sourceRateHz > 0.0) ||
		    !std::isfinite(displayRateHz) || !(displayRateHz > 0.0))
		{
			return 0.0;
		}
		const double tDisp = 1.0 / displayRateHz;
		if (mode == VpSkeleton::Admission::LatencyMode::Games)
			return (1.0 / sourceRateHz) + tDisp;
		return tDisp;
	}

	ScheduleDecision LowLatencyScheduler::ScheduleFrame(const FrameInput& in)
	{
		ScheduleDecision out;
		out.slip.deferredForCut = false;

		if (!std::isfinite(in.sourceTimeSeconds) ||
		    !std::isfinite(in.sourceRateHz) || !(in.sourceRateHz > 0.0) ||
		    !std::isfinite(in.displayRateHz) || !(in.displayRateHz > 0.0) ||
		    (in.hasArrivalTime && !std::isfinite(in.arrivalTimeSeconds)) ||
		    (in.hasVsyncGridOrigin && !std::isfinite(in.vsyncGridOriginSeconds)))
		{
			out.valid = false;
			out.diagnosticNote = "low-latency scheduler: invalid non-finite or non-positive timing input";
			return out;
		}

		const double tSrc = 1.0 / in.sourceRateHz;
		const double tDisp = 1.0 / in.displayRateHz;
		if (!std::isfinite(tSrc) || !(tSrc > 0.0) || !std::isfinite(tDisp) || !(tDisp > 0.0))
		{
			out.valid = false;
			out.diagnosticNote = "low-latency scheduler: degenerate non-finite period";
			return out;
		}

		const size_t targetDepth = TargetQueueDepthFor(in.mode);
		const double queueLead = (in.mode == VpSkeleton::Admission::LatencyMode::Games) ? tSrc : 0.0;

		out.valid = true;
		out.targetQueueDepth = targetDepth;
		out.queueExcessFrames = in.currentQueueDepth > targetDepth ? (in.currentQueueDepth - targetDepth) : 0;
		out.maxHoldBoundSeconds = MaxHoldBoundSeconds(in.mode, in.sourceRateHz, in.displayRateHz);

		auto anchorFreshAtCurrentFrame = [&](const char* reasonNote)
		{
			const InitialAnchor a = ComputeInitialAnchor(
				in.sourceTimeSeconds,
				queueLead,
				tDisp,
				in.hasVsyncGridOrigin,
				in.vsyncGridOriginSeconds);
			lastMode_ = in.mode;
			anchorSourceTimeSeconds_ = in.sourceTimeSeconds;
			anchorVsyncTimeSeconds_ = a.vsync0;
			anchorIdealDisplayTimeSeconds_ = a.ideal0;
			segmentSourceTimeSeconds_ = in.sourceTimeSeconds;
			segmentVsyncTimeSeconds_ = a.vsync0;
			segmentVsyncIndex_ = 0;
			segmentResidualSeconds_ = a.phi0 * tDisp;
			segmentPeriodSeconds_ = tDisp;
			hasAnchor_ = true;
			hasScheduledFrame_ = true;
			lastSourceTimeSeconds_ = in.sourceTimeSeconds;
			lastIdealDisplayTimeSeconds_ = a.ideal0;
			lastTargetVsyncTimeSeconds_ = a.vsync0;
			phaseResidualRefreshes_ = a.phi0;
			lastVsyncIndex_ = 0;
			lastVsyncDelta_ = 1;

			slipPolicy_.NoteFrameEvaluated();

			out.anchored = true;
			out.targetVsyncIndex = 0;
			out.vsyncDelta = 1;
			out.idealDisplayTimeSeconds = a.ideal0;
			out.targetVsyncTimeSeconds = a.vsync0;
			out.phaseResidualRefreshes = a.phi0;
			out.schedulingHoldSeconds = a.vsync0 - in.sourceTimeSeconds;
			out.dropFrame = false;
			out.presentCount = 1;
			out.repeatPriorVsyncs = 0;
			if (reasonNote != nullptr && reasonNote[0] != '\0')
				out.diagnosticNote = reasonNote;
			else if (a.gridOriginOutOfRange)
				out.diagnosticNote = "low-latency scheduler: vsync grid origin out of range; centered anchor";
		};

		// Auto-anchor on first frame, or re-anchor cleanly on live mode transition (Games <-> Competitive)
		// or backwards timestamp discontinuity.
		const bool modeChanged = hasScheduledFrame_ && (in.mode != lastMode_);
		const bool backwardsJump = hasScheduledFrame_ && (in.sourceTimeSeconds < lastSourceTimeSeconds_);
		if (!hasAnchor_ || modeChanged || backwardsJump)
		{
			if (modeChanged || backwardsJump)
				++resyncs_;
			const char* note = modeChanged
				? "low-latency scheduler: latency mode changed; re-anchored"
				: (backwardsJump ? "low-latency scheduler: backwards source timestamp; re-anchored" : nullptr);
			anchorFreshAtCurrentFrame(note);
		}
		else if (!hasScheduledFrame_)
		{
			// First frame scheduled after an explicit SetAnchor(t_src0, t_vsync0).
			// Apply queueLead consistently in Games mode if the explicit anchor did not already include it.
			const double anchorLead = anchorVsyncTimeSeconds_ - anchorSourceTimeSeconds_;
			const double extraLead = (queueLead > 0.0 && anchorLead < queueLead) ? queueLead : 0.0;
			const double dtFromAnchor = (in.sourceTimeSeconds - anchorSourceTimeSeconds_) + extraLead;
			const double rawIndex = dtFromAnchor / tDisp;
			if (!std::isfinite(rawIndex) || std::fabs(rawIndex) > kMaxSafeVsyncStep)
			{
				++resyncs_;
				anchorFreshAtCurrentFrame("low-latency scheduler: anchor offset out of range; re-anchored");
			}
			else
			{
				const int64_t idx = static_cast<int64_t>(std::llround(rawIndex));
				const double rawPhi = rawIndex - static_cast<double>(idx);
				const double phi = (std::max)(-kAnchorPhaseClampRefreshes, (std::min)(kAnchorPhaseClampRefreshes, rawPhi));
				const double targetTime = anchorVsyncTimeSeconds_ + static_cast<double>(idx) * tDisp;
				const double idealTime = targetTime + phi * tDisp;

				lastMode_ = in.mode;
				anchorIdealDisplayTimeSeconds_ = idealTime - (in.sourceTimeSeconds - anchorSourceTimeSeconds_);
				segmentSourceTimeSeconds_ = in.sourceTimeSeconds;
				segmentVsyncTimeSeconds_ = targetTime;
				segmentVsyncIndex_ = idx;
				segmentResidualSeconds_ = phi * tDisp;
				segmentPeriodSeconds_ = tDisp;
				hasScheduledFrame_ = true;
				lastSourceTimeSeconds_ = in.sourceTimeSeconds;
				lastIdealDisplayTimeSeconds_ = idealTime;
				lastTargetVsyncTimeSeconds_ = targetTime;
				phaseResidualRefreshes_ = phi;
				lastVsyncIndex_ = idx;
				lastVsyncDelta_ = 1;
				slipPolicy_.NoteFrameEvaluated();

				out.anchored = true;
				out.targetVsyncIndex = idx;
				out.vsyncDelta = 1;
				out.idealDisplayTimeSeconds = idealTime;
				out.targetVsyncTimeSeconds = targetTime;
				out.phaseResidualRefreshes = phi;
				out.schedulingHoldSeconds = targetTime - in.sourceTimeSeconds;
				out.dropFrame = false;
				out.presentCount = 1;
				out.repeatPriorVsyncs = 0;
			}
		}
		else
		{
			const double dtSrc = in.sourceTimeSeconds - lastSourceTimeSeconds_;
			if (dtSrc == 0.0)
			{
				// Duplicate source timestamp: immediate 1-frame drop without moving target time backwards
				// or disturbing lastVsyncIndex_ / phaseResidualRefreshes_.
				out.anchored = false;
				out.targetVsyncIndex = lastVsyncIndex_;
				out.vsyncDelta = 0;
				out.idealDisplayTimeSeconds = lastIdealDisplayTimeSeconds_;
				out.targetVsyncTimeSeconds = lastTargetVsyncTimeSeconds_;
				out.phaseResidualRefreshes = phaseResidualRefreshes_;
				out.schedulingHoldSeconds = lastTargetVsyncTimeSeconds_ - in.sourceTimeSeconds;
				out.dropFrame = true;
				out.presentCount = 0;
				out.repeatPriorVsyncs = 0;
				out.slip = slipPolicy_.Record(
					SlipAction::Drop,
					SlipReason::SourceFasterThanDisplay,
					1u,
					phaseResidualRefreshes_);
				out.diagnosticNote = FormatSlipReason(slipPolicy_.Counters());
			}
			else
			{
				// Rebase the O(1) constant-rate segment ONLY on a genuine refresh-rate change (> 100 ppm),
				// preserving phase residual in SECONDS before converting to the new display period.
				if (std::fabs(tDisp - segmentPeriodSeconds_) > kPeriodRebaseRelativeEps * segmentPeriodSeconds_)
				{
					const double residualSeconds = phaseResidualRefreshes_ * segmentPeriodSeconds_;
					segmentSourceTimeSeconds_ = lastSourceTimeSeconds_;
					segmentVsyncTimeSeconds_ = lastTargetVsyncTimeSeconds_;
					segmentVsyncIndex_ = lastVsyncIndex_;
					segmentResidualSeconds_ = residualSeconds;
					segmentPeriodSeconds_ = tDisp;
					phaseResidualRefreshes_ = residualSeconds / tDisp;
					lastVsyncDelta_ = 0;
				}

				// F180: derive the nominal vsync cadence step for slower-than-display sources so normal
				// multi-refresh holds (e.g. 30->60 N=2, 24->120 N=5, 24->60 3:2 pulldown) never count as
				// slips while genuine clock drift above nominal cadence (e.g. 29.97->60) STILL counts and
				// emits repeatPriorVsyncs for DXGI Present(1 + repeatPriorVsyncs).
				const double rateRatio = tSrc / tDisp;
				const bool safeRateRatio = std::isfinite(rateRatio) && rateRatio > 0.0 && rateRatio <= kMaxSafeVsyncStep;
				const int64_t nearestCadenceStep = (safeRateRatio && rateRatio >= (1.0 + kHalfRefreshBoundary))
					? (std::max)(int64_t{ 1 }, static_cast<int64_t>(std::llround(rateRatio)))
					: int64_t{ 1 };
				const bool nearIntegerCadence = (nearestCadenceStep >= 2) &&
					(std::fabs(rateRatio - static_cast<double>(nearestCadenceStep)) < kSlipHysteresisRefreshes);
				const int64_t nominalStep = nearIntegerCadence ? nearestCadenceStep : int64_t{ 1 };

				// Continuous O(1) phase evaluation against the active slip-rebased segment:
				//   phi = (segmentResidualSeconds + (t_src(k) - segmentSourceTime)) / T_disp - expectedSegSteps
				// Arrival time t_arr(k) is NEVER read here (jitter-immune).
				// A slip fires ONLY when |phi| >= kSlipTriggerRefreshes (0.55 T_disp), genuinely rebasing
				// anchorVsyncTimeSeconds_ and the active segment by +/- T_disp so post-slip phase lands at
				// -/+0.45 T_disp (0.10 * T_disp hysteresis away from the opposite slip boundary).
				const double segDtSrc = in.sourceTimeSeconds - segmentSourceTimeSeconds_;
				const int64_t expectedSegSteps = (lastVsyncIndex_ - segmentVsyncIndex_) + nominalStep;
				const double rawSegRefreshes = (segmentResidualSeconds_ + segDtSrc) / tDisp;
				const double phi1to1 = rawSegRefreshes - static_cast<double>(expectedSegSteps);

				if (!std::isfinite(rawSegRefreshes) || !std::isfinite(phi1to1) ||
				    std::fabs(rawSegRefreshes) > kMaxSafeVsyncStep ||
				    std::fabs(phi1to1) > kMaxSafeVsyncStep)
				{
					++resyncs_;
					anchorFreshAtCurrentFrame("low-latency scheduler: large source timestamp jump; re-anchored");
				}
				else if (phi1to1 <= -kSlipTriggerRefreshes)
				{
					// Source faster than nominal cadence: immediate 1-refresh slip; genuinely rebase anchor & segment by -T_disp.
					const double phiAfter = phi1to1 + 1.0;
					const int64_t vsyncDelta = nominalStep - 1;
					const int64_t nextIndex = lastVsyncIndex_ + vsyncDelta;
					const double nextTarget = segmentVsyncTimeSeconds_ +
						static_cast<double>(nextIndex - segmentVsyncIndex_) * tDisp;
					const double nextIdeal = nextTarget + phiAfter * tDisp;
					const bool dropsSourceFrame = (vsyncDelta == 0);

					anchorVsyncTimeSeconds_ -= tDisp;
					segmentSourceTimeSeconds_ = in.sourceTimeSeconds;
					segmentVsyncTimeSeconds_ = nextTarget;
					segmentVsyncIndex_ = nextIndex;
					segmentResidualSeconds_ = phiAfter * tDisp;
					segmentPeriodSeconds_ = tDisp;

					lastSourceTimeSeconds_ = in.sourceTimeSeconds;
					lastIdealDisplayTimeSeconds_ = nextIdeal;
					lastTargetVsyncTimeSeconds_ = nextTarget;
					phaseResidualRefreshes_ = phiAfter;
					lastVsyncIndex_ = nextIndex;
					lastVsyncDelta_ = vsyncDelta;

					out.anchored = false;
					out.targetVsyncIndex = nextIndex;
					out.vsyncDelta = vsyncDelta;
					out.idealDisplayTimeSeconds = nextIdeal;
					out.targetVsyncTimeSeconds = nextTarget;
					out.phaseResidualRefreshes = phiAfter;
					out.schedulingHoldSeconds = nextTarget - in.sourceTimeSeconds;
					out.dropFrame = dropsSourceFrame;
					out.presentCount = dropsSourceFrame ? 0 : 1;
					out.repeatPriorVsyncs = 0;
					out.slip = slipPolicy_.Record(
						SlipAction::Drop,
						SlipReason::SourceFasterThanDisplay,
						1u,
						phi1to1);
					out.diagnosticNote = FormatSlipReason(slipPolicy_.Counters());
				}
				else if (phi1to1 >= kSlipTriggerRefreshes)
				{
					const int64_t extraRepeats64 = (std::max)(int64_t{ 1 },
						static_cast<int64_t>(std::floor(phi1to1 + kHalfRefreshBoundary)));
					const uint32_t repeatCount = SaturateToUint32(extraRepeats64);
					const int64_t vsyncDelta = nominalStep + static_cast<int64_t>(repeatCount);
					const int64_t nextIndex = lastVsyncIndex_ + vsyncDelta;
					const double nextTarget = segmentVsyncTimeSeconds_ +
						static_cast<double>(nextIndex - segmentVsyncIndex_) * tDisp;
					const double phiAfter = phi1to1 - static_cast<double>(repeatCount);
					const double nextIdeal = nextTarget + phiAfter * tDisp;

					anchorVsyncTimeSeconds_ += static_cast<double>(repeatCount) * tDisp;
					segmentSourceTimeSeconds_ = in.sourceTimeSeconds;
					segmentVsyncTimeSeconds_ = nextTarget;
					segmentVsyncIndex_ = nextIndex;
					segmentResidualSeconds_ = phiAfter * tDisp;
					segmentPeriodSeconds_ = tDisp;

					const int64_t prevVsyncDelta = lastVsyncDelta_;
					lastSourceTimeSeconds_ = in.sourceTimeSeconds;
					lastIdealDisplayTimeSeconds_ = nextIdeal;
					lastTargetVsyncTimeSeconds_ = nextTarget;
					phaseResidualRefreshes_ = phiAfter;
					lastVsyncIndex_ = nextIndex;
					lastVsyncDelta_ = vsyncDelta;

					out.anchored = false;
					out.targetVsyncIndex = nextIndex;
					out.vsyncDelta = vsyncDelta;
					out.idealDisplayTimeSeconds = nextIdeal;
					out.targetVsyncTimeSeconds = nextTarget;
					out.phaseResidualRefreshes = phiAfter;
					out.schedulingHoldSeconds = nextTarget - in.sourceTimeSeconds;
					out.dropFrame = false;
					out.presentCount = 1;
					// F180: for fractional pulldown slower than display (e.g. 24->60 ratio=2.5, nominalStep=1),
					// steps up to ceil(rateRatio) (3 refreshes on 3:2) are normal cadence holds, not slips;
					// any excess beyond that ceiling, or any slip above an integer cadence step (e.g. 29.97->60
					// vsyncDelta=3 > nominalStep=2), IS recorded as a real repeat slip with repeatPriorVsyncs > 0.
					const int64_t maxNominalStep = (safeRateRatio && !nearIntegerCadence && rateRatio >= (1.0 + kHalfRefreshBoundary))
						? static_cast<int64_t>(std::ceil(rateRatio - 1e-9))
						: nominalStep;
					// M4: compare dimensionless relative offset (rateRatio - (N + 0.5)) / (N + 0.5) against
					// the relative tolerance band [kPeriodRebaseRelativeEps, kNearHalfPulldownMaxRelDrift]
					// (100 ppm .. 10,000 ppm around N + 0.5, capturing 1000 ppm 1001/1000 beats symmetrically):
					//  - 23.976->60 (ratio 2.5025, rel +0.001): two consecutive maxNominalStep holds (3-3)
					//    record a 1-refresh Repeat slip (repeatPriorVsyncs = 0).
					//  - 24.0->59.94 (ratio 2.4975, rel -0.001): two consecutive baseFloorStep holds (2-2)
					//    record a 1-refresh Drop slip (repeatPriorVsyncs = 0).
					// Exact half-integer cadences (24->60, 23.976->59.94), integer cadences (30->60), and
					// non-near-half cadences (24->70, rel +0.167) emit zero spurious slips.
					const int64_t baseFloorStep = safeRateRatio
						? static_cast<int64_t>(std::floor(rateRatio))
						: int64_t{ 0 };
					const double baseHalf = static_cast<double>(baseFloorStep) + kHalfRefreshBoundary;
					const double relHalfExcess = (baseHalf > 0.0) ? ((rateRatio - baseHalf) / baseHalf) : 0.0;
					const bool fractionalPulldownRepeatSlip = !nearIntegerCadence &&
						baseFloorStep >= 1 &&
						relHalfExcess > kPeriodRebaseRelativeEps &&
						relHalfExcess < kNearHalfPulldownMaxRelDrift &&
						vsyncDelta == maxNominalStep &&
						prevVsyncDelta == maxNominalStep;
					const bool fractionalPulldownDropSlip = !nearIntegerCadence &&
						baseFloorStep >= 1 &&
						relHalfExcess < -kPeriodRebaseRelativeEps &&
						relHalfExcess > -kNearHalfPulldownMaxRelDrift &&
						vsyncDelta == baseFloorStep &&
						prevVsyncDelta == baseFloorStep;
					if (vsyncDelta <= maxNominalStep)
					{
						out.repeatPriorVsyncs = 0;
						if (fractionalPulldownRepeatSlip)
						{
							out.slip = slipPolicy_.Record(
								SlipAction::Repeat,
								SlipReason::SourceSlowerThanDisplay,
								1u,
								phi1to1);
							out.diagnosticNote = FormatSlipReason(slipPolicy_.Counters());
						}
						else if (fractionalPulldownDropSlip)
						{
							out.slip = slipPolicy_.Record(
								SlipAction::Drop,
								SlipReason::SourceFasterThanDisplay,
								1u,
								phi1to1);
							out.diagnosticNote = FormatSlipReason(slipPolicy_.Counters());
						}
						else
						{
							slipPolicy_.NoteFrameEvaluated();
						}
					}
					else
					{
						const uint32_t slipRepeatCount = SaturateToUint32(vsyncDelta - maxNominalStep);
						out.repeatPriorVsyncs = slipRepeatCount;
						out.slip = slipPolicy_.Record(
							SlipAction::Repeat,
							SlipReason::SourceSlowerThanDisplay,
							slipRepeatCount,
							phi1to1);
						out.diagnosticNote = FormatSlipReason(slipPolicy_.Counters());
					}
				}
				else
				{
					// Steady nominal cadence strictly inside (-kSlipTriggerRefreshes, +kSlipTriggerRefreshes).
					const int64_t nextIndex = lastVsyncIndex_ + nominalStep;
					const double nextTarget = segmentVsyncTimeSeconds_ +
						static_cast<double>(nextIndex - segmentVsyncIndex_) * tDisp;
					const double nextIdeal = nextTarget + phi1to1 * tDisp;

					lastSourceTimeSeconds_ = in.sourceTimeSeconds;
					lastIdealDisplayTimeSeconds_ = nextIdeal;
					lastTargetVsyncTimeSeconds_ = nextTarget;
					phaseResidualRefreshes_ = phi1to1;
					lastVsyncIndex_ = nextIndex;
					lastVsyncDelta_ = nominalStep;

					out.anchored = false;
					out.targetVsyncIndex = nextIndex;
					out.vsyncDelta = nominalStep;
					out.idealDisplayTimeSeconds = nextIdeal;
					out.targetVsyncTimeSeconds = nextTarget;
					out.phaseResidualRefreshes = phi1to1;
					out.schedulingHoldSeconds = nextTarget - in.sourceTimeSeconds;
					out.dropFrame = false;
					out.presentCount = 1;
					out.repeatPriorVsyncs = 0;
					slipPolicy_.NoteFrameEvaluated();
				}
			}
		}

		if (in.hasArrivalTime)
		{
			const double arrivalHold = out.targetVsyncTimeSeconds - in.arrivalTimeSeconds;
			out.arrivedLate = arrivalHold < 0.0;
			out.holdFromArrivalSeconds = (std::max)(0.0, arrivalHold);
		}
		else
		{
			out.arrivedLate = false;
			out.holdFromArrivalSeconds = (std::max)(0.0, out.schedulingHoldSeconds);
		}

		return out;
	}
}
}
