// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <LiveEpochConvergenceController.h>
#include <VP-V/core/lib/GeneralRate.h>

#include <cstdint>

namespace Vpv
{
	namespace LiveEpochConvergencePolicy
	{
		constexpr uint32_t kMinimumPacedWarmupDeliveries = 12;
		constexpr uint32_t kRequiredPacedDeliveries = 6;

		inline uint32_t PacedWarmupDeliveries(uint64_t nominalFrameDurationUs, bool general)
		{
			const double rateHz = nominalFrameDurationUs > 0 ?
				1.0e6 / static_cast<double>(nominalFrameDurationUs) : 0.0;
			return GeneralRate::FramesWithFloor(kMinimumPacedWarmupDeliveries, rateHz, general);
		}

		inline uint32_t RequiredPacedDeliveries(uint64_t nominalFrameDurationUs, bool general)
		{
			const double rateHz = nominalFrameDurationUs > 0 ?
				1.0e6 / static_cast<double>(nominalFrameDurationUs) : 0.0;
			return GeneralRate::FramesWithFloor(kRequiredPacedDeliveries, rateHz, general);
		}
	}
}
