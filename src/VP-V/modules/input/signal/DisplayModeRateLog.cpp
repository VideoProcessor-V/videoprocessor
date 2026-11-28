// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <DisplayMode.h>
#include <DebugLog.h>

#include <atomic>
#include <cmath>
#include <stdexcept>

void ValidateDisplayModeRefreshRatePolicy(
	double refreshRateHz,
	unsigned int frameWidth,
	unsigned int frameHeight,
	bool interlaced)
{
	if (!DisplayMode::IsRefreshRateSupported(refreshRateHz))
		throw std::runtime_error("frameDuration and timeScale do not lead to a supported refresh rate");
	if (DisplayMode::IsRefreshRateUnusual(refreshRateHz))
	{
		static std::atomic<long long> lastLoggedMilliHz{ -1 };
		const long long milliHz = (long long)std::llround(refreshRateHz * 1000.0);
		if (lastLoggedMilliHz.exchange(milliHz) != milliHz)
			DebugLog::Log("DisplayMode: unusual refresh rate %.3f Hz (%ux%u%s) accepted by the %.0f-%.0f Hz policy",
				refreshRateHz, frameWidth, frameHeight, interlaced ? "i" : "p",
				DisplayMode::MinimumRefreshRateHz(), DisplayMode::MaximumRefreshRateHz());
	}
}

bool DisplayMode::IsRefreshRateSupported(double refreshRateHz)
{
	return refreshRateHz >= MinimumRefreshRateHz() &&
		refreshRateHz <= MaximumRefreshRateHz();
}

bool DisplayMode::IsRefreshRateUnusual(double refreshRateHz)
{
	return refreshRateHz < 23.0 || refreshRateHz > 120.5;
}

uint64_t DisplayMode::NanosecondsPerFrame() const
{
	return ((uint64_t)m_frameDuration * 1000000000ULL + m_timeScale / 2) / m_timeScale;
}
