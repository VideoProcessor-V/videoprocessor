// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "IntentMotionMethods.h"
#include "IntentMotionStep.h"
#include <VP-V/modules/colour/appearance/AppearanceStage.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace Vpv
{
	namespace IntentMotion
	{
		// ---- Intent interpreter items 2-5 (2026-10-17) ----
		// The switches and settings from the active profile (render loop, per frame;
		// each consumer logs only on a change).
		void Configure(MotionIntentState& state, const VpvRenderer::Fields& s,
			const ContentIntent::Observer* contentIntent, bool appearanceActive)
		{
			IntentInterpreter::Switches switches;
			switches.content = s.intentContent;
			switches.motion = s.intentMotion;
			switches.ambient = AppearanceStage::AmbientAdaptOn(s.ambientAdapt, s.ambientAdaptReplaced, appearanceActive);   // CF1-G7b
			switches.black = s.intentBlack != BlackIntentMode::Off;
			switches.display = s.intentDisplay;
			IntentInterpreter::MotionSettings motion;
			motion.policy = s.intentMotionPolicy;
			motion.minScale = s.intentMotionMin;
			motion.minShotSeconds = s.intentMotionMinShotSeconds;
			motion.easeSeconds = s.intentEaseSeconds;
			motion.rolloffOn = s.dejudderMotionRolloff;
			state.intentInterpreter->Configure(switches, motion);
			if (switches.Any() && contentIntent)
			{
				const ContentIntentStatus content = contentIntent->Status();
				state.intentInterpreter->SetContentField(IntentField<ContentClass>::Make(content.content,
					content.content == ContentClass::Unknown ? IntentSource::Off : content.source));
			}
		}

		// led_protect's share under the fade model (intent_ease_s; owner decision
		// 2026-10-17). At the shot's first displayed frame: the share measured from
		// the queued frames when they gave statistics, otherwise the previous share
		// carried over; over the first intent_ease_s it follows the shot's newer
		// measurements rate-limited (the full 0..1 range per intent_ease_s), then it
		// holds for the rest of the shot. intent_ease_s 0: the measured share at once
		// (as before).
		double EaseBlackShareStep(MotionIntentState& state, double easeSeconds, double measured,
			bool haveMeasurement, double dtSeconds)
		{
			const bool finiteMeasured = std::isfinite(measured);
			const double safeMeasured = finiteMeasured ? measured : (state.blackShareValid ? state.blackShareApplied : 0.0);
			const bool validMeasurement = haveMeasurement && finiteMeasured;
			if (!std::isfinite(easeSeconds) || !(easeSeconds > 0.0))
			{
				state.blackShareValid = false;
				return safeMeasured;
			}
			const uint64_t shot = state.intentInterpreter ? state.intentInterpreter->DisplayedShotStart() : 0ull;
			if (!state.blackShareValid || shot != state.blackShareShot)
			{
				state.blackShareShot = shot;
				if (validMeasurement || !state.blackShareValid)
					state.blackShareApplied = safeMeasured;   // provisional at the cut (carried over without statistics)
				state.blackShareValid = true;
				state.blackShareEase.Start(easeSeconds);
				return state.blackShareApplied;
			}
			const double dt = std::isfinite(dtSeconds) ? (std::min)(0.25, (std::max)(0.0, dtSeconds)) : 0.0;
			state.blackShareApplied = state.blackShareEase.Step(state.blackShareApplied, safeMeasured, 1.0, dt, validMeasurement);
			return state.blackShareApplied;
		}

		double EaseBlackShare(MotionIntentState& state, double easeSeconds, double measured, bool haveMeasurement)
		{
			const auto nowTime = std::chrono::steady_clock::now();
			const bool wasValid = state.blackShareValid;
			const uint64_t prevShot = state.blackShareShot;
			const uint64_t shot = state.intentInterpreter ? state.intentInterpreter->DisplayedShotStart() : 0ull;
			const double dt = (wasValid && shot == prevShot)
				? std::chrono::duration<double>(nowTime - state.blackShareTime).count()
				: 0.0;
			const double result = EaseBlackShareStep(state, easeSeconds, measured, haveMeasurement, dt);
			if (state.blackShareValid)
				state.blackShareTime = nowTime;
			return result;
		}
	}
}
