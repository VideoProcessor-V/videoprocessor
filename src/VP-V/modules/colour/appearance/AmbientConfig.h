// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/colour/appearance/AmbientState.h>

#include <string>
#include <vector>

class ConfigFile;
namespace ConfigSchema
{
	struct KeyRule;
}

// Stage 9a: the [ambient] section (docs/VP-stage9-ambient.md). A plain
// section, not a profile: mode, the manual room, and the detector's
// thresholds (used once the detector's driver exists, 9b).
namespace Ambient
{
	const std::vector<ConfigSchema::KeyRule>& SchemaRules();

	// The sensor needs its own port: a COM port opens for one user at a time,
	// so the projector's (the LED drive, the RS-232 test) cannot be shared.
	bool PortClashesWithProjector(const ConfigFile& config, std::string& error);

	// Defaults for absent keys; false (with error) for an invalid value, the
	// settings then keep their defaults for that key.
	bool Read(const ConfigFile& config, Settings& settings, std::string& error);
}
