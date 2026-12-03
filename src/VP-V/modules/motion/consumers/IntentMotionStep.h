// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/motion/consumers/IntentMotionState.h>

namespace Vpv
{
	namespace IntentMotion
	{
		// Pure deterministic clock seam for EaseBlackShare (PROD-BUG-6 / F-15).
		// Clamps dtSeconds to [0.0, 0.25] (non-finite -> 0.0) and guards non-finite measured values
		// (treated as missing measurement, defaulting to 0.0 if no prior valid share exists).
		double EaseBlackShareStep(MotionIntentState& state, double easeSeconds, double measured,
			bool haveMeasurement, double dtSeconds);
	}
}
