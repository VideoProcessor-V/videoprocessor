// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The room-light sensor filter (the ONE sensor filter): median of 5, log-lux EMA, hold then decay on sensor loss.
// Pure logic: no renderer, GPU or configuration state. Its smoothed lux is published as the room_light product
// (modules/colour/appearance/RoomLight.h) and feeds colour appearance and the LED shadow cap.
// The ambient_adapt black-lift correction that was built on it was retired 2026-12-05 (owner 2026-11-12);
// nothing lifts the render target black any more.

#include <VP-V/core/lib/IntentDescriptor.h>

#include <cmath>

namespace AmbientAdapt
{
    struct Settings
    {
        double screenReflectNitsPerLux = 0.01;  // ambient_screen_reflect (cd/m2 per lux; owner calibration)
        double maxBlackNits = 1.0;          // ambient_max_black_nits (cap on B_eff)
        double tauUpSeconds = 15.0;         // ambient_tau_up_s (room getting brighter)
        double tauDownSeconds = 90.0;       // ambient_tau_down_s (room getting darker)
    };

    // ---- Documented constants (taste / plumbing, never fitted) ----
    // The median window (design: median of 5 rejects flicker and a person
    // walking past: up to two outliers in five readings change nothing).
    constexpr int kMedianWindow = 5;
    // The log-lux filter works on log2(lux + kLuxOffset) so 0 lux (a dark
    // room, manual mode "dark") is a finite state and maps back to exactly 0.
    // 0.5 lux is darker than any lit living room; the veil there is far below
    // one quantisation step for any plausible ambient_screen_reflect.
    constexpr double kLuxOffset = 0.5;
    // No reading for this long = sensor lost (the GUI feeds about 1 Hz).
    constexpr double kSensorLossSeconds = 5.0;
    // After a loss the last value is held this long (a reconnecting USB
    // sensor, a brief GUI stall), then decays toward off (0 lux) with
    // kDecayTauSeconds; below kOffLux it is off (invalid, lux 0).
    constexpr double kHoldSeconds = 60.0;
    constexpr double kDecayTauSeconds = 60.0;
    constexpr double kOffLux = 0.01;
    // Quantisation: steps of 1/6 stop of effective black, B x 2^(k/6).
    constexpr double kStepsPerStop = 6.0;
    // Slew without cuts: below 1 %/s of the value (design).
    constexpr double kSlewPerSecond = 0.009;

    // The lux filter: median of 5, asymmetric EMA in log-lux, hold then decay
    // toward off on sensor loss. Times are seconds on one monotonic clock.
    class Filter
    {
    public:
        void Configure(const Settings& settings) { m_settings = settings; }
        const Settings& GetSettings() const { return m_settings; }

        // A reading (lux >= 0; negative is clamped to 0). Non-finite readings
        // are ignored (they do not count as a reading for loss handling).
        void AddReading(double lux, double now);
        // Advance time without a reading (sensor loss handling).
        void Tick(double now);

        bool Valid() const { return m_valid; }
        // The smoothed room light; exactly 0 while invalid or dark.
        double SmoothedLux() const;
        bool Holding() const { return m_phase == Phase::Holding; }
        bool Decaying() const { return m_phase == Phase::Decaying; }
        // The sensor went away and the value decayed to off.
        bool Lost() const { return m_phase == Phase::Lost; }
        void Reset();

    private:
        enum class Phase { None, Tracking, Holding, Decaying, Lost };

        static double Alpha(double dt, double tau);

        Settings m_settings;
        bool m_valid = false;
        bool m_haveState = false;
        double m_state = 0.0;           // log2(lux + kLuxOffset)
        double m_lastUpdate = 0.0;
        double m_lastReading = 0.0;
        double m_window[kMedianWindow] = {};
        int m_windowCount = 0;
        int m_windowNext = 0;
        Phase m_phase = Phase::None;
    };
}
