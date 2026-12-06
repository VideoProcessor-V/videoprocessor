// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VideoState.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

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
		// Fixed-capacity bounded ring (zero unbounded growth across long sessions).
		constexpr size_t kMaxEntries = 64;

		struct Entry
		{
			const VideoState* state = nullptr;
			DolbyVisionVsif vsif = DolbyVisionVsif::Unknown;
		};

		struct Store
		{
			std::mutex mutex;
			std::array<Entry, kMaxEntries> entries{};
			size_t nextSlot = 0;
		};

		inline Store& Instance()
		{
			static Store store;
			return store;
		}

		inline void ClearVsif(const VideoState* state)
		{
			if (!state)
				return;
			Store& s = Instance();
			std::lock_guard<std::mutex> lock(s.mutex);
			for (Entry& e : s.entries)
			{
				if (e.state == state)
				{
					e.state = nullptr;
					e.vsif = DolbyVisionVsif::Unknown;
				}
			}
		}

		inline void SetVsif(const VideoState* state, DolbyVisionVsif value)
		{
			if (!state)
				return;
			if (value == DolbyVisionVsif::Unknown)
			{
				ClearVsif(state);
				return;
			}
			Store& s = Instance();
			std::lock_guard<std::mutex> lock(s.mutex);
			for (Entry& e : s.entries)
			{
				if (e.state == state)
				{
					e.vsif = value;
					return;
				}
			}
			for (Entry& e : s.entries)
			{
				if (e.state == nullptr)
				{
					e.state = state;
					e.vsif = value;
					return;
				}
			}
			s.entries[s.nextSlot] = Entry{ state, value };
			s.nextSlot = (s.nextSlot + 1) % kMaxEntries;
		}

		inline DolbyVisionVsif GetVsif(const VideoState* state)
		{
			if (!state)
				return DolbyVisionVsif::Unknown;
			Store& s = Instance();
			std::lock_guard<std::mutex> lock(s.mutex);
			for (const Entry& e : s.entries)
			{
				if (e.state == state)
					return e.vsif;
			}
			return DolbyVisionVsif::Unknown;
		}
	}
}
