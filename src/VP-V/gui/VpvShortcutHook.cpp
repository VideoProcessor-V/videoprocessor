// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <ConfigurationLiveApply.h>
#include <DebugLog.h>
#include <ShortcutDefaults.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <resource.h>

#include <set>
#include <string>
#include <vector>

namespace DialogShortcuts
{
struct ShortcutDefinition
{
	const char* configKey;
	WORD command;
};

namespace
{
// The compiled default chord of each command comes from ShortcutDefaults.h
// (DV input fixes 2026-10-18: one table for VP and Config, checked for
// collisions by ShortcutDefaultsTests).
const ShortcutDefinition kHostShortcutDefinitions[] =
{
	{ "auto_set",              ID_COMMAND_AUTO_SET },
	{ "fullscreen_exit",       ID_COMMAND_FULLSCREEN_EXIT },
	{ "fullscreen_toggle",     ID_COMMAND_FULLSCREEN_TOGGLE },
	{ "toggle_stats_overlay",  ID_COMMAND_TOGGLE_STATS_OVERLAY },
	{ "capture_rendered_output", ID_COMMAND_CAPTURE_RENDERED_OUTPUT },
	{ "dv_compare_capture",    ID_COMMAND_DV_COMPARE_CAPTURE },   // feat/dv-l8 WIP
	{ "reapply_rules",         ID_COMMAND_REAPPLY_RULES },
	{ "show_profiles",         ID_COMMAND_SHOW_PROFILES },
	{ "pq_set",                ID_COMMAND_PQ_SET },
	{ "renderer_restart",      ID_COMMAND_RENDERER_RESTART },
	{ "renderer_reset",        ID_COMMAND_RENDERER_RESET },
	{ "capture_1",             ID_COMMAND_CAPTURE_1 },
	{ "capture_2",             ID_COMMAND_CAPTURE_2 },
	{ "capture_3",             ID_COMMAND_CAPTURE_3 },
	{ "capture_4",             ID_COMMAND_CAPTURE_4 },
	{ "video_conversion_off",  ID_COMMAND_VC_NONE },
	{ "video_conversion_p010", ID_COMMAND_VC_P010 },
	{ "config_editor",         ID_COMMAND_CONFIG_EDITOR },
	{ "toggle_noui",           ID_COMMAND_TOGGLE_NO_UI },
	{ "display_rules_auto",    ID_COMMAND_DISPLAY_RULE_AUTO },
};

class GlobalShortcutObserver
{
public:
	static bool Start(HWND target, const std::vector<ACCEL>& accelerators,
		bool sameProcessOnly, HWND (*findConfigEditor)())
	{
		Stop();
		if (!target || accelerators.empty())
			return false;
		s_target = target;
		s_accelerators = accelerators;
		s_sameProcessOnly = sameProcessOnly;
		s_findConfigEditor = findConfigEditor;
		s_readyEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!s_readyEvent)
		{
			ClearState();
			return false;
		}
		s_thread = ::CreateThread(nullptr, 0, ThreadProcedure, nullptr, 0,
			&s_threadId);
		if (!s_thread)
		{
			::CloseHandle(s_readyEvent);
			s_readyEvent = nullptr;
			ClearState();
			return false;
		}
		const DWORD ready = ::WaitForSingleObject(s_readyEvent, 2000);
		::CloseHandle(s_readyEvent);
		s_readyEvent = nullptr;
		if (ready != WAIT_OBJECT_0 || !s_hook)
		{
			Stop();
			return false;
		}
		return true;
	}

	static void Stop()
	{
		if (s_thread)
		{
			if (s_threadId)
				::PostThreadMessageW(s_threadId, WM_QUIT, 0, 0);
			::WaitForSingleObject(s_thread, INFINITE);
			::CloseHandle(s_thread);
		}
		s_thread = nullptr;
		s_threadId = 0;
		s_hook = nullptr;
		ClearState();
	}

	static bool IsRunning() { return s_thread != nullptr && s_hook != nullptr; }

private:
	static void ClearState()
	{
		s_target = nullptr;
		s_accelerators.clear();
		s_pressedKeys.clear();
		s_sameProcessOnly = false;
		s_findConfigEditor = nullptr;
	}

	static DWORD WINAPI ThreadProcedure(void*)
	{
		MSG message = {};
		::PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
		s_hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, HookProcedure,
			::GetModuleHandleW(nullptr), 0);
		if (s_readyEvent)
			::SetEvent(s_readyEvent);
		if (s_hook)
		{
			while (::GetMessageW(&message, nullptr, 0, 0) > 0)
			{
				::TranslateMessage(&message);
				::DispatchMessageW(&message);
			}
			::UnhookWindowsHookEx(s_hook);
			s_hook = nullptr;
		}
		return 0;
	}

	static LRESULT CALLBACK HookProcedure(int code, WPARAM message,
		LPARAM parameter)
	{
		if (code != HC_ACTION || !s_target)
			return ::CallNextHookEx(s_hook, code, message, parameter);
		const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(parameter);
		const WORD virtualKey = static_cast<WORD>(key->vkCode);
		const bool keyUp = message == WM_KEYUP || message == WM_SYSKEYUP;
		if (keyUp)
		{
			s_pressedKeys.erase(virtualKey);
			return ::CallNextHookEx(s_hook, code, message, parameter);
		}
		if (message != WM_KEYDOWN && message != WM_SYSKEYDOWN)
			return ::CallNextHookEx(s_hook, code, message, parameter);
		if (!s_pressedKeys.insert(virtualKey).second)
			return ::CallNextHookEx(s_hook, code, message, parameter);

		const HWND foreground = ::GetForegroundWindow();
		DWORD foregroundProcessId = 0;
		if (foreground)
			::GetWindowThreadProcessId(foreground, &foregroundProcessId);
		// Bug hunt 3 (SH6): the observer holds only explicitly global
		// bindings ([shortcuts] global_actions / global_hotkeys), or - with
		// foreground_only - the Config chord for VP's own fullscreen output.
		// ConfigurationLiveApply::DecideBackgroundShortcut: VP acts while
		// another application has focus only on an explicitly global
		// binding, and never swallows a key it does not act on. AltGr (Right
		// Alt reported as Ctrl+Alt) is not a Ctrl+Alt chord.
		const bool control = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool leftAlt = (::GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
		const bool rightAlt = (::GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
		const bool alt = leftAlt || rightAlt ||
			(::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
		const bool shift = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		const ACCEL* matchedAccelerator = nullptr;
		for (const ACCEL& accelerator : s_accelerators)
		{
			if (accelerator.key == virtualKey &&
				ConfigurationLiveApply::KeyboardShortcutMatches(
					(accelerator.fVirt & FCONTROL) != 0,
					(accelerator.fVirt & FALT) != 0,
					(accelerator.fVirt & FSHIFT) != 0,
					control, leftAlt || (alt && !rightAlt), rightAlt, shift))
			{
				matchedAccelerator = &accelerator;
				break;
			}
		}
		if (!matchedAccelerator && rightAlt)
		{
			for (const ACCEL& accelerator : s_accelerators)
			{
				if (accelerator.cmd == ID_COMMAND_FULLSCREEN_TOGGLE &&
					accelerator.key == virtualKey &&
					ConfigurationLiveApply::FullscreenShortcutModifiersMatch(
						(accelerator.fVirt & FCONTROL) != 0,
						(accelerator.fVirt & FALT) != 0,
						(accelerator.fVirt & FSHIFT) != 0,
						control, alt, shift, rightAlt))
				{
					matchedAccelerator = &accelerator;
					break;
				}
			}
		}
		if (!matchedAccelerator)
			return ::CallNextHookEx(s_hook, code, message, parameter);

		// Looked up only for a matched key (it enumerates windows).
		const HWND configurationEditor =
			s_findConfigEditor ? s_findConfigEditor() : nullptr;
		DWORD configurationEditorProcessId = 0;
		if (configurationEditor)
			::GetWindowThreadProcessId(configurationEditor,
				&configurationEditorProcessId);
		const bool configurationModal =
			configurationEditorProcessId != 0 &&
			foregroundProcessId == configurationEditorProcessId;
		const ACCEL& accelerator = *matchedAccelerator;
		ConfigurationLiveApply::BackgroundShortcutContext context;
		context.matched = true;
		context.vpForeground = foregroundProcessId == ::GetCurrentProcessId();
		context.configurationForeground = configurationModal ||
			(accelerator.cmd == ID_COMMAND_CONFIG_EDITOR && foreground &&
				foreground == configurationEditor);
		context.explicitlyGlobal = !s_sameProcessOnly;   // only global bindings are observed
		context.sameProcessConfigRoute = s_sameProcessOnly &&
			accelerator.cmd == ID_COMMAND_CONFIG_EDITOR;
		context.consumeWhenActing = accelerator.cmd == ID_COMMAND_CONFIG_EDITOR ||
			accelerator.cmd == ID_COMMAND_TOGGLE_NO_UI;
		const ConfigurationLiveApply::BackgroundShortcutAction action =
			ConfigurationLiveApply::DecideBackgroundShortcut(context);
		if (action == ConfigurationLiveApply::BackgroundShortcutAction::PassThrough)
			return ::CallNextHookEx(s_hook, code, message, parameter);
		const BOOL posted = ::PostMessageW(s_target, WM_COMMAND,
			MAKEWPARAM(accelerator.cmd, 0), 0);
		const bool consume = posted &&
			action == ConfigurationLiveApply::BackgroundShortcutAction::DispatchAndConsume;
		DebugLog::Log(
			"Background shortcut dispatch: command=%u foreground_pid=%lu global=%d posted=%d consume=%d",
			static_cast<unsigned>(accelerator.cmd), foregroundProcessId,
			context.explicitlyGlobal ? 1 : 0, posted ? 1 : 0, consume ? 1 : 0);
		if (consume)
			return 1;
		return ::CallNextHookEx(s_hook, code, message, parameter);
	}

	static HANDLE s_thread;
	static DWORD s_threadId;
	static HANDLE s_readyEvent;
	static HHOOK s_hook;
	static HWND s_target;
	static std::vector<ACCEL> s_accelerators;
	static std::set<WORD> s_pressedKeys;
	static bool s_sameProcessOnly;
	static HWND (*s_findConfigEditor)();
};

HANDLE GlobalShortcutObserver::s_thread = nullptr;
DWORD GlobalShortcutObserver::s_threadId = 0;
HANDLE GlobalShortcutObserver::s_readyEvent = nullptr;
HHOOK GlobalShortcutObserver::s_hook = nullptr;
HWND GlobalShortcutObserver::s_target = nullptr;
std::vector<ACCEL> GlobalShortcutObserver::s_accelerators;
std::set<WORD> GlobalShortcutObserver::s_pressedKeys;
bool GlobalShortcutObserver::s_sameProcessOnly = false;
HWND (*GlobalShortcutObserver::s_findConfigEditor)() = nullptr;
} // namespace

// audit 2026-10-16: keyboard auto-repeat (a held key) re-dispatches only the
// commands listed here. The allow-list is deliberately empty: every
// configurable command toggles, selects, cycles (unified profile keys),
// captures or restarts - none is a volume-like step or nudge - so a held key
// must act once. Add a command here only if it is a genuine step command.
bool IsRepeatableShortcutCommand(WORD command)
{
	(void)command;
	return false;
}

const std::vector<ShortcutDefinition>& AllShortcutDefinitions()
{
	static const std::vector<ShortcutDefinition> all = VpvShortcuts::MergeAll(kHostShortcutDefinitions);
	return all;
}

bool TryGetCompiledDefault(const char* configKey, const char*& chord, bool& rendererSpecific)
{
	const ShortcutDefault* compiled = FindShortcutDefault(configKey);
	if (compiled)
	{
		chord = compiled->chord;
		rendererSpecific = compiled->rendererSpecific;
		return true;
	}
	if (const VpvShortcuts::VpDefault* vp = VpvShortcuts::FindVpDefault(configKey))
	{
		chord = vp->chord;
		rendererSpecific = vp->rendererSpecific;
		return true;
	}
	chord = "";
	rendererSpecific = false;
	return false;
}

// Bug hunt 3 (SH10): Config's grammar (ShortcutChord.h), not a second copy.
bool TryParseShortcut(const std::string& value, ACCEL& accelerator)
{
	// Report-a-problem (2026-10-17) and VP share StateReportSettings::TryParseChord,
	// which now parses through ShortcutChord.h (bug hunt 3 SH10, integration round 5).
	return StateReportSettings::TryParseChord(value, accelerator);
}

void StartObserverForDialog(
	HWND target,
	bool modernInterface,
	bool hideUi,
	bool foregroundOnly,
	bool globalHotkeys,
	const std::set<std::string>& globalActions,
	const std::vector<ACCEL>& configuredAccelerators,
	HWND (*findConfigEditor)())
{
	if (GlobalShortcutObserver::IsRunning())
		DebugLog::Log("Background shortcut observer stopped");
	GlobalShortcutObserver::Stop();
	const bool enableAllBackgroundShortcuts =
		ConfigurationLiveApply::ShouldEnableBackgroundShortcuts(
		modernInterface, hideUi, foregroundOnly);
	// Bug hunt 3 (SH6): only explicitly global bindings act while another
	// application has focus: the actions listed in [shortcuts]
	// global_actions (none by default), or every binding with global_hotkeys
	// on. Everything else acts only while VP's window or fullscreen output
	// has focus, through the dialog and the fullscreen host - never through
	// this low-level hook, which therefore is not installed at all by
	// default.
	std::set<WORD> globalCommands;
	for (const ShortcutDefinition& definition : AllShortcutDefinitions())
		if (globalActions.count(definition.configKey))
			globalCommands.insert(definition.command);
	std::vector<ACCEL> observedAccelerators;
	const bool sameProcessOnly = !enableAllBackgroundShortcuts && foregroundOnly;
	for (const ACCEL& accelerator : configuredAccelerators)
	{
		if (sameProcessOnly ? accelerator.cmd == ID_COMMAND_CONFIG_EDITOR :
			(enableAllBackgroundShortcuts &&
				(globalHotkeys || globalCommands.count(accelerator.cmd))))
			observedAccelerators.push_back(accelerator);
	}
	if (!target || observedAccelerators.empty())
	{
		DebugLog::Log(
			"Background shortcut observer not installed: modern=%d noui=%d foreground_only=%d "
			"global_hotkeys=%d global_actions=%zu (no shortcut acts while another application has focus)",
			modernInterface ? 1 : 0,
			hideUi ? 1 : 0, foregroundOnly ? 1 : 0,
			globalHotkeys ? 1 : 0, globalActions.size());
		return;
	}

	const bool observerStarted = GlobalShortcutObserver::Start(target,
		observedAccelerators, sameProcessOnly, findConfigEditor);
	DebugLog::Log(
		"Background shortcut observer %s (%zu global bindings, config_only=%d)",
		observerStarted ? "started" : "unavailable",
		observedAccelerators.size(), sameProcessOnly ? 1 : 0);
}

void StopObserverForDialog()
{
	if (GlobalShortcutObserver::IsRunning())
		DebugLog::Log("Background shortcut observer stopped");
	GlobalShortcutObserver::Stop();
}
} // namespace DialogShortcuts

void CVideoProcessorDlg::StopGlobalShortcutObserver()
{
	if (m_extensionState)
		VpvGuiInternal::StateOf(m_extensionState).activityToast.Shutdown();
	DialogShortcuts::StopObserverForDialog();
}

BOOL CVideoProcessorDlg::TranslateConfiguredAccelerator(MSG* message)
{
	if (!ConfigurationLiveApply::MayDispatchForegroundPresentationShortcut(
		m_accelerator != nullptr, m_hideUI) || !message)
		return FALSE;

	if (message->message == WM_KEYDOWN || message->message == WM_SYSKEYDOWN)
	{
		const WORD virtualKey = static_cast<WORD>(message->wParam);
		const bool control = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
		const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
		const bool rightAlt = (::GetKeyState(VK_RMENU) & 0x8000) != 0;
		const bool leftAlt = (::GetKeyState(VK_LMENU) & 0x8000) != 0 ||
			(alt && !rightAlt);
		// Bug hunt 3 (SH6): AltGr is not Ctrl+Alt (KeyboardShortcutMatches).
		const ACCEL* matchedAccelerator = nullptr;
		bool rightAltFallback = false;
		for (const ACCEL& accelerator : m_configuredAccelerators)
		{
			if (accelerator.key == virtualKey &&
				ConfigurationLiveApply::KeyboardShortcutMatches(
					(accelerator.fVirt & FCONTROL) != 0,
					(accelerator.fVirt & FALT) != 0,
					(accelerator.fVirt & FSHIFT) != 0,
					control, leftAlt, rightAlt, shift))
			{
				matchedAccelerator = &accelerator;
				break;
			}
		}
		if (!matchedAccelerator && rightAlt)
		{
			for (const ACCEL& accelerator : m_configuredAccelerators)
			{
				if (accelerator.cmd == ID_COMMAND_FULLSCREEN_TOGGLE &&
					accelerator.key == virtualKey &&
					ConfigurationLiveApply::FullscreenShortcutModifiersMatch(
						(accelerator.fVirt & FCONTROL) != 0,
						(accelerator.fVirt & FALT) != 0,
						(accelerator.fVirt & FSHIFT) != 0,
						control, alt, shift, rightAlt))
				{
					matchedAccelerator = &accelerator;
					rightAltFallback = true;
					break;
				}
			}
		}
		// audit 2026-10-16: drop keyboard auto-repeat (lParam bit 30) before
		// any accelerator dispatch, including ::TranslateAccelerator below,
		// which fires on every repeat. A matched non-repeatable shortcut is
		// consumed; an unmatched repeat passes on to normal processing (for
		// example held keys in an edit box).
		const bool repeat = (static_cast<ULONG_PTR>(message->lParam) &
			(1ull << 30)) != 0;
		if (repeat)
		{
			if (!matchedAccelerator)
				return FALSE;
			if (!DialogShortcuts::IsRepeatableShortcutCommand(matchedAccelerator->cmd))
				return TRUE;
		}
		if (matchedAccelerator)
		{
			const ACCEL& accelerator = *matchedAccelerator;

			const ULONGLONG now = GetTickCount64();
			if (ConfigurationLiveApply::IsDuplicateBackgroundShortcut(
				m_lastBackgroundShortcutCommand, accelerator.cmd,
				now - m_lastBackgroundShortcutTick,
				BACKGROUND_SHORTCUT_DUPLICATE_WINDOW_MS))
			{
				m_lastBackgroundShortcutCommand = 0;
				m_lastBackgroundShortcutTick = 0;
				DebugLog::Log(
					"Keyboard message: suppressed duplicate background command=%u",
					static_cast<unsigned int>(accelerator.cmd));
				return TRUE;
			}

			if (accelerator.cmd == ID_COMMAND_CONFIG_EDITOR)
			{
				ToggleConfigurationEditor();
				return TRUE;
			}
			// Bug hunt 3 (SH7): a bare fullscreen_exit (Esc by default) acts
			// only while VP's fullscreen output has focus. Elsewhere it is
			// consumed and does nothing, so the dialog manager cannot turn it
			// into IDCANCEL.
			if (accelerator.cmd == ID_COMMAND_FULLSCREEN_EXIT &&
				(accelerator.fVirt & (FCONTROL | FALT)) == 0 &&
				!FullscreenOutputHasFocus())
				return TRUE;
			if (rightAltFallback)
			{
				DebugLog::Log(
					"Keyboard message: Right Alt normalized to fullscreen shortcut command=%u",
					static_cast<unsigned int>(accelerator.cmd));
				::SendMessageW(m_hWnd, WM_COMMAND,
					MAKEWPARAM(accelerator.cmd, 1), 0);
				return TRUE;
			}
		}
	}

	// Bug hunt 3 (SH6): ::TranslateAccelerator reads AltGr as Ctrl+Alt; an
	// AltGr press that matched nothing above is not a shortcut.
	if ((message->message == WM_KEYDOWN || message->message == WM_SYSKEYDOWN) &&
		ConfigurationLiveApply::IsAltGr((::GetKeyState(VK_CONTROL) & 0x8000) != 0,
			(::GetKeyState(VK_LMENU) & 0x8000) != 0, (::GetKeyState(VK_RMENU) & 0x8000) != 0))
		return FALSE;
	return ::TranslateAccelerator(m_hWnd, m_accelerator, message);
}
