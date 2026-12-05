// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Intent interpreter items 2-5 (2026-10-17): small pure helpers shared by the
// renderer and the GUI, kept here so they are CPU-tested:
// - the lux the GUI hands the renderer (IRenderer::SetAmbientLux) from the
//   [ambient] detector (contract: sensor = newest reading; manual lit =
//   lux_lit, dark = 0 lux; off or detector lost = invalid);
// - change detection for the LED intent limits.

#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>
#include <VP-V/modules/colour/appearance/AmbientState.h>

#include <cmath>
#include <cstdio>
#include <string>

namespace IntentInterpreter
{
    // The renderer's ambient input from the GUI's room detector.
    // manualRoomOverride: the room a key override set (manual mode only).
    inline bool AmbientLuxFromDetector(const Ambient::State& state, double nowSeconds, double& lux,
        const Ambient::Room* manualRoomOverride = nullptr)
    {
        lux = 0.0;
        const Ambient::Settings& s = state.GetSettings();
        switch (s.mode)
        {
        case Ambient::Mode::Manual:
            lux = (manualRoomOverride ? *manualRoomOverride : s.room) == Ambient::Room::Lit ? s.luxLit : 0.0;
            return true;
        case Ambient::Mode::Sensor:
            if (!state.Sensed() || state.DetectorLost(nowSeconds) || !std::isfinite(state.LastLux()))
                return false;
            lux = state.LastLux() < 0.0 ? 0.0 : state.LastLux();
            return true;
        default:
            return false;
        }
    }

    // What the renderer last handed LedDriveModule::SetIntentLimits.
    struct LedIntentLimits
    {
        double shadowMinimumShare = 0.0;
        double ambientBlackNits = 0.0;
    };

    inline bool LedLimitsDiffer(const LedIntentLimits& a, const LedIntentLimits& b)
    {
        return std::fabs(a.shadowMinimumShare - b.shadowMinimumShare) >= 0.005 ||
            std::fabs(a.ambientBlackNits - b.ambientBlackNits) > 1e-6 ||
            ((a.shadowMinimumShare == 0.0) != (b.shadowMinimumShare == 0.0));
    }

    // ---- the GUI's text (stats overlay lines, crash state, log; empty = off) ----
    inline std::string MotionIntentLine(const MotionIntentStatus& m)
    {
        if (!m.enabled) return std::string();
        char text[256];
        std::snprintf(text, sizeof(text), "%s x%.2f (%s), shot pan %.3f h/s spread %.3f edge %.2f J %.2f (%s), next x%.2f; %s",
            ToString(m.policy), m.appliedScale, DisplayName(m.source), m.panPictureHeightsPerSecond, m.panSpread,
            m.edgeContrast, m.visibility, m.vectorsUsed ? "vectors" : "cpu", m.candidateScale, m.reason);
        std::string line = text;
        if (m.sceneRecordPairs != 0 || m.privateCutPairs != 0)   // row 2: visible cut source (record, or the private-rule step down)
            line += ", cut: scene record " + std::to_string(m.sceneRecordPairs) + " / private rule " + std::to_string(m.privateCutPairs);
        return line;
    }

    inline std::string BlackIntentLine(const BlackIntentStatus& b)
    {
        if (b.mode == BlackIntentMode::Off) return std::string();
        char text[256];
        if (!b.valid)
            std::snprintf(text, sizeof(text), "%s: no shadow statistics%s%s", ToString(b.mode),
                b.reason[0] ? "; " : "", b.reason);
        else
            std::snprintf(text, sizeof(text), "%s: %d of %d shadow steps below %.4f nits, p5 %.4f nits, L1 min %s%s",
                ToString(b.mode), b.stepsBelow, b.stepsTotal, b.thresholdNits, b.p5Nits,
                b.l1Source == IntentSource::Off ? "absent" : std::to_string(b.l1MinNits).c_str(),
                b.mode == BlackIntentMode::LedProtect ? (std::string(", LED min share ") + std::to_string(b.ledMinimumShare)).c_str() : "");
        return text;
    }

    inline std::string DisplayIntentLine(const DisplayIntentStatus& d)
    {
        if (!d.enabled) return std::string();
        if (!d.valid || !d.line[0]) return "no scene maximum";
        return d.line;
    }

    // What a change log keys on (not the per-second measurements).
    inline std::string MotionLogKey(const MotionIntentStatus& m)
    {
        if (!m.enabled) return std::string();
        char text[160];
        std::snprintf(text, sizeof(text), "%s x%.2f (%s) %s", ToString(m.policy), m.appliedScale, DisplayName(m.source), m.reason);
        return text;
    }

    inline std::string BlackLogKey(const BlackIntentStatus& b)
    {
        if (b.mode == BlackIntentMode::Off) return std::string();
        char text[96];
        std::snprintf(text, sizeof(text), "%s valid=%d steps=%d/%d", ToString(b.mode), b.valid ? 1 : 0, b.stepsBelow, b.stepsTotal);
        return text;
    }
}
