// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V global shortcut observer and chord-table helpers in namespace
// DialogShortcuts. Bill's CVideoProcessorDlg::StopGlobalShortcutObserver and
// CVideoProcessorDlg::TranslateConfiguredAccelerator live natively in Bill's
// untouched v2.0.11-beta VideoProcessorDlg.cpp.

#include <pch.h>

#include <ConfigurationLiveApply.h>
#include <VP-V/gui/VpvShortcutPolicy.h>
#include <DebugLog.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <Resource.h>

#include <atomic>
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
// (one table for VP and Config, checked for collisions by ShortcutDefaultsTests).
const ShortcutDefinition kHostShortcutDefinitions[] =
{
	{ "auto_set",              ID_COMMAND_AUTO_SET },
	{ "fullscreen_exit",       ID_COMMAND_FULLSCREEN_EXIT },
	{ "fullscreen_toggle",     ID_COMMAND_FULLSCREEN_TOGGLE },
	{ "toggle_stats_overlay",  ID_COMMAND_TOGGLE_STATS_OVERLAY },
	{ "capture_rendered_output", ID_COMMAND_CAPTURE_RENDERED_OUTPUT },
	{ "dv_compare_capture",    ID_COMMAND_DV_COMPARE_CAPTURE },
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
		const HANDLE ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!ready)
		{
			ClearState();
			return false;
		}
		s_thread = ::CreateThread(nullptr, 0, ThreadProcedure, ready, 0,
			&s_threadId);
		if (!s_thread)
		{
			::CloseHandle(ready);
			ClearState();
			return false;
		}
		const bool running = ::WaitForSingleObject(ready, 2000) == WAIT_OBJECT_0 &&
			s_hook.load(std::memory_order_acquire) != nullptr;
		if (!running)
			Stop();
		::CloseHandle(ready);
		return running;
	}

	static void Stop()
	{
		if (s_thread)
		{
			while (::WaitForSingleObject(s_thread, 0) == WAIT_TIMEOUT)
			{
				if (s_threadId)
					::PostThreadMessageW(s_threadId, WM_QUIT, 0, 0);
				::WaitForSingleObject(s_thread, 50);
			}
			::CloseHandle(s_thread);
		}
		s_thread = nullptr;
		s_threadId = 0;
		s_hook.store(nullptr, std::memory_order_release);
		ClearState();
	}

	static bool IsRunning()
	{
		return s_thread != nullptr && s_hook.load(std::memory_order_acquire) != nullptr;
	}

private:
	static void ClearState()
	{
		s_target = nullptr;
		s_accelerators.clear();
		s_pressedKeys.clear();
		s_sameProcessOnly = false;
		s_findConfigEditor = nullptr;
	}

	static DWORD WINAPI ThreadProcedure(void* readyParam)
	{
		const HANDLE ready = static_cast<HANDLE>(readyParam);
		MSG message = {};
		::PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
		// One of two WH_KEYBOARD_LL hooks, never both at once: this one serves global_hotkeys, an explicit
		// global_actions list and the foreground_only Config-editor key (StartObserverForDialog above). The
		// other (ShortcutObserverStatus.cpp) is wanted only while global_actions is absent AND global_hotkeys
		// and foreground_only are off (ShortcutObserverStatus::Decide), and then this observer has nothing to
		// observe (empty globalCommands, no global_hotkeys, not sameProcessOnly) and is not installed.
		const HHOOK hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, HookProcedure,
			::GetModuleHandleW(nullptr), 0);
		s_hook.store(hook, std::memory_order_release);
		if (ready)
			::SetEvent(ready);
		if (hook)
		{
			while (::GetMessageW(&message, nullptr, 0, 0) > 0)
			{
				::TranslateMessage(&message);
				::DispatchMessageW(&message);
			}
			::UnhookWindowsHookEx(hook);
			s_hook.store(nullptr, std::memory_order_release);
		}
		return 0;
	}

	static LRESULT CALLBACK HookProcedure(int code, WPARAM message,
		LPARAM parameter)
	{
		const HHOOK hook = s_hook.load(std::memory_order_acquire);
		if (code != HC_ACTION || !s_target)
			return ::CallNextHookEx(hook, code, message, parameter);
		const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(parameter);
		const WORD virtualKey = static_cast<WORD>(key->vkCode);
		const bool keyUp = message == WM_KEYUP || message == WM_SYSKEYUP;
		if (keyUp)
		{
			s_pressedKeys.erase(virtualKey);
			return ::CallNextHookEx(hook, code, message, parameter);
		}
		if (message != WM_KEYDOWN && message != WM_SYSKEYDOWN)
			return ::CallNextHookEx(hook, code, message, parameter);
		if (!s_pressedKeys.insert(virtualKey).second)
			return ::CallNextHookEx(hook, code, message, parameter);

		const HWND foreground = ::GetForegroundWindow();
		DWORD foregroundProcessId = 0;
		if (foreground)
			::GetWindowThreadProcessId(foreground, &foregroundProcessId);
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
			return ::CallNextHookEx(hook, code, message, parameter);

		const HWND configurationEditor =
			s_findConfigEditor ? s_findConfigEditor() : nullptr;
		DWORD configurationEditorProcessId = 0;
		if (configurationEditor)
		{
			::GetWindowThreadProcessId(configurationEditor,
				&configurationEditorProcessId);
		}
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
		context.explicitlyGlobal = !s_sameProcessOnly;
		context.sameProcessConfigRoute = s_sameProcessOnly &&
			accelerator.cmd == ID_COMMAND_CONFIG_EDITOR;
		context.consumeWhenActing = accelerator.cmd == ID_COMMAND_CONFIG_EDITOR ||
			accelerator.cmd == ID_COMMAND_TOGGLE_NO_UI;
		const ConfigurationLiveApply::BackgroundShortcutAction action =
			ConfigurationLiveApply::DecideBackgroundShortcut(context);
		if (action == ConfigurationLiveApply::BackgroundShortcutAction::PassThrough)
			return ::CallNextHookEx(hook, code, message, parameter);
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
		return ::CallNextHookEx(hook, code, message, parameter);
	}

	static HANDLE s_thread;
	static DWORD s_threadId;
	static std::atomic<HHOOK> s_hook;
	static HWND s_target;
	static std::vector<ACCEL> s_accelerators;
	static std::set<WORD> s_pressedKeys;
	static bool s_sameProcessOnly;
	static HWND (*s_findConfigEditor)();
};

HANDLE GlobalShortcutObserver::s_thread = nullptr;
DWORD GlobalShortcutObserver::s_threadId = 0;
std::atomic<HHOOK> GlobalShortcutObserver::s_hook{ nullptr };
HWND GlobalShortcutObserver::s_target = nullptr;
std::vector<ACCEL> GlobalShortcutObserver::s_accelerators;
std::set<WORD> GlobalShortcutObserver::s_pressedKeys;
bool GlobalShortcutObserver::s_sameProcessOnly = false;
HWND (*GlobalShortcutObserver::s_findConfigEditor)() = nullptr;
} // namespace

// Keyboard auto-repeat allow-list is deliberately empty: every configurable
// command toggles, selects, cycles, captures, or restarts.
bool IsRepeatableShortcutCommand(WORD command)
{
	(void)command;
	return false;
}

const std::vector<ShortcutDefinition>& AllShortcutDefinitions()
{
	static const std::vector<ShortcutDefinition> all =
		VpvShortcuts::MergeAll(kHostShortcutDefinitions);
	return all;
}

bool TryGetCompiledDefault(const char* configKey, const char*& chord,
	bool& rendererSpecific)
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
	std::set<WORD> globalCommands;
	for (const ShortcutDefinition& definition : AllShortcutDefinitions())
	{
		if (globalActions.count(definition.configKey))
			globalCommands.insert(definition.command);
	}
	std::vector<ACCEL> observedAccelerators;
	const bool sameProcessOnly = !enableAllBackgroundShortcuts && foregroundOnly;
	for (const ACCEL& accelerator : configuredAccelerators)
	{
		if (sameProcessOnly
			? accelerator.cmd == ID_COMMAND_CONFIG_EDITOR
			: (enableAllBackgroundShortcuts &&
				(globalHotkeys || globalCommands.count(accelerator.cmd))))
		{
			observedAccelerators.push_back(accelerator);
		}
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
