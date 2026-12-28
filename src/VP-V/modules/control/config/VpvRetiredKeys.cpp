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
			{ "preserve_extended_range", "BTB/WTW are kept for SDR and HDR/Dolby Vision to SDR (limited YCbCr, DV post-reshape, float RGB) on the VP-V pathway (no off switch)" },
			{ "frame_analysis_store", "Retired: frame analysis demand is managed automatically by active consumers." },
			{ "ambient_adapt", "retired (owner 2026-11-12): room light now feeds colour appearance and the LED shadow cap" },
			{ "ambient_adapt_strength", "retired (owner 2026-11-12): room light now feeds colour appearance and the LED shadow cap" },
		};
		for (const Key& entry : keys)
			if (key == entry.key) return &entry;
		return nullptr;
	}

	const Key* FindVpvGeneralKey(const std::string& key)
	{
		static const Key keys[] = {
			{ "magewell_recover_faults", "Bill's Magewell recovery is in force in both pathways; magewell_recover_faults is retired and ignored" },
			{ "capture_display_fixes", "Bill's DeckLink translation and display topology selection are in force in both pathways; capture_display_fixes is retired and ignored" },
		};
		for (const Key& entry : keys)
			if (key == entry.key) return &entry;
		return nullptr;
	}
}
