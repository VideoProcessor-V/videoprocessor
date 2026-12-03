// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The general bounds for a display (output) refresh rate read from the system:
// DWM's composition period, the monitor's mode, a vblank cadence. The floor is
// DisplayMode's minimum; the ceiling covers today's fastest panels (500 Hz) and
// matches the renderer's SetRenderLoadDisplayRefreshRate. Render-ahead 2026-10-17:
// the DWM rate used to be accepted only in 20..120 Hz, which hid 144-500 Hz
// panels from the open-loop rate source. (Capture-side limits stay DisplayMode's.)
struct DisplayRefreshBounds
{
	static constexpr double kMinimumHz = 10.0;
	static constexpr double kMaximumHz = 500.0;
	static bool Accepts(double hz);
	// Fixed-constant batch 2026-10-18 (B1): a refresh period in clock ticks (QPC), checked
	// against the same bounds (the scene-timing phase used to copy 10-240 Hz).
	static bool AcceptsPeriod(long long periodTicks, long long ticksPerSecond);
};

// The general bounds for a capture (source) frame rate: DisplayMode's accepted
// range (DisplayMode::MinimumRefreshRateHz/MaximumRefreshRateHz return these).
// Hunt 2 15-intent C3: every capture-rate check goes through this one bound and
// every display-rate check through DisplayRefreshBounds, never a copied literal
// (RateBoundLiteralTests forbids them).
struct CaptureRateBounds
{
	static constexpr double kMinimumHz = 10.0;
	static constexpr double kMaximumHz = 240.0;
	static bool Accepts(double hz);
};
