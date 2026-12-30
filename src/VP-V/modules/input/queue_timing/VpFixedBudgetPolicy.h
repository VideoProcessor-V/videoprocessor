// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP's queue/timing policy (VP-ONLY, 2026-10-24 draft): the ONE user-set total delay (ADR-0020),
// the 4/3/2 ladder, the FIFO capacity cap, the held-queue shed (gate 5/7, audit MED 6) and the age
// gate measured from the frame's START (arrivalQpc normalised, audit MED 7), behind upstream's
// QueueTimingPolicy::IQueueTimingPolicy.
//
// Commit (a) - byte-identical move: every decision below is the text of the renderer's
//   UpdateQueueDelayHold (pure part), PrefillTargetLocked, HoldTicksUntilDueLocked and the backlog
//   block of RenderLoop at d0212534 (with the re-audit MED 1 frame-start rule of integ/batch1
//   e9f27487), in the same order (including the || short-circuit that leaves
//   the excess run untouched when the backlog rule fires). The host keeps acting on the result
//   (EngageFallback/ReleaseFallback, logs, drops). QueueTimingPolicyTests compares it against a
//   frozen copy of that host code over a parameter sweep.
//
// Either/or (owner 2026-10-24, vp-either-or-overlaps): the host selects this policy or upstream's
// BillQueuePolicy. In commit (a) this policy also serves the Original pathway (Options::
// originalPathway: budget off, queue_timing_fixes off - exactly today's decisions); a later,
// separate commit hands the Original pathway to BillQueuePolicy (behaviour change, stated there).

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/DelayBudgetLadder.h>
#include "LowLatencySlip.h"
#include "QueueDefaults.h"
#include "VpQueueRules.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>

namespace VpQueueTiming
{
	using namespace QueueTimingPolicy;

	inline bool IsLowLatencyMode(VpSkeleton::Admission::LatencyMode mode)
	{
		return mode == VpSkeleton::Admission::LatencyMode::Games ||
			mode == VpSkeleton::Admission::LatencyMode::Competitive;
	}

	inline size_t LowLatencyQueueFrames(VpSkeleton::Admission::LatencyMode mode)
	{
		return mode == VpSkeleton::Admission::LatencyMode::Games ? LowLatency::kGamesQueueDepth : LowLatency::kCompetitiveQueueDepth;
	}

	// Pre-dequeue QueueTarget (PrefillTargetLocked) is ahead + 1: 1 for Competitive (0-ahead) and
	// 2 for Games (1-ahead), matching LvrHostAccess queueAheadCapacity = target > 1 ? target - 1 : 0.
	inline size_t LowLatencyPrefillTargetFrames(VpSkeleton::Admission::LatencyMode mode)
	{
		return LowLatencyQueueFrames(mode) + 1;
	}

	// A5 / F100: signed tri-state budget passed through SetQueueDelayBudget across every sender:
	//   < 0 (-1): not set (use active LatencyMode default: 250 ms Standard / 200 ms AvrSafe)
	//   == 0    : explicit off (frame-count queue / low-latency path; never coerced to 250 ms)
	//   > 0     : explicit total-delay budget in ms
	constexpr int kUnsetDelayBudgetMs = -1;

	inline int ResolveQueuePolicyBridgeBudgetMs(
		bool originalPathway,
		bool lowLatencyPath,
		bool hasTargetLatencyMs,
		int targetLatencyMs,
		bool hasTargetFrames,
		int baseTargetLatencyMs)
	{
		if (originalPathway)
			return kUnsetDelayBudgetMs;
		if (lowLatencyPath)
			return 0;
		if (hasTargetLatencyMs)
			return targetLatencyMs > 0 ? targetLatencyMs : (targetLatencyMs == 0 ? 0 : kUnsetDelayBudgetMs);
		if (hasTargetFrames)
			return 0;
		return baseTargetLatencyMs > 0 ? baseTargetLatencyMs : kUnsetDelayBudgetMs;
	}

	inline void DecodeQueueDelayBudgetSetting(int totalMs, int& clampedMsOut, bool& configuredOut)
	{
		configuredOut = (totalMs >= 0);
		clampedMsOut = totalMs > 0 ? totalMs : 0;
	}

	// GRANT-CONVERSION-WINDOW (AUDIT-3-8-C-PROD1.md:75): expands Bill's conversion window by +1
	// capped by queueSize while the VP-V delay hold is active so the newest queued frame converts
	// while the head waits; returns billTarget unchanged in Original, without RendererState, or hold off.
	inline size_t ConversionWindowTargetFor(
		bool originalOrUnattached,
		bool holdActive,
		size_t billTarget,
		size_t queueSize) noexcept
	{
		if (originalOrUnattached || !holdActive)
			return billTarget;
		const size_t expanded = billTarget < (std::numeric_limits<size_t>::max)()
			? (billTarget + size_t{ 1 })
			: billTarget;
		return (std::min)(expanded, queueSize);
	}

	// D-S7: guard arrival motion walks in WaitForDequeueLocked so the render thread never starts
	// a walk when remaining time until due (timeLeftMicros) does not exceed the measured walk time.
	// Before any walk has been measured (sampleCount == 0), require > 1 ms (1000 us, matching the
	// render-thread 1 ms chunk cap) so sub-millisecond head waits never overrun the present deadline.
	inline bool ArrivalWalkHasTimeMargin(
		int64_t timeLeftMicros,
		double measuredMeanWalkMs,
		uint64_t sampleCount)
	{
		if (timeLeftMicros <= 0)
			return false;
		int64_t requiredMicros = DelayBudget::kOsTimerMinSleepUs;
		if (sampleCount > 0 && std::isfinite(measuredMeanWalkMs) && measuredMeanWalkMs >= 0.0)
		{
			const double scaled = measuredMeanWalkMs * 1000.0;
			if (scaled >= static_cast<double>((std::numeric_limits<int64_t>::max)()))
				return false;
			requiredMicros = (std::max)(int64_t{ 1 }, static_cast<int64_t>(std::ceil(scaled)));
		}
		return timeLeftMicros > requiredMicros;
	}

	// H6 / L4 runtime seam: shared arrival-walk margin & trigger decision used directly by
	// WaitForDequeueLocked (QueueDelayHold.inl) and unit tests. Sums only active-walk means and
	// applies the cold-start 1000 us floor independently per active unmeasured subsystem so an
	// already-measured motion walk never hides an unmeasured LED walk (or vice versa).
	struct ArrivalWalkMarginInput
	{
		int64_t timeLeftMicros = 0;
		bool requireMargin = true;
		bool motionRunning = false;
		uint64_t motionWalkCount = 0;
		double motionWalkTotalMs = 0.0;
		bool ledWanted = false;
		uint64_t ledWalkCount = 0;
		double ledWalkTotalMs = 0.0;
		uint64_t newestSeq = 0;
		uint64_t producerLastSubmitted = 0;
		size_t convertedReadyCount = 0;
		uint64_t lastArrivalWalkedSeq = 0;
		size_t lastArrivalWalkedReady = 0;
	};

	struct ArrivalWalkDecision
	{
		bool allowedByMargin = false;
		bool motionShouldWalk = false;
		bool ledShouldWalk = false;
		bool shouldWalk = false;
		int64_t requiredMicros = 0;
	};

	inline ArrivalWalkDecision EvaluateArrivalWalk(const ArrivalWalkMarginInput& in)
	{
		ArrivalWalkDecision out;
		if (!in.motionRunning && !in.ledWanted)
			return out;
		if (in.requireMargin)
		{
			if (in.timeLeftMicros <= 0)
				return out;
			static constexpr int64_t kColdStartFloorUs = DelayBudget::kOsTimerMinSleepUs;
			auto subsystemRequiredUs = [](uint64_t count, double totalMs) -> int64_t {
				if (count == 0)
					return kColdStartFloorUs;
				const double meanMs = totalMs / static_cast<double>(count);
				if (!std::isfinite(meanMs) || meanMs < 0.0)
					return kColdStartFloorUs;
				const double scaled = meanMs * 1000.0;
				if (scaled >= static_cast<double>((std::numeric_limits<int64_t>::max)()))
					return (std::numeric_limits<int64_t>::max)();
				return (std::max)(int64_t{ 1 }, static_cast<int64_t>(std::ceil(scaled)));
			};
			int64_t requiredUs = 0;
			if (in.motionRunning)
			{
				const int64_t m = subsystemRequiredUs(in.motionWalkCount, in.motionWalkTotalMs);
				requiredUs = (m >= (std::numeric_limits<int64_t>::max)() - requiredUs)
					? (std::numeric_limits<int64_t>::max)()
					: (requiredUs + m);
			}
			if (in.ledWanted)
			{
				const int64_t l = subsystemRequiredUs(in.ledWalkCount, in.ledWalkTotalMs);
				requiredUs = (l >= (std::numeric_limits<int64_t>::max)() - requiredUs)
					? (std::numeric_limits<int64_t>::max)()
					: (requiredUs + l);
			}
			out.requiredMicros = requiredUs;
			out.allowedByMargin = (in.timeLeftMicros > requiredUs);
			if (!out.allowedByMargin)
				return out;
		}
		else
		{
			out.allowedByMargin = true;
		}
		out.motionShouldWalk = in.motionRunning && (in.requireMargin
			? VpQueueRules::ShouldTriggerArrivalMotionWalk(
				in.newestSeq, in.producerLastSubmitted, in.convertedReadyCount,
				in.lastArrivalWalkedSeq, in.lastArrivalWalkedReady)
			: (in.newestSeq > in.lastArrivalWalkedSeq || in.convertedReadyCount > in.lastArrivalWalkedReady));
		out.ledShouldWalk = in.ledWanted && (in.requireMargin
			? VpQueueRules::ShouldTriggerArrivalMotionWalk(
				in.newestSeq, 0u, in.convertedReadyCount,
				in.lastArrivalWalkedSeq, in.lastArrivalWalkedReady)
			: (in.newestSeq > in.lastArrivalWalkedSeq || in.convertedReadyCount > in.lastArrivalWalkedReady));
		out.shouldWalk = out.motionShouldWalk || out.ledShouldWalk;
		return out;
	}

	// BH1-6 / F1-02 / F4-03: collision-free two-word epoch key for arrival-walk EWMA state.
	// Replaces lossy bit-shift / & 0xFF packing so full 64-bit frameGeneration and subkey values
	// never alias across modes or lookahead depths.
	struct ArrivalWalkEwmaEpoch
	{
		uint64_t frameGen = 0;
		uint64_t subkey = 0;
		bool operator==(const ArrivalWalkEwmaEpoch& o) const noexcept
		{
			return frameGen == o.frameGen && subkey == o.subkey;
		}
		bool operator!=(const ArrivalWalkEwmaEpoch& o) const noexcept
		{
			return !(*this == o);
		}
	};

	inline ArrivalWalkEwmaEpoch MakeMotionWalkEpoch(uint64_t gen, uint64_t mode) noexcept
	{
		return ArrivalWalkEwmaEpoch{ gen, mode };
	}

	inline ArrivalWalkEwmaEpoch MakeLedWalkEpoch(uint64_t gen, uint64_t wantedFrames) noexcept
	{
		return ArrivalWalkEwmaEpoch{ gen, wantedFrames };
	}

	// BH1-6: bounded EWMA update for arrival-walk timing margin (alpha derived from
	// DelayBudget::kDesignDepth = 4). Resets on epoch (format/mode/depth) change and ignores
	// no-op walks (processedFrames == 0) and non-finite/negative samples.
	struct ArrivalWalkEwmaState
	{
		double ms = 0.0;
		bool valid = false;
		ArrivalWalkEwmaEpoch epoch{};
	};

	inline bool UpdateArrivalWalkEwma(
		ArrivalWalkEwmaState& state,
		ArrivalWalkEwmaEpoch epoch,
		size_t processedFrames,
		double sampleMs) noexcept
	{
		if (processedFrames == 0 || !std::isfinite(sampleMs) || sampleMs < 0.0)
			return false;
		constexpr double kAlpha = 1.0 / static_cast<double>(DelayBudget::kDesignDepth);
		if (!state.valid || state.epoch != epoch)
		{
			state.ms = sampleMs;
			state.epoch = epoch;
			state.valid = true;
			return true;
		}
		state.ms = state.ms + kAlpha * (sampleMs - state.ms);
		return true;
	}

	// D-S5 (F45): bounded cut-or-1s deferral gate for non-stall held-backlog drops.
	// Single timer owner (driftDropCutWaitStartQpc) when the timed delay hold is active; never blocks.
	struct HeldBacklogCutHideOutcome
	{
		size_t dropCount = 0;         // > 0 when ready to shed now (at scene cut or 1 s timeout)
		bool deferred = false;        // true when waiting non-blockingly for cut or timeout
		bool timedOut = false;        // true when waitSeconds >= kMaxCutHideWaitSeconds without a cut
		double waitedSeconds = 0.0;
	};

	inline HeldBacklogCutHideOutcome EvaluateHeldBacklogCutHide(
		bool freshTrigger,
		size_t freshMaxDrop,
		size_t queueDepth,
		size_t targetDepth,
		bool sceneCutDetected,
		bool qpcAvailable,
		int64_t nowQpc,
		int64_t qpcFrequency,
		int64_t& waitStartQpc)
	{
		HeldBacklogCutHideOutcome out;
		const size_t normalizedTarget = VpQueueRules::NormalizeDesiredDepth(targetDepth);
		const bool hasExcess = queueDepth > normalizedTarget;
		if (!hasExcess)
		{
			waitStartQpc = 0;
			return out;
		}
		size_t pendingDrop = 0;
		if (freshTrigger && freshMaxDrop > 0)
			pendingDrop = freshMaxDrop;
		else if (waitStartQpc > 0)
			pendingDrop = 1;
		else
			return out;

		if (!qpcAvailable || qpcFrequency <= 0 || nowQpc <= 0)
		{
			waitStartQpc = 0;
			out.dropCount = pendingDrop;
			return out;
		}
		if (waitStartQpc <= 0)
			waitStartQpc = nowQpc;
		const double waitSeconds = nowQpc > waitStartQpc
			? static_cast<double>(nowQpc - waitStartQpc) / static_cast<double>(qpcFrequency)
			: 0.0;
		out.waitedSeconds = waitSeconds;
		if (VpQueueRules::ShouldDeferDropForSceneCut(sceneCutDetected, waitSeconds))
		{
			out.deferred = true;
			return out;
		}
		waitStartQpc = 0;
		out.dropCount = pendingDrop;
		out.timedOut = !sceneCutDetected;
		return out;
	}

	// Blueprint 1 (IN-L1, IN-L3): derives the effective total-delay budget (ms) for a LatencyMode.
	//  - Original pathway: always 0 (ignores LatencyMode; bit-identical to Bill).
	//  - Standard: configured budget, or Vpv::QueueDefaults::kStandardDelayMs (250 ms) when unset (< 0 or !hasExplicitBudget).
	//  - AvrSafe: ceiling at Vpv::QueueDefaults::kAvrSafeDelayMs (200 ms; never a floor).
	//  - Games / Competitive: 0 (delay hold off; fixed 1-frame / 0-frame low-latency queue).
	inline int EffectiveBudgetMsForMode(
		VpSkeleton::Admission::LatencyMode mode,
		int configuredBudgetMs,
		bool originalPathway,
		bool hasExplicitBudget = false)
	{
		if (originalPathway)
			return 0;
		// A5 / F100: < 0 ALWAYS means unset (mode default); explicit 0 means off; > 0 means value.
		const bool explicitOff = (configuredBudgetMs == 0) && hasExplicitBudget;
		switch (mode)
		{
		case VpSkeleton::Admission::LatencyMode::Standard:
			if (explicitOff)
				return 0;
			return configuredBudgetMs > 0 ? configuredBudgetMs : Vpv::QueueDefaults::kStandardDelayMs;
		case VpSkeleton::Admission::LatencyMode::AvrSafe:
			// F8: AVR-safe ceiling is strictly <= kAvrSafeDelayMs (200 ms), never a floor.
			if (explicitOff)
				return 0;
			return configuredBudgetMs > 0
				? (std::min)(configuredBudgetMs, Vpv::QueueDefaults::kAvrSafeDelayMs)
				: Vpv::QueueDefaults::kAvrSafeDelayMs;
		case VpSkeleton::Admission::LatencyMode::Games:
		case VpSkeleton::Admission::LatencyMode::Competitive:
			return 0;
		}
		return 0;
	}

	struct Options
	{
		bool originalPathway = false;     // pipeline_original_pathway: budget off (ADR-0019)
		bool queueTimingFixes = true;     // queue_timing_fixes (H1 stale beyond target, M3 floor)
		bool lowLatency = false;          // R30: low-latency queue active (delay hold off; enables sustained excess shed)
		double cadenceLeadMs = 0.0;       // W23-DV-M1: locked pulldown FilmClock +cadenceLatenessMax shift (ms)
		// Blueprint 1 (IN-L1, IN-L3): explicit LatencyMode policy (Standard 250 ms, AvrSafe 200 ms ceiling,
		// Games 1-frame, Competitive 0-frame). Inactive until latencyModeActive or SetLatencyMode is set so
		// existing callers passing { original, fixes } keep exact legacy behavior.
		VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
		bool latencyModeActive = false;
	};

	class VpFixedBudgetPolicy final : public IQueueTimingPolicy
	{
	public:
		explicit VpFixedBudgetPolicy(const Options& options = Options()) { SetOptions(options); }
		// Any thread (the settings apply, or the host right before a call from the same sources it
		// read before the move); each option is read once per decision.
		void SetOptions(const Options& options)
		{
			m_originalPathway.store(options.originalPathway, std::memory_order_release);
			m_queueTimingFixes.store(options.queueTimingFixes, std::memory_order_release);
			m_lowLatency.store(options.lowLatency, std::memory_order_release);
			m_cadenceLeadMs.store(options.cadenceLeadMs > 0.0 ? options.cadenceLeadMs : 0.0, std::memory_order_release);
			m_latencyModePacked.store(PackLatencyMode(options.latencyModeActive, options.latencyMode), std::memory_order_release);
		}
		Options GetOptions() const
		{
			bool modeActive = false;
			const VpSkeleton::Admission::LatencyMode mode = UnpackLatencyMode(
				m_latencyModePacked.load(std::memory_order_acquire), modeActive);
			return Options{ m_originalPathway.load(std::memory_order_acquire),
				m_queueTimingFixes.load(std::memory_order_acquire),
				m_lowLatency.load(std::memory_order_acquire),
				m_cadenceLeadMs.load(std::memory_order_acquire),
				mode,
				modeActive };
		}

		// Blueprint 1 (IN-L1, IN-L3): explicitly selects a LatencyMode policy on VP-V pathway
		// (ignored automatically whenever originalPathway == true). Packed in one atomic to prevent tearing.
		void SetLatencyMode(VpSkeleton::Admission::LatencyMode mode)
		{
			m_latencyModePacked.store(PackLatencyMode(true, mode), std::memory_order_release);
		}
		void ClearLatencyMode()
		{
			m_latencyModePacked.store(0u, std::memory_order_release);
		}
		VpSkeleton::Admission::LatencyMode GetLatencyMode() const
		{
			bool active = false;
			return UnpackLatencyMode(m_latencyModePacked.load(std::memory_order_acquire), active);
		}
		bool LatencyModeActive() const
		{
			return m_latencyModePacked.load(std::memory_order_acquire) != 0u;
		}

		// S1 amendment (TD design (a)4/(b)6; RenderAhead::FloorPolicy::RaiseQueue): the look-ahead
		// floor may raise the queue target above the desired one (up to capacity). Default off:
		// QueueTarget is CombineQueueTarget exactly. Any thread. Set together with RenderAhead::Presenter::floorPolicy =
		// RaiseQueue (+ queueCapacity): the coupling test TheTwoRaiseQueueSwitchesAgreeOnTheRaisedQueue pins that both
		// give the same raised queue (P6-rest audit S1).
		void SetRaiseQueueForAnalysis(bool raise) { m_raiseQueueForAnalysis.store(raise, std::memory_order_release); }
		bool RaiseQueueForAnalysis() const { return m_raiseQueueForAnalysis.load(std::memory_order_acquire); }

		Kind GetKind() const override { return Kind::External; }
		const char* Name() const override
		{
			if (m_originalPathway.load(std::memory_order_acquire))
				return "vp (original pathway)";
			bool active = false;
			const VpSkeleton::Admission::LatencyMode mode = UnpackLatencyMode(
				m_latencyModePacked.load(std::memory_order_acquire), active);
			if (active)
			{
				switch (mode)
				{
				case VpSkeleton::Admission::LatencyMode::AvrSafe: return "vp fixed delay (AVR-safe)";
				case VpSkeleton::Admission::LatencyMode::Games: return "vp low latency (games)";
				case VpSkeleton::Admission::LatencyMode::Competitive: return "vp low latency (competitive)";
				case VpSkeleton::Admission::LatencyMode::Standard: break;
				}
			}
			return "vp fixed delay";
		}

		// Bodies in VpFixedBudgetPolicy.cpp (VideoProcessor-Lib).
		HoldPlan PlanHold(const HoldContext& c) const override;
		size_t QueueTarget(const TargetContext& c) const override;
		int64_t TicksUntilDue(const DueContext& c) const override;
		BacklogDecision EvaluateBacklog(const BacklogContext& c, BacklogRunState& run) const override;

		// Explicit LatencyMode query helpers (zero mutation; respects originalPathway).
		HoldPlan PlanHoldForMode(const HoldContext& c, VpSkeleton::Admission::LatencyMode mode) const;
		size_t QueueTargetForMode(const TargetContext& c, VpSkeleton::Admission::LatencyMode mode) const;

	private:
		static uint8_t PackLatencyMode(bool active, VpSkeleton::Admission::LatencyMode mode)
		{
			return active ? static_cast<uint8_t>(static_cast<uint8_t>(mode) + 1u) : 0u;
		}
		static VpSkeleton::Admission::LatencyMode UnpackLatencyMode(uint8_t packed, bool& active)
		{
			if (packed == 0u)
			{
				active = false;
				return VpSkeleton::Admission::LatencyMode::Standard;
			}
			active = true;
			return static_cast<VpSkeleton::Admission::LatencyMode>(packed - 1u);
		}

		HoldPlan PlanHoldImpl(const HoldContext& c, bool modeActive, VpSkeleton::Admission::LatencyMode mode) const;
		size_t QueueTargetImpl(const TargetContext& c, bool modeActive, VpSkeleton::Admission::LatencyMode mode) const;

		std::atomic<bool> m_originalPathway{ false };
		std::atomic<bool> m_queueTimingFixes{ true };
		std::atomic<bool> m_lowLatency{ false };
		std::atomic<bool> m_raiseQueueForAnalysis{ false };
		std::atomic<double> m_cadenceLeadMs{ 0.0 };
		std::atomic<uint8_t> m_latencyModePacked{ 0u };
	};

	// The either/or selection (owner 2026-10-24): queue_policy = vp (default) | upstream. The
	// Original pathway selects upstream once the separate hand-over commit lands; until then it is
	// served by VpFixedBudgetPolicy with Options::originalPathway (today's exact decisions).
	enum class Selection { Vp, Upstream };

	inline Selection Select(bool upstreamRequested, bool originalPathway, bool originalUsesUpstream)
	{
		if (upstreamRequested)
			return Selection::Upstream;
		return originalPathway && originalUsesUpstream ? Selection::Upstream : Selection::Vp;
	}

	inline const char* SelectionName(Selection s) { return s == Selection::Upstream ? "upstream" : "vp"; }
}
