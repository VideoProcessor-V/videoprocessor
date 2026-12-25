// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "LedIntentMethods.h"

#include <DebugLog.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>

#include <string>

namespace Vpv
{
	namespace LedIntent
	{
		double RoomLightAmbientBlackNits(const RoomLight::Record& r, double reflectNitsPerLux, double maxBlackNits,
			double displayBlackNits, bool ledProtect)
		{
			if (!ledProtect || !r.valid || r.lost)
				return 0.0;
			const double veil = RoomLight::VeilNits(r.smoothedLux, reflectNitsPerLux, maxBlackNits);
			return veil > displayBlackNits ? veil : 0.0;
		}

		// The one room_light sensor filter: configured from the [ambient] keys, fed whenever appearance or led_protect reads
		// the room_light product. ambient_adapt is retired (owner 2026-11-12): nothing lifts the render target black.
		void ConfigureAmbient(LedIntentState& ledIntent, const VpvRenderer::Fields& s)
		{
			AmbientAdapt::Settings ambient;
			ambient.screenReflectNitsPerLux = s.ambientScreenReflect;
			ambient.maxBlackNits = s.ambientMaxBlackNits;
			ambient.tauUpSeconds = s.ambientTauUpSeconds;
			ambient.tauDownSeconds = s.ambientTauDownSeconds;
			std::lock_guard<std::mutex> guard(ledIntent.intentMutex);
			ledIntent.intentBlackPublished = s.intentBlack;
			ledIntent.intentDisplayPublished = s.intentDisplay;
			ledIntent.roomLightFeed = (s.appearance || s.intentBlack == BlackIntentMode::LedProtect) && !s.pipelineOriginalPathway;
			const AmbientAdapt::Settings& was = ledIntent.ambientSettings;
			if (was.screenReflectNitsPerLux != ambient.screenReflectNitsPerLux || was.maxBlackNits != ambient.maxBlackNits ||
				was.tauUpSeconds != ambient.tauUpSeconds || was.tauDownSeconds != ambient.tauDownSeconds)
			{
				ledIntent.ambientSettings = ambient;
				ledIntent.ambientFilter.Configure(ambient);
				DebugLog::Log("Room light filter: screen_reflect=%.4f cd/m2 per lux max_black=%.3f nits tau up %.0f s down %.0f s",
					ambient.screenReflectNitsPerLux, ambient.maxBlackNits, ambient.tauUpSeconds, ambient.tauDownSeconds);
			}
		}

		// The black the frame renders to: the owner's sdr_black_nits exactly (ambient_adapt is retired, nothing lifts it).
		// Still moves the shot observer's display position (motion intent decides at the same cuts).
		double TargetBlackNits(LedIntentState& /*ledIntent*/, MotionIntentState& motionIntent,
			double sdrBlackNits, uint64_t sourceSequence)
		{
			motionIntent.intentInterpreter->AdvanceDisplay(sourceSequence);
			return sdrBlackNits;
		}

		// Black protection (report / led_protect) for the shot on screen, the display
		// mapping readout, and the LED's intent limits; per rendered frame, cheap
		// (pure), logged on a change only.
		void EvaluateBlackDisplay(LedIntentState& ledIntent, MotionIntentState& motionIntent,
			const VpvRenderer::Fields& activeSettings, double sdrBlackNits,
			LedDrive::DynamicDriveFrame& dynamicDrive,
			const SceneDescriptor& scene, const DisplayProfile& display)
		{
			const BlackIntentMode mode = activeSettings.intentBlack;
			BlackIntentStatus black;
			black.mode = mode;
			double share = 0.0;
			if (mode != BlackIntentMode::Off)
			{
				const BlackIntent::ShadowStats shadows = motionIntent.intentInterpreter->DisplayedShadows();
				IntentField<float> l1;
				if (scene.sceneMin.present)
					l1 = IntentField<float>::Make(scene.sceneMin.nits, IntentSource::DvL1);
				black = BlackIntent::Evaluate(mode, shadows, l1, display.peakNits, display.blackNits);
				black.mode = mode;
				if (mode == BlackIntentMode::LedProtect)
				{
					share = IntentMotion::EaseBlackShare(motionIntent, activeSettings.intentEaseSeconds,
						BlackIntent::LedMinimumShare(shadows, display.peakNits, display.blackNits), shadows.valid);
					black.ledMinimumShare = static_cast<float>(share);
				}
				else
					motionIntent.blackShareValid = false;
				const int logged = black.valid ? black.stepsBelow * 1000 + static_cast<int>(share * 100.0 + 0.5) : -2;
				if (logged != ledIntent.blackIntentLogged)
				{
					ledIntent.blackIntentLogged = logged;
					DebugLog::Log("Black intent: %s %s: %d of %d shadow steps below %.5f nits (display black %.5f, "
						"L1 min %s, p1/p5/p10 %.5f/%.5f/%.5f nits) LED minimum share %.3f",
						ToString(mode), black.valid ? "valid" : "no statistics", black.stepsBelow, black.stepsTotal,
						black.thresholdNits, display.blackNits,
						l1.valid ? std::to_string(l1.value).c_str() : "absent", shadows.p1Nits, shadows.p5Nits, shadows.p10Nits, share);
				}
				if (black.valid)
					motionIntent.intentInterpreter->SetBlackField(IntentField<float>::Make(static_cast<float>(black.stepsBelow),
						l1.valid ? IntentSource::DvL1 : IntentSource::Inferred));
			}
			else
				ledIntent.blackIntentLogged = -1;
			DisplayIntentStatus mapping;
			if (activeSettings.intentDisplay)
			{
				mapping = DisplayIntent::Evaluate(true, scene, display, 0.0);
				mapping.enabled = true;
				if (ledIntent.displayIntentLogged != mapping.line)
				{
					ledIntent.displayIntentLogged = mapping.line;
					DebugLog::Log("Display intent: %s", mapping.line[0] ? mapping.line : "no scene maximum");
				}
				if (mapping.valid)
					motionIntent.intentInterpreter->SetDisplayField(IntentField<float>::Make(mapping.compressionStops,
						mapping.sceneMaxSource));
			}
			else
				ledIntent.displayIntentLogged.clear();
			IntentInterpreter::LedIntentLimits limits;
			{
				std::lock_guard<std::mutex> guard(ledIntent.intentMutex);
				RoomLight::Record room;
				const bool haveRoom = ledIntent.roomLight.ReadLatest(room);
				const bool ledProtect = mode == BlackIntentMode::LedProtect;
				limits.ambientBlackNits = haveRoom ? RoomLightAmbientBlackNits(room, activeSettings.ambientScreenReflect,
					activeSettings.ambientMaxBlackNits, sdrBlackNits, ledProtect) : 0.0;
				ledIntent.ledShadowCapNoRoomLight = ledProtect && !(haveRoom && room.valid && !room.lost);
				ledIntent.blackIntentStatus = black;
				ledIntent.displayIntentStatus = mapping;
			}
			limits.shadowMinimumShare = share;
			// F181: clear cached protection floor when Dynamic Drive module is recreated so led_protect re-sends on restart.
			const bool moduleChanged = ledIntent.ledIntentModuleSeen != dynamicDrive.ModuleGeneration();
			if (moduleChanged)
				ledIntent.ledIntentLimitsSent = IntentInterpreter::LedIntentLimits{};
			if ((moduleChanged || IntentInterpreter::LedLimitsDiffer(limits, ledIntent.ledIntentLimitsSent)) &&
				dynamicDrive.SendIntentLimits(limits.shadowMinimumShare, limits.ambientBlackNits, sdrBlackNits))
			{
				ledIntent.ledIntentLimitsSent = limits;
				ledIntent.ledIntentModuleSeen = dynamicDrive.ModuleGeneration();
			}
		}
	}
}
