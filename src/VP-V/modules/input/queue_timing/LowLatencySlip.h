// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Blueprint 1 (Wave A T-A3; 115:INPUT 19, CR:IN-L11, Rule 4):
// Immediate counted drop/repeat slip policy for low-latency presentation (Games & Competitive).
//
// In low latency, a clock-drift slip is NEVER deferred to a scene cut: whenever cumulative
// source-clock phase drift reaches the exact half-refresh rounding boundary (+/- 0.5 * T_disp,
// where nearest-vsync quantization flips to the adjacent refresh), the policy emits an immediate
// Drop (source faster than display) or Repeat (source slower than display), increments monotonic
// counters, and exposes visible FallbackCatalog & Ctrl+I diagnostics.
//
// Pure C++14/17 header-only; no Windows headers; zero hard-coded frame/refresh rates (CR:CF-U1).

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>

namespace VpQueueTiming
{
namespace LowLatency
{
	// Derived half-refresh quantization boundary (Rule 1: elementary dimensionless ratio 1/2).
	// Nearest-vsync rounding flips at exactly +/- 0.5 * T_disp; never an arbitrary constant.
	constexpr double kHalfRefreshBoundary = 0.5;

	// Owner-approved low-latency queue depths (OD:344; CR:IN-L3).
	constexpr size_t kCompetitiveQueueDepth = 0;
	constexpr size_t kGamesQueueDepth = 1;

	// Derived integer-range ceiling for std::llround / uint32_t slip counts (prevents FP-to-int UB and wraparound).
	constexpr double kMaxSafeSlipSteps = static_cast<double>((std::numeric_limits<int32_t>::max)());

	// Stable FallbackCatalog identifiers (Blueprint 1 s1.1 / Rule 4).
	constexpr const char* kSlipFallbackId = "low_latency_slip";
	constexpr const char* kModeFallbackId = "low_latency_mode";

	inline uint32_t SaturateToUint32(uint64_t value)
	{
		const uint64_t limit = static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)());
		return value > limit ? (std::numeric_limits<uint32_t>::max)() : static_cast<uint32_t>(value);
	}

	inline uint32_t SaturateToUint32(int64_t value)
	{
		if (value <= 0)
			return 0u;
		return SaturateToUint32(static_cast<uint64_t>(value));
	}

	enum class SlipAction : uint8_t
	{
		None = 0,
		Drop,       // Immediate drop: source outran display by >= 0.5 * T_disp (or queue exceeded target)
		Repeat,     // Immediate repeat: display outran source by >= 0.5 * T_disp
	};

	enum class SlipReason : uint8_t
	{
		None = 0,
		SourceFasterThanDisplay,   // Cumulative drift <= -0.5 * T_disp
		SourceSlowerThanDisplay,   // Cumulative drift >= +0.5 * T_disp
		QueueDepthExceeded,        // Queue depth exceeded low-latency target (0 competitive / 1 games)
	};

	inline const char* SlipActionName(SlipAction action)
	{
		switch (action)
		{
		case SlipAction::None: return "none";
		case SlipAction::Drop: return "drop";
		case SlipAction::Repeat: return "repeat";
		}
		return "?";
	}

	inline const char* SlipReasonName(SlipReason reason)
	{
		switch (reason)
		{
		case SlipReason::None: return "none";
		case SlipReason::SourceFasterThanDisplay: return "source faster than display";
		case SlipReason::SourceSlowerThanDisplay: return "source slower than display";
		case SlipReason::QueueDepthExceeded: return "queue depth exceeded low-latency target";
		}
		return "?";
	}

	struct SlipEvent
	{
		SlipAction action = SlipAction::None;
		SlipReason reason = SlipReason::None;
		uint32_t count = 0;                 // Frames dropped or repeated on this event (0 when None)
		double phaseErrorRefreshes = 0.0;   // Signed cumulative drift / T_disp prior to snapping
		bool deferredForCut = false;        // Invariant: ALWAYS false (zero cut-aligned deferral, 115:INPUT 19)
	};

	struct SlipCounters
	{
		uint64_t drops = 0;
		uint64_t repeats = 0;
		uint64_t totalSlips = 0;            // Monotonic count of slipped frames (drops + repeats)
		uint64_t slipEvents = 0;            // Monotonic count of discrete events with action != None
		uint64_t framesEvaluated = 0;
		SlipAction lastAction = SlipAction::None;
		SlipReason lastReason = SlipReason::None;
		uint64_t lastSlipFrameIndex = 0;    // 1-based framesEvaluated of most recent slip (0 if none)
	};

	// Builds a concise human-readable reason string for FallbackCatalog / Ctrl+I.
	inline std::string FormatSlipReason(const SlipCounters& c)
	{
		char buf[256] = {};
		std::snprintf(
			buf,
			sizeof(buf),
			"low-latency drift slip: %llu dropped, %llu repeated (last: %s - %s; immediate, no cut deferral)",
			static_cast<unsigned long long>(c.drops),
			static_cast<unsigned long long>(c.repeats),
			SlipActionName(c.lastAction),
			SlipReasonName(c.lastReason));
		return std::string(buf);
	}

	// FallbackCatalog decision for "low_latency_slip": released while 0 slips, engaged immediately once any slip occurs.
	inline FallbackCatalog::Decision SlipFallbackDecision(const SlipCounters& c)
	{
		if (c.totalSlips == 0)
			return FallbackCatalog::Released(kSlipFallbackId);
		return FallbackCatalog::Engaged(kSlipFallbackId, FormatSlipReason(c));
	}

	// FallbackCatalog decision for "low_latency_mode": surfaces active depth & disabled features in Games / Competitive.
	inline FallbackCatalog::Decision ModeFallbackDecision(
		VpSkeleton::Admission::LatencyMode mode,
		bool hiccupDisabled,
		bool tdDisabled,
		bool motionDisabled)
	{
		if (mode == VpSkeleton::Admission::LatencyMode::Competitive)
		{
			std::string why = "competitive low latency (0-frame queue";
			if (motionDisabled)
				why += ", motion-free";
			if (tdDisabled)
				why += ", zero TD products";
			if (hiccupDisabled)
				why += ", hiccup repair off";
			why += ", immediate drift slip)";
			return FallbackCatalog::Engaged(kModeFallbackId, why);
		}
		if (mode == VpSkeleton::Admission::LatencyMode::Games)
		{
			std::string why = "games low latency (1-frame queue";
			if (hiccupDisabled)
				why += ", hiccup repair off";
			why += tdDisabled ? ", TD off" : ", TD backward-only";
			why += ", immediate drift slip)";
			return FallbackCatalog::Engaged(kModeFallbackId, why);
		}
		return FallbackCatalog::Released(kModeFallbackId);
	}

	// Single-line Ctrl+I diagnostic summary for low-latency mode, slip counters, and current phase residual.
	inline std::string FormatCtrlILine(
		VpSkeleton::Admission::LatencyMode mode,
		const SlipCounters& c,
		double phaseResidualRefreshes)
	{
		const size_t targetDepth = (mode == VpSkeleton::Admission::LatencyMode::Competitive)
			? kCompetitiveQueueDepth
			: (mode == VpSkeleton::Admission::LatencyMode::Games ? kGamesQueueDepth : 0);
		const double safePhase = std::isfinite(phaseResidualRefreshes) ? phaseResidualRefreshes : 0.0;
		char buf[256] = {};
		std::snprintf(
			buf,
			sizeof(buf),
			"Low latency (%s, target %zu): slips %llu drop / %llu repeat (phase %+.3f T_disp; immediate)",
			VpSkeleton::Admission::LatencyModeName(mode),
			targetDepth,
			static_cast<unsigned long long>(c.drops),
			static_cast<unsigned long long>(c.repeats),
			safePhase);
		return std::string(buf);
	}

	// Immediate counted drop/repeat slip policy (zero cut-aligned deferral).
	class SlipPolicy
	{
	public:
		void Reset()
		{
			counters_ = SlipCounters{};
		}

		// Evaluates cumulative drift (in seconds) against the exact +/- 0.5 * T_disp boundary.
		// Positive driftSeconds (source slower than display) -> immediate Repeat.
		// Negative driftSeconds (source faster than display) -> immediate Drop.
		SlipEvent EvaluateDrift(double driftSeconds, double displayPeriodSeconds)
		{
			SlipEvent ev;
			ev.deferredForCut = false;
			if (!std::isfinite(driftSeconds) || !std::isfinite(displayPeriodSeconds) || !(displayPeriodSeconds > 0.0))
				return ev;

			const double driftRefreshes = driftSeconds / displayPeriodSeconds;
			if (!std::isfinite(driftRefreshes))
				return ev;

			ev.phaseErrorRefreshes = driftRefreshes;
			const double absRefreshes = std::fabs(driftRefreshes);
			if (absRefreshes >= kHalfRefreshBoundary)
			{
				uint32_t count = 1u;
				if (absRefreshes >= kMaxSafeSlipSteps)
				{
					count = static_cast<uint32_t>((std::numeric_limits<int32_t>::max)());
				}
				else
				{
					const int64_t steps = static_cast<int64_t>(std::llround(absRefreshes));
					count = steps > 0 ? SaturateToUint32(steps) : 1u;
				}
				if (driftRefreshes > 0.0)
					return Record(SlipAction::Repeat, SlipReason::SourceSlowerThanDisplay, count, driftRefreshes);
				return Record(SlipAction::Drop, SlipReason::SourceFasterThanDisplay, count, driftRefreshes);
			}
			NoteFrameEvaluated();
			return ev;
		}

		// Evaluates immediate excess-depth drop for low-latency queue targets (0 Competitive, 1 Games).
		// Does not increment framesEvaluated so callers running both EvaluateDrift / ScheduleFrame and
		// EvaluateQueueExcess on the same frame never double-count framesEvaluated.
		SlipEvent EvaluateQueueExcess(size_t currentQueueDepth, size_t targetQueueDepth)
		{
			SlipEvent ev;
			ev.deferredForCut = false;
			if (currentQueueDepth > targetQueueDepth)
			{
				const uint32_t count = SaturateToUint32(static_cast<uint64_t>(currentQueueDepth - targetQueueDepth));
				return RecordSlipOnly(SlipAction::Drop, SlipReason::QueueDepthExceeded, count, 0.0);
			}
			return ev;
		}

		// Records a per-frame slip decision produced by LowLatencyScheduler (always immediate, never cut-deferred).
		SlipEvent Record(SlipAction action, SlipReason reason, uint32_t count, double phaseErrorRefreshes)
		{
			++counters_.framesEvaluated;
			return RecordSlipOnly(action, reason, count, phaseErrorRefreshes);
		}

		void NoteFrameEvaluated()
		{
			++counters_.framesEvaluated;
		}

		const SlipCounters& Counters() const { return counters_; }
		FallbackCatalog::Decision FallbackDecision() const { return SlipFallbackDecision(counters_); }
		std::string CtrlILine(VpSkeleton::Admission::LatencyMode mode, double phaseResidualRefreshes) const
		{
			return FormatCtrlILine(mode, counters_, phaseResidualRefreshes);
		}

	private:
		SlipEvent RecordSlipOnly(SlipAction action, SlipReason reason, uint32_t count, double phaseErrorRefreshes)
		{
			SlipEvent ev;
			ev.deferredForCut = false;
			ev.phaseErrorRefreshes = std::isfinite(phaseErrorRefreshes) ? phaseErrorRefreshes : 0.0;
			if (action == SlipAction::None || count == 0)
				return ev;

			ev.action = action;
			ev.reason = reason;
			ev.count = count;
			if (action == SlipAction::Drop)
				counters_.drops += count;
			else if (action == SlipAction::Repeat)
				counters_.repeats += count;
			counters_.totalSlips = counters_.drops + counters_.repeats;
			++counters_.slipEvents;
			counters_.lastAction = action;
			counters_.lastReason = reason;
			counters_.lastSlipFrameIndex = counters_.framesEvaluated;
			return ev;
		}

		SlipCounters counters_;
	};
}
}
