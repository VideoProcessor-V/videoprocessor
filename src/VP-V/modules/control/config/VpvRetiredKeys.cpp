// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// A2 (OD 11-15 12:20 "preserve_extended_range switch REMOVED"; OD 11-21 09:24 retired keys load, do nothing; owner
// 11-29 ~11:00: Bill translation units may only shrink): VP-V's own retired renderer-profile keys, the same Key rows
// read by the same callers as RetiredSettings::FindKey (the VP-V schema hook in VpvSchemaKeys.h and VpvRendererSettings'
// retired-key log). RetiredSettings.h only declares FindVpvKey; this table compiles in VP-V code alone. One small file so
// every project that compiles the schema hook links it: VideoProcessor-Lib (GUI, VPRendererFilter, Test, VPRenderer),
// VideoProcessor-Config, VideoProcessor-ConfigTests and VideoProcessor-VPRendererBeta.
#include <VP-V/core/lib/RetiredSettings.h>

#include <string>

namespace RetiredSettings
{
	const Key* FindVpvKey(const std::string& key)
	{
		static const Key keys[] = {
			{ "preserve_extended_range", "BTB/WTW are always kept on the VP-V pathway (owner 2026-11-15 12:20: no off switch)" },
			{ "ambient_adapt", "retired (owner 2026-11-12): room light now feeds colour appearance and the LED shadow cap" },
			{ "ambient_adapt_strength", "retired (owner 2026-11-12): room light now feeds colour appearance and the LED shadow cap" },
		};
		for (const Key& entry : keys)
			if (key == entry.key) return &entry;
		return nullptr;
	}
}
