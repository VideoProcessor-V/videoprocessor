// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/core/RateBounds.h>

bool DisplayRefreshBounds::Accepts(double hz)
{
	return hz >= kMinimumHz && hz <= kMaximumHz;   // false for NaN
}

bool DisplayRefreshBounds::AcceptsPeriod(long long periodTicks, long long ticksPerSecond)
{
	return periodTicks > 0 && ticksPerSecond > 0 &&
		Accepts(static_cast<double>(ticksPerSecond) / static_cast<double>(periodTicks));
}

bool CaptureRateBounds::Accepts(double hz)
{
	return hz >= kMinimumHz && hz <= kMaximumHz;   // false for NaN
}
