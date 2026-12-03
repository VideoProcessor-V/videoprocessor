// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/modules/input/queue_timing/DirectShowRatePolicy.h>

#include <algorithm>
#include <cmath>

namespace DirectShowRatePolicy
{
	size_t StartupBufferingFrames(size_t nominalTarget, double fps, bool general)
	{
		size_t frames;
		if (general && std::isfinite(fps) && fps > 0.0)
		{
			const double lead = (std::max)(1.0, std::ceil(kStartupLeadSeconds * fps - 1e-6));
			frames = (std::max)(nominalTarget + 1, (std::min)(static_cast<size_t>(kStartupLeadFrames), static_cast<size_t>(lead)));
		}
		else if (fps < 30.0)   // GENERAL-REF: legacy !general_rate_fixes branch preserved verbatim from DirectShowRatePolicy.h
		{
			frames = (std::max)(static_cast<size_t>(kStartupLeadFrames), nominalTarget);
		}
		else
		{
			frames = nominalTarget + 1;
		}
		return (std::max)(static_cast<size_t>(kMinimumStartupFrames), frames);
	}

	int64_t DeliveryHoldTimeoutUs(bool general, uint64_t timeScale, uint64_t frameDurationTicks)
	{
		if (!general || timeScale == 0 || frameDurationTicks == 0)
			return kDeliveryHoldMinimumUs;
		const double periodUs = 1.0e6 * static_cast<double>(frameDurationTicks) / static_cast<double>(timeScale);
		const double holdUs = (std::min)(1.0e6, 1.15 * periodUs);
		return (std::max)(static_cast<int64_t>(kDeliveryHoldMinimumUs), static_cast<int64_t>(std::ceil(holdUs)));
	}
}
