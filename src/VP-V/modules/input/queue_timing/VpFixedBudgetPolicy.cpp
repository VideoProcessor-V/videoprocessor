// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line bodies of VpQueueTiming::VpFixedBudgetPolicy (see VpFixedBudgetPolicy.h).
#include <pch.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <string>

namespace VpQueueTiming
{
	using namespace QueueTimingPolicy;

	// UpdateQueueDelayHold, d0212534 26866-26927 (the decision; the host keeps status/log).
	HoldPlan VpFixedBudgetPolicy::PlanHold(const HoldContext& c) const
	{
		bool modeActive = false;
		const VpSkeleton::Admission::LatencyMode mode = UnpackLatencyMode(
			m_latencyModePacked.load(std::memory_order_acquire), modeActive);
		return PlanHoldImpl(c, modeActive, mode);
	}

	HoldPlan VpFixedBudgetPolicy::PlanHoldForMode(const HoldContext& c, VpSkeleton::Admission::LatencyMode mode) const
	{
		return PlanHoldImpl(c, true, mode);
	}

	HoldPlan VpFixedBudgetPolicy::PlanHoldImpl(const HoldContext& c, bool modeActive, VpSkeleton::Admission::LatencyMode mode) const
	{
		const bool original = m_originalPathway.load(std::memory_order_acquire);
		int budgetMs = c.budgetMs;
		bool lowLatency = c.lowLatency;
		// The Original pathway keeps upstream's frame-count queue and ignores LatencyMode (ADR-0019; audit B2).
		if (original)
		{
			budgetMs = 0;
			modeActive = false;
		}
		else if (modeActive)
		{
			if (mode == VpSkeleton::Admission::LatencyMode::Competitive)
			{
				HoldPlan next;
				next.active = false;
				next.queueFrames = static_cast<int>(LowLatency::kCompetitiveQueueDepth);
				next.targetFrames = LowLatency::kCompetitiveQueueDepth;
				next.note = "low latency (competitive): 0-frame queue, delay hold off";
				return next;
			}
			if (mode == VpSkeleton::Admission::LatencyMode::Games)
			{
				HoldPlan next;
				next.active = false;
				next.queueFrames = static_cast<int>(LowLatency::kGamesQueueDepth);
				next.targetFrames = LowLatency::kGamesQueueDepth;
				next.note = "low latency (games): 1-frame queue, delay hold off";
				return next;
			}
			budgetMs = EffectiveBudgetMsForMode(mode, c.budgetMs, false, c.hasExplicitBudget || c.budgetMs > 0);
			if (mode == VpSkeleton::Admission::LatencyMode::AvrSafe && budgetMs > Vpv::QueueDefaults::kAvrSafeDelayMs)
				budgetMs = Vpv::QueueDefaults::kAvrSafeDelayMs;
		}
		DelayBudget::Plan plan;
		double transferMs = 0.0;   // the plan's capture transfer (timestamps mark a frame's start)
		std::string budgetNote;
		bool budgetBelowFixedCosts = false;
		if (budgetMs > 0 && c.sourceRateHz > 0.0 && !lowLatency)
		{
			DelayBudget::Model model;
			// The MEASURED display refresh (or the monitor's), never an assumed one (audit B2).
			const double displayHz = c.displayHz;
			if (displayHz > 0.0)
			{
				model.refreshHz = displayHz;
				// Owner decision 2 (Bill merge): the configured presentation depth, never a fixed 2.
				if (c.presentationFrames > 0)
					model.swapchainFrames = c.presentationFrames;
				if (c.renderAheadActive)
				{
					const double ps = 1.0 / c.sourceRateHz;
					const double lead = c.renderAheadLeadSeconds;
					const size_t credit = c.renderAheadCreditFrames;
					model.renderAheadMs = (std::max)(0.0, lead - static_cast<double>(credit) * ps) * 1000.0;
					budgetNote = "render-ahead on: the total across frame rates is not verified yet (PENDING-RA)";
				}
				model.cadenceLeadMs = m_cadenceLeadMs.load(std::memory_order_acquire);
				if (c.maxQueueDepth > 0)
					model.maxDepth = c.maxQueueDepth;
				const DelayBudget::Inputs budgetInputs = DelayBudget::InputsFor(budgetMs, c.sourceRateHz, model, c.signalRateHz);
				transferMs = budgetInputs.captureTransferMs;
				plan = DelayBudget::Compute(budgetInputs);
				if (!plan.feasible)
				{
					// F8 (Owner 2026-12-25): only when budget <= fixedCosts (nothing left) switch off hold,
					// use smallest queue (1), and emit a visible notice naming the shortest possible delay.
					budgetBelowFixedCosts = true;
					const double shortestMs = plan.fixedMs > 0.0
						? std::ceil(plan.fixedMs - DelayBudget::kExactFitTolerance)
						: 0.0;
					char text[192] = {};
					std::snprintf(text, sizeof(text),
						"delay budget %d ms <= fixed pipeline cost %.0f ms (shortest possible delay %.0f ms); hold off, smallest queue",
						budgetMs, plan.fixedMs, shortestMs);
					budgetNote = text;
				}
				else
				{
					const size_t capacity = c.queueCapacity;
					const double periodMs = 1000.0 / c.sourceRateHz;
					const size_t needed = DelayBudget::QueueCapacityFor(plan.holdMs, periodMs);
					if (needed > capacity)
					{
						const double reachableMs = plan.fixedMs + DelayBudget::HoldForCapacity(capacity, periodMs);
						const DelayBudget::Plan cut = DelayBudget::Compute(DelayBudget::InputsFor(reachableMs, c.sourceRateHz, model, c.signalRateHz));
						char text[192] = {};
						std::snprintf(text, sizeof(text), "queue_size %zu holds %.0f of %d ms at %.3f Hz (needs %zu); raise queue_size", capacity,
							cut.feasible ? cut.fixedMs + cut.holdMs : 0.0, budgetMs, c.sourceRateHz, needed);
						budgetNote = text;
						plan = cut;
						if (!plan.feasible)
							budgetBelowFixedCosts = true;
					}
				}
			}
			else
				budgetNote = "display refresh not known yet; frame-count queue";
		}
		HoldPlan next;
		next.active = plan.feasible;
		next.holdMs = next.active ? plan.holdMs : 0.0;
		next.transferMs = next.active ? transferMs : 0.0;
		next.fraction = next.active ? plan.holdFraction : 0.0;
		next.targetFrames = next.active ? plan.queueTargetFrames : (budgetBelowFixedCosts ? size_t{ 1 } : size_t{ 0 });
		next.queueFrames = plan.queueFrames;
		next.degraded = plan.degraded || budgetBelowFixedCosts;
		next.fixedMs = plan.fixedMs;
		next.paddingMs = plan.paddingMs;
		next.note = budgetNote;
		return next;
	}

	// PrefillTargetLocked, d0212534 32535-32551.
	size_t VpFixedBudgetPolicy::QueueTarget(const TargetContext& c) const
	{
		bool modeActive = false;
		const VpSkeleton::Admission::LatencyMode mode = UnpackLatencyMode(
			m_latencyModePacked.load(std::memory_order_acquire), modeActive);
		return QueueTargetImpl(c, modeActive, mode);
	}

	size_t VpFixedBudgetPolicy::QueueTargetForMode(const TargetContext& c, VpSkeleton::Admission::LatencyMode mode) const
	{
		return QueueTargetImpl(c, true, mode);
	}

	size_t VpFixedBudgetPolicy::QueueTargetImpl(const TargetContext& c, bool modeActive, VpSkeleton::Admission::LatencyMode mode) const
	{
		if (!m_originalPathway.load(std::memory_order_acquire) && modeActive && IsLowLatencyMode(mode))
		{
			// Doc 91 C / OD:344 / CR:MO-13: pre-dequeue PrefillTargetLocked is ahead + 1 (1 for Competitive
			// 0-ahead, 2 for Games 1-ahead, capped to capacity) so LvrHostAccess computes
			// queueAheadCapacity = target > 1 ? target - 1 : 0 (0 Competitive, 1 Games ForwardShallow).
			// Low latency means latency first: no look-ahead floor or RaiseQueueForAnalysis raises it.
			if (!c.useFrameQueue)
				return 1;
			const size_t prefill = LowLatencyPrefillTargetFrames(mode);
			return c.capacity > 0 ? (std::min)(prefill, c.capacity) : prefill;
		}
		if (!c.useFrameQueue)
			return 1;
		// F8: when budget <= fixedCosts (hold off with fixedMs > 0 and smallest-queue targetFrames == 1),
		// keep the smallest queue (1) so delay does not inflate to the frame-count depth.
		if (!c.hold.active && c.hold.fixedMs > 0.0 && c.hold.targetFrames == 1)
			return 1;
		const size_t desired = c.hold.active ?
			AlphaQueuePolicy::ClampDesiredDepthToCapacity(c.hold.targetFrames, c.capacity) :
			c.cadenceScaledDepth;
		return VpQueueRules::CombineQueueTarget(desired, c.renderAheadCreditFrames, c.lookaheadFloor,
			m_queueTimingFixes.load(std::memory_order_acquire), m_raiseQueueForAnalysis.load(std::memory_order_acquire),
			c.capacity);
	}

	// HoldTicksUntilDueLocked, d0212534 26978-26997 + e9f27487 (the host checks the empty queue / no Impl).
	int64_t VpFixedBudgetPolicy::TicksUntilDue(const DueContext& c) const
	{
		if (!c.hold.active || c.timelineActive)
			return 0;
		const int64_t since = c.arrivalQpc != 0 ? c.arrivalQpc : c.enqueueQpc;
		if (c.fileFrame || since == 0)
			return 0;
		if (c.qpcFrequency <= 0)
			return 0;
		// A hardware FRAME-START time (audit MED 7): the frame arrives after the transfer, then waits the
		// hold - the transfer counted once. A callback or enqueue time (re-audit MED 1): the hold alone.
		const double waitMs = DelayBudget::WaitAfterTimestampMs(c.hold.holdMs, c.hold.transferMs, c.arrivalQpc != 0 && c.arrivalIsFrameStart);
		const int64_t due = since + static_cast<int64_t>(waitMs * static_cast<double>(c.qpcFrequency) / 1000.0);
		return due > c.nowQpc ? due - c.nowQpc : 0;
	}

	// RenderLoop backlog block, d0212534 31877-31914 + e9f27487 + R30 low-latency sustained excess shed.
	BacklogDecision VpFixedBudgetPolicy::EvaluateBacklog(const BacklogContext& c, BacklogRunState& run) const
	{
		BacklogDecision d;
		const bool original = m_originalPathway.load(std::memory_order_acquire);
		const bool queueFixes = m_queueTimingFixes.load(std::memory_order_acquire);
		const double queueRateHz = queueFixes ? VpQueueRules::QueueFrameRateHz(c.frontFilmHz, c.measuredSignalRateHz) :
			c.captureRateHz;
		d.queueRateHz = queueRateHz;
		bool packedActive = false;
		const VpSkeleton::Admission::LatencyMode mode = UnpackLatencyMode(
			m_latencyModePacked.load(std::memory_order_acquire), packedActive);
		const bool modeActive = !original && packedActive;
		// Blueprint 1 (115:INPUT 19, CR:IN-L11): explicit Games (1) / Competitive (0) shed any excess depth
		// immediately without sustained deferral or timing restart.
		if (modeActive && IsLowLatencyMode(mode))
		{
			run.heldExcessRun = 0;
			const size_t targetDepth = LowLatencyQueueFrames(mode);
			if (!c.fileSource && c.queueBefore > targetDepth)
			{
				d.recover = true;
				d.trigger = Trigger::HeldBacklog;
				d.maxDrop = c.queueBefore - targetDepth;
				d.restartsTiming = false;
			}
			return d;
		}
		bool recovered = !c.fileSource &&
			VpQueueRules::ShouldRecoverBacklog(c.queueBefore, c.target, c.oldestQueuedAgeMs, c.renderCycleMs,
				queueRateHz, queueFixes);
		bool heldBacklog = false;
		size_t heldDrop = 0;
		const bool heldEvaluated = !recovered && c.hold.active && c.qpcAvailable && !c.fileSource && c.queueBefore > 0;
		const bool lowLatencyEvaluated = !recovered && !c.hold.active
			&& m_lowLatency.load(std::memory_order_acquire)
			&& !original
			&& queueFixes && !c.fileSource && c.queueBefore > 0;
		if (!heldEvaluated && !lowLatencyEvaluated)
			run.heldExcessRun = 0;   // a skipped evaluation breaks the run
		if (heldEvaluated)
		{
			const double headAgeMs = c.headArrivalAgeMs > 0.0 ? c.headArrivalAgeMs : 0.0;
			// The transfer only for a hardware frame-start time (re-audit MED 1).
			const double heldMs = DelayBudget::WaitAfterTimestampMs(c.hold.holdMs, c.hold.transferMs, c.headArrivalIsFrameStart);
			heldBacklog = VpQueueRules::ShouldShedHeldBacklog(c.queueBefore, c.target, headAgeMs, heldMs, queueRateHz) ||
				VpQueueRules::ShouldShedHeldExcess(c.queueBefore, c.target, headAgeMs, heldMs, queueRateHz,
					run.heldExcessRun, c.hold.holdMs);
			if (heldBacklog)
				heldDrop = VpQueueRules::HeldShedFrames(c.queueBefore, c.target, headAgeMs, heldMs, queueRateHz);
			recovered = heldBacklog && heldDrop > 0;
		}
		else if (lowLatencyEvaluated)
		{
			const size_t desired = VpQueueRules::NormalizeDesiredDepth(c.target);
			if (VpQueueRules::ShouldShedLowLatencyExcess(c.queueBefore, desired, queueRateHz, run.heldExcessRun)
				&& c.queueBefore > desired)
			{
				heldBacklog = true;
				heldDrop = c.queueBefore - desired;
				recovered = true;
			}
		}
		d.recover = recovered;
		if (recovered)
		{
			d.trigger = heldBacklog ? Trigger::HeldBacklog :
				c.renderCycleMs >= VpQueueRules::RenderStallThresholdMs(c.captureRateHz) ? Trigger::RenderStall : Trigger::StaleAge;
			d.maxDrop = heldBacklog ? heldDrop : (std::numeric_limits<size_t>::max)();
			d.restartsTiming = !heldBacklog;
		}
		return d;
	}
}
