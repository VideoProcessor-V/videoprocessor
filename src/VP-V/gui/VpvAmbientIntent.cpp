// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage 9 ambient, content intent, intent interpreter and startup active-picture
// look-ahead helpers in namespace VpvGui (zero out-of-line Bill methods).
#include "pch.h"

#include "VpvGuiController.h"
#include "VideoProcessorApp.h"

#include <VP-V/core/lib/IntentInterpreterSupport.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>

namespace VpvGui
{
// Stage 9: the room as the rules' `ambient` variable ("" when off).
std::string CurrentAmbientValue(const VpvGuiInternal::DialogState& s)
{
	if (s.ambientConfigured.mode == Ambient::Mode::Off)
		return std::string();
	if (s.ambientOverride)
		return Ambient::Name(s.ambientOverrideRoom);
	Ambient::Room room = Ambient::Room::Dark;
	if (!s.ambientState.Current(static_cast<double>(GetTickCount64()) / 1000.0, room))
		return std::string();
	return Ambient::Name(room);
}

// Re-evaluates the profile rules when the room changed.
void UpdateAmbient(VpvGuiInternal::DialogState& s,
	const char* reason,
	const std::function<void(const char*)>& refreshProfiles)
{
	const std::string value = CurrentAmbientValue(s);
	if (value == s.ambientValue)
		return;
	DebugLog::Log("Room lights: %s -> %s (%s)",
		s.ambientValue.empty() ? "off" : s.ambientValue.c_str(),
		value.empty() ? "off" : value.c_str(),
		reason ? reason : "");
	s.ambientValue = value;
	if (refreshProfiles)
		refreshProfiles(reason);
}

// 9b: the sensor reader runs while mode is sensor and a port is set; it is
// restarted when the port or speed changes.
void ConfigureAmbientSensor(VpvGuiInternal::DialogState& s)
{
	const bool originalPath = s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	const Ambient::Settings& cfg = s.ambientConfigured;
	if (originalPath || cfg.mode != Ambient::Mode::Sensor || cfg.port.empty())
	{
		if (s.ambientSensor.Running())
		{
			s.ambientSensor.Stop();
			DebugLog::Log("Room light sensor: stopped");
		}
		return;
	}
	if (s.ambientSensor.Running() &&
		s.ambientSensor.Port() == cfg.port &&
		s.ambientSensor.Baud() == cfg.baud)
		return;
	s.ambientSensorSequence = 0;
	s.ambientSensor.Start(cfg.port, cfg.baud,
		[] { return LedDrive::CreateWin32SerialPort(); });
}

// Once a second: the newest reading into the state; a detector that went
// quiet falls back to the saved room, and its next reading decides at once.
void PollAmbientSensor(VpvGuiInternal::DialogState& s)
{
	const double now = static_cast<double>(GetTickCount64()) / 1000.0;
	double lux = 0.0;
	if (s.ambientSensor.Newest(s.ambientSensorSequence, lux))
		s.ambientState.AddReading(lux, now);
	else if (s.ambientState.Sensed() && s.ambientState.DetectorLost(now))
	{
		DebugLog::Log(
			"Room light sensor: no reading for %.0f s; using the saved room (%s)",
			s.ambientConfigured.lostSeconds,
			Ambient::Name(s.ambientConfigured.room));
		s.ambientState.ResetSensor();
	}
}

void PollAmbientSensorOnTimer(VpvGuiInternal::DialogState& s,
	const std::function<void(const char*)>& refreshProfiles)
{
	if (s.ambientConfigured.mode != Ambient::Mode::Sensor)
		return;
	PollAmbientSensor(s);
	UpdateAmbient(s, "ambient-sensor", refreshProfiles);
}

// Content intent: the renderer's content class as the rules' `content`
// variable ("" while intent_content is off or nothing is classified).
// The last classification is held across renderer stops/restarts
// (ContentRuleHold) and changes only on a real classification change.
void UpdateContentIntent(VpvGuiInternal::DialogState& s,
	IVideoRenderer* renderer,
	RendererState rendererState,
	const char* reason,
	const std::function<void(const char*)>& refreshProfiles)
{
	ContentIntentStatus status;
	const bool rendering = renderer != nullptr &&
		rendererState == RendererState::RENDERSTATE_RENDERING;
	const bool statusAvailable = rendering &&
		VpvCalls::GetContentIntentStatus(renderer, status);
	if (!statusAvailable)
		status = ContentIntentStatus();
	if (rendering)
		s.contentStatus = status;
	const std::string value =
		s.contentRuleHold.Update(rendering, statusAvailable, status);
	if (value == s.contentValue)
		return;
	DebugLog::Log("Content intent: rules see content=%s (was %s; %s, %s)",
		value.empty() ? "(empty)" : value.c_str(),
		s.contentValue.empty() ? "(empty)" : s.contentValue.c_str(),
		DisplayName(status.source),
		reason ? reason : "");
	s.contentValue = value;
	if (refreshProfiles)
		refreshProfiles(reason);
}

// Owner 2026-10-17: the active-picture look-ahead for a renderer start.
size_t StartupActivePictureLookaheadFrames(
	VpvGuiInternal::DialogState& s,
	CVideoProcessorApp& app,
	bool profileQueueDefaultsCaptured,
	size_t queueCapacity)
{
	if (profileQueueDefaultsCaptured || s.activePictureLookaheadConfigured)
	{
		s.activePictureLookaheadAutomatic = profileQueueDefaultsCaptured
			? !s.activePictureLookaheadLoggedConfigured
			: false;
		return app.GetActivePictureLookaheadFrames();
	}
	s.activePictureLookaheadAutomatic = true;
	const size_t frames = QueueLookahead::ResolveActivePictureLookahead(
		false, 0, false, app.GetQueueSteadyReserveFrames(), queueCapacity);
	if (frames != app.GetActivePictureLookaheadFrames())
	{
		DebugLog::Log(
			"Queue: active_picture_lookahead_frames=%zu (auto; no queue profile, target=%zu queue_size=%zu)",
			frames, app.GetQueueSteadyReserveFrames(), queueCapacity);
		app.SetActivePictureLookaheadFrames(frames);
	}
	return frames;
}

// Bug hunt 3 F2: the startup look-ahead and whether it is automatic.
void ApplyStartupActivePictureLookahead(
	VpvGuiInternal::DialogState& s,
	CVideoProcessorApp& app,
	IVideoRenderer* renderer,
	bool profileQueueDefaultsCaptured,
	size_t queueCapacity)
{
	if (!renderer)
		return;
	const size_t frames = StartupActivePictureLookaheadFrames(
		s, app, profileQueueDefaultsCaptured, queueCapacity);
	VpvCalls::SetActivePictureLookaheadAutomatic(
		renderer, s.activePictureLookaheadAutomatic);
	renderer->SetActivePictureLookaheadFrames(frames);
}

// Intent interpreter items 2-5: once a second, pass room lux to the renderer
// and poll intent status for overlay and crash state.
void UpdateIntentInterpreter(VpvGuiInternal::DialogState& s,
	IVideoRenderer* renderer,
	RendererState rendererState)
{
	const bool rendering = renderer != nullptr &&
		rendererState == RendererState::RENDERSTATE_RENDERING;
	IntentStatus status;
	if (rendering)
	{
		const double now = static_cast<double>(GetTickCount64()) / 1000.0;
		double lux = 0.0;
		const Ambient::Room overrideRoom = s.ambientOverrideRoom;
		const bool valid = IntentInterpreter::AmbientLuxFromDetector(
			s.ambientState, now, lux,
			s.ambientOverride ? &overrideRoom : nullptr);
		VpvCalls::SetAmbientLux(renderer, lux, valid, now);
		if (!VpvCalls::GetIntentStatus(renderer, status))
			status = IntentStatus();
	}
	s.intentStatus = status;
	const std::string keys[3] = {
		IntentInterpreter::MotionLogKey(status.motion),
		IntentInterpreter::BlackLogKey(status.black),
		IntentInterpreter::DisplayIntentLine(status.display)
	};
	static const char* const kNames[3] = {
		"Motion intent", "Black", "Display"
	};
	for (int i = 0; i < 3; ++i)
	{
		if (keys[i] == s.intentLogKeys[i])
			continue;
		if (rendering || keys[i].empty())
		{
			DebugLog::Log("Intent interpreter: %s: %s",
				kNames[i], keys[i].empty() ? "off" : keys[i].c_str());
		}
		s.intentLogKeys[i] = keys[i];
	}
}

// "sports (inferred)" / "film (from metadata)"; empty while the switch is off.
CString ContentIntentLine(const VpvGuiInternal::DialogState& s)
{
	return ContentIntentLine(s.contentStatus);
}

CString AmbientOverlayLine(const VpvGuiInternal::DialogState& s)
{
	VpStatusText::AmbientFacts facts;
	facts.enabled = s.ambientConfigured.mode != Ambient::Mode::Off;
	if (facts.enabled)
	{
		facts.value = CurrentAmbientValue(s);
		facts.keyOverride = s.ambientOverride;
		facts.manual = s.ambientConfigured.mode == Ambient::Mode::Manual;
		facts.portSet = !s.ambientConfigured.port.empty();
		facts.sensed = facts.portSet && s.ambientState.Sensed();
		facts.lux = facts.sensed ? s.ambientState.LastLux() : 0.0;
	}
	return VpvGui::AmbientLine(facts);
}

// Backup key (settings first): flips dark / lit until restart or a Config
// change of [ambient]; a second press ends the override.
void OnCommandRoomLights(VpvGuiInternal::DialogState& s,
	const std::function<void(const char*)>& refreshProfiles)
{
	if (s.ambientConfigured.mode == Ambient::Mode::Off)
	{
		if (!s.ambientKeyOffLogged)
			DebugLog::Log("Room lights key ignored: [ambient] mode is off");
		s.ambientKeyOffLogged = true;
		return;
	}
	if (s.ambientOverride)
		s.ambientOverride = false;
	else
	{
		s.ambientOverrideRoom = CurrentAmbientValue(s) == "lit"
			? Ambient::Room::Dark
			: Ambient::Room::Lit;
		s.ambientOverride = true;
	}
	ToggleKeyOverride(s, "room lights", CString(Ambient::Name(s.ambientOverrideRoom)));
	UpdateAmbient(s, "ambient-key", refreshProfiles);
}
} // namespace VpvGui
