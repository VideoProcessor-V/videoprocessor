// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// LS-MO-CONS item 7 (FC #10): the one pure mapping from the VP-V renderer settings to the fast-object tracker Config.
// Starts from the Config defaults (strictly default OFF) and applies the settings that exist so far. The tracker is parked
// (no production site builds a Config yet); the future wiring constructs its Config through this function.

#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>

#include <algorithm>

namespace FastObjects
{
	inline Config ConfigFromSettings(const VpvRenderer::Fields& f)
	{
		Config cfg;
		cfg.stormCeiling = static_cast<uint32_t>(std::max(f.fastObjectStormCeiling, 1));   // fast_object_storm_ceiling
		cfg.stormCeiling = StormCeilingFor(cfg);   // the one clamp: [1, kMaxBlobs]
		return cfg;
	}
}
