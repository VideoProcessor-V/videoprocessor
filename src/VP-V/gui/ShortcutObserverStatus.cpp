// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S-3f b (owner 2026-11-15 21:28: the default lives in VP-V code): the default report key's background
// hook and the static registration of its extension (refs/112 pattern P4, as ExeLogRing.cpp). Compiled
// into the VideoProcessor-GUI executable through src/VP-V/build/VideoProcessor-GUI.items.props with the
// GUI's precompiled header (MFC: AfxGetMainWnd is the dialog the report command goes to), so the dialog
// needs no call line of its own. DialogExtension::Register only appends to a function-local static
// registry, so running it during static initialization (before the dialog creates its timers) keeps the
// registration contract; the configuration is read on the ticks, never during static initialization.
#include "pch.h"

#include "ShortcutObserverStatus.h"

#include <VP-V/gui/VpShortcuts.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <atomic>
#include <string>

namespace
{
	// The one hook of the default report key. A low-level keyboard hook needs a thread with a message
	// loop, so it runs on its own thread, never on the UI thread (the dialog's GlobalShortcutObserver
	// pattern). The UI thread writes target, plan and keyDown only while no hook thread runs; the hook
	// thread reads them, and keyDown is its own while it runs.
	struct HookState
	{
		HWND target = nullptr;
		ShortcutObserverStatus::Plan plan;
		bool keyDown = false;   // the plan's key is held: auto-repeat acts once
		std::atomic<HHOOK> hook{ nullptr };
	};
	HookState g_hook;

	// VP's Config in front: a Qt top-level window with Config's title, or a window it owns (the dialog's
	// IsConfigurationEditorTopLevel test without its installation-path match, which only narrows it).
	bool ConfigurationEditorInFront(HWND foreground)
	{
		const HWND root = foreground ? ::GetAncestor(foreground, GA_ROOTOWNER) : nullptr;
		wchar_t className[128] = {};
		wchar_t title[512] = {};
		return root != nullptr &&
			::GetClassNameW(root, className, ARRAYSIZE(className)) > 0 && _wcsnicmp(className, L"Qt", 2) == 0 &&
			::GetWindowTextW(root, title, ARRAYSIZE(title)) > 0 &&
			ConfigurationLiveApply::IsConfigurationEditorTitle(title);
	}

	// No logging on this thread (it may still run while statics are destroyed at exit); the report that
	// the command starts is logged by the dialog.
	LRESULT CALLBACK HookProcedure(int code, WPARAM message, LPARAM parameter)
	{
		if (code == HC_ACTION)
		{
			const auto* keyEvent = reinterpret_cast<const KBDLLHOOKSTRUCT*>(parameter);
			const unsigned short virtualKey = static_cast<unsigned short>(keyEvent->vkCode);
			if (virtualKey == g_hook.plan.key)
			{
				const bool isKeyUp = (message == WM_KEYUP || message == WM_SYSKEYUP);
				const bool isKeyDown = (message == WM_KEYDOWN || message == WM_SYSKEYDOWN);
				bool control = false, leftAlt = false, rightAlt = false, shift = false;
				if (isKeyDown && !g_hook.keyDown)
				{
					control = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
					const bool lAlt = (::GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
					rightAlt = (::GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
					const bool alt = lAlt || rightAlt || (::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
					leftAlt = lAlt || (alt && !rightAlt);
					shift = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
				}
				if (ShortcutObserverStatus::HandleKeyEvent(g_hook.plan, g_hook.keyDown, virtualKey,
					isKeyDown, isKeyUp, control, leftAlt, rightAlt, shift))
				{
					const HWND foreground = ::GetForegroundWindow();
					DWORD foregroundProcessId = 0;
					if (foreground)
						::GetWindowThreadProcessId(foreground, &foregroundProcessId);
					const bool vpForeground = foregroundProcessId == ::GetCurrentProcessId();
					if (ShortcutObserverStatus::Dispatches(vpForeground,
						!vpForeground && ConfigurationEditorInFront(foreground)))
						::PostMessageW(g_hook.target, WM_COMMAND, MAKEWPARAM(ID_COMMAND_STATE_REPORT, 0), 0);
				}
			}
		}
		return ::CallNextHookEx(g_hook.hook.load(), code, message, parameter);
	}

	DWORD WINAPI HookThread(void* ready)
	{
		MSG message = {};
		// The thread's queue exists before the ready signal.
		::PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
		// One of two WH_KEYBOARD_LL hooks, never both at once. This one runs only for ShortcutObserverStatus::
		// Decide(...).wanted (global_actions absent, global_hotkeys off, foreground_only off); in exactly those
		// states the dialog's GlobalShortcutObserver (VpvShortcutHook.cpp) observes nothing and is not installed.
		const HHOOK hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, HookProcedure, ::GetModuleHandleW(nullptr), 0);
		g_hook.hook.store(hook);
		::SetEvent(static_cast<HANDLE>(ready));
		if (!hook)
			return 0;
		while (::GetMessageW(&message, nullptr, 0, 0) > 0)
		{
			::TranslateMessage(&message);
			::DispatchMessageW(&message);
		}
		::UnhookWindowsHookEx(hook);
		g_hook.hook.store(nullptr);
		return 0;
	}

	class ReportKeyHook final : public ShortcutObserverStatus::IObserver
	{
	public:
		~ReportKeyHook() override { Join(); }   // no log: statics may be gone at exit

		bool Start(const ShortcutObserverStatus::Plan& plan) override
		{
			const bool wasRunning = Running();
			Join();
			if (wasRunning)
				DebugLog::Log("Default report key: background hook stopped");
			if (!plan.wanted)
				return false;
			CWnd* dialog = AfxGetMainWnd();
			const HWND target = dialog ? dialog->GetSafeHwnd() : nullptr;
			if (!target)
			{
				if (!m_loggedUnavailable)
				{
					m_loggedUnavailable = true;
					DebugLog::Log("Default report key: background hook not started (no dialog window)");
				}
				return false;
			}
			g_hook.target = target;
			g_hook.plan = plan;
			g_hook.keyDown = false;
			const HANDLE ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			m_thread = ready ? ::CreateThread(nullptr, 0, HookThread, ready, 0, &m_threadId) : nullptr;
			const bool running = m_thread != nullptr &&
				::WaitForSingleObject(ready, 2000) == WAIT_OBJECT_0 && g_hook.hook.load() != nullptr;
			if (!running)
				Join();   // the thread has ended afterwards, so it no longer uses `ready`
			if (ready)
				::CloseHandle(ready);
			// VPV-FALLBACK global shortcuts: an unavailable hook is the Extension's "global shortcuts" Fallbacks entry (ShortcutObserverStatus::Note)
			if (running)
			{
				m_loggedUnavailable = false;
				DebugLog::Log("Default report key: background hook started (modifiers=0x%02x key=0x%02x; "
					"[shortcuts] global_actions absent, VP-V pathway)",
					static_cast<unsigned>(plan.modifiers), static_cast<unsigned>(plan.key));
			}
			else if (!m_loggedUnavailable)
			{
				m_loggedUnavailable = true;
				DebugLog::Log("Default report key: background hook unavailable (modifiers=0x%02x key=0x%02x; "
					"[shortcuts] global_actions absent, VP-V pathway)",
					static_cast<unsigned>(plan.modifiers), static_cast<unsigned>(plan.key));
			}
			return running;
		}

		void Stop() override
		{
			const bool wasRunning = Running();
			Join();
			m_loggedUnavailable = false;
			if (wasRunning)
				DebugLog::Log("Default report key: background hook stopped");
		}

		bool Running() const override { return m_thread != nullptr && g_hook.hook.load() != nullptr; }

	private:
		// Ends the hook thread. WM_QUIT is posted again until the thread ends (a post can fail while the
		// thread is still starting), then the shared state is cleared.
		void Join()
		{
			if (m_thread)
			{
				while (::WaitForSingleObject(m_thread, 0) == WAIT_TIMEOUT)
				{
					::PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);
					::WaitForSingleObject(m_thread, 50);
				}
				::CloseHandle(m_thread);
			}
			m_thread = nullptr;
			m_threadId = 0;
			g_hook.hook.store(nullptr);
			g_hook.target = nullptr;
			g_hook.plan = ShortcutObserverStatus::Plan();
			g_hook.keyDown = false;
		}

		HANDLE m_thread = nullptr;
		DWORD m_threadId = 0;
		bool m_loggedUnavailable = false;
	};

	// Every tick: resolve effective VP-V configuration via SidecarConfig::LoadEffective (including
	// standalone vpv.cfg when VideoProcessor.cfg is absent; fail-closed on existing vpv.cfg load/parse
	// errors so stale VideoProcessor.cfg is never read). Bill's upstream [shortcuts] foreground_only
	// is still respected from VideoProcessor.cfg when present.
	bool ReadFacts(ShortcutObserverStatus::Facts& facts)
	{
		static std::string s_lastSidecarError;
		auto logFailClosedOnce = [](const std::string& detail)
		{
			if (detail != s_lastSidecarError)
			{
				s_lastSidecarError = detail;
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed (no VideoProcessor.cfg fallback)
				DebugLog::Log("Default report key: vpv.cfg rejected (fail-closed): %s", detail.c_str());
			}
		};

		ConfigFile billConfig;
		const bool billLoaded = billConfig.Load();
		ConfigFile effectiveConfig;
		if (billLoaded)
		{
			std::string sidecarErr;
			if (!Vpv::SidecarConfig::LoadEffective(billConfig, effectiveConfig, nullptr, &sidecarErr))
			{
				logFailClosedOnce(sidecarErr.empty() ? std::string("failed to load vpv.cfg") : sidecarErr);
				return false;
			}
		}
		else
		{
			const std::string hostHint = !billConfig.GetLoadedPath().empty()
				? billConfig.GetLoadedPath()
				: std::string(ConfigFile::DEFAULT_FILENAME);
			if (!Vpv::SidecarConfig::SidecarExistsFor(hostHint))
				return false;
			const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostHint);
			if (!Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(vpvPath, effectiveConfig) ||
				!effectiveConfig.GetWarnings().empty())
			{
				const std::string detail = !effectiveConfig.GetWarnings().empty()
					? ("parse warning in '" + vpvPath + "': " + effectiveConfig.GetWarnings().front())
					: ("failed to load '" + vpvPath + "'");
				logFailClosedOnce(detail);
				return false;
			}
		}

		s_lastSidecarError.clear();
		facts = ShortcutObserverStatus::FromConfig(
			effectiveConfig, ShortcutObserverStatus::OriginalPathwayOf(effectiveConfig));
		if (billLoaded)
		{
			bool billForegroundOnly = false;
			if (billConfig.TryGetBool("shortcuts", "foreground_only", billForegroundOnly) && billForegroundOnly)
				facts.foregroundOnly = true;
		}
		return true;
	}

	struct ShortcutObserverStatusRegistration
	{
		ReportKeyHook hook;
		ShortcutObserverStatus::Extension extension{
			ReadFacts, hook, ShortcutObserverStatus::CurrentNote() };
		ShortcutObserverStatusRegistration() { DialogExtension::Register(&extension); }
	};
	ShortcutObserverStatusRegistration g_shortcutObserverStatusRegistration;
}
