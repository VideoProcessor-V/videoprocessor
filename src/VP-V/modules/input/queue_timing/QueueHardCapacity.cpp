// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <ConfigFile.h>
#include <QueueConfiguration.h>
#include <VP-V/modules/input/queue_timing/QueueHardCapacity.h>

namespace QueueConfiguration
{
	bool TryGetHardCapacityString(const ConfigFile& config,
		std::string& value, std::string& source)
	{
		std::string section;
		if (TryGetDefaultString(config, "queue_size", value, &section))
		{
			source = section;
			return true;
		}
		for (const char* legacy : { "command_line", "general" })
			if (config.TryGetString(legacy, "queue_size", value))
			{
				source = legacy;
				return true;
			}
		return false;
	}
}
