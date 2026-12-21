// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

// Pure-CPU grain-separation mode enum shared by GrainTierPolicy.h and VpvRendererFields.h
// without pulling in FallbackCatalog.h / OverloadOrder.h / GrainLevel.h. Pure C++14.
namespace GrainLevel
{
	// User-selectable grain-separation mode (OD:735, SR:1).
	enum class GrainSeparationMode : uint8_t
	{
		Auto = 0,
		Full = 1,
		Lean = 2,
		Minimal = 3,
		Off = 4
	};

	inline const char* Token(GrainSeparationMode m)
	{
		switch (m)
		{
		case GrainSeparationMode::Auto: return "auto";
		case GrainSeparationMode::Full: return "full";
		case GrainSeparationMode::Lean: return "lean";
		case GrainSeparationMode::Minimal: return "minimal";
		case GrainSeparationMode::Off: return "off";
		}
		return "off";
	}
}
