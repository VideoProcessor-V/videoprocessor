// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Wave A Track T-A4 Red-Team CPU unit tests for GrainTierPolicy.h:
//   - Auto tier step-down ladder (Full 8+4 -> Lean 8 -> Minimal 6 -> Off) at > 12% of derived sourcePeriodMs
//     after sustained 2000 ms (kGrainTierDownAfterMs), with visible StepdownDecision() & one-shot TakeFillOffNotice().
//   - Calm recovery below 10% (10/12 proportional return share) strictly after 10000 ms (kGrainTierUpCalmMs),
//     plus same-input negative controls (transient < 2000 ms spikes, < 10000 ms calm, deadband [10%, 12%] hover).
//   - Backward nowMs clock-jump resilience, non-finite clock resilience, Auto -> Off -> Auto fresh Full reset,
//     and anti-spam FillOff notice re-arm after kGrainTierNoticeCalmMs at Full.
//   - ResolveWindow queue-ahead & low-latency clamping, explicit tier pins bypassing Auto overload step-down
//     (compared against Auto on identical overload), and Original pathway zero-fallback Off enforcement.
//   - C8 repeat gate off fallback (GrainSepRepeatGateOff) and ParseGrainSeparationMode / ParseStepdownSharePercent.

#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainTierPolicyTestsNs
{
	using namespace GrainLevel;

	inline void Require(bool ok, const std::string& msg)
	{
		if (!ok)
			Logger::WriteMessage(("FAILED: " + msg + "\n").c_str());
		const std::wstring w(msg.begin(), msg.end());
		Assert::IsTrue(ok, w.c_str());
	}

	inline bool Contains(const std::string& haystack, const char* needle)
	{
		return haystack.find(needle) != std::string::npos;
	}

	inline GrainTierStepInput MakeAutoInput(double nowMs, double measuredMs, double sourcePeriodMs,
		double share = kDefaultStepdownShare, int queueAhead = 4, bool lowLatency = false)
	{
		GrainTierStepInput in;
		in.mode = GrainSeparationMode::Auto;
		in.nowMs = nowMs;
		in.measuredGpuMs = measuredMs;
		in.hasMeasurement = true;
		in.sourcePeriodMs = sourcePeriodMs;
		in.stepdownShare = share;
		in.queueAhead = queueAhead;
		in.lowLatency = lowLatency;
		in.originalPathway = false;
		in.repeatGateEnabled = true;
		return in;
	}

	TEST_CLASS(GrainTierPolicyTests)
	{
	public:
		TEST_METHOD(AutoLadderStepsDownAfter2000MsAndRecoversAfter10000Ms)
		{
			// Verify across derived source periods (never hard-coded frame rates).
			const double ratesHz[] = { 24000.0 / 1001.0, 30000.0 / 1001.0, 60000.0 / 1001.0 };
			for (double hz : ratesHz)
			{
				const double periodMs = 1000.0 / hz;
				const double overMs = 0.13 * periodMs;     // strictly > 12%
				const double underMs = 0.09 * periodMs;    // strictly < 10%

				GrainTierLadder ladder;
				std::string notice;

				// Initial Auto entry starts at Full (8+4) with no step-down fallback engaged.
				GrainTierStepResult r = ladder.Step(MakeAutoInput(0.0, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Full, "initial Auto tier must be Full");
				Require(r.window.back == 8 && r.window.ahead == 4 && !r.window.aheadClamped, "initial Auto window 8+4");
				Require(!r.steppedDown && !r.stepdownDecision.engaged, "initial Auto stepdownDecision released");
				Require(!ladder.TakeFillOffNotice(&notice), "no FillOff notice at Full");

				// 1999 ms sustained overload: must NOT step down early.
				r = ladder.Step(MakeAutoInput(kGrainTierDownAfterMs - 1.0, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Full && ladder.StepsDown() == 0,
					"must not step down before 2000 ms sustained overload");
				Require(!r.stepdownDecision.engaged, "stepdownDecision still released before 2000 ms");

				// 2000 ms sustained overload: Full -> Lean (8).
				r = ladder.Step(MakeAutoInput(kGrainTierDownAfterMs, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Lean && r.transitioned && r.steppedDown,
					"Full -> Lean strictly at 2000 ms");
				Require(ladder.StepsDown() == 1 && !r.fillOffTriggered, "StepsDown == 1 at Lean");
				Require(r.stepdownDecision.engaged && r.stepdownDecision.id == kStepdownFallbackId,
					"stepdownDecision engaged at Lean");
				Require(Contains(r.stepdownDecision.reason, "lean") && Contains(r.stepdownDecision.reason, "8"),
					"Lean stepdown reason names lean and 8 neighbours");
				Require(!ladder.TakeFillOffNotice(&notice), "no FillOff notice at Lean");

				// 3999 ms: still Lean; 4000 ms: Lean -> Minimal (6).
				r = ladder.Step(MakeAutoInput(2.0 * kGrainTierDownAfterMs - 1.0, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Lean, "must stay Lean at 3999 ms");
				r = ladder.Step(MakeAutoInput(2.0 * kGrainTierDownAfterMs, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Minimal && r.transitioned && r.steppedDown,
					"Lean -> Minimal strictly at 4000 ms");
				Require(ladder.StepsDown() == 2 && !r.fillOffTriggered, "StepsDown == 2 at Minimal");
				Require(r.stepdownDecision.engaged && Contains(r.stepdownDecision.reason, "minimal") &&
					Contains(r.stepdownDecision.reason, "6"),
					"Minimal stepdown reason names minimal and 6 neighbours");
				Require(!ladder.TakeFillOffNotice(&notice), "no FillOff notice at Minimal");

				// 5999 ms: still Minimal; 6000 ms: Minimal -> Off (FillOff + one-shot notice).
				r = ladder.Step(MakeAutoInput(3.0 * kGrainTierDownAfterMs - 1.0, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Minimal, "must stay Minimal at 5999 ms");
				r = ladder.Step(MakeAutoInput(3.0 * kGrainTierDownAfterMs, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off && r.transitioned && r.steppedDown && r.fillOffTriggered,
					"Minimal -> Off strictly at 6000 ms");
				Require(ladder.StepsDown() == 3, "StepsDown == 3 at Off");
				Require(r.stepdownDecision.engaged && Contains(r.stepdownDecision.reason, "off") &&
					Contains(r.stepdownDecision.reason, "12%"),
					"FillOff stepdown reason names off and 12% threshold");
				Require(ladder.TakeFillOffNotice(&notice) && Contains(notice, "off"),
					"one-shot TakeFillOffNotice fires on Auto -> Off");
				Require(!ladder.TakeFillOffNotice(&notice), "TakeFillOffNotice is strictly one-shot");

				// Continued overload at Off stays Off without extra transitions or counter increments.
				r = ladder.Step(MakeAutoInput(10000.0, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off && !r.transitioned && ladder.StepsDown() == 3,
					"continued overload at Off stays pinned at Off");

				// Calm recovery (< 10%): anchor at t = 10000 ms.
				r = ladder.Step(MakeAutoInput(10000.0, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off && ladder.StepsUp() == 0, "calm anchor at 10000 ms stays Off");

				// Negative control: < 10000 ms calm MUST stay at Off.
				r = ladder.Step(MakeAutoInput(10000.0 + kGrainTierUpCalmMs - 1.0, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off && ladder.StepsUp() == 0,
					"negative control: 9999 ms calm must stay at Off");

				// Strictly at 10000 ms calm: Off -> Minimal.
				r = ladder.Step(MakeAutoInput(10000.0 + kGrainTierUpCalmMs, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Minimal && r.transitioned && ladder.StepsUp() == 1,
					"Off -> Minimal strictly after 10000 ms calm");
				Require(r.stepdownDecision.engaged, "stepdownDecision remains engaged while below Full");

				// Next 9999 ms calm stays Minimal; 10000 ms steps Minimal -> Lean.
				r = ladder.Step(MakeAutoInput(10000.0 + 2.0 * kGrainTierUpCalmMs - 1.0, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Minimal, "9999 ms calm at Minimal must stay Minimal");
				r = ladder.Step(MakeAutoInput(10000.0 + 2.0 * kGrainTierUpCalmMs, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Lean && r.transitioned && ladder.StepsUp() == 2,
					"Minimal -> Lean after second 10000 ms calm window");

				// Next 9999 ms calm stays Lean; 10000 ms steps Lean -> Full and releases fallback.
				r = ladder.Step(MakeAutoInput(10000.0 + 3.0 * kGrainTierUpCalmMs - 1.0, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Lean, "9999 ms calm at Lean must stay Lean");
				r = ladder.Step(MakeAutoInput(10000.0 + 3.0 * kGrainTierUpCalmMs, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Full && r.transitioned && ladder.StepsUp() == 3,
					"Lean -> Full after third 10000 ms calm window");
				Require(!r.steppedDown && !r.stepdownDecision.engaged,
					"stepdownDecision released upon returning to Full");

				// Anti-spam FillOff notice re-arm check: dropping to Off again before kGrainTierNoticeCalmMs at Full
				// must suppress the duplicate toast and increment FillOffNoticeRepeats().
				const double tFull = 10000.0 + 3.0 * kGrainTierUpCalmMs;
				const double tReOver = tFull + 5000.0; // < kGrainTierNoticeCalmMs (24000 ms)
				ladder.Step(MakeAutoInput(tReOver, overMs, periodMs));
				ladder.Step(MakeAutoInput(tReOver + kGrainTierDownAfterMs, overMs, periodMs));
				ladder.Step(MakeAutoInput(tReOver + 2.0 * kGrainTierDownAfterMs, overMs, periodMs));
				r = ladder.Step(MakeAutoInput(tReOver + 3.0 * kGrainTierDownAfterMs, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off, "second descent reaches Off");
				Require(!ladder.TakeFillOffNotice(&notice) && ladder.FillOffNoticeRepeats() == 1,
					"anti-spam suppresses duplicate FillOff notice before kGrainTierNoticeCalmMs calm at Full");

				// Recover to Full, hold Full for kGrainTierNoticeCalmMs, then descend again -> notice re-arms!
				const double tCalm2 = tReOver + 3.0 * kGrainTierDownAfterMs;
				ladder.Step(MakeAutoInput(tCalm2, underMs, periodMs));
				ladder.Step(MakeAutoInput(tCalm2 + kGrainTierUpCalmMs, underMs, periodMs));
				ladder.Step(MakeAutoInput(tCalm2 + 2.0 * kGrainTierUpCalmMs, underMs, periodMs));
				r = ladder.Step(MakeAutoInput(tCalm2 + 3.0 * kGrainTierUpCalmMs, underMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Full, "recovered back to Full");
				const double tFull2 = tCalm2 + 3.0 * kGrainTierUpCalmMs;
				ladder.Step(MakeAutoInput(tFull2 + kGrainTierNoticeCalmMs, underMs, periodMs));
				const double tReOver2 = tFull2 + kGrainTierNoticeCalmMs + 100.0;
				ladder.Step(MakeAutoInput(tReOver2, overMs, periodMs));
				ladder.Step(MakeAutoInput(tReOver2 + kGrainTierDownAfterMs, overMs, periodMs));
				ladder.Step(MakeAutoInput(tReOver2 + 2.0 * kGrainTierDownAfterMs, overMs, periodMs));
				r = ladder.Step(MakeAutoInput(tReOver2 + 3.0 * kGrainTierDownAfterMs, overMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Off && ladder.TakeFillOffNotice(&notice),
					"FillOff notice re-arms after kGrainTierNoticeCalmMs calm at Full");
			}
		}

		TEST_METHOD(AutoLadderResistsTransientSpikesAndDeadbandHover)
		{
			const double periodMs = 1000.0 / 24.0;
			const double spikeMs = 0.16 * periodMs; // well above 12%
			const double calmMs = 0.08 * periodMs;  // below 10%
			const double deadbandMs = 0.11 * periodMs; // strictly between 10% and 12%

			// Positive proof on same spike magnitude: sustained >= 2000 ms steps down.
			{
				GrainTierLadder sustained;
				sustained.Step(MakeAutoInput(0.0, spikeMs, periodMs));
				const GrainTierStepResult r = sustained.Step(MakeAutoInput(kGrainTierDownAfterMs, spikeMs, periodMs));
				Require(r.activeTier == ActiveGrainTier::Lean && sustained.StepsDown() == 1,
					"sustained 16% load steps down to Lean");
			}

			// Same-input negative control: repeated 1900 ms transient spikes (< 2000 ms) NEVER step down!
			{
				GrainTierLadder spiky;
				double t = 0.0;
				for (int cycle = 0; cycle < 8; ++cycle)
				{
					spiky.Step(MakeAutoInput(t, spikeMs, periodMs));
					t += kGrainTierDownAfterMs - 100.0; // 1900 ms
					const GrainTierStepResult peak = spiky.Step(MakeAutoInput(t, spikeMs, periodMs));
					Require(peak.activeTier == ActiveGrainTier::Full,
						"transient < 2000 ms spike must never trigger step-down");
					t += 100.0;
					spiky.Step(MakeAutoInput(t, calmMs, periodMs));
					t += 500.0;
				}
				Require(spiky.ActiveTier() == ActiveGrainTier::Full && spiky.StepsDown() == 0 &&
					!spiky.StepdownDecision().engaged,
					"repeated transient spikes leave ladder cleanly at Full with 0 step-downs");
			}

			// Deadband [10%, 12%] negative control: hovering at 11% holds both Full and Lean without oscillation.
			{
				GrainTierLadder hover;
				hover.Step(MakeAutoInput(0.0, deadbandMs, periodMs));
				hover.Step(MakeAutoInput(30000.0, deadbandMs, periodMs));
				Require(hover.ActiveTier() == ActiveGrainTier::Full && hover.StepsDown() == 0 && hover.StepsUp() == 0,
					"11% deadband load holds Full indefinitely");

				// Step down once to Lean, then hover at 11% for 30 s: must neither step down nor step up.
				hover.Step(MakeAutoInput(31000.0, spikeMs, periodMs));
				hover.Step(MakeAutoInput(31000.0 + kGrainTierDownAfterMs, spikeMs, periodMs));
				Require(hover.ActiveTier() == ActiveGrainTier::Lean, "stepped down to Lean");

				const double tBase = 31000.0 + kGrainTierDownAfterMs;
				for (int i = 1; i <= 30; ++i)
				{
					const GrainTierStepResult r = hover.Step(MakeAutoInput(tBase + i * 1000.0, deadbandMs, periodMs));
					Require(r.activeTier == ActiveGrainTier::Lean && !r.transitioned,
						"11% deadband load holds Lean cleanly without oscillation");
				}
				Require(hover.StepsDown() == 1 && hover.StepsUp() == 0, "no oscillation in deadband");
			}

			// Custom stepdownShare = 0.24 -> proportional return share = 0.20 (10/12).
			{
				const double customShare = 0.24;
				Require(std::fabs(ReturnShareFor(customShare) - 0.20) < 1e-12, "ReturnShareFor(0.24) == 0.20");
				GrainTierLadder custom;
				custom.Step(MakeAutoInput(0.0, 0.22 * periodMs, periodMs, customShare));
				custom.Step(MakeAutoInput(20000.0, 0.22 * periodMs, periodMs, customShare));
				Require(custom.ActiveTier() == ActiveGrainTier::Full, "22% stays in [20%, 24%] custom deadband");

				custom.Step(MakeAutoInput(21000.0, 0.25 * periodMs, periodMs, customShare));
				custom.Step(MakeAutoInput(23000.0, 0.25 * periodMs, periodMs, customShare));
				Require(custom.ActiveTier() == ActiveGrainTier::Lean, "25% (> 24%) steps down after 2000 ms");

				custom.Step(MakeAutoInput(24000.0, 0.19 * periodMs, periodMs, customShare));
				custom.Step(MakeAutoInput(33999.0, 0.19 * periodMs, periodMs, customShare));
				Require(custom.ActiveTier() == ActiveGrainTier::Lean, "19% (< 20%) holds Lean at 9999 ms");
				custom.Step(MakeAutoInput(34000.0, 0.19 * periodMs, periodMs, customShare));
				Require(custom.ActiveTier() == ActiveGrainTier::Full, "19% (< 20%) recovers to Full at 10000 ms");
			}

			// Missing measurement resets hysteresis timer safely without false step-down.
			{
				GrainTierLadder noMeas;
				noMeas.Step(MakeAutoInput(0.0, spikeMs, periodMs));
				noMeas.Step(MakeAutoInput(1500.0, spikeMs, periodMs));
				GrainTierStepInput missing = MakeAutoInput(1600.0, spikeMs, periodMs);
				missing.hasMeasurement = false;
				noMeas.Step(missing);
				noMeas.Step(MakeAutoInput(2500.0, spikeMs, periodMs));
				Require(noMeas.ActiveTier() == ActiveGrainTier::Full,
					"hasMeasurement=false resets overload timer cleanly");
			}
		}

		TEST_METHOD(AutoLadderBackwardClockJumpAndAutoOffAutoReset)
		{
			const double periodMs = 1000.0 / 60.0;
			const double overMs = 0.15 * periodMs;
			const double underMs = 0.05 * periodMs;

			// Backward clock jump during overload accumulation re-anchors cleanly.
			GrainTierLadder ladder;
			ladder.Step(MakeAutoInput(5000.0, overMs, periodMs));
			ladder.Step(MakeAutoInput(6500.0, overMs, periodMs));
			Require(ladder.ActiveTier() == ActiveGrainTier::Full, "still Full after 1500 ms");

			// Jump backward to t = 1000 ms: must re-anchor overSince to 1000 ms, not trigger immediately.
			GrainTierStepResult r = ladder.Step(MakeAutoInput(1000.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full && ladder.StepsDown() == 0,
				"backward clock jump during overload must not trigger spurious step-down");
			r = ladder.Step(MakeAutoInput(1000.0 + kGrainTierDownAfterMs - 1.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full, "1999 ms after re-anchor stays Full");
			r = ladder.Step(MakeAutoInput(1000.0 + kGrainTierDownAfterMs, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Lean && ladder.StepsDown() == 1,
				"2000 ms after re-anchor steps down cleanly to Lean");

			// Backward clock jump during calm recovery re-anchors cleanly.
			ladder.Step(MakeAutoInput(10000.0, underMs, periodMs));
			ladder.Step(MakeAutoInput(18000.0, underMs, periodMs));
			Require(ladder.ActiveTier() == ActiveGrainTier::Lean, "still Lean after 8000 ms calm");

			r = ladder.Step(MakeAutoInput(2000.0, underMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Lean && ladder.StepsUp() == 0,
				"backward clock jump during calm must not trigger spurious step-up");
			r = ladder.Step(MakeAutoInput(2000.0 + kGrainTierUpCalmMs - 1.0, underMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Lean, "9999 ms after calm re-anchor stays Lean");
			r = ladder.Step(MakeAutoInput(2000.0 + kGrainTierUpCalmMs, underMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full && ladder.StepsUp() == 1,
				"10000 ms after calm re-anchor steps up cleanly to Full");

			// Non-finite nowMs (NaN / Inf) does not corrupt timers or tier state.
			GrainTierStepInput nanIn = MakeAutoInput(std::numeric_limits<double>::quiet_NaN(), overMs, periodMs);
			r = ladder.Step(nanIn);
			Require(r.activeTier == ActiveGrainTier::Full && !r.transitioned, "NaN nowMs preserves valid state");
			GrainTierStepInput infIn = MakeAutoInput(std::numeric_limits<double>::infinity(), overMs, periodMs);
			r = ladder.Step(infIn);
			Require(r.activeTier == ActiveGrainTier::Full && !r.transitioned, "Inf nowMs preserves valid state");

			// Clear any overload timer anchored at m_lastNowMs during the non-finite-clock probe with a calm sample,
			// then verify Auto -> Off -> Auto transitions cleanly on every 2000 ms boundary with no stale timer carry.
			r = ladder.Step(MakeAutoInput(13000.0, underMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full && !r.transitioned, "calm reset after NaN/Inf keeps Full");

			r = ladder.Step(MakeAutoInput(20000.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full && !r.transitioned,
				"fresh overload at 20000 ms anchors cleanly with no stale NaN timer carry");
			r = ladder.Step(MakeAutoInput(22000.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Lean && r.transitioned, "Full -> Lean at 22000 ms");
			r = ladder.Step(MakeAutoInput(24000.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Minimal && r.transitioned, "Lean -> Minimal at 24000 ms");
			r = ladder.Step(MakeAutoInput(26000.0, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Off && r.transitioned && r.fillOffTriggered &&
				r.steppedDown && r.stepdownDecision.engaged,
				"Minimal -> Off transitions cleanly at 26000 ms");

			GrainTierStepInput offIn = MakeAutoInput(27000.0, overMs, periodMs);
			offIn.mode = GrainSeparationMode::Off;
			r = ladder.Step(offIn);
			Require(r.activeTier == ActiveGrainTier::Off && !r.steppedDown && !r.stepdownDecision.engaged,
				"explicit Off clears Auto step-down state");

			r = ladder.Step(MakeAutoInput(28000.0, underMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full && !r.steppedDown && !r.stepdownDecision.engaged &&
				r.window.back == 8 && r.window.ahead == 4,
				"Auto -> Off -> Auto starts fresh at Full (8+4)");
		}

		TEST_METHOD(ResolveWindowClampsQueueAheadAndLowLatencyVisibly)
		{
			// Full (8+4): clamps to 8 + min(4, queueAhead) with visible clampReason.
			{
				const ResolvedWindow w4 = ResolveWindow(ActiveGrainTier::Full, 4, false);
				Require(w4.back == 8 && w4.ahead == 4 && w4.Total() == 12 && !w4.aheadClamped && w4.clampReason.empty(),
					"Full with queueAhead=4 is unclamped 8+4");

				const ResolvedWindow w6 = ResolveWindow(ActiveGrainTier::Full, 6, false);
				Require(w6.back == 8 && w6.ahead == 4 && !w6.aheadClamped, "Full caps ahead at 4 without claiming clamp");

				const ResolvedWindow w2 = ResolveWindow(ActiveGrainTier::Full, 2, false);
				Require(w2.back == 8 && w2.ahead == 2 && w2.Total() == 10 && w2.aheadClamped,
					"Full with queueAhead=2 clamps to 8+2");
				Require(Contains(w2.clampReason, "8+2") && Contains(w2.clampReason, "queue ahead 2 < 4"),
					"Full queue clamp reason is explicit");

				const ResolvedWindow w0 = ResolveWindow(ActiveGrainTier::Full, 0, false);
				Require(w0.back == 8 && w0.ahead == 0 && w0.aheadClamped && Contains(w0.clampReason, "8+0"),
					"Full with queueAhead=0 clamps to 8+0 visibly");

				const ResolvedWindow wNeg = ResolveWindow(ActiveGrainTier::Full, -3, false);
				Require(wNeg.back == 8 && wNeg.ahead == 0 && wNeg.aheadClamped,
					"Full with negative queueAhead clamps to 8+0");

				const ResolvedWindow wLL = ResolveWindow(ActiveGrainTier::Full, 4, true);
				Require(wLL.back == 10 && wLL.ahead == 0 && wLL.aheadClamped && Contains(wLL.clampReason, "low latency"),
					"Full in low latency clamps strictly backward-only (10+0) with visible reason");
			}

			// Lean (8): 6+2 when queueAhead >= 2, else 8+0 visibly; low-latency clamps to 8+0.
			{
				const ResolvedWindow l2 = ResolveWindow(ActiveGrainTier::Lean, 2, false);
				Require(l2.back == 6 && l2.ahead == 2 && l2.Total() == 8 && !l2.aheadClamped && l2.clampReason.empty(),
					"Lean with queueAhead=2 is unclamped 6+2");

				const ResolvedWindow l1 = ResolveWindow(ActiveGrainTier::Lean, 1, false);
				Require(l1.back == 8 && l1.ahead == 0 && l1.Total() == 8 && l1.aheadClamped,
					"Lean with queueAhead=1 clamps 6+2 -> 8+0");
				Require(Contains(l1.clampReason, "6+2") && Contains(l1.clampReason, "8+0"),
					"Lean queue clamp reason names 6+2 -> 8+0");

				const ResolvedWindow l0 = ResolveWindow(ActiveGrainTier::Lean, 0, false);
				Require(l0.back == 8 && l0.ahead == 0 && l0.Total() == 8 && l0.aheadClamped &&
					Contains(l0.clampReason, "queue ahead 0 < 2"),
					"Lean with queueAhead=0 clamps 6+2 -> 8+0 visibly");

				const ResolvedWindow lLL = ResolveWindow(ActiveGrainTier::Lean, 4, true);
				Require(lLL.back == 8 && lLL.ahead == 0 && lLL.aheadClamped && Contains(lLL.clampReason, "low latency"),
					"Lean in low latency clamps strictly backward-only (8+0) with visible reason");
			}

			// Minimal (6): always 6+0 backward-only, never ahead-clamped.
			{
				const ResolvedWindow m4 = ResolveWindow(ActiveGrainTier::Minimal, 4, false);
				const ResolvedWindow m0 = ResolveWindow(ActiveGrainTier::Minimal, 0, true);
				Require(m4.back == 6 && m4.ahead == 0 && !m4.aheadClamped && m4.clampReason.empty(),
					"Minimal uses 6+0 unclamped");
				Require(m0.back == 6 && m0.ahead == 0 && !m0.aheadClamped && m0.clampReason.empty(),
					"Minimal in low latency uses 6+0 unclamped");
			}

			// Off (0): 0+0, never ahead-clamped.
			{
				const ResolvedWindow o = ResolveWindow(ActiveGrainTier::Off, 4, false);
				Require(o.back == 0 && o.ahead == 0 && o.Total() == 0 && !o.aheadClamped, "Off uses 0+0");
			}

			// Ladder QueueClampDecision engages when clamped and releases when full look-ahead returns.
			{
				GrainTierLadder ladder;
				const double periodMs = 1000.0 / 24.0;
				const GrainTierStepResult clamped = ladder.Step(MakeAutoInput(0.0, 0.05 * periodMs, periodMs, kDefaultStepdownShare, 2, false));
				Require(clamped.window.back == 8 && clamped.window.ahead == 2 && clamped.queueClampDecision.engaged &&
					clamped.queueClampDecision.id == kQueueClampFallbackId,
					"QueueClampDecision engages when queueAhead < 4 on Full");

				// Dynamic look-ahead settles back up one frame per kGrainTierUpCalmMs; clamp notice clears at 8+4.
				const GrainTierStepResult anchor = ladder.Step(MakeAutoInput(100.0, 0.05 * periodMs, periodMs, kDefaultStepdownShare, 4, false));
				Require(anchor.window.back == 8 && anchor.window.ahead == 2 && anchor.queueClampDecision.engaged,
					"queueAhead == 4 anchors recovery at 8+2 before settling time elapses");

				const GrainTierStepResult step1 = ladder.Step(MakeAutoInput(100.0 + kGrainTierUpCalmMs, 0.05 * periodMs, periodMs, kDefaultStepdownShare, 4, false));
				Require(step1.window.back == 8 && step1.window.ahead == 3 && step1.queueClampDecision.engaged,
					"after one settling window, ahead steps up one frame to 8+3 with clamp notice still engaged");

				const GrainTierStepResult unclamped = ladder.Step(MakeAutoInput(100.0 + 2.0 * kGrainTierUpCalmMs, 0.05 * periodMs, periodMs, kDefaultStepdownShare, 4, false));
				Require(unclamped.window.back == 8 && unclamped.window.ahead == 4 && !unclamped.queueClampDecision.engaged,
					"QueueClampDecision releases once settled back to 8+4");
			}
		}

		TEST_METHOD(ExplicitTierPinsBypassAutoStepDownAndOriginalForcesOff)
		{
			const double periodMs = 1000.0 / 60.0;
			const double heavyMs = 0.45 * periodMs; // extreme overload (45% > 12%)

			// Same-input negative control: Auto under identical heavy overload descends all the way to Off.
			{
				GrainTierLadder autoLadder;
				for (int step = 0; step <= 10; ++step)
					autoLadder.Step(MakeAutoInput(step * 1000.0, heavyMs, periodMs));
				Require(autoLadder.ActiveTier() == ActiveGrainTier::Off && autoLadder.StepsDown() == 3 &&
					autoLadder.StepdownDecision().engaged,
					"negative control: Auto steps all the way down to Off on identical 45% overload");
			}

			// Explicit pins Full / Lean / Minimal / Off MUST bypass Auto step-down on the exact same overload.
			struct PinCase { GrainSeparationMode mode; ActiveGrainTier want; int wantTotal; };
			const PinCase pins[] = {
				{ GrainSeparationMode::Full, ActiveGrainTier::Full, 12 },
				{ GrainSeparationMode::Lean, ActiveGrainTier::Lean, 8 },
				{ GrainSeparationMode::Minimal, ActiveGrainTier::Minimal, 6 },
				{ GrainSeparationMode::Off, ActiveGrainTier::Off, 0 },
			};
			for (const PinCase& pc : pins)
			{
				GrainTierLadder pinned;
				GrainTierStepResult last;
				for (int step = 0; step <= 10; ++step)
				{
					GrainTierStepInput in = MakeAutoInput(step * 1000.0, heavyMs, periodMs);
					in.mode = pc.mode;
					last = pinned.Step(in);
				}
				Require(last.activeTier == pc.want, std::string("explicit pin ") + Token(pc.mode) + " holds pinned tier");
				Require(last.window.Total() == pc.wantTotal, std::string("explicit pin ") + Token(pc.mode) + " keeps nominal window");
				Require(pinned.StepsDown() == 0 && pinned.StepsUp() == 0 && !last.steppedDown && !last.stepdownDecision.engaged,
					std::string("explicit pin ") + Token(pc.mode) + " never engages Auto stepdown");
			}

			// Original pathway forces Off with zero fallback engagement regardless of requested mode / repeat gate / queueAhead.
			{
				GrainTierLadder orig;
				GrainTierStepInput in = MakeAutoInput(0.0, heavyMs, periodMs, kDefaultStepdownShare, 0, true);
				in.mode = GrainSeparationMode::Full;
				in.originalPathway = true;
				in.repeatGateEnabled = false;
				const GrainTierStepResult r = orig.Step(in);
				Require(r.activeTier == ActiveGrainTier::Off && r.window.Total() == 0,
					"Original pathway forces ActiveGrainTier::Off and 0+0 window");
				Require(!r.stepdownDecision.engaged && !r.queueClampDecision.engaged && !r.repeatGateDecision.engaged,
					"Original pathway engages zero fallbacks");
				Require(Contains(r.statusLine, "Original pathway"), "Original pathway status line is explicit");
			}
		}

		TEST_METHOD(RepeatGateOffFallbackAndModeShareParsing)
		{
			// ParseGrainSeparationMode valid tokens (case-insensitive & trimmed, including numeric shorthands).
			struct ModeCase { const char* raw; GrainSeparationMode want; };
			const ModeCase validModes[] = {
				{ "auto", GrainSeparationMode::Auto },
				{ "AUTO", GrainSeparationMode::Auto },
				{ "  full  ", GrainSeparationMode::Full },
				{ "8+4", GrainSeparationMode::Full },
				{ "lean", GrainSeparationMode::Lean },
				{ "8", GrainSeparationMode::Lean },
				{ "Minimal", GrainSeparationMode::Minimal },
				{ "6", GrainSeparationMode::Minimal },
				{ "off", GrainSeparationMode::Off },
			};
			for (const ModeCase& mc : validModes)
			{
				GrainSeparationMode m = GrainSeparationMode::Off;
				std::string problem = "stale";
				Require(ParseGrainSeparationMode(mc.raw, m, problem), std::string("valid mode: ") + mc.raw);
				Require(m == mc.want && problem.empty(), std::string("parsed mode matches and problem empty: ") + mc.raw);
			}

			// ParseGrainSeparationMode invalid tokens fail visibly and fall back to Off.
			const char* badModes[] = { "", "   ", "screen", "12", "medium", "auto2", "4+2" };
			for (const char* raw : badModes)
			{
				GrainSeparationMode m = GrainSeparationMode::Full;
				std::string problem;
				Require(!ParseGrainSeparationMode(raw, m, problem), std::string("invalid mode rejected: ") + raw);
				Require(m == GrainSeparationMode::Off && !problem.empty(),
					std::string("invalid mode falls back to Off with visible problem: ") + raw);
			}

			// ParseStepdownSharePercent valid boundary & interior values.
			struct ShareCase { const char* raw; double want; };
			const ShareCase validShares[] = {
				{ "1", 0.01 },
				{ "1.0", 0.01 },
				{ "12", 0.12 },
				{ " 12.5 ", 0.125 },
				{ "50", 0.50 },
				{ "50.0", 0.50 },
			};
			for (const ShareCase& sc : validShares)
			{
				double share = 0.0;
				std::string problem = "stale";
				Require(ParseStepdownSharePercent(sc.raw, share, problem), std::string("valid share: ") + sc.raw);
				Require(std::fabs(share - sc.want) < 1e-12 && problem.empty(),
					std::string("parsed share exact and problem empty: ") + sc.raw);
			}

			// ParseStepdownSharePercent invalid / out-of-range values fail visibly and fall back to 0.12.
			const char* badShares[] = { "", "0", "0.99", "-5", "50.01", "100", "12%", "abc", "NaN", "inf" };
			for (const char* raw : badShares)
			{
				double share = 0.25;
				std::string problem;
				Require(!ParseStepdownSharePercent(raw, share, problem), std::string("invalid share rejected: ") + raw);
				Require(std::fabs(share - kDefaultStepdownShare) < 1e-12 && !problem.empty(),
					std::string("invalid share falls back to 12% with visible problem: ") + raw);
			}

			// ClampStepdownShare domain protection.
			Require(std::fabs(ClampStepdownShare(std::numeric_limits<double>::quiet_NaN()) - kDefaultStepdownShare) < 1e-12,
				"NaN share clamps to default 12%");
			Require(std::fabs(ClampStepdownShare(-0.1) - kDefaultStepdownShare) < 1e-12,
				"negative share clamps to default 12%");
			Require(std::fabs(ClampStepdownShare(0.001) - kStepdownShareMin) < 1e-12,
				"below-min share clamps to 1%");
			Require(std::fabs(ClampStepdownShare(0.95) - kStepdownShareMax) < 1e-12,
				"above-max share clamps to 50%");

			// C8 repeat gate off fallback (GrainSepRepeatGateOff) + negative control.
			const FallbackCatalog::Decision engaged = GrainSepRepeatGateOff(true);
			Require(engaged.engaged && engaged.id == kRepeatGateOffFallbackId && !engaged.reason.empty() &&
				Contains(engaged.reason, "repeat gate"),
				"GrainSepRepeatGateOff(true) engages grain_sep_repeat_gate with visible reason");

			const FallbackCatalog::Decision released = GrainSepRepeatGateOff(false);
			Require(!released.engaged && released.id == kRepeatGateOffFallbackId && released.reason.empty(),
				"negative control: GrainSepRepeatGateOff(false) is disengaged");

			// Ladder RepeatGateDecision surfaces repeatGateEnabled=false on active tiers and releases on true / Off.
			{
				GrainTierLadder ladder;
				const double periodMs = 1000.0 / 24.0;
				GrainTierStepInput in = MakeAutoInput(0.0, 0.05 * periodMs, periodMs);
				in.repeatGateEnabled = false;
				const GrainTierStepResult rOff = ladder.Step(in);
				Require(rOff.activeTier == ActiveGrainTier::Full && rOff.repeatGateDecision.engaged &&
					rOff.repeatGateDecision.id == kRepeatGateOffFallbackId,
					"ladder engages grain_sep_repeat_gate when repeatGateEnabled=false on active tier");

				in.repeatGateEnabled = true;
				const GrainTierStepResult rOn = ladder.Step(in);
				Require(!rOn.repeatGateDecision.engaged,
					"ladder releases grain_sep_repeat_gate when repeatGateEnabled=true");

				in.repeatGateEnabled = false;
				in.mode = GrainSeparationMode::Off;
				const GrainTierStepResult rTierOff = ladder.Step(in);
				Require(!rTierOff.repeatGateDecision.engaged,
					"ladder releases grain_sep_repeat_gate when grain separation itself is Off");
			}
		}

		// S6: Auto Off recovery uses binary exponential backoff (10 s -> 20 s -> 40 s -> ... capped at 320 s)
		// on repeated failed Off -> Minimal probes (prevents rapid 10s/2s pulsing), AND recovers from Off
		// when no live GPU measurement arrives (real player stops measuring at Off).
		TEST_METHOD(AutoLadderOffRecoveryBacksOffAndRecoversWithoutLiveMeasurement)
		{
			const double periodMs = 1000.0 / 24.0;
			const double overMs = 0.16 * periodMs;
			const double calmMs = 0.05 * periodMs;
			auto makeNoMeas = [&](double nowMs) {
				GrainTierStepInput in = MakeAutoInput(nowMs, 0.0, periodMs);
				in.hasMeasurement = false;
				return in;
			};

			GrainTierLadder ladder;
			double t = 0.0;
			// Descend Full -> Lean -> Minimal -> Off (6 s sustained overload).
			ladder.Step(MakeAutoInput(t, overMs, periodMs));
			t += kGrainTierDownAfterMs;
			ladder.Step(MakeAutoInput(t, overMs, periodMs));
			t += kGrainTierDownAfterMs;
			ladder.Step(MakeAutoInput(t, overMs, periodMs));
			t += kGrainTierDownAfterMs;
			GrainTierStepResult r = ladder.Step(MakeAutoInput(t, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Off && ladder.OffRetryFailures() == 0,
				"S6: initial descent reaches Off with 0 failed probes");
			Require(std::fabs(ladder.OffRetryWaitMs() - kGrainTierUpCalmMs) < 1e-9,
				"S6: first Off probe wait is 1x kGrainTierUpCalmMs (10 s)");

			// Negative control / Probe 1 with NO live measurement: stays Off at 9999 ms, probes Minimal at 10000 ms.
			ladder.Step(makeNoMeas(t));
			r = ladder.Step(makeNoMeas(t + kGrainTierUpCalmMs - 1.0));
			Require(r.activeTier == ActiveGrainTier::Off, "S6: must not probe before 10 s");
			t += kGrainTierUpCalmMs;
			r = ladder.Step(makeNoMeas(t));
			Require(r.activeTier == ActiveGrainTier::Minimal,
				"S6: Off must probe Minimal after 10 s even without live measurement (no permanent stuck Off)");

			// Fail probe 1 (overloaded again for 2 s): back to Off, backoff doubles to 20 s!
			ladder.Step(MakeAutoInput(t, overMs, periodMs));
			t += kGrainTierDownAfterMs;
			r = ladder.Step(MakeAutoInput(t, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Off && ladder.OffRetryFailures() == 1,
				"S6: failed probe increments OffRetryFailures to 1");
			Require(std::fabs(ladder.OffRetryWaitMs() - 2.0 * kGrainTierUpCalmMs) < 1e-9,
				"S6: second Off probe wait doubles to 20 s");

			// Must NOT pulse back up at 10 s or 19.999 s!
			ladder.Step(makeNoMeas(t));
			r = ladder.Step(makeNoMeas(t + kGrainTierUpCalmMs));
			Require(r.activeTier == ActiveGrainTier::Off, "S6: no rapid 10 s pulsing after failed probe");
			r = ladder.Step(makeNoMeas(t + 2.0 * kGrainTierUpCalmMs - 1.0));
			Require(r.activeTier == ActiveGrainTier::Off, "S6: stays Off until 20 s backoff elapses");
			t += 2.0 * kGrainTierUpCalmMs;
			r = ladder.Step(makeNoMeas(t));
			Require(r.activeTier == ActiveGrainTier::Minimal, "S6: probes Minimal after 20 s backoff");

			// Fail probe 2 -> backoff doubles to 40 s.
			ladder.Step(MakeAutoInput(t, overMs, periodMs));
			t += kGrainTierDownAfterMs;
			r = ladder.Step(MakeAutoInput(t, overMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Off && ladder.OffRetryFailures() == 2,
				"S6: second failed probe increments OffRetryFailures to 2 (40 s wait)");
			Require(std::fabs(ladder.OffRetryWaitMs() - 4.0 * kGrainTierUpCalmMs) < 1e-9,
				"S6: third Off probe wait doubles to 40 s");

			// Recover on probe 3 when load genuinely drops -> climbs back to Full and resets backoff after calm.
			ladder.Step(makeNoMeas(t));
			t += 4.0 * kGrainTierUpCalmMs;
			r = ladder.Step(makeNoMeas(t));
			Require(r.activeTier == ActiveGrainTier::Minimal, "S6: probe 3 enters Minimal after 40 s");
			ladder.Step(MakeAutoInput(t, calmMs, periodMs));
			t += kGrainTierUpCalmMs;
			r = ladder.Step(MakeAutoInput(t, calmMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Lean, "S6: calm load climbs Minimal -> Lean");
			t += kGrainTierUpCalmMs;
			r = ladder.Step(MakeAutoInput(t, calmMs, periodMs));
			Require(r.activeTier == ActiveGrainTier::Full, "S6: calm load climbs Lean -> Full");
			ladder.Step(MakeAutoInput(t + kGrainTierNoticeCalmMs, calmMs, periodMs));
			Require(ladder.OffRetryFailures() == 0, "S6: sustained calm at Full resets Off retry backoff");
		}
	};
}
