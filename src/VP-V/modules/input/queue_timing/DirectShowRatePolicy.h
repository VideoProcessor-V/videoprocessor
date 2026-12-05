// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>

namespace DirectShowRatePolicy
{
	enum : size_t { kStartupLeadFrames = 5, kMinimumStartupFrames = 3 };
	enum : int64_t { kDeliveryHoldMinimumUs = 50000 };
	static constexpr double kStartupLeadSeconds = 5.0 * 1001.0 / 24000.0;

	size_t StartupBufferingFrames(size_t nominalTarget, double fps, bool general);
	int64_t DeliveryHoldTimeoutUs(bool general, uint64_t timeScale, uint64_t frameDurationTicks);
}
