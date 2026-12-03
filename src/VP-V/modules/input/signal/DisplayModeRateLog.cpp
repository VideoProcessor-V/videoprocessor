// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/input/signal/DisplayModeRateLog.h>
#include <DebugLog.h>

#include <atomic>
#include <cmath>
#include <stdexcept>

namespace Vpv
{
	namespace DisplayModePolicy
	{
		bool IsRefreshRateSupported(double refreshRateHz)
		{
			return refreshRateHz >= MinimumRefreshRateHz() &&
				refreshRateHz <= MaximumRefreshRateHz();
		}

		bool IsRefreshRateUnusual(double refreshRateHz)
		{
			return refreshRateHz < 23.0 || refreshRateHz > 120.5;
		}

		uint64_t NanosecondsPerFrame(const DisplayMode& mode)
		{
			const uint64_t timeScale = mode.TimeScale();
			if (timeScale == 0)
				return 0;
			return (static_cast<uint64_t>(mode.FrameDuration()) * 1000000000ULL + timeScale / 2) / timeScale;
		}

		void ValidateRefreshRate(
			double refreshRateHz,
			unsigned int frameWidth,
			unsigned int frameHeight,
			bool interlaced)
		{
			if (!IsRefreshRateSupported(refreshRateHz))
				throw std::runtime_error("frameDuration and timeScale do not lead to a supported refresh rate");
			if (IsRefreshRateUnusual(refreshRateHz))
			{
				static std::atomic<long long> lastLoggedMilliHz{ -1 };
				const long long milliHz = static_cast<long long>(std::llround(refreshRateHz * 1000.0));
				if (lastLoggedMilliHz.exchange(milliHz) != milliHz)
				{
					DebugLog::Log(
						"DisplayMode: unusual refresh rate %.3f Hz (%ux%u%s) accepted by the %.0f-%.0f Hz policy",
						refreshRateHz,
						frameWidth,
						frameHeight,
						interlaced ? "i" : "p",
						MinimumRefreshRateHz(),
						MaximumRefreshRateHz());
				}
			}
		}
	}
}

void ValidateDisplayModeRefreshRatePolicy(
	double refreshRateHz,
	unsigned int frameWidth,
	unsigned int frameHeight,
	bool interlaced)
{
	Vpv::DisplayModePolicy::ValidateRefreshRate(refreshRateHz, frameWidth, frameHeight, interlaced);
}
