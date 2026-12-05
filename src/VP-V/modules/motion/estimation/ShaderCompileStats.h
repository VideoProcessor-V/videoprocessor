// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <string>

// The render-thread shader-compile counter's numbers and their text form (fix soak-shader, spec 4b). No libplacebo and no
// Windows: the renderer answers the module command ("shader_compile" / "stats") with FormatStats, the host-side call
// VpvCalls::GetShaderCompileStats parses it with ParseStats. One key=value per line; unknown keys are ignored.
namespace VpShaderCompile
{
	struct Stats
	{
		uint64_t renderCompiles = 0;      // objects added during frame windows with no worker job overlapping
		uint64_t renderCompileFrames = 0; // those frames
		uint64_t ambiguousCompiles = 0;   // objects added during frame windows that overlapped a worker job
		uint64_t workerCompiles = 0;      // objects the worker's own jobs added
		int objects = 0;                  // the cache's object count at the last frame end
		uint64_t lastGrowthSeq = 0;       // the source sequence of the last frame with render-thread growth
		uint64_t renderCompilesAfterFirstFrame = 0;     // renderCompiles judged after the counter's first closed frame window
		uint64_t ambiguousCompilesAfterFirstFrame = 0;  // ambiguousCompiles judged after it (gaps included; adoption never counts)
		std::string lastGrowthOwners;     // L2 stage A: the owners of that growth ("render_image pass '...' +n; entrance stage ... +m")
	};


	// The status text the renderer answers through the module command ("shader_compile" / "stats") and the
	// parser VpvCalls::GetShaderCompileStats uses; one key=value per line.
	inline std::string FormatStats(const Stats& s)
	{
		char text[256];
		std::snprintf(text, sizeof(text), "render_compiles=%llu\nambiguous_compiles=%llu\nobjects=%d\nworker_compiles=%llu\n"
			"render_compile_frames=%llu\nlast_growth_seq=%llu\n",
			static_cast<unsigned long long>(s.renderCompiles), static_cast<unsigned long long>(s.ambiguousCompiles), s.objects,
			static_cast<unsigned long long>(s.workerCompiles), static_cast<unsigned long long>(s.renderCompileFrames),
			static_cast<unsigned long long>(s.lastGrowthSeq));
		char after[128];
		std::snprintf(after, sizeof(after), "render_compiles_after_first_frame=%llu\nambiguous_compiles_after_first_frame=%llu\n",
			static_cast<unsigned long long>(s.renderCompilesAfterFirstFrame),
			static_cast<unsigned long long>(s.ambiguousCompilesAfterFirstFrame));
		std::string owners = s.lastGrowthOwners;
		std::replace(owners.begin(), owners.end(), '\n', ' ');   // one key=value per line
		return std::string(text) + after + "last_growth_owners=" + owners + "\n";
	}

	inline bool ParseStats(const std::string& text, Stats& out)
	{
		Stats parsed;
		bool any = false;
		size_t at = 0;
		while (at < text.size())
		{
			size_t end = text.find('\n', at);
			if (end == std::string::npos)
				end = text.size();
			const std::string line = text.substr(at, end - at);
			at = end + 1;
			const size_t eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = line.substr(0, eq);
			if (key == "last_growth_owners")
			{
				parsed.lastGrowthOwners = line.substr(eq + 1);
				any = true;
				continue;
			}
			const unsigned long long value = std::strtoull(line.c_str() + eq + 1, nullptr, 10);
			any = true;
			if (key == "render_compiles") parsed.renderCompiles = value;
			else if (key == "ambiguous_compiles") parsed.ambiguousCompiles = value;
			else if (key == "objects") parsed.objects = static_cast<int>(value);
			else if (key == "worker_compiles") parsed.workerCompiles = value;
			else if (key == "render_compile_frames") parsed.renderCompileFrames = value;
			else if (key == "last_growth_seq") parsed.lastGrowthSeq = value;
			else if (key == "render_compiles_after_first_frame") parsed.renderCompilesAfterFirstFrame = value;
			else if (key == "ambiguous_compiles_after_first_frame") parsed.ambiguousCompilesAfterFirstFrame = value;
		}
		if (any)
			out = parsed;
		return any;
	}
}
