// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Intent interpreter item 3: ambient adaptation (Light Sense analog, living
// rooms). docs/VP-intent-interpreter-design.md section 4. Pure logic: no
// renderer, GPU or configuration state.
//
// Model: veil V = lux x ambient_screen_reflect; effective black
// B_eff = B + strength x V, capped at ambient_max_black_nits (never below B),
// quantised to 1/6-stop steps of effective black (with hysteresis), applied at
// cuts (or slewed below 1 %/s on static pictures). Strength 0 (or the switch
// off) = the owner's black exactly (bit-identical).
//
// What it changes: only the target black the renderer renders to through the
// BT.1886 black point (LibplaceboRenderParameters::ResolveTargetBlack). BT.1886
// with a raised black lifts the bottom of the curve and converges on the same
// white, so code order (BTB < black < shadows < ... < WTW) is kept and the
// change falls off towards zero above the midtones; peak white never moves.
//
// Open (not built): the optional BT.2390 surround gamma between owner-set
// dark and lit endpoints (design section 4, "Adaptation").

#include <VP-V/core/lib/IntentDescriptor.h>

#include <cmath>

namespace AmbientAdapt
{
    struct Settings
    {
        bool enabled = false;               // ambient_adapt
        double strength = 1.0;              // ambient_adapt_strength 0..1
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
    // Hysteresis: the step only changes once the continuous value is this far
    // (in steps) outside the current step, so a boundary never flickers.
    constexpr double kHysteresisSteps = 0.25;
    // Slew without cuts: below 1 %/s of the value (design).
    constexpr double kSlewPerSecond = 0.009;
    // The smallest black the step grid / slew is relative to (a zero display
    // black; libplacebo's PL_COLOR_HDR_BLACK is 1e-6).
    constexpr double kMinGridNits = 1e-4;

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

    // The function changes anything at all.
    bool Active(const Settings& s);

    // B_eff for the smoothed lux (unquantised). Monotonic in lux; never below
    // B; capped at max(B, maxBlackNits). Off / strength 0: B exactly.
    double EffectiveBlackNits(const Settings& s, double displayBlackNits, double smoothedLux);

    // B_eff quantised to the step grid B x 2^(k/6), rounded DOWN (never above
    // the wanted value, so never above the cap). B itself is a grid point: off
    // / strength 0 / no veil returns B exactly. Stateless (no hysteresis).
    double QuantisedBlackNits(const Settings& s, double displayBlackNits, double smoothedLux);

    // The same with hysteresis against the previously quantised value (what
    // the filter wanted last time; pass B the first time): the step changes
    // only when the continuous position leaves [k_prev - h, k_prev + 1 + h)
    // (h = kHysteresisSteps), so a value hovering at a boundary keeps its step.
    // Never above the cap. Off / strength 0 returns B exactly.
    double QuantisedBlackNits(const Settings& s, double displayBlackNits, double smoothedLux,
        double previousQuantisedNits);

    // When the renderer may move from `appliedNits` to `wantedNits`: at a cut
    // at once; on a picture without cuts a slew below 1 %/s (kSlewPerSecond of
    // the smaller of the two values per second of `secondsSinceLastStep`, the
    // time since this was last evaluated). Returns the value to apply now
    // (== appliedNits, bit for bit, when nothing should change).
    double NextAppliedBlackNits(double appliedNits, double wantedNits, bool atCut, double secondsSinceLastStep);

    // Fills the plain-data status.
    void FillStatus(const Settings& s, const Filter& f, double displayBlackNits, double appliedNits,
        AmbientIntentStatus& out);
}
