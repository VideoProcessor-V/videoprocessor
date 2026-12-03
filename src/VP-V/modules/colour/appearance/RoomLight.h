// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// colour.appearance: the room-light reader of the appearance stage (CF-1 CAM-2).
//
// ONE sensor filter exists: the LED intent's AmbientAdapt::Filter (median of 5, log-lux EMA, hold 60 s then decay on
// loss). The LED intent PUBLISHES its state as the room_light product (Record below, held state like P14); this header
// only READS it. Nothing here is a second estimator: the extra Smoother is the appearance path's own slow adaptation
// (minutes, owner answer Q3) applied to the already filtered lux, and it is the only thing that differs from the filter.
//
//   lux -> surround (CIE dark / dim / average): F, c, Nc interpolated continuously in log-lux between lux_dark and
//          lux_lit, dim at the geometric middle (refs/125 s4).
//   lux -> screen veil (cd/m2) = lux x ambient_screen_reflect, capped by ambient_max_black_nits (the old ambient_adapt
//          physics, now inside the one owner).
//   manual presets: Cinema = dark, Living low = dim, Living lit = average (a preset ignores the sensor).
//   changes land at a cut, or as a slew below 1 %/s of the value.
//
// General, not fixed: the anchors, the reflect factor, the cap and the taus are parameters; no room, lux or rate is
// hard-coded beyond the documented defaults of the existing [ambient] keys.

#include "Cam16.h"

#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace RoomLight
{
	// The room the appearance stage assumes. Auto reads the sensor (the published record).
	enum class Room { Cinema, LivingLow, LivingLit, Auto };

	// What the LED intent publishes each time its filter changes (the room_light product record).
	struct Record
	{
		double smoothedLux = 0.0;   // the filter's value, exactly 0 while invalid or dark
		bool valid = false;         // a reading is being tracked
		bool holding = false;       // sensor lost, last value held (up to 60 s)
		bool decaying = false;      // sensor lost, value decaying toward off
		bool lost = false;          // decayed to off
		uint64_t seq = 0;           // publish counter
	};

	Record MakeRecord(const AmbientAdapt::Filter& filter, uint64_t seq);

	// The room_light held state (product 33): ONE writer (the LED intent, on each sensor reading), any thread reads the latest
	// sealed record (lag >= 1, no live fill). A mutex guards ~48 B read once per frame.
	class HeldState
	{
	public:
		void Reset();
		uint64_t Publish(Record r);
		// False while nothing was published: the reader treats the room as unknown (dark assumed, said in the status).
		bool ReadLatest(Record& out) const;
		uint64_t Serial() const;

	private:
		mutable std::mutex m_;
		Record rec_;
		uint64_t serial_ = 0;
	};

	struct Anchors
	{
		double luxDark = 8.0;    // [ambient] lux_dark: at or below this the room is dark
		double luxLit = 20.0;    // [ambient] lux_lit: at or above this the room is average
	};

	Cam16::Surround Lerp(const Cam16::Surround& a, const Cam16::Surround& b, double t);

	// Continuous surround from the smoothed lux: dark at lux_dark, dim at the geometric middle, average at lux_lit.
	Cam16::Surround SurroundForLux(double lux, const Anchors& a);

	Cam16::Surround PresetSurround(Room room);

	// Screen veil in cd/m2: reflected room light, capped (ambient_max_black_nits). 0 lux or 0 reflect: exactly 0.
	double VeilNits(double lux, double reflectNitsPerLux, double maxBlackNits);

	// The appearance path's slow adaptation of the room: an asymmetric one-pole in log-lux with MINUTES time constants
	// (up 60 s, down 180 s: refs/125 s4, owner Q3 (a)), landing at cuts or slewing below 1 %/s of the value on a static
	// picture. The LED path keeps the filter's own taus (they are the Filter's settings and are not touched).
	constexpr double kAppearanceTauUpSeconds = 60.0;
	constexpr double kAppearanceTauDownSeconds = 180.0;

	class Smoother
	{
	public:
		void Reset() { m_init = false; }
		bool Initialised() const { return m_init; }

		// `lux`: the room_light value; `atCut`: a displayed cut happened since the last step; `now`: monotonic seconds.
		double Step(double lux, bool atCut, double now, double tauUp = kAppearanceTauUpSeconds, double tauDown = kAppearanceTauDownSeconds);

		double Lux() const;

	private:
		bool m_init = false;
		double m_ema = 0.0;
		double m_applied = 0.0;
		double m_last = 0.0;
	};

	struct Resolved
	{
		Cam16::Surround surround = Cam16::kSurroundDark;
		double veilNits = 0.0;
		double appliedLux = 0.0;
		bool fromSensor = false;
		bool sensorHeld = false, sensorDecaying = false, sensorMissing = false;   // CAM-4: the sensor states that reach the Fallbacks line
		std::string status;          // plain text for the Ctrl+I / Config status line
	};

	struct Params
	{
		Room room = Room::Cinema;
		Anchors anchors;
		double reflectNitsPerLux = 0.01;
		double maxBlackNits = 1.0;
	};

	// One step: a preset ignores the sensor (and clears the smoother so a later Auto starts from the live value); Auto reads
	// the record. A lost sensor is never silent: the filter holds, then decays, and the status says which.
	Resolved Resolve(const Params& p, const Record& record, Smoother& smoother, bool atCut, double now);
}
