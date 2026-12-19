// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line helpers and state machine methods for Ambient::State (see AmbientState.h).
#include <VP-V/modules/colour/appearance/AmbientState.h>

#include <cmath>
#include <string>

namespace Ambient
{
	bool ParseMode(const std::string& value, Mode& mode)
	{
		if (value == "off") {
			mode = Mode::Off;
			return true;
		}
		if (value == "manual") {
			mode = Mode::Manual;
			return true;
		}
		if (value == "sensor") {
			mode = Mode::Sensor;
			return true;
		}
		return false;
	}

	bool ParseRoom(const std::string& value, Room& room)
	{
		if (value == "dark") {
			room = Room::Dark;
			return true;
		}
		if (value == "lit") {
			room = Room::Lit;
			return true;
		}
		return false;
	}

	void State::Configure(const Settings& value)
	{
		if (value == settings)
			return;
		// A different detector (mode, port, speed) starts over from the
		// saved room: its next reading decides at once. New thresholds, a
		// new hold or a new saved room keep what was sensed (audit
		// stage8-3-9-10b item 1: a Config Apply switched the profiles to
		// the saved room and back a second later).
		const bool detectorChanged = value.mode != settings.mode || value.port != settings.port ||
			value.baud != settings.baud;
		settings = value;
		candidateSince = -1.0;
		if (detectorChanged)
		{
			haveReading = false;
			lastReading = 0.0;
			lastLux = 0.0;
		}
		if (detectorChanged || !sensed)
		{
			sensorRoom = settings.room;
			sensed = false;
		}
	}

	bool State::AddReading(double lux, double now)
	{
		if (settings.mode != Mode::Sensor || !std::isfinite(lux) || lux < 0.0 || !std::isfinite(now))
			return false;
		lastReading = now;
		haveReading = true;
		lastLux = lux;
		Room wanted = sensorRoom;
		if (lux > settings.luxLit) wanted = Room::Lit;
		else if (lux <= settings.luxDark) wanted = Room::Dark;
		if (!sensed)
		{
			// The first reading decides at once (no hold at start).
			sensed = true;
			const bool changed = wanted != sensorRoom;
			sensorRoom = wanted;
			candidateSince = -1.0;
			return changed;
		}
		if (wanted == sensorRoom)
		{
			candidateSince = -1.0;
			return false;
		}
		if (candidateSince < 0.0 || candidateRoom != wanted)
		{
			candidateRoom = wanted;
			candidateSince = now;
		}
		if (now - candidateSince >= settings.holdSeconds)
		{
			sensorRoom = wanted;
			candidateSince = -1.0;
			return true;
		}
		return false;
	}

	bool State::DetectorLost(double now) const
	{
		return !haveReading || !std::isfinite(now) || !std::isfinite(lastReading) || now - lastReading > settings.lostSeconds;
	}

	bool State::Current(double now, Room& room) const
	{
		switch (settings.mode)
		{
		case Mode::Off: return false;
		case Mode::Manual:
			room = settings.room;
			return true;
		case Mode::Sensor:
			room = sensed && !DetectorLost(now) ? sensorRoom : settings.room;
			return true;
		}
		return false;
	}

	void State::ResetSensor()
	{
		sensed = false;
		candidateSince = -1.0;
	}
}
