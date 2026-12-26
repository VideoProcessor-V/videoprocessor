// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// repair.grain_split / GrainTierPolicy: tier selector and automatic overload step-down ladder for live
// multi-frame grain separation (OD:722 / OD:734 / OD:735 / OD:737; SR:1-2; CR:RP-R12/R13/R14).
//
// Contract (every constant derived from owner decisions or OverloadOrder.h; zero arbitrary magic numbers):
//   - User modes (GrainSeparationMode): Auto, Full (12 = 8 back + 4 ahead), Lean (8), Minimal (6), Off (0).
//     Default on initial landing is Off (single-frame unit-4 law, zero extra GPU work) until cost-proof sign-off.
//   - Active tiers (ActiveGrainTier): Off (0), Minimal (6), Lean (8), Full (12).
//   - Automatic step-down ladder in Auto mode (OD:737):
//       * Down-step trigger: measuredGpuMs > stepdownShare * sourcePeriodMs (default stepdownShare = 0.12,
//         from GrainLevel::kBudgetStepDown) sustained for kGrainTierDownAfterMs = VpSkeleton::kOverloadDownAfterMs
//         (2000.0 ms, OverloadOrder.h:38). Steps one tier down per sustained window: Full(12) -> Lean(8) -> Minimal(6) -> Off(0).
//       * Up-step return trigger: measuredGpuMs < (stepdownShare * (10.0 / 12.0)) * sourcePeriodMs (10% at 12% default)
//         sustained for kGrainTierUpCalmMs = 10000.0 ms (OD:737: "return <10% for 10 s"). Steps one tier up per calm window.
//       * Deadband [10%, 12%] (scaled with stepdownShare): holds current tier and resets both hysteresis timers so load
//         hovering between return and step-down thresholds never oscillates.
//   - Queue-depth & low-latency clamp (OD:722 / OD:737):
//       * Full (8+4): clamps ahead count to min(4, effectiveQueueAhead) with visible clamp notice; low latency clamps to 8+0.
//       * Lean (8): 6 back + 2 ahead when effectiveQueueAhead >= 2, else 8 back + 0 ahead with visible clamp notice.
//       * Minimal (6): 6 back + 0 ahead (backward-only).
//       * Off (0): 0 back + 0 ahead (single-frame unit-4 law bit-for-bit).
//   - Visibility (Rule 4): every automatic step-down, FillOff (e.g. heavy load on high-rate source), queue-depth clamp,
//     and disabled C8 repeat gate produces an explicit FallbackCatalog::Decision and human-readable status line.
//   - Original pathway: always forces Off with zero fallback engagement.
//
// Header-only, pure C++14/17, no Windows headers, no GPU headers, deterministic.

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainSeparationMode.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace GrainLevel
{
	// GrainSeparationMode and Token(GrainSeparationMode) live in GrainSeparationMode.h.

	// Active runtime neighbour tier (enumerator value = nominal neighbour budget K; OD:737).
	enum class ActiveGrainTier : uint8_t
	{
		Off = 0,
		Minimal = 6,
		Lean = 8,
		Full = 12
	};

	// Derived contract constants (Rule 1 — zero invented magic constants).
	constexpr double kDefaultStepdownShare = kBudgetStepDown;                      // 0.12 (12% of measured source period, OD:737)
	constexpr double kReturnToStepdownRatio = 10.0 / 12.0;                         // 10% return at 12% step-down (OD:737)
	constexpr double kStepdownShareMin = 0.01;                                     // 1% lower domain bound
	constexpr double kStepdownShareMax = 0.50;                                     // 50% upper domain bound (half a source period)
	constexpr double kGrainTierDownAfterMs = VpSkeleton::kOverloadDownAfterMs;     // 2000.0 ms sustained overload (OverloadOrder.h:38)
	constexpr double kGrainTierUpCalmMs = 10000.0;                                 // 10000.0 ms sustained calm return (OD:737)
	// Anti-spam notice re-arm calm interval: two full down+up hover cycles at Full (mirrors OverloadOrder.h:45).
	constexpr double kGrainTierNoticeCalmMs = 2.0 * (kGrainTierDownAfterMs + kGrainTierUpCalmMs);
	// S6: binary exponential backoff cap for repeated failed Off -> Minimal probes (10s * 2^5 = 320s).
	constexpr int kGrainTierMaxOffBackoffPow = 5;

	// FallbackCatalog identifiers (Rule 4 — every degradation is visible by name).
	constexpr const char* kStepdownFallbackId = "grain_separation_stepdown";
	constexpr const char* kQueueClampFallbackId = "grain_separation_queue_clamp";
	constexpr const char* kRepeatGateOffFallbackId = "grain_sep_repeat_gate";

	inline const char* Token(ActiveGrainTier t)
	{
		switch (t)
		{
		case ActiveGrainTier::Full: return "full";
		case ActiveGrainTier::Lean: return "lean";
		case ActiveGrainTier::Minimal: return "minimal";
		case ActiveGrainTier::Off: return "off";
		}
		return "off";
	}

	inline int NominalNeighbours(ActiveGrainTier t)
	{
		return static_cast<int>(t);
	}

	inline ActiveGrainTier TierForFixedMode(GrainSeparationMode m)
	{
		switch (m)
		{
		case GrainSeparationMode::Full: return ActiveGrainTier::Full;
		case GrainSeparationMode::Lean: return ActiveGrainTier::Lean;
		case GrainSeparationMode::Minimal: return ActiveGrainTier::Minimal;
		case GrainSeparationMode::Off: return ActiveGrainTier::Off;
		case GrainSeparationMode::Auto: return ActiveGrainTier::Full;
		}
		return ActiveGrainTier::Off;
	}

	inline ActiveGrainTier StepTierDown(ActiveGrainTier t)
	{
		switch (t)
		{
		case ActiveGrainTier::Full: return ActiveGrainTier::Lean;
		case ActiveGrainTier::Lean: return ActiveGrainTier::Minimal;
		case ActiveGrainTier::Minimal: return ActiveGrainTier::Off;
		case ActiveGrainTier::Off: return ActiveGrainTier::Off;
		}
		return ActiveGrainTier::Off;
	}

	inline ActiveGrainTier StepTierUp(ActiveGrainTier t)
	{
		switch (t)
		{
		case ActiveGrainTier::Off: return ActiveGrainTier::Minimal;
		case ActiveGrainTier::Minimal: return ActiveGrainTier::Lean;
		case ActiveGrainTier::Lean: return ActiveGrainTier::Full;
		case ActiveGrainTier::Full: return ActiveGrainTier::Full;
		}
		return ActiveGrainTier::Full;
	}

	// Clamp step-down share to its valid domain [1%, 50%], falling back to 12% on non-finite input.
	inline double ClampStepdownShare(double share)
	{
		if (!std::isfinite(share) || !(share > 0.0))
			return kDefaultStepdownShare;
		return (std::max)(kStepdownShareMin, (std::min)(kStepdownShareMax, share));
	}

	// Return threshold share derived proportionally from stepdownShare (10/12 -> 10% at default 12%).
	inline double ReturnShareFor(double stepdownShare)
	{
		return ClampStepdownShare(stepdownShare) * kReturnToStepdownRatio;
	}

	// Parse grain_separation (auto|full|lean|minimal|off). Unknown text falls back visibly to off.
	inline bool ParseGrainSeparationMode(const std::string& raw, GrainSeparationMode& mode, std::string& problem)
	{
		problem.clear();
		const std::string v = LowerTrim(raw);
		if (v == "auto") { mode = GrainSeparationMode::Auto; return true; }
		if (v == "full" || v == "8+4") { mode = GrainSeparationMode::Full; return true; }
		if (v == "lean" || v == "8") { mode = GrainSeparationMode::Lean; return true; }
		if (v == "minimal" || v == "6") { mode = GrainSeparationMode::Minimal; return true; }
		if (v == "off") { mode = GrainSeparationMode::Off; return true; }
		problem = "grain_separation '" + raw + "' is not valid (auto|full|lean|minimal|off); kept off";
		mode = GrainSeparationMode::Off;
		return false;
	}

	// Parse grain_separation_stepdown_share (percent in [1.0, 50.0], default 12.0 -> 0.12 share).
	inline bool ParseStepdownSharePercent(const std::string& raw, double& shareOut, std::string& problem)
	{
		problem.clear();
		const std::string v = LowerTrim(raw);
		char* end = nullptr;
		const double pct = v.empty() ? 0.0 : std::strtod(v.c_str(), &end);
		const double minPct = kStepdownShareMin * 100.0;
		const double maxPct = kStepdownShareMax * 100.0;
		if (!v.empty() && end && *end == '\0' && std::isfinite(pct) && pct >= minPct && pct <= maxPct)
		{
			shareOut = pct / 100.0;
			return true;
		}
		problem = "grain_separation_stepdown_share '" + raw + "' is not in 1-50%; kept 12%";
		shareOut = kDefaultStepdownShare;
		return false;
	}

	// Visible FallbackCatalog decision when the C8 repeat gate is explicitly switched off (CR:RP-R13).
	inline FallbackCatalog::Decision GrainSepRepeatGateOff(bool keyOff)
	{
		if (!keyOff)
			return FallbackCatalog::Released(kRepeatGateOffFallbackId);
		return FallbackCatalog::Engaged(kRepeatGateOffFallbackId,
			"grain separation repeat gate: off (repeated neighbour frames are not filtered)");
	}

	// Plain-English reason for the active F34 dynamic look-ahead window (Ctrl+I & telemetry).
	enum class LookaheadReason : uint8_t
	{
		Off = 0,
		FullWindow = 1,
		DelayBudget = 2,
		Load = 3,
		LowLatency = 4,
		QueueDepth = 5,
		VectorsMissing = 6,
		PictureNotKept = 7,
		Memory = 8,
		NeighboursFiltered = 9
	};

	// F34 S3: diagnostic tally of why requested neighbours were unavailable, so Ctrl+I never reports "full window"
	// when fewer neighbours were actually used than wanted.
	struct NeighbourMissCounts
	{
		int missingVectors = 0;
		int pictureNotKept = 0;
		int memory = 0;
		int filtered = 0;

		bool Any() const { return missingVectors > 0 || pictureNotKept > 0 || memory > 0 || filtered > 0; }
	};

	// Dynamic F34 look-ahead inputs (Owner 2026-12-25: nothing may assume 200 or 250 ms,
	// a fixed frame count, or a fixed rate; ahead is derived from live delay, rates, and measured prep cost).
	struct DynamicLookaheadInput
	{
		double delayBudgetMs = 0.0;              // configured total delay budget in ms (0 = frame-count mode)
		double sourceHz = 0.0;                   // measured source / film rate (Hz)
		double displayHz = 0.0;                  // measured display refresh rate (Hz)
		double signalHz = 0.0;                   // measured input signal rate for capture transfer (0 = none)
		int swapchainFrames = DelayBudget::kSwapchainFrames;
		int displayPhaseRefreshes = 1;
		double processingMs = DelayBudget::kProcessingAllowanceMs;
		double renderAheadMs = 0.0;
		double cadenceLeadMs = 0.0;
		double conversionMs = 0.0;               // measured per-frame CPU conversion time (ms; Audit C S3)
		double uploadMs = 0.0;                   // measured per-frame upload time (ms)
		double motionMs = 0.0;                   // measured per-pair motion estimation time (ms)
		double fixedCostsMsOverride = -1.0;      // >= 0: use live QueueHold::fixedMs directly (exact parity with render-ahead/pulldown)
		int queueAhead = 4;                      // live available look-ahead slots in queue
		int targetAhead = 4;                     // reader's target ahead count (4 for F34 8+4; <= kAheadCeiling)
		bool lowLatency = false;                 // Games / Competitive -> backward-only (0 ahead)
	};

	struct DynamicLookaheadResult
	{
		int ahead = 0;                           // available ahead frames in [0, targetAhead] (e.g. 4, 3, 2, 1, 0)
		int targetAhead = 4;
		int delayFitAhead = 0;                   // whole ahead frames that fit inside delayBudgetMs - fixedMs - prepMs
		double fixedMs = 0.0;
		double holdMs = 0.0;
		double prepMs = 0.0;
		LookaheadReason reason = LookaheadReason::Off;
	};

	// Pure physics derivation of how many ahead frames (0..targetAhead, e.g. 4, 3, 2, 1, 0) are actually
	// available with vectors ready before frame N renders:
	//   k * periodMs + uploadMs + motionMs <= delayBudgetMs - FixedCostsMs(...)
	// Bounded above by targetAhead (capped to VpSkeleton::kAheadCeiling) and live queueAhead.
	inline DynamicLookaheadResult ComputeAvailableAhead(const DynamicLookaheadInput& in)
	{
		DynamicLookaheadResult r;
		const int ceiling = static_cast<int>(VpSkeleton::kAheadCeiling);
		r.targetAhead = (std::max)(0, (std::min)(ceiling, in.targetAhead));
		if (r.targetAhead == 0)
		{
			r.ahead = 0;
			r.reason = LookaheadReason::FullWindow;
			return r;
		}
		if (in.lowLatency)
		{
			r.ahead = 0;
			r.reason = LookaheadReason::LowLatency;
			return r;
		}
		const int queueBound = (std::max)(0, (std::min)(r.targetAhead, in.queueAhead));
		const bool hasDelay = std::isfinite(in.delayBudgetMs) && in.delayBudgetMs > 0.0
			&& std::isfinite(in.sourceHz) && in.sourceHz > 0.0;
		if (!hasDelay)
		{
			r.ahead = queueBound;
			r.delayFitAhead = queueBound;
			r.reason = (r.ahead >= r.targetAhead) ? LookaheadReason::FullWindow : LookaheadReason::QueueDepth;
			return r;
		}

		if (std::isfinite(in.fixedCostsMsOverride) && in.fixedCostsMsOverride >= 0.0)
		{
			r.fixedMs = in.fixedCostsMsOverride;
		}
		else
		{
			DelayBudget::Inputs dbi;
			dbi.budgetMs = in.delayBudgetMs;
			dbi.sourceFps = in.sourceHz;
			dbi.refreshHz = (std::isfinite(in.displayHz) && in.displayHz > 0.0) ? in.displayHz : in.sourceHz;
			dbi.swapchainFrames = in.swapchainFrames;
			dbi.displayPhaseRefreshes = in.displayPhaseRefreshes;
			dbi.processingMs = (std::isfinite(in.processingMs) && in.processingMs >= 0.0) ? in.processingMs : 0.0;
			dbi.renderAheadMs = (std::isfinite(in.renderAheadMs) && in.renderAheadMs >= 0.0) ? in.renderAheadMs : 0.0;
			dbi.cadenceLeadMs = (std::isfinite(in.cadenceLeadMs) && in.cadenceLeadMs >= 0.0) ? in.cadenceLeadMs : 0.0;
			dbi.captureTransferMs = (std::isfinite(in.signalHz) && in.signalHz > 0.0) ? (1000.0 / in.signalHz) : 0.0;
			r.fixedMs = DelayBudget::FixedCostsMs(dbi);
		}
		r.holdMs = (std::max)(0.0, in.delayBudgetMs - r.fixedMs);
		const double convMs = (std::isfinite(in.conversionMs) && in.conversionMs > 0.0) ? in.conversionMs : 0.0;
		const double upMs = (std::isfinite(in.uploadMs) && in.uploadMs > 0.0) ? in.uploadMs : 0.0;
		const double moMs = (std::isfinite(in.motionMs) && in.motionMs > 0.0) ? in.motionMs : 0.0;
		r.prepMs = convMs + upMs + moMs;
		const double periodMs = 1000.0 / in.sourceHz;
		const double usableMs = r.holdMs - r.prepMs;
		int fit = 0;
		if (usableMs > 0.0 && periodMs > 0.0)
		{
			const double raw = std::floor(usableMs / periodMs + DelayBudget::kExactFitTolerance);
			if (raw > 0.0)
				fit = raw >= static_cast<double>(r.targetAhead) ? r.targetAhead : static_cast<int>(raw);
		}
		r.delayFitAhead = fit;
		r.ahead = (std::min)(fit, queueBound);
		if (r.ahead >= r.targetAhead)
			r.reason = LookaheadReason::FullWindow;
		else if (fit <= queueBound)
			r.reason = LookaheadReason::DelayBudget;
		else
			r.reason = LookaheadReason::QueueDepth;
		return r;
	}

	// Plain-English Ctrl+I window line, e.g. "grain 8+3: delay 250 ms" / "grain 8+4: full window" / "grain 8+2: load".
	inline std::string FormatCtrlIWindowLine(int back, int ahead, LookaheadReason reason, double delayBudgetMs)
	{
		if (back <= 0 && ahead <= 0)
			return "grain off";
		char buf[128];
		switch (reason)
		{
		case LookaheadReason::FullWindow:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: full window", back, ahead);
			return std::string(buf);
		case LookaheadReason::DelayBudget:
			if (std::isfinite(delayBudgetMs) && delayBudgetMs > 0.0)
				std::snprintf(buf, sizeof(buf), "grain %d+%d: delay %ld ms", back, ahead, std::lround(delayBudgetMs));
			else
				std::snprintf(buf, sizeof(buf), "grain %d+%d: delay", back, ahead);
			return std::string(buf);
		case LookaheadReason::Load:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: load", back, ahead);
			return std::string(buf);
		case LookaheadReason::LowLatency:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: low latency", back, ahead);
			return std::string(buf);
		case LookaheadReason::QueueDepth:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: queue depth", back, ahead);
			return std::string(buf);
		case LookaheadReason::VectorsMissing:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: vectors missing", back, ahead);
			return std::string(buf);
		case LookaheadReason::PictureNotKept:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: picture not kept", back, ahead);
			return std::string(buf);
		case LookaheadReason::Memory:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: memory", back, ahead);
			return std::string(buf);
		case LookaheadReason::NeighboursFiltered:
			std::snprintf(buf, sizeof(buf), "grain %d+%d: neighbours filtered", back, ahead);
			return std::string(buf);
		case LookaheadReason::Off:
		default:
			return "grain off";
		}
	}

	// Resolved neighbour window for a given active tier, queue look-ahead depth, and low-latency state.
	struct ResolvedWindow
	{
		int back = 0;
		int ahead = 0;
		int nominalBack = 0;
		int nominalAhead = 0;
		bool aheadClamped = false;
		LookaheadReason reason = LookaheadReason::Off;
		double delayBudgetMs = 0.0;
		std::string clampReason;

		int Total() const { return back + ahead; }
		Window ToWindow() const
		{
			Window w;
			w.back = back;
			w.ahead = ahead;
			return w;
		}
	};

	// Dynamic queue-depth & low-latency clamp (OD:722 / OD:737 / Audit B S2):
	//   Full (8+4):    lowLatency -> 10 back + 0 ahead; else back = 8, ahead = min(4, effAhead).
	//   Lean (8):      6 back + 2 ahead when effAhead >= 2, else 8 back + 0 ahead.
	//   Minimal (6):   6 back + 0 ahead.
	//   Off (0):       0 back + 0 ahead.
	inline ResolvedWindow ResolveWindow(ActiveGrainTier tier, int queueAhead, bool lowLatency)
	{
		ResolvedWindow w;
		const int effAhead = lowLatency ? 0 : (std::max)(0, queueAhead);
		switch (tier)
		{
		case ActiveGrainTier::Full:
			w.nominalBack = 8;
			w.nominalAhead = 4;
			w.back = lowLatency ? 10 : 8;
			w.ahead = (std::min)(4, effAhead);
			w.reason = (w.ahead >= w.nominalAhead)
				? LookaheadReason::FullWindow
				: (lowLatency ? LookaheadReason::LowLatency : LookaheadReason::QueueDepth);
			if (w.ahead < w.nominalAhead)
			{
				w.aheadClamped = true;
				w.clampReason = "grain separation: Full window clamped from 8+4 to " + std::to_string(w.back) + "+" + std::to_string(w.ahead) +
					(lowLatency ? " (low latency: backward-only)" : " (queue ahead " + std::to_string(effAhead) + " < 4)");
			}
			break;
		case ActiveGrainTier::Lean:
			w.nominalBack = 6;
			w.nominalAhead = 2;
			if (effAhead >= 2)
			{
				w.back = 6;
				w.ahead = 2;
				w.reason = LookaheadReason::FullWindow;
			}
			else
			{
				w.back = 8;
				w.ahead = 0;
				w.aheadClamped = true;
				w.reason = lowLatency ? LookaheadReason::LowLatency : LookaheadReason::QueueDepth;
				w.clampReason = "grain separation: Lean window clamped from 6+2 to 8+0" +
					(lowLatency ? std::string(" (low latency: backward-only)")
						: (" (queue ahead " + std::to_string(effAhead) + " < 2)"));
			}
			break;
		case ActiveGrainTier::Minimal:
			w.nominalBack = 6;
			w.nominalAhead = 0;
			w.back = 6;
			w.ahead = 0;
			w.reason = lowLatency ? LookaheadReason::LowLatency : LookaheadReason::FullWindow;
			break;
		case ActiveGrainTier::Off:
		default:
			break;
		}
		return w;
	}

	struct GrainTierStepInput
	{
		GrainSeparationMode mode = GrainSeparationMode::Off;
		double nowMs = 0.0;                                     // monotonic measured clock in ms
		double measuredGpuMs = 0.0;                             // measured GPU pass time in ms (from pl_timer)
		bool hasMeasurement = false;                            // false when no completed pl_timer reading yet
		double sourcePeriodMs = 0.0;                            // measured 1000.0 / f_src in ms (never hard-coded)
		double stepdownShare = kDefaultStepdownShare;           // default 0.12 (12% of sourcePeriodMs)
		int queueAhead = 4;                                     // available look-ahead frames in the queue
		bool lowLatency = false;                                // true -> backward-only (effAhead = 0)
		bool originalPathway = false;                           // Original forces Off with zero fallback
		bool repeatGateEnabled = true;                          // grain_sep_repeat_gate (auto=true, off=false)
		// Dynamic F34 look-ahead inputs (Owner 2026-12-25: derived from live delay, rates, and measured prep time).
		double delayBudgetMs = 0.0;                             // configured total delay budget in ms (0 = frame-count mode)
		double displayHz = 0.0;                                 // measured display refresh rate (Hz)
		double signalHz = 0.0;                                  // measured signal rate for capture transfer (0 = none)
		int swapchainFrames = DelayBudget::kSwapchainFrames;    // live presentation swapchain depth
		int displayPhaseRefreshes = 1;
		double processingMs = DelayBudget::kProcessingAllowanceMs;
		double renderAheadMs = 0.0;
		double cadenceLeadMs = 0.0;
		double conversionMs = 0.0;                              // measured per-frame CPU conversion time (ms; Audit C S3)
		double uploadMs = 0.0;                                  // measured per-frame upload time (ms)
		double motionMs = 0.0;                                  // measured per-pair motion estimation time (ms)
		double fixedCostsMsOverride = -1.0;                     // >= 0: live QueueHold::fixedMs (includes render-ahead/pulldown)
		bool multiFrameNeighboursActive = false;                // true strictly when live multi-frame neighbours are active
		bool hasActualNeighbours = false;                       // true when actual usedBack/usedAhead from last pass are known
		int actualUsedBack = 0;
		int actualUsedAhead = 0;
		std::string singleFrameReason;                          // plain reason when 0 neighbours are actually used
	};

	struct GrainTierStepResult
	{
		GrainSeparationMode mode = GrainSeparationMode::Off;
		ActiveGrainTier activeTier = ActiveGrainTier::Off;
		ResolvedWindow window;
		int settledAhead = 0;                                   // settled steady-state ahead count (4, 3, 2, 1, 0)
		bool steppedDown = false;                               // true when Auto is below Full
		bool transitioned = false;                              // true on the step that changed activeTier
		bool fillOffTriggered = false;                          // true when Auto stepped down to Off
		double downThresholdMs = 0.0;
		double upThresholdMs = 0.0;
		double measuredShare = 0.0;                             // measuredGpuMs / sourcePeriodMs when valid
		FallbackCatalog::Decision stepdownDecision;
		FallbackCatalog::Decision queueClampDecision;
		FallbackCatalog::Decision repeatGateDecision;
		std::string ctrlIWindowLine;                            // e.g. "grain 8+3: delay 250 ms"
		std::string statusLine;
	};

	class GrainTierLadder
	{
	public:
		GrainTierLadder() { Reset(); }

		void Reset()
		{
			m_mode = GrainSeparationMode::Off;
			m_tier = ActiveGrainTier::Off;
			m_window = ResolvedWindow();
			m_overSinceMs = -1.0;
			m_underSinceMs = -1.0;
			m_fullSinceMs = -1.0;
			m_lastNowMs = 0.0;
			m_lastMeasuredMs = 0.0;
			m_lastPeriodMs = 0.0;
			m_lastShare = kDefaultStepdownShare;
			m_hasMeasured = false;
			m_repeatGateEnabled = true;
			m_originalPathway = false;
			m_stepsDown = 0;
			m_stepsUp = 0;
			m_offRetryFailures = 0;
			m_offProbePending = false;
			m_noticeArmed = true;
			m_noticePending = false;
			m_noticeRepeats = 0;
			m_fillOffNoticeText.clear();
			m_hasSettledAhead = false;
			m_settledAhead = 0;
			m_settledReason = LookaheadReason::Off;
			m_aheadDownSinceMs = -1.0;
			m_aheadUpSinceMs = -1.0;
			m_lastDelayBudgetMs = 0.0;
			m_lastDisplayHz = 0.0;
			m_lastSignalHz = 0.0;
			m_lastSwapchainFrames = DelayBudget::kSwapchainFrames;
			m_lastLowLatency = false;
			m_multiFrameActive = false;
			m_hasActualNeighbours = false;
			m_actualUsedBack = 0;
			m_actualUsedAhead = 0;
			m_singleFrameReason.clear();
		}

		GrainTierStepResult Step(const GrainTierStepInput& in)
		{
			const ActiveGrainTier prevTier = m_tier;
			const GrainSeparationMode prevMode = m_mode;

			const double nowMs = std::isfinite(in.nowMs) ? in.nowMs : m_lastNowMs;
			m_lastNowMs = nowMs;
			m_originalPathway = in.originalPathway;
			m_repeatGateEnabled = in.repeatGateEnabled;
			const double share = ClampStepdownShare(in.stepdownShare);
			const double returnShare = ReturnShareFor(share);
			m_lastShare = share;

			const double prevPeriodMs = m_lastPeriodMs;
			const bool validPeriod = std::isfinite(in.sourcePeriodMs) && in.sourcePeriodMs > 0.0;
			const bool validMeas = in.hasMeasurement && std::isfinite(in.measuredGpuMs) && in.measuredGpuMs >= 0.0;
			if (validPeriod)
				m_lastPeriodMs = in.sourcePeriodMs;
			if (validMeas)
			{
				m_lastMeasuredMs = in.measuredGpuMs;
				m_hasMeasured = true;
			}
			const double safeDelayMs = (std::isfinite(in.delayBudgetMs) && in.delayBudgetMs > 0.0) ? in.delayBudgetMs : 0.0;
			const double safeDisplayHz = (std::isfinite(in.displayHz) && in.displayHz > 0.0) ? in.displayHz : 0.0;
			const double safeSignalHz = (std::isfinite(in.signalHz) && in.signalHz > 0.0) ? in.signalHz : 0.0;
			const bool delayChanged = std::fabs(safeDelayMs - m_lastDelayBudgetMs) > 0.5;
			const bool rateChanged = validPeriod && prevPeriodMs > 0.0
				&& std::fabs(in.sourcePeriodMs - prevPeriodMs) > 0.05 * prevPeriodMs;
			const bool displayChanged = (m_lastDisplayHz > 0.0 || safeDisplayHz > 0.0)
				&& std::fabs(safeDisplayHz - m_lastDisplayHz) > 0.05 * (std::max)(safeDisplayHz, m_lastDisplayHz);
			const bool signalChanged = (m_lastSignalHz > 0.0 || safeSignalHz > 0.0)
				&& std::fabs(safeSignalHz - m_lastSignalHz) > 0.05 * (std::max)(safeSignalHz, m_lastSignalHz);
			const bool swapchainChanged = (in.swapchainFrames != m_lastSwapchainFrames);
			const bool lowLatChanged = (in.lowLatency != m_lastLowLatency);
			const bool configOrFormatChanged = delayChanged || rateChanged || displayChanged || signalChanged || swapchainChanged || lowLatChanged;
			// Audit C Must-Fix #2: NEVER claim multi-frame active from safeDelayMs > 0 alone; drive strictly from real neighbours used.
			m_multiFrameActive = in.multiFrameNeighboursActive;
			m_hasActualNeighbours = in.hasActualNeighbours;
			m_actualUsedBack = in.hasActualNeighbours ? (std::max)(0, in.actualUsedBack) : 0;
			m_actualUsedAhead = in.hasActualNeighbours ? (std::max)(0, in.actualUsedAhead) : 0;
			m_singleFrameReason = in.singleFrameReason;

			if (in.originalPathway)
			{
				m_mode = GrainSeparationMode::Off;
				m_tier = ActiveGrainTier::Off;
				m_overSinceMs = -1.0;
				m_underSinceMs = -1.0;
				m_fullSinceMs = -1.0;
				m_offRetryFailures = 0;
				m_offProbePending = false;
				m_hasSettledAhead = false;
				m_settledAhead = 0;
				m_settledReason = LookaheadReason::Off;
				m_aheadDownSinceMs = -1.0;
				m_aheadUpSinceMs = -1.0;
				m_window = ResolveWindow(m_tier, 0, false);
			}
			else if (in.mode != GrainSeparationMode::Auto)
			{
				m_mode = in.mode;
				m_tier = TierForFixedMode(in.mode);
				m_overSinceMs = -1.0;
				m_underSinceMs = -1.0;
				m_fullSinceMs = -1.0;
				m_offRetryFailures = 0;
				m_offProbePending = false;
				SettleDynamicWindow(in, safeDelayMs, nowMs,
					!m_hasSettledAhead || prevMode != m_mode || prevTier != m_tier || configOrFormatChanged);
			}
			else
			{
				m_mode = GrainSeparationMode::Auto;
				if (prevMode != GrainSeparationMode::Auto)
				{
					m_tier = ActiveGrainTier::Full;
					m_overSinceMs = -1.0;
					m_underSinceMs = -1.0;
					m_fullSinceMs = nowMs;
					m_offRetryFailures = 0;
					m_offProbePending = false;
				}
				if (validPeriod && validMeas)
				{
					const double downMs = share * in.sourcePeriodMs;
					const double upMs = returnShare * in.sourcePeriodMs;
					const bool over = in.measuredGpuMs > downMs;
					const bool under = in.measuredGpuMs < upMs;
					if (over)
					{
						m_underSinceMs = -1.0;
						if (m_overSinceMs < 0.0 || nowMs < m_overSinceMs)
							m_overSinceMs = nowMs;
						if (nowMs - m_overSinceMs >= kGrainTierDownAfterMs && m_tier != ActiveGrainTier::Off)
						{
							m_tier = StepTierDown(m_tier);
							++m_stepsDown;
							m_overSinceMs = nowMs;
							m_fullSinceMs = -1.0;
							if (m_tier == ActiveGrainTier::Off)
							{
								if (m_offProbePending)
								{
									if (m_offRetryFailures < kGrainTierMaxOffBackoffPow)
										++m_offRetryFailures;
									m_offProbePending = false;
								}
								ArmFillOffNotice();
							}
						}
					}
					else if (under)
					{
						m_overSinceMs = -1.0;
						if (m_underSinceMs < 0.0 || nowMs < m_underSinceMs)
							m_underSinceMs = nowMs;
						const double neededCalmMs = (m_tier == ActiveGrainTier::Off) ? OffRetryWaitMs() : kGrainTierUpCalmMs;
						if (nowMs - m_underSinceMs >= neededCalmMs && m_tier != ActiveGrainTier::Full)
						{
							const bool leavingOff = (m_tier == ActiveGrainTier::Off);
							m_tier = StepTierUp(m_tier);
							++m_stepsUp;
							// Clear off-probe latch once Minimal survives calm time and steps up past Minimal,
							// so a later spike after a stable Lean session does not double the Off cooldown.
							m_offProbePending = leavingOff;
							m_underSinceMs = nowMs;
							if (m_tier == ActiveGrainTier::Full)
							{
								m_offProbePending = false;
								m_fullSinceMs = nowMs;
							}
						}
					}
					else
					{
						// Deadband [returnShare, stepdownShare]: hold tier cleanly without oscillating.
						m_overSinceMs = -1.0;
						m_underSinceMs = -1.0;
					}
				}
				else if (validPeriod && m_tier == ActiveGrainTier::Off)
				{
					// S6: at Off zero temporal GPU work runs so there is no live measurement.
					// Wait the exponential backoff cooldown (10 s, 20 s, 40 s, ...) then probe Minimal once
					// so a previously overloaded GPU can recover instead of remaining stuck at Off forever.
					m_overSinceMs = -1.0;
					if (m_underSinceMs < 0.0 || nowMs < m_underSinceMs)
						m_underSinceMs = nowMs;
					if (nowMs - m_underSinceMs >= OffRetryWaitMs())
					{
						m_tier = StepTierUp(m_tier);
						++m_stepsUp;
						m_offProbePending = true;
						m_underSinceMs = nowMs;
					}
				}
				else
				{
					m_overSinceMs = -1.0;
					m_underSinceMs = -1.0;
				}
				if (m_tier == ActiveGrainTier::Full)
				{
					m_offProbePending = false;
					if (m_fullSinceMs < 0.0 || nowMs < m_fullSinceMs)
						m_fullSinceMs = nowMs;
					else if (!m_noticeArmed && (nowMs - m_fullSinceMs) >= kGrainTierNoticeCalmMs)
					{
						m_noticeArmed = true;
						m_offRetryFailures = 0;
					}
					else if (m_offRetryFailures > 0 && (nowMs - m_fullSinceMs) >= kGrainTierNoticeCalmMs)
					{
						m_offRetryFailures = 0;
					}
				}
				else
				{
					m_fullSinceMs = -1.0;
				}
				SettleDynamicWindow(in, safeDelayMs, nowMs,
					!m_hasSettledAhead || prevMode != m_mode || prevTier != m_tier || configOrFormatChanged);
			}
			m_lastDelayBudgetMs = safeDelayMs;
			m_lastDisplayHz = safeDisplayHz;
			m_lastSignalHz = safeSignalHz;
			m_lastSwapchainFrames = in.swapchainFrames;
			m_lastLowLatency = in.lowLatency;

			GrainTierStepResult r;
			r.mode = m_mode;
			r.activeTier = m_tier;
			r.window = m_window;
			r.settledAhead = m_window.ahead;
			r.steppedDown = !m_originalPathway && m_mode == GrainSeparationMode::Auto && m_tier != ActiveGrainTier::Full;
			r.transitioned = (m_tier != prevTier);
			r.fillOffTriggered = r.steppedDown && m_tier == ActiveGrainTier::Off;
			r.downThresholdMs = validPeriod ? share * in.sourcePeriodMs : 0.0;
			r.upThresholdMs = validPeriod ? returnShare * in.sourcePeriodMs : 0.0;
			r.measuredShare = (validPeriod && validMeas) ? (in.measuredGpuMs / in.sourcePeriodMs) : 0.0;
			r.stepdownDecision = StepdownDecision();
			r.queueClampDecision = QueueClampDecision();
			r.repeatGateDecision = RepeatGateDecision();
			r.ctrlIWindowLine = CtrlIWindowLine();
			r.statusLine = StatusLine();
			return r;
		}

		// One-time notice emitted when Auto steps all the way down to Off (FillOff).
		bool TakeFillOffNotice(std::string* text)
		{
			if (!m_noticePending)
				return false;
			m_noticePending = false;
			if (text != nullptr)
				*text = m_fillOffNoticeText;
			return true;
		}

		FallbackCatalog::Decision StepdownDecision() const
		{
			if (m_originalPathway || m_mode != GrainSeparationMode::Auto || m_tier == ActiveGrainTier::Full)
				return FallbackCatalog::Released(kStepdownFallbackId);
			return FallbackCatalog::Engaged(kStepdownFallbackId, FormatStepdownText());
		}

		FallbackCatalog::Decision QueueClampDecision() const
		{
			if (m_originalPathway || m_tier == ActiveGrainTier::Off || !m_window.aheadClamped)
				return FallbackCatalog::Released(kQueueClampFallbackId);
			return FallbackCatalog::Engaged(kQueueClampFallbackId, m_window.clampReason);
		}

		FallbackCatalog::Decision RepeatGateDecision() const
		{
			if (m_originalPathway || m_tier == ActiveGrainTier::Off)
				return FallbackCatalog::Released(kRepeatGateOffFallbackId);
			return GrainSepRepeatGateOff(!m_repeatGateEnabled);
		}

		// Plain-English Ctrl+I active window & reason (e.g. "grain 8+3: delay 250 ms", "grain 8+4: full window").
		// Audit C Must-Fix #2: driven strictly from actual used neighbours; with 0 neighbours say "grain single-frame" + reason.
		std::string CtrlIWindowLine() const
		{
			if (m_originalPathway || m_tier == ActiveGrainTier::Off)
				return "grain off";
			const bool noNeighboursUsed = !m_multiFrameActive
				|| (m_hasActualNeighbours && (m_actualUsedBack + m_actualUsedAhead) <= 0);
			if (noNeighboursUsed)
			{
				const std::string why = m_singleFrameReason.empty() ? std::string("no neighbours") : m_singleFrameReason;
				return "grain single-frame: " + why;
			}
			const int shownBack = m_hasActualNeighbours ? m_actualUsedBack : m_window.back;
			const int shownAhead = m_hasActualNeighbours ? m_actualUsedAhead : m_window.ahead;
			LookaheadReason displayReason = m_window.reason;
			if (m_mode == GrainSeparationMode::Auto && m_tier != ActiveGrainTier::Full
				&& displayReason == LookaheadReason::FullWindow)
				displayReason = LookaheadReason::Load;
			return FormatCtrlIWindowLine(shownBack, shownAhead, displayReason, m_window.delayBudgetMs);
		}

		std::string StatusLine() const
		{
			if (m_originalPathway)
				return "grain separation: off (Original pathway)";
			if (m_tier == ActiveGrainTier::Off)
			{
				if (m_mode == GrainSeparationMode::Auto)
					return FormatStepdownText();
				return "grain separation: off (single-frame unit-4 law)";
			}
			const bool noNeighboursUsed = !m_multiFrameActive
				|| (m_hasActualNeighbours && (m_actualUsedBack + m_actualUsedAhead) <= 0);
			std::string line;
			if (noNeighboursUsed)
			{
				line = std::string("grain separation: ") + Token(m_tier) + " (single-frame";
				if (!m_singleFrameReason.empty())
					line += ": " + m_singleFrameReason;
				line += ")";
			}
			else
			{
				line = std::string("grain separation: ") + CtrlIWindowLine();
			}
			if (m_mode == GrainSeparationMode::Auto)
				line += " [auto]";
			if (m_hasMeasured && m_lastPeriodMs > 0.0)
			{
				char buf[96];
				const double pct = 100.0 * m_lastMeasuredMs / m_lastPeriodMs;
				std::snprintf(buf, sizeof(buf), " (%.2f ms, %.1f%% of %.1f ms)", m_lastMeasuredMs, pct, m_lastPeriodMs);
				line += buf;
			}
			return line;
		}

		ActiveGrainTier ActiveTier() const { return m_tier; }
		GrainSeparationMode Mode() const { return m_mode; }
		const ResolvedWindow& Window() const { return m_window; }
		bool SteppedDown() const { return !m_originalPathway && m_mode == GrainSeparationMode::Auto && m_tier != ActiveGrainTier::Full; }
		uint64_t StepsDown() const { return m_stepsDown; }
		uint64_t StepsUp() const { return m_stepsUp; }
		uint64_t FillOffNoticeRepeats() const { return m_noticeRepeats; }
		double OffRetryWaitMs() const
		{
			const int p = (std::max)(0, (std::min)(kGrainTierMaxOffBackoffPow, m_offRetryFailures));
			return kGrainTierUpCalmMs * static_cast<double>(1 << p);
		}
		int OffRetryFailures() const { return m_offRetryFailures; }

	private:
		void SettleDynamicWindow(const GrainTierStepInput& in, double safeDelayMs, double nowMs, bool immediateResettle)
		{
			if (m_tier == ActiveGrainTier::Off)
			{
				m_hasSettledAhead = false;
				m_settledAhead = 0;
				m_settledReason = LookaheadReason::Off;
				m_aheadDownSinceMs = -1.0;
				m_aheadUpSinceMs = -1.0;
				m_window = ResolveWindow(m_tier, 0, false);
				return;
			}
			const int targetAhead = (m_tier == ActiveGrainTier::Full) ? 4
				: ((m_tier == ActiveGrainTier::Lean) ? 2 : 0);
			DynamicLookaheadInput dli;
			dli.delayBudgetMs = safeDelayMs;
			dli.sourceHz = (std::isfinite(in.sourcePeriodMs) && in.sourcePeriodMs > 0.0) ? (1000.0 / in.sourcePeriodMs) : 0.0;
			dli.displayHz = in.displayHz;
			dli.signalHz = in.signalHz;
			dli.swapchainFrames = in.swapchainFrames;
			dli.displayPhaseRefreshes = in.displayPhaseRefreshes;
			dli.processingMs = in.processingMs;
			dli.renderAheadMs = in.renderAheadMs;
			dli.cadenceLeadMs = in.cadenceLeadMs;
			dli.conversionMs = in.conversionMs;
			dli.uploadMs = in.uploadMs;
			dli.motionMs = in.motionMs;
			dli.fixedCostsMsOverride = in.fixedCostsMsOverride;
			dli.queueAhead = in.queueAhead;
			dli.targetAhead = targetAhead;
			dli.lowLatency = in.lowLatency;

			const DynamicLookaheadResult dyn = ComputeAvailableAhead(dli);
			if (immediateResettle || !m_hasSettledAhead)
			{
				m_settledAhead = dyn.ahead;
				m_settledReason = dyn.reason;
				m_hasSettledAhead = true;
				m_aheadDownSinceMs = -1.0;
				m_aheadUpSinceMs = -1.0;
			}
			else if (dyn.ahead < m_settledAhead)
			{
				m_aheadUpSinceMs = -1.0;
				if (m_aheadDownSinceMs < 0.0 || nowMs < m_aheadDownSinceMs)
					m_aheadDownSinceMs = nowMs;
				if (nowMs - m_aheadDownSinceMs >= kGrainTierDownAfterMs)
				{
					m_settledAhead = dyn.ahead;
					m_settledReason = dyn.reason;
					m_aheadDownSinceMs = nowMs;
				}
			}
			else if (dyn.ahead > m_settledAhead)
			{
				m_aheadDownSinceMs = -1.0;
				if (m_aheadUpSinceMs < 0.0 || nowMs < m_aheadUpSinceMs)
					m_aheadUpSinceMs = nowMs;
				if (nowMs - m_aheadUpSinceMs >= kGrainTierUpCalmMs)
				{
					m_settledAhead = (std::min)(dyn.ahead, m_settledAhead + 1);
					m_settledReason = (m_settledAhead >= targetAhead) ? LookaheadReason::FullWindow : dyn.reason;
					m_aheadUpSinceMs = nowMs;
				}
			}
			else
			{
				m_aheadDownSinceMs = -1.0;
				m_aheadUpSinceMs = -1.0;
				m_settledReason = dyn.reason;
			}

			m_window = ResolveWindow(m_tier, m_settledAhead, in.lowLatency);
			m_window.delayBudgetMs = safeDelayMs;
			if (!in.lowLatency && m_window.ahead < m_window.nominalAhead)
			{
				m_window.reason = m_settledReason;
				if (m_settledReason == LookaheadReason::DelayBudget && safeDelayMs > 0.0)
				{
					char buf[160];
					std::snprintf(buf, sizeof(buf), "grain %d+%d: delay %ld ms",
						m_window.back, m_window.ahead, std::lround(safeDelayMs));
					m_window.clampReason = buf;
				}
			}
			else if (m_mode == GrainSeparationMode::Auto && m_tier != ActiveGrainTier::Full)
			{
				m_window.reason = LookaheadReason::Load;
			}
		}

		void ArmFillOffNotice()
		{
			m_fillOffNoticeText = FormatStepdownText();
			if (m_noticeArmed)
			{
				m_noticePending = true;
				m_noticeArmed = false;
			}
			else
			{
				++m_noticeRepeats;
			}
		}

		std::string FormatStepdownText() const
		{
			char buf[224];
			const double sharePct = m_lastShare * 100.0;
			const double returnPct = ReturnShareFor(m_lastShare) * 100.0;
			const bool currentlyOver = (m_lastPeriodMs > 0.0) && (m_lastMeasuredMs > m_lastShare * m_lastPeriodMs);
			if (m_tier == ActiveGrainTier::Off)
			{
				if (currentlyOver)
				{
					std::snprintf(buf, sizeof(buf),
						"grain separation: off (measured %.1f ms exceeds %.0f%% of %.1f ms period)",
						m_lastMeasuredMs, sharePct, m_lastPeriodMs);
				}
				else
				{
					std::snprintf(buf, sizeof(buf),
						"grain separation: off (stepped down after exceeding %.0f%% of %.1f ms period; now %.1f ms, awaiting calm recovery below %.0f%%)",
						sharePct, m_lastPeriodMs, m_lastMeasuredMs, returnPct);
				}
				return std::string(buf);
			}
			if (currentlyOver)
			{
				std::snprintf(buf, sizeof(buf),
					"grain separation: stepped down to %s (%d neighbours; measured %.1f ms exceeds %.0f%% of %.1f ms period)",
					Token(m_tier), NominalNeighbours(m_tier), m_lastMeasuredMs, sharePct, m_lastPeriodMs);
			}
			else
			{
				std::snprintf(buf, sizeof(buf),
					"grain separation: stepped down to %s (%d neighbours; now %.1f ms / %.1f ms period, awaiting calm recovery below %.0f%%)",
					Token(m_tier), NominalNeighbours(m_tier), m_lastMeasuredMs, m_lastPeriodMs, returnPct);
			}
			return std::string(buf);
		}

		GrainSeparationMode m_mode = GrainSeparationMode::Off;
		ActiveGrainTier m_tier = ActiveGrainTier::Off;
		ResolvedWindow m_window;
		double m_overSinceMs = -1.0;
		double m_underSinceMs = -1.0;
		double m_fullSinceMs = -1.0;
		double m_lastNowMs = 0.0;
		double m_lastMeasuredMs = 0.0;
		double m_lastPeriodMs = 0.0;
		double m_lastShare = kDefaultStepdownShare;
		bool m_hasMeasured = false;
		bool m_repeatGateEnabled = true;
		bool m_originalPathway = false;
		uint64_t m_stepsDown = 0;
		uint64_t m_stepsUp = 0;
		int m_offRetryFailures = 0;
		bool m_offProbePending = false;
		bool m_noticeArmed = true;
		bool m_noticePending = false;
		uint64_t m_noticeRepeats = 0;
		std::string m_fillOffNoticeText;
		bool m_hasSettledAhead = false;
		int m_settledAhead = 0;
		LookaheadReason m_settledReason = LookaheadReason::Off;
		double m_aheadDownSinceMs = -1.0;
		double m_aheadUpSinceMs = -1.0;
		double m_lastDelayBudgetMs = 0.0;
		double m_lastDisplayHz = 0.0;
		double m_lastSignalHz = 0.0;
		int m_lastSwapchainFrames = DelayBudget::kSwapchainFrames;
		bool m_lastLowLatency = false;
		bool m_multiFrameActive = false;
		bool m_hasActualNeighbours = false;
		int m_actualUsedBack = 0;
		int m_actualUsedAhead = 0;
		std::string m_singleFrameReason;
	};
}
