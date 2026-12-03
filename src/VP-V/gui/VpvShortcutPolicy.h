// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V shortcut policy helpers moved out of Bill's ConfigurationLiveApply.h
// so Bill's v2.0.11-beta header stays at zero edits while VP-V GUI and tests
// share the exact same AltGr, global-safe, background-dispatch, and Config
// window-title rules.
#include <ConfigurationLiveApply.h>

#include <string>

namespace ConfigurationLiveApply
{
	// Delta 6 (planner, global_hotkeys): with [shortcuts] global_hotkeys off
	// (the default) only chords that cannot be ordinary typing act while
	// another application has focus: Ctrl or Alt combinations and the
	// function keys. A bare key or Shift+key (a capital letter) acts only
	// while VP has focus. On, every configured key is global.
	inline bool IsGlobalSafeShortcut(bool control, bool alt, bool shift,
		unsigned int virtualKey)
	{
		(void)shift;
		if (control || alt)
			return true;
		return virtualKey >= 0x70 && virtualKey <= 0x87;   // VK_F1..VK_F24
	}

	// Bug hunt 3 (SH6): AltGr (Right Alt on layouts that have it) reaches
	// Windows as Ctrl+Alt (a synthetic Left Ctrl plus Right Alt). It is not a
	// Ctrl+Alt chord: AltGr+letter types a character, so a Ctrl+Alt shortcut
	// must never fire from it. Detected as Right Alt held with Ctrl and
	// without Left Alt.
	inline bool IsAltGr(bool control, bool leftAlt, bool rightAlt)
	{
		return rightAlt && control && !leftAlt;
	}

	// Exact chord match from the physical key state, AltGr excluded.
	inline bool KeyboardShortcutMatches(bool expectedControl, bool expectedAlt,
		bool expectedShift, bool control, bool leftAlt, bool rightAlt,
		bool shift)
	{
		if (IsAltGr(control, leftAlt, rightAlt))
			return false;
		return ShortcutModifiersMatch(expectedControl, expectedAlt,
			expectedShift, control, leftAlt || rightAlt, shift);
	}

	// Bug hunt 3 (SH6): what the background (low-level) keyboard observer
	// does with a key press. A key VP does not act on is never swallowed.
	enum class BackgroundShortcutAction
	{
		PassThrough,         // not VP's: the foreground application gets it untouched
		DispatchAndPass,     // VP acts; the foreground application still gets the key
		DispatchAndConsume   // VP acts and takes the key
	};

	struct BackgroundShortcutContext
	{
		bool matched = false;                // matched an observed binding (AltGr excluded)
		bool vpForeground = false;           // a VP window (main or fullscreen) is foreground
		bool configurationForeground = false; // VP's Config owns the foreground
		bool explicitlyGlobal = false;       // the user marked this action global
		bool sameProcessConfigRoute = false; // foreground_only: Config chord from VP fullscreen
		bool consumeWhenActing = false;      // command owns its key (config_editor, toggle_noui)
	};

	inline BackgroundShortcutAction DecideBackgroundShortcut(
		const BackgroundShortcutContext& c)
	{
		if (!c.matched || c.configurationForeground)
			return BackgroundShortcutAction::PassThrough;
		if (c.vpForeground)
		{
			return c.sameProcessConfigRoute
				? BackgroundShortcutAction::DispatchAndConsume
				: BackgroundShortcutAction::PassThrough;
		}
		if (!c.explicitlyGlobal)
			return BackgroundShortcutAction::PassThrough;
		return c.consumeWhenActing
			? BackgroundShortcutAction::DispatchAndConsume
			: BackgroundShortcutAction::DispatchAndPass;
	}

	// Bug hunt 3 (SH9): Config's window title is "VideoProcessor
	// Configuration", or "VideoProcessor Configuration <U+00B7> <target>"
	// while it edits a remote VP.
	inline bool IsConfigurationEditorTitle(const std::wstring& title)
	{
		static const std::wstring base = L"VideoProcessor Configuration";
		if (title == base)
			return true;
		static const std::wstring remotePrefix =
			base + L" " + std::wstring(1, static_cast<wchar_t>(0x00B7)) + L" ";
		return title.size() > remotePrefix.size() &&
			title.compare(0, remotePrefix.size(), remotePrefix) == 0;
	}
}
