// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>

class ConfigFile;

namespace QueueConfiguration
{
	// Hunt 3 (CFG9): the renderer queue's hard capacity at start-up - the
	// default queue profile's queue_size, else the legacy application keys
	// ([command_line], then [general]; both validated by MainConfigSchema,
	// [general] was never read before). `source` names where it came from.
	bool TryGetHardCapacityString(const ConfigFile& config, std::string& value, std::string& source);
}
