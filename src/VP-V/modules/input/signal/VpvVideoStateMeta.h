// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VideoState.h>

#include <cstdint>
#include <mutex>
#include <unordered_map>

enum class DolbyVisionVsif : uint8_t
{
	Unknown,     // device does not report it (DeckLink)
	Absent,      // reported: no Dolby VSIF
	LowLatency,  // player-led LLDV (source-mapped PQ, no tunnel)
	TvLed,       // TV-led Dolby Vision (the RGB tunnel)
};

namespace Vpv
{
	namespace VideoStateMeta
	{
		struct Store
		{
			std::mutex mutex;
			std::unordered_map<const VideoState*, DolbyVisionVsif> vsif;
		};

		inline Store& Instance()
		{
			static Store store;
			return store;
		}

		inline void SetVsif(const VideoState* state, DolbyVisionVsif value)
		{
			if (!state)
				return;
			Store& s = Instance();
			std::lock_guard<std::mutex> lock(s.mutex);
			if (value == DolbyVisionVsif::Unknown)
				s.vsif.erase(state);
			else
				s.vsif[state] = value;
		}

		inline DolbyVisionVsif GetVsif(const VideoState* state)
		{
			if (!state)
				return DolbyVisionVsif::Unknown;
			Store& s = Instance();
			std::lock_guard<std::mutex> lock(s.mutex);
			const auto it = s.vsif.find(state);
			return it != s.vsif.end() ? it->second : DolbyVisionVsif::Unknown;
		}
	}
}
