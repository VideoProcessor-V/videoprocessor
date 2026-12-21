// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure-CPU default constants shared by DetailPulse.h, TextureRestore.h, SceneRestart.h,
// and VpvRendererFields.h without pulling in libplacebo or GPU pass headers. Pure C++14.
namespace DetailPulse
{
	constexpr double kDefaultCap = 1.35;
	constexpr double kCapMin = 1.0, kCapMax = 1.5;
	constexpr bool kDefaultFast = true;   // detail_pulse_fast
}

namespace TextureRestore
{
	constexpr double kDefaultCap = 1.5;
	constexpr double kCapMin = 1.0, kCapMax = 2.0;
}

namespace VpDetailRestore
{
	// cut_soft_reset's built-in default (owner U7 Q4 / settings register row 9: on, at a high bar).
	constexpr bool kDefaultCutSoftReset = true;
}
