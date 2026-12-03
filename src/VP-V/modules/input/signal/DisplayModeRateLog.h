// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <DisplayMode.h>
#include <VP-V/core/RateBounds.h>

#include <cstdint>

namespace Vpv
{
	namespace DisplayModePolicy
	{
		inline double MinimumRefreshRateHz() { return CaptureRateBounds::kMinimumHz; }
		inline double MaximumRefreshRateHz() { return CaptureRateBounds::kMaximumHz; }

		bool IsRefreshRateSupported(double refreshRateHz);
		bool IsRefreshRateUnusual(double refreshRateHz);
		uint64_t NanosecondsPerFrame(const DisplayMode& mode);
		void ValidateRefreshRate(
			double refreshRateHz,
			unsigned int frameWidth,
			unsigned int frameHeight,
			bool interlaced);
	}
}
