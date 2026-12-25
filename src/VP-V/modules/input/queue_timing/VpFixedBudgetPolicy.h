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
#include <cstdint>
#include <cstdio>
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

	// Blueprint 1 (IN-L1, IN-L3): derives the effective total-delay budget (ms) for a LatencyMode.
	//  - Original pathway: always 0 (ignores LatencyMode; bit-identical to Bill).
	//  - Standard: configured budget, or Vpv::QueueDefaults::kStandardDelayMs (250 ms) when unset.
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
		switch (mode)
		{
		case VpSkeleton::Admission::LatencyMode::Standard:
			// F100: separate explicit "off" (0 ms) from "not set" so "By frames" / "Off" disables the hold.
			if (hasExplicitBudget && configuredBudgetMs <= 0)
				return 0;
			return configuredBudgetMs > 0 ? configuredBudgetMs : Vpv::QueueDefaults::kStandardDelayMs;
		case VpSkeleton::Admission::LatencyMode::AvrSafe:
			// F8: AVR-safe ceiling is strictly <= kAvrSafeDelayMs (200 ms), never a floor.
			if (hasExplicitBudget && configuredBudgetMs <= 0)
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
