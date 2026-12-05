// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>

// R9-F4-S4: monitor refresh reading carrying whether the rate came from Windows DisplayConfig's
// exact rational timing (exact = true) or fell back to EnumDisplaySettingsExW's integer Hz
// (exact = false, cannot distinguish 23.976 from 24.000).
struct MonitorRefreshReading
{
	double hz = 0.0;
	bool exact = false;
};

// Integer refresh of the monitor showing the output window (EnumDisplaySettingsW), for the
// {{refresh_hz}} custom-hook template and integer-mode fallback. 0 when unknown.
double MonitorRefreshHz(HWND window);

// Exact rational refresh rate from an active DisplayConfig target path. 0 when unknown.
double ExtractDisplayConfigRefreshHz(const DISPLAYCONFIG_PATH_INFO& path,
	const DISPLAYCONFIG_MODE_INFO* modes, UINT32 modeCount);

// R9-F4-S4: queries the active monitor's refresh rate via Windows QueryDisplayConfig +
// ExtractDisplayConfigRefreshHz so fractional NTSC rates (e.g. 24000/1001 = 23.976 Hz) are
// distinguished from integer rates (24.000 Hz). Falls back visibly (exact = false) to
// EnumDisplaySettingsExW integer Hz when QueryDisplayConfig is unavailable.
MonitorRefreshReading MonitorExactRefreshHz(HWND window);

// R9-F4-S4: true when `actualHz` is a whole multiple k >= 1 of `targetHz`.
// - exactSource = true (DisplayConfig rational timing): relative tolerance is 0.5 / 1001.0
//   (half the NTSC 1000/1001 separation, ~500 ppm), cleanly separating 23.976 from 24.000 and
//   59.94 from 60.00 while admitting EDID/CVT pixel-clock rounding.
// - exactSource = false (integer EnumDisplaySettings fallback): accepts an exact match or the
//   integer floor/nearest quantization of k * targetHz (e.g. Windows reporting 23 or 24 for
//   23.976, 59 or 60 for 59.94, while still rejecting 24 for 25 or 50 for 24).
bool RefreshRateMatches(double actualHz, double targetHz, bool exactSource);

// DWM's composition timing (non-blocking; hwnd must be null since Windows 8.1):
// its refresh period as a rate and its last vblank (QPC).
bool DwmCompositionTiming(double& hz, int64_t& vblankQpc);
