// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure-CPU POD settings struct shared by SdrToneShape.h and VpvRendererFields.h
// without pulling in FallbackCatalog.h / Ramp.h. Pure C++14.
namespace SdrToneShape
{
	struct Settings
	{
		bool knee = false;          // sdr_tone_shape: knee
		double headroom = 0.0;      // sdr_white_headroom, 0-0.5
		double kneeStart = 0.80;    // sdr_knee_start, 0.5-0.99
		double kneeStrength = 0.5;  // sdr_knee_strength, 0-1
		double recovery = -1.0;     // sdr_contrast_recovery: -1 auto, 0 off, else 0-2
	};
}
