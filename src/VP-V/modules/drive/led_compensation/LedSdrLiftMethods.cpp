// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "LedSdrLiftMethods.h"

#include <DebugLog.h>

namespace Vpv
{
	namespace LedSdrLift
	{
		// The gamma an SDR output transfer encodes for: the gamma boost's base
		// (delta 4). Pure powers as given; BT.1886 as 2.4 and sRGB as 2.2; anything
		// else (HDR) keeps 2.2, the value the boost has always used.
		double DisplayGamma(enum pl_color_transfer transfer)
		{
			switch (transfer)
			{
			case PL_COLOR_TRC_GAMMA18: return 1.8;
			case PL_COLOR_TRC_GAMMA20: return 2.0;
			case PL_COLOR_TRC_GAMMA22: return 2.2;
			case PL_COLOR_TRC_GAMMA24: return 2.4;
			case PL_COLOR_TRC_GAMMA26: return 2.6;
			case PL_COLOR_TRC_GAMMA28: return 2.8;
			case PL_COLOR_TRC_BT_1886: return 2.4;
			case PL_COLOR_TRC_SRGB: return 2.2;
			default: return 2.2;
			}
		}
	}
}
