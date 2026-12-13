// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Internal shared physics cache declaration for split TdV2Gpu translation units.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>

namespace TdV2
{
namespace Gpu
{
		struct LumaStaticPhysics
		{
			BandWhiteNoiseGains gains;
			double gainMD3 = 0.0;
			double fSharp = 0.0;
			double fDefocus = 0.0;
			double fShiftDelta = 0.0;
			double hmPeakF = 0.0;
			double a2PeakMidSq = 0.0;
			double naturalHM = 1.0;
			double pixelBoundSigma = 0.0;
			double deadZoneStepScale = 0.0;
			int rFine = 0;
			int rLow = 0;
			int rHLow = 0;
			int rFDiff = 0;
			int rHDiff = 0;
		};

	const LumaStaticPhysics& GetLumaStaticPhysics();

} // namespace Gpu
} // namespace TdV2
