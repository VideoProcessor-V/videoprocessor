// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P11a-f (refs/110 s2.2): the ambient, black-intent and LED-limit state of the renderer's intent interpreter
// items 2-5 (2026-10-17), moved out of LibplaceboVideoRenderer.cpp's Impl. It is `Vpv::HostState::Led::Intent`
// (core/hub/HostState.h), reached from the Impl code as `vpv.led.intent.x`. Data only; the members keep their
// old names, types, initial values and thread notes. intentMutex guards the ambient filter and the published
// statuses (SetAmbientLux and GetIntentStatus come from the GUI thread). The behaviour is in
// LedIntentMethods.inl (ConfigureIntentInterpreter, ConfigureIntentAmbient, IntentTargetBlackNits,
// EvaluateIntentBlackDisplay) and control/diagnostics/StatusMethods.inl (GetIntentStatus, SetAmbientLux).
// C++14 only.

#include <VP-V/core/lib/BlackIntent.h>
#include <VP-V/core/lib/DisplayIntent.h>
#include <VP-V/core/lib/IntentInterpreterSupport.h>

#include <VP-V/modules/colour/appearance/RoomLight.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace Vpv
{
	struct LedIntentState
	{
		mutable std::mutex intentMutex;
		AmbientAdapt::Settings ambientSettings;               // intentMutex: the filter settings: reflect, max black, taus
		AmbientAdapt::Filter ambientFilter;                   // intentMutex
		RoomLight::HeldState roomLight;                       // room_light product (33): the filter above, published on each reading
		bool roomLightFeed = false;                           // intentMutex: appearance or led_protect needs the filter fed (the one room_light sensor filter)
		BlackIntentStatus blackIntentStatus;                  // intentMutex
		DisplayIntentStatus displayIntentStatus;              // intentMutex
		BlackIntentMode intentBlackPublished = BlackIntentMode::Off;   // intentMutex
		bool intentDisplayPublished = false;                  // intentMutex
		IntentInterpreter::LedIntentLimits ledIntentLimitsSent;   // render thread
		uint64_t ledIntentModuleSeen = 0;                         // render thread: F181 module generation tracking
		bool ledShadowCapNoRoomLight = false;                 // render thread: led_protect on but room_light has no usable record
		int blackIntentLogged = -1;                           // render thread: steps below last logged
		std::string displayIntentLogged;                      // render thread
	};
}
