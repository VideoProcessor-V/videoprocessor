// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V-only extended shortcuts (Option B: strictly inside src/VP-V/, zero edits outside src/VP-V/).
// Included ONLY by VP-V .cpp translation units (VpvShortcutHook.cpp, VpvShortcutValidation.cpp,
// VpvSchemaValidation.cpp, VpvStateReport.cpp, tests) — never by Bill's VideoProcessorDlg.cpp.

#include <VP-V/gui/VpShortcuts.h>

#include <cstddef>
#include <cstring>
#include <functional>
#include <vector>

#define ID_COMMAND_ACTIVITY_TOAST_TOGGLE 33210  // Live Activity Corner Toast cycle (default Ctrl+Alt+T)

namespace VpvShortcuts
{
	struct VpDefault
	{
		const char* key;
		const char* chord;
		bool rendererSpecific;
		bool fullscreenFocusOnly;
	};

	constexpr VpDefault kVpDefaults[] = {
		// Live Activity Corner Toast cycle (off -> brief -> detailed -> off).
		{ "toggle_activity_toast", "Ctrl+Alt+T", false, false },
	};

	constexpr Definition kExtendedDefinitions[] = {
		{ "toggle_activity_toast", ID_COMMAND_ACTIVITY_TOAST_TOGGLE, "toggle_stats_overlay" },
	};

	inline constexpr bool KeyEquals(const char* a, const char* b)
	{
		while (*a && *b && *a == *b) { ++a; ++b; }
		return *a == *b;
	}

	inline constexpr const VpDefault* FindVpDefault(const char* key)
	{
		if (!key)
			return nullptr;
		for (const VpDefault& entry : kVpDefaults)
			if (KeyEquals(entry.key, key))
				return &entry;
		return nullptr;
	}

	inline constexpr const char* VpDefaultChord(const char* key)
	{
		const VpDefault* entry = FindVpDefault(key);
		return entry ? entry->chord : "";
	}

	namespace Detail
	{
		template <class Def>
		inline void InsertAfterAnchor(std::vector<Def>& all, const Definition& vp)
		{
			Def def = {};
			def.configKey = vp.configKey;
			def.command = static_cast<decltype(def.command)>(vp.command);
			size_t at = all.size();
			for (size_t i = 0; i < all.size(); ++i)
				if (std::strcmp(all[i].configKey, vp.after) == 0)
				{
					at = i + 1;
					break;
				}
			all.insert(all.begin() + static_cast<std::ptrdiff_t>(at), def);
		}
	}

	// Full VP-V table: Merge() plus VP-V-only extended shortcuts (e.g., toggle_activity_toast).
	template <class Def, size_t N>
	std::vector<Def> MergeAll(const Def (&host)[N])
	{
		std::vector<Def> all = Merge(host);
		for (const Definition& vp : kExtendedDefinitions)
			Detail::InsertAfterAnchor(all, vp);
		return all;
	}

	// Dispatches VP-V-only extended commands inside the reserved ID_COMMAND_VP_FIRST..LAST range.
	inline bool DispatchExtendedCommand(unsigned int command, const std::function<void()>& activityToastToggle)
	{
		if (command == ID_COMMAND_ACTIVITY_TOAST_TOGGLE)
		{
			if (activityToastToggle)
				activityToastToggle();
			return true;
		}
		return false;
	}
}
