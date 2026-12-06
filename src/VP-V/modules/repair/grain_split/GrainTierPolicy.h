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

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace GrainLevel
{
	// User-selectable grain-separation mode (OD:735, SR:1).
	enum class GrainSeparationMode : uint8_t
	{
		Auto = 0,
		Full = 1,
		Lean = 2,
		Minimal = 3,
		Off = 4
	};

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

	// FallbackCatalog identifiers (Rule 4 — every degradation is visible by name).
	constexpr const char* kStepdownFallbackId = "grain_separation_stepdown";
	constexpr const char* kQueueClampFallbackId = "grain_separation_queue_clamp";
	constexpr const char* kRepeatGateOffFallbackId = "grain_sep_repeat_gate";

	inline const char* Token(GrainSeparationMode m)
	{
		switch (m)
		{
		case GrainSeparationMode::Auto: return "auto";
		case GrainSeparationMode::Full: return "full";
		case GrainSeparationMode::Lean: return "lean";
		case GrainSeparationMode::Minimal: return "minimal";
		case GrainSeparationMode::Off: return "off";
		}
		return "off";
	}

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

	// Resolved neighbour window for a given active tier, queue look-ahead depth, and low-latency state.
	struct ResolvedWindow
	{
		int back = 0;
		int ahead = 0;
		int nominalBack = 0;
		int nominalAhead = 0;
		bool aheadClamped = false;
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

	// Dynamic queue-depth & low-latency clamp (OD:722 / OD:737):
	//   Full (8+4):    back = 8, ahead = min(4, effAhead).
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
			w.back = 8;
			w.ahead = (std::min)(4, effAhead);
			if (w.ahead < w.nominalAhead)
			{
				w.aheadClamped = true;
				w.clampReason = "grain separation: Full window clamped from 8+4 to 8+" + std::to_string(w.ahead) +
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
			}
			else
			{
				w.back = 8;
				w.ahead = 0;
				w.aheadClamped = true;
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
	};

	struct GrainTierStepResult
	{
		GrainSeparationMode mode = GrainSeparationMode::Off;
		ActiveGrainTier activeTier = ActiveGrainTier::Off;
		ResolvedWindow window;
		bool steppedDown = false;                               // true when Auto is below Full
		bool transitioned = false;                              // true on the step that changed activeTier
		bool fillOffTriggered = false;                          // true when Auto stepped down to Off
		double downThresholdMs = 0.0;
		double upThresholdMs = 0.0;
		double measuredShare = 0.0;                             // measuredGpuMs / sourcePeriodMs when valid
		FallbackCatalog::Decision stepdownDecision;
		FallbackCatalog::Decision queueClampDecision;
		FallbackCatalog::Decision repeatGateDecision;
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
			m_noticeArmed = true;
			m_noticePending = false;
			m_noticeRepeats = 0;
			m_fillOffNoticeText.clear();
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

			const bool validPeriod = std::isfinite(in.sourcePeriodMs) && in.sourcePeriodMs > 0.0;
			const bool validMeas = in.hasMeasurement && std::isfinite(in.measuredGpuMs) && in.measuredGpuMs >= 0.0;
			if (validPeriod)
				m_lastPeriodMs = in.sourcePeriodMs;
			if (validMeas)
			{
				m_lastMeasuredMs = in.measuredGpuMs;
				m_hasMeasured = true;
			}

			if (in.originalPathway)
			{
				m_mode = GrainSeparationMode::Off;
				m_tier = ActiveGrainTier::Off;
				m_overSinceMs = -1.0;
				m_underSinceMs = -1.0;
				m_fullSinceMs = -1.0;
				m_window = ResolveWindow(m_tier, 0, false);
			}
			else if (in.mode != GrainSeparationMode::Auto)
			{
				m_mode = in.mode;
				m_tier = TierForFixedMode(in.mode);
				m_overSinceMs = -1.0;
				m_underSinceMs = -1.0;
				m_fullSinceMs = -1.0;
				m_window = ResolveWindow(m_tier, in.queueAhead, in.lowLatency);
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
								ArmFillOffNotice();
						}
					}
					else if (under)
					{
						m_overSinceMs = -1.0;
						if (m_underSinceMs < 0.0 || nowMs < m_underSinceMs)
							m_underSinceMs = nowMs;
						if (nowMs - m_underSinceMs >= kGrainTierUpCalmMs && m_tier != ActiveGrainTier::Full)
						{
							m_tier = StepTierUp(m_tier);
							++m_stepsUp;
							m_underSinceMs = nowMs;
							if (m_tier == ActiveGrainTier::Full)
								m_fullSinceMs = nowMs;
						}
					}
					else
					{
						// Deadband [returnShare, stepdownShare]: hold tier cleanly without oscillating.
						m_overSinceMs = -1.0;
						m_underSinceMs = -1.0;
					}
				}
				else
				{
					m_overSinceMs = -1.0;
					m_underSinceMs = -1.0;
				}
				if (m_tier == ActiveGrainTier::Full)
				{
					if (m_fullSinceMs < 0.0 || nowMs < m_fullSinceMs)
						m_fullSinceMs = nowMs;
					else if (!m_noticeArmed && (nowMs - m_fullSinceMs) >= kGrainTierNoticeCalmMs)
						m_noticeArmed = true;
				}
				else
				{
					m_fullSinceMs = -1.0;
				}
				m_window = ResolveWindow(m_tier, in.queueAhead, in.lowLatency);
			}

			GrainTierStepResult r;
			r.mode = m_mode;
			r.activeTier = m_tier;
			r.window = m_window;
			r.steppedDown = !m_originalPathway && m_mode == GrainSeparationMode::Auto && m_tier != ActiveGrainTier::Full;
			r.transitioned = (m_tier != prevTier);
			r.fillOffTriggered = r.steppedDown && m_tier == ActiveGrainTier::Off;
			r.downThresholdMs = validPeriod ? share * in.sourcePeriodMs : 0.0;
			r.upThresholdMs = validPeriod ? returnShare * in.sourcePeriodMs : 0.0;
			r.measuredShare = (validPeriod && validMeas) ? (in.measuredGpuMs / in.sourcePeriodMs) : 0.0;
			r.stepdownDecision = StepdownDecision();
			r.queueClampDecision = QueueClampDecision();
			r.repeatGateDecision = RepeatGateDecision();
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
			std::string line = std::string("grain separation: ") + Token(m_tier) +
				" (" + std::to_string(m_window.back) + "+" + std::to_string(m_window.ahead) + ")";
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

	private:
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
		bool m_noticeArmed = true;
		bool m_noticePending = false;
		uint64_t m_noticeRepeats = 0;
		std::string m_fillOffNoticeText;
	};
}
