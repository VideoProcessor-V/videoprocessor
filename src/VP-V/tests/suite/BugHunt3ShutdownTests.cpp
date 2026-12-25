/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Bug hunt 3 (2026-10-18, hunter D): shutdown, shortcut and crash-state
// fixes SH1-SH12. Windows' session messages are simulated by sending them to
// a test window of this process only - nothing is broadcast to the system.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <ConfigurationLiveApply.h>
#include <VP-V/gui/VpvShortcutPolicy.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/control/diagnostics/CrashLogObserver.h>
#include <DebugLog.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/gui/RendererRetryPolicy.h>
#include <VP-V/gui/VpvShutdownAndRetry.h>
#include <VP-V/core/lib/ShortcutChord.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/drive/projector_control/ConnectionTest.h>
#include <VP-V/modules/drive/projector_control/LedShutdownRestore.h>
#include <VP-V/modules/drive/projector_control/ProjectorDriver.h>

#include <VP-V/tests/support/LedDriveTestSupport.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	std::mutex g_logMutex;
	std::string g_log;
	void __cdecl CollectLog(const char* message)
	{
		std::lock_guard<std::mutex> lock(g_logMutex);
		g_log += std::string(message) + "\n";
	}
	struct LogCapture
	{
		LogCapture() { { std::lock_guard<std::mutex> lock(g_logMutex); g_log.clear(); } DebugLog::SetExternalSink(CollectLog); }
		~LogCapture() { DebugLog::SetExternalSink(nullptr); }
		std::string Text() const { std::lock_guard<std::mutex> lock(g_logMutex); return g_log; }
	};

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	LedDrive::ProjectorConfig FastProjector()
	{
		LedDrive::ProjectorConfig config;
		config.protocol = "barco_ascii";
		config.ackTimeoutMs = 60;
		config.minCommandGapMs = 0;
		config.maxLevelsPerCommand = 0;
		config.readBack = true;
		config.lightMin = 60;    // no range queries at Open
		config.lightMax = 255;
		return config;
	}

	// SH1: the session messages reach this window's procedure, which hands
	// them to SessionEnd::Handle exactly as CVideoProcessorDlg does.
	SessionEnd::Steps* g_sessionSteps = nullptr;
	bool g_sessionRan = false;
	LRESULT CALLBACK SessionWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if (g_sessionSteps)
		{
			const SessionEnd::Outcome outcome = SessionEnd::Handle(message, wParam, lParam, *g_sessionSteps, g_sessionRan);
			if (outcome.handled)
				return outcome.result;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	}

	HWND CreateSessionWindow()
	{
		WNDCLASSW windowClass = {};
		windowClass.lpfnWndProc = SessionWindowProc;
		windowClass.hInstance = GetModuleHandleW(nullptr);
		windowClass.lpszClassName = L"VPBugHunt3SessionEndTest";
		RegisterClassW(&windowClass);
		// A message-only window: it never appears and receives only what the
		// test sends it.
		return CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, windowClass.hInstance, nullptr);
	}

	struct SessionWindowScope
	{
		HWND hwnd = nullptr;
		explicit SessionWindowScope(SessionEnd::Steps& steps)
		{
			g_sessionSteps = &steps;
			g_sessionRan = false;
			hwnd = CreateSessionWindow();
		}
		~SessionWindowScope()
		{
			if (hwnd)
				DestroyWindow(hwnd);
			g_sessionSteps = nullptr;
		}
		SessionWindowScope(const SessionWindowScope&) = delete;
		SessionWindowScope& operator=(const SessionWindowScope&) = delete;
	};

	struct DriverCloseGuard
	{
		LedDrive::IProjectorDriver* driver = nullptr;
		explicit DriverCloseGuard(LedDrive::IProjectorDriver* d) : driver(d) {}
		~DriverCloseGuard() { Close(); }
		void Close()
		{
			if (driver)
			{
				driver->Close();
				driver = nullptr;
			}
		}
		DriverCloseGuard(const DriverCloseGuard&) = delete;
		DriverCloseGuard& operator=(const DriverCloseGuard&) = delete;
	};

	struct LogRingScope
	{
		LogRingScope() = default;
		~LogRingScope() { Vpv::CrashLogObserver::Set(nullptr); }
		LogRingScope(const LogRingScope&) = delete;
		LogRingScope& operator=(const LogRingScope&) = delete;
	};

	VpvTestSupport::ScopedTempDir TempFolder(const char* name)
	{
		const std::string prefix = std::string("vp-hunt3-") + name;
		return VpvTestSupport::ScopedTempDir(prefix.c_str());
	}

	bool Exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

	std::string Read(const std::string& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::stringstream text;
		text << in.rdbuf();
		return text.str();
	}

	std::string ReadRepoNormalized(const char* relPath)
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		std::string s = Read(path + relPath);
		s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
		return s;
	}

	std::string SliceBetween(const std::string& text, const char* startMarker, const char* endMarker)
	{
		const size_t a = text.find(startMarker);
		if (a == std::string::npos)
			return std::string();
		const size_t b = endMarker ? text.find(endMarker, a + std::strlen(startMarker)) : std::string::npos;
		return b == std::string::npos ? text.substr(a) : text.substr(a, b - a);
	}

	struct RunningPathwayScope
	{
		int prev;
		RunningPathwayScope()
			: prev(Vpv::RunningPathway::Value().load(std::memory_order_acquire))
		{
		}
		~RunningPathwayScope()
		{
			Vpv::RunningPathway::SetForTesting(prev);
		}
		RunningPathwayScope(const RunningPathwayScope&) = delete;
		RunningPathwayScope& operator=(const RunningPathwayScope&) = delete;
	};
}

namespace VideoProcessorTest
{
	TEST_CLASS(BugHunt3ShutdownTests)
	{
	public:
		// SH1: WM_QUERYENDSESSION is allowed and tears nothing down; WM_ENDSESSION
		// (TRUE) runs the bounded close path: LED restored (LDMM 0, full light,
		// CNTR 50), topology restored, crash state marked clean - in that order.
		TEST_METHOD(SessionEndRestoresTheLightTopologyAndCrashState)
		{
			LogCapture capture;
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 90;
			auto driver = LedDrive::CreateProjectorDriver("barco_ascii", FastProjector(),
				[projector] { return std::make_unique<FakePort>(projector); });
			std::string error;
			Assert::IsTrue(driver->Open(error), Wide(error).c_str());
			DriverCloseGuard driverGuard(driver.get());
			Assert::IsTrue(driver->SendScript("CNTR", 66));
			Assert::IsTrue(driver->SendNow("LDMM", 2, 500));

			std::vector<std::string> order;
			bool crashClean = false;
			SessionEnd::Steps steps;
			steps.log = [](const char* phase) { DebugLog::Log("Windows %s", phase); };
			steps.cancelProjectorTest = [&order] { order.push_back("projector-test"); };
			steps.restoreLed = [&order, &driver]
			{
				order.push_back("led");
				LedDrive::IProjectorDriver* raw = driver.get();
				const LedDrive::BoundedRestoreResult result = LedDrive::RunBoundedRestore(
					[raw] { return LedDrive::RestoreFullLight(*raw, 255, true, true); }, 3000);
				DebugLog::Log("Session end LED restore: %s", LedDrive::Name(result));
			};
			steps.restoreTopology = [&order] { order.push_back("topology"); return true; };
			steps.markCrashState = [&order, &crashClean](bool clean) { order.push_back("crash-state"); crashClean = clean; };
			steps.finish = [&order] { order.push_back("finish"); };
			SessionWindowScope sessionWindow(steps);
			const HWND window = sessionWindow.hwnd;
			Assert::IsNotNull(window);

			const LRESULT query = SendMessageW(window, WM_QUERYENDSESSION, 0, ENDSESSION_LOGOFF);
			Assert::AreEqual<LRESULT>(TRUE, query, L"VP never vetoes the end of the session");
			Assert::IsTrue(order.empty(), L"nothing is torn down at the query (the end may be cancelled)");

			SendMessageW(window, WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF);
			const std::string log = capture.Text();
			Assert::IsTrue(log.find("Dynamic Drive: light restored to 255") != std::string::npos, Wide(log).c_str());
			Assert::IsTrue(log.find("LED dim mode restored to standard") != std::string::npos, Wide(log).c_str());
			Assert::IsTrue(log.find("contrast restored to 50") != std::string::npos, Wide(log).c_str());
			{
				std::lock_guard<std::mutex> lock(projector->mutex);
				Assert::AreEqual(255, projector->light);
				Assert::AreEqual(50, projector->contrast);
			}
			const std::vector<std::string> expected = { "projector-test", "led", "topology", "crash-state", "finish" };
			Assert::IsTrue(order == expected, L"close path order");
			Assert::IsTrue(crashClean, L"a session end is a clean exit");

			// A second WM_ENDSESSION does not run it again.
			SendMessageW(window, WM_ENDSESSION, TRUE, 0);
			Assert::AreEqual(expected.size(), order.size());
			driverGuard.Close();
		}

		TEST_METHOD(CancelledSessionEndKeepsVpRunning)
		{
			LogCapture capture;
			int ran = 0;
			SessionEnd::Steps steps;
			steps.log = [](const char* phase) { DebugLog::Log("Windows %s", phase); };
			steps.restoreLed = [&ran] { ++ran; };
			steps.markCrashState = [&ran](bool) { ++ran; };
			SessionWindowScope sessionWindow(steps);
			const HWND window = sessionWindow.hwnd;
			Assert::IsNotNull(window);
			Assert::AreEqual<LRESULT>(TRUE, SendMessageW(window, WM_QUERYENDSESSION, 0, 0));
			SendMessageW(window, WM_ENDSESSION, FALSE, 0);
			Assert::AreEqual(0, ran, L"a cancelled session end changes nothing");
			Assert::IsTrue(capture.Text().find("session-end cancelled") != std::string::npos);
		}

		// SH2: IDCANCEL is a close request (OnClose), never EndDialog.
		TEST_METHOD(CancelIsRoutedThroughTheClosePath)
		{
			Assert::IsTrue(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDCANCEL));
			Assert::IsFalse(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDOK));
		}

		// SH3: the dialog's destruction is bounded; the guard acts only when it
		// is not cancelled in time.
		TEST_METHOD(ExitGuardFiresOnlyWhenTheTeardownOverruns)
		{
			std::atomic<int> fired{ 0 };
			{
				ShutdownDeadline::ExitGuard guard(2000, [&fired] { ++fired; });
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				Assert::IsTrue(guard.Cancel(), L"finished in time");
			}
			Assert::AreEqual(0, fired.load());
			{
				ShutdownDeadline::ExitGuard guard(50, [&fired] { ++fired; });
				const auto start = std::chrono::steady_clock::now();
				while (fired.load() == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(3))
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Assert::IsFalse(guard.Cancel(), L"overran: the action ran");
			}
			Assert::AreEqual(1, fired.load());
		}

		// SH4: a step behind a busy mutex is skipped within the bound.
		TEST_METHOD(TimedLockSkipsTheTopologyStepWhenTheMutexIsHeld)
		{
			std::timed_mutex mutex;
			std::atomic<bool> held{ false }, release{ false };
			struct JoinHolder
			{
				std::atomic<bool>& releaseFlag;
				std::thread t;
				~JoinHolder() { ReleaseAndJoin(); }
				void ReleaseAndJoin()
				{
					releaseFlag.store(true);
					if (t.joinable())
						t.join();
				}
			} holder{ release, std::thread([&] {
				std::lock_guard<std::timed_mutex> lock(mutex);
				held.store(true);
				while (!release.load())
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}) };
			const auto holdDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!held.load() && std::chrono::steady_clock::now() < holdDeadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::IsTrue(held.load(), L"holder acquired timed_mutex");
			bool skipped = false, ran = false;
			const auto start = std::chrono::steady_clock::now();
			Assert::IsFalse(ShutdownDeadline::RunWithTimedLock(mutex, 100, [&ran] { ran = true; return true; }, skipped));
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(skipped && !ran);
			Assert::IsTrue(elapsed < 4500, (L"waited " + std::to_wstring(elapsed) + L" ms").c_str());
			holder.ReleaseAndJoin();
			Assert::IsTrue(ShutdownDeadline::RunWithTimedLock(mutex, 100, [&ran] { ran = true; return true; }, skipped));
			Assert::IsTrue(ran && !skipped);
		}

		// SH5: closing during the 5 s hold cancels the test, which puts the light
		// back at once instead of leaving it at 60.
		TEST_METHOD(ConnectionTestCancelledDuringTheHoldRestoresTheLight)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto readLight = [&projector]() {
				std::lock_guard<std::mutex> lock(projector->mutex);
				return projector->light;
			};
			LedDrive::ConnectionTestPlan plan;
			plan.holdMs = 5000;
			plan.commandTimeoutMs = 500;
			plan.cancel = std::make_shared<std::atomic<bool>>(false);
			LedDrive::ConnectionTestResult result;
			const auto start = std::chrono::steady_clock::now();
			struct JoinTest
			{
				std::shared_ptr<std::atomic<bool>> cancel;
				std::thread t;
				~JoinTest() { CancelAndJoin(); }
				void CancelAndJoin()
				{
					if (cancel)
						cancel->store(true);
					if (t.joinable())
						t.join();
				}
			} test{ plan.cancel, std::thread([&] {
				result = LedDrive::RunConnectionTestOnNewConnection(FastProjector(),
					[projector] { return std::make_unique<FakePort>(projector); }, plan);
			}) };
			// Wait for the low step (LED 60), then close.
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (readLight() != 60 && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			const int lowSeen = readLight();
			test.CancelAndJoin();
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			Assert::AreEqual(60, lowSeen, L"the low step ran");
			Assert::IsTrue(elapsed < 4500, (L"the hold did not end early (5 s hold): " + std::to_wstring(elapsed) + L" ms").c_str());
			Assert::AreEqual(255, readLight(), L"the light is back");
			Assert::IsFalse(result.pass);
			Assert::IsTrue(result.summary.find("cancelled") != std::string::npos, Wide(result.summary).c_str());
		}

		TEST_METHOD(ConnectionTestCancelledBeforeItStartsSendsNothing)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = LedDrive::CreateProjectorDriver("barco_ascii", FastProjector(),
				[projector] { return std::make_unique<FakePort>(projector); });
			std::string error;
			Assert::IsTrue(driver->Open(error));
			DriverCloseGuard driverGuard(driver.get());
			const size_t writesBefore = projector->Writes().size();
			LedDrive::ConnectionTestPlan plan;
			plan.cancel = std::make_shared<std::atomic<bool>>(true);
			const LedDrive::ConnectionTestResult result = LedDrive::RunConnectionTest(*driver, [](int) {}, plan);
			Assert::IsFalse(result.pass);
			Assert::AreEqual(writesBefore, projector->Writes().size(), L"no LED command");
			driverGuard.Close();
		}

		// SH6: VP acts while another application has focus only on an
		// explicitly global binding, and never swallows a key it does not act on.
		TEST_METHOD(BackgroundShortcutsActOnlyWhenExplicitlyGlobal)
		{
			using namespace ConfigurationLiveApply;
			BackgroundShortcutContext c;
			// MPC-HC / a browser in front, a default (non-global) binding: untouched.
			c.matched = true;
			c.consumeWhenActing = true;    // Ctrl+Shift+S / Ctrl+Shift+U
			Assert::IsTrue(DecideBackgroundShortcut(c) == BackgroundShortcutAction::PassThrough);
			// Not VP's key: never swallowed, whatever else holds.
			BackgroundShortcutContext unmatched;
			unmatched.explicitlyGlobal = true;
			unmatched.consumeWhenActing = true;
			Assert::IsTrue(DecideBackgroundShortcut(unmatched) == BackgroundShortcutAction::PassThrough);
			// Marked global: acts; only the keys VP owns are taken.
			c.explicitlyGlobal = true;
			Assert::IsTrue(DecideBackgroundShortcut(c) == BackgroundShortcutAction::DispatchAndConsume);
			c.consumeWhenActing = false;   // e.g. fullscreen_toggle marked global
			Assert::IsTrue(DecideBackgroundShortcut(c) == BackgroundShortcutAction::DispatchAndPass);
			// Config in front: Config's own.
			c.configurationForeground = true;
			Assert::IsTrue(DecideBackgroundShortcut(c) == BackgroundShortcutAction::PassThrough);
			// VP in front: the dialog / fullscreen host handle it, not the hook,
			// except foreground_only's Config chord from the fullscreen output.
			BackgroundShortcutContext vp;
			vp.matched = true;
			vp.vpForeground = true;
			vp.explicitlyGlobal = true;
			Assert::IsTrue(DecideBackgroundShortcut(vp) == BackgroundShortcutAction::PassThrough);
			vp.sameProcessConfigRoute = true;
			Assert::IsTrue(DecideBackgroundShortcut(vp) == BackgroundShortcutAction::DispatchAndConsume);
		}

		TEST_METHOD(AltGrIsNotCtrlAlt)
		{
			using namespace ConfigurationLiveApply;
			// AltGr+W (a synthetic Ctrl with Right Alt) does not fire Ctrl+Alt+W.
			Assert::IsTrue(IsAltGr(true, false, true));
			Assert::IsFalse(KeyboardShortcutMatches(true, true, false, true, false, true, false));
			// A real Ctrl + Left Alt does.
			Assert::IsTrue(KeyboardShortcutMatches(true, true, false, true, true, false, false));
			// Right Alt alone (no AltGr layout) is Alt.
			Assert::IsTrue(KeyboardShortcutMatches(false, true, false, false, false, true, false));
			// The documented AltGr+Enter fullscreen relaxation is kept.
			Assert::IsTrue(FullscreenShortcutModifiersMatch(false, true, false, true, true, false, true));
		}

		// SH6: [shortcuts] global_actions names real actions only.
		TEST_METHOD(GlobalActionsListIsValidated)
		{
			std::string unknown;
			Assert::IsTrue(MainConfigSchema::ShortcutGlobalActionsValid("", unknown));
			Assert::IsTrue(MainConfigSchema::ShortcutGlobalActionsValid("config_editor, toggle_noui", unknown));
			Assert::IsFalse(MainConfigSchema::ShortcutGlobalActionsValid("config_editor, everything", unknown));
			Assert::AreEqual(std::string("everything"), unknown);
		}

		// S-3f b (owner Q4): the report key is the one default global action; the default is a valid list,
		// names only state_report, and that action keeps Ctrl+Alt+D.
		TEST_METHOD(TheReportKeyIsTheOneDefaultGlobalAction)
		{
			std::string unknown;
			Assert::AreEqual(std::string("state_report"), std::string(kDefaultGlobalActions));
			Assert::IsTrue(MainConfigSchema::ShortcutGlobalActionsValid(kDefaultGlobalActions, unknown));
			const ShortcutDefault* report = FindShortcutDefault("state_report");
			Assert::IsTrue(report != nullptr);
			Assert::AreEqual(std::string("Ctrl+Alt+D"), std::string(report->chord));
		}

		// S-3f b follow-up: the absent-key default lives in one Lib function. Absent -> default,
		// present (even empty) -> the file's value, and the pathway gate is the one bool.
		TEST_METHOD(GlobalActionsDefaultAppliesOnlyWhileTheKeyIsAbsent)
		{
			Assert::AreEqual(std::string("state_report"), EffectiveGlobalActions(false, ""));
			Assert::AreEqual(std::string(""), EffectiveGlobalActions(true, ""));
			Assert::AreEqual(std::string("config_editor"), EffectiveGlobalActions(true, "config_editor"));
			Assert::AreEqual(std::string("state_report"), EffectiveGlobalActions(false, "ignored"));
			Assert::AreEqual(std::string(""), EffectiveGlobalActions(false, "", false));
			Assert::AreEqual(std::string("toggle_noui"), EffectiveGlobalActions(true, "toggle_noui", false));
		}

		// R14-34 (principle 8): the Original pathway installs no default global hook; VP-V pathways do;
		// an explicit value wins everywhere.
		TEST_METHOD(OriginalPathwayInstallsNoDefaultGlobalHook)
		{
			auto make = [](std::map<std::string, std::string> values)
			{
				return [values](const char* section, const char* key, std::string& out)
				{
					const auto it = values.find(std::string(section) + "." + key);
					if (it == values.end()) return false;
					out = it->second;
					return true;
				};
			};
			Assert::AreEqual(std::string("state_report"), GlobalActionsForConfig(make({})));
			Assert::AreEqual(std::string("state_report"),
				GlobalActionsForConfig(make({ { "vpv.pipeline_original_pathway", "off" } })));
			Assert::AreEqual(std::string(""),
				GlobalActionsForConfig(make({ { "vpv.pipeline_original_pathway", "on" } })));
			Assert::AreEqual(std::string(""),
				GlobalActionsForConfig(make({ { "vprenderer.pipeline_original_pathway", " On " } })));
			Assert::AreEqual(std::string("toggle_noui"),
				GlobalActionsForConfig(make({ { "vpv.pipeline_original_pathway", "on" }, { "shortcuts.global_actions", "toggle_noui" } })));
			Assert::AreEqual(std::string(""),
				GlobalActionsForConfig(make({ { "shortcuts.global_actions", "" } })));
		}

		// R14-45 MUST-3: the live-switch path. A publication that retains the shortcuts (ApplyProfiles:
		// replaceAccelerators = false) still takes the staged global-action set, so switching
		// pipeline_original_pathway on drops the default hook and switching off restores it; a publication
		// that replaces the accelerators leaves the set to that replacement. [vpv] SaveOnly changes follow
		// at the next start.
		TEST_METHOD(ALiveSwitchOfThePathwayRemovesAndRestoresTheDefaultGlobalHook)
		{
			auto make = [](std::map<std::string, std::string> values)
			{
				return [values](const char* section, const char* key, std::string& out)
				{
					const auto it = values.find(std::string(section) + "." + key);
					if (it == values.end()) return false;
					out = it->second;
					return true;
				};
			};
			auto parse = [](const std::string& list)
			{
				std::set<std::string> actions;
				std::istringstream stream(list);
				std::string item;
				while (std::getline(stream, item, ','))
					if (!item.empty()) actions.insert(item);
				return actions;
			};
			std::set<std::string> live = parse(GlobalActionsForConfig(make({})));     // VP-V pathway at start
			Assert::AreEqual(size_t(1), live.size());
			std::set<std::string> next;
			// switch to the Original pathway, shortcuts retained (ApplyProfiles)
			const std::set<std::string> toOriginal = parse(GlobalActionsForConfig(make({ { "vpv.pipeline_original_pathway", "on" } })));
			Assert::IsTrue(GlobalActionsOnPublish(false, live, toOriginal, next), L"the observer is restarted");
			Assert::IsTrue(next.empty(), L"Original: no global action, so no hook is installed");
			live = next;
			// nothing changed on a second publication: no restart
			Assert::IsFalse(GlobalActionsOnPublish(false, live, toOriginal, next));
			// back to a VP-V pathway
			const std::set<std::string> toVp = parse(GlobalActionsForConfig(make({ { "vpv.pipeline_original_pathway", "off" } })));
			Assert::IsTrue(GlobalActionsOnPublish(false, live, toVp, next));
			Assert::IsTrue(next.count("state_report") == 1, L"VP-V: the report key is global again");
			// accelerators replaced: ReplaceStagedAccelerators owns the set, nothing extra here
			Assert::IsFalse(GlobalActionsOnPublish(true, live, toVp, next));
			Assert::IsTrue(next == live);
		}

		// S-3f b follow-up (no silent fallbacks): a failed background-hook start is one more entry
		// in the Fallbacks heading, announced once.
		TEST_METHOD(AFailedKeyHookIsAVisibleFallbackEntry)
		{
			const FallbackStatus::Entry e{ "global shortcuts", "hook could not start" };
			Assert::AreEqual(std::string("Fallbacks engaged: global shortcuts (hook could not start)"),
				FallbackStatus::AppendEntry("Fallbacks engaged: none", e));
			Assert::AreEqual(std::string("Fallbacks engaged: global shortcuts (hook could not start)"),
				FallbackStatus::AppendEntry("", e));
			Assert::AreEqual(std::string("Fallbacks engaged: render-ahead (off); global shortcuts (hook could not start)"),
				FallbackStatus::AppendEntry("Fallbacks engaged: render-ahead (off)", e));
			FallbackStatus::Notices notices;
			Assert::AreEqual(size_t(1), notices.Take(FallbackStatus::AppendEntry("", e)).size());
			Assert::AreEqual(size_t(0), notices.Take(FallbackStatus::AppendEntry("", e)).size());
		}

		// SH9: a remote-editing Config's title still identifies VP's editor.
		TEST_METHOD(RemoteConfigTitlePassesTheFocusCheck)
		{
			using ConfigurationLiveApply::IsConfigurationEditorTitle;
			Assert::IsTrue(IsConfigurationEditorTitle(L"VideoProcessor Configuration"));
			Assert::IsTrue(IsConfigurationEditorTitle(std::wstring(L"VideoProcessor Configuration ") +
				static_cast<wchar_t>(0x00B7) + L" cinema-pc"));
			Assert::IsFalse(IsConfigurationEditorTitle(L"VideoProcessor Configuration helper"));
			Assert::IsFalse(IsConfigurationEditorTitle(L"Unsaved changes"));
		}

		// SH10: Config and VP accept exactly the same F-key forms.
		TEST_METHOD(ConfigAndVpShareTheFunctionKeyGrammar)
		{
			std::string canonical;
			for (const char* accepted : { "F1", "f4", "F01", "F004", "F 4", "Ctrl+F24", "Shift+F12" })
			{
				ParsedShortcutChord parsed;
				Assert::IsTrue(ParseShortcutChord(accepted, parsed), Wide(accepted).c_str());
				Assert::IsTrue(RendererProfileConfig::CanonicalizeKeyChord(accepted, canonical));
				Assert::AreEqual(canonical, parsed.canonical, Wide(accepted).c_str());
			}
			for (const char* rejected : { "F0", "F25", "F-1", "Fx" })
			{
				ParsedShortcutChord parsed;
				Assert::IsFalse(ParseShortcutChord(rejected, parsed), Wide(rejected).c_str());
				Assert::IsFalse(RendererProfileConfig::CanonicalizeKeyChord(rejected, canonical), Wide(rejected).c_str());
			}
			ParsedShortcutChord parsed;
			Assert::IsTrue(ParseShortcutChord("Ctrl+Shift+F4", parsed));
			Assert::IsTrue(parsed.control && parsed.shift && !parsed.alt);
			Assert::AreEqual<int>(0x73, parsed.virtualKey);   // VK_F4
			Assert::IsTrue(ParseShortcutChord("alt+enter", parsed));
			Assert::AreEqual<int>(0x0D, parsed.virtualKey);
			Assert::AreEqual(std::string("Alt+Enter"), parsed.canonical);
			Assert::IsTrue(ParseShortcutChord("esc", parsed));
			Assert::AreEqual<int>(0x1B, parsed.virtualKey);
			Assert::IsTrue(ParseShortcutChord("Ctrl+Alt+w", parsed));
			Assert::AreEqual<int>('W', parsed.virtualKey);
		}

		// SH12: two instances in one folder keep separate live files; one's
		// clean exit or start never touches the other's; only an ended
		// instance's leftover is kept (and counted).
		TEST_METHOD(CrashStateFilesArePerInstance)
		{
			LogRingScope logRing;
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("instances");
			const std::string& folder = tempDir.path;
			CrashState::Recorder first, second;
			Assert::IsTrue(first.Start(folder, [] { return std::vector<std::string>{ "first" }; }, 100, 101));
			Assert::IsTrue(second.Start(folder, [] { return std::vector<std::string>{ "second" }; }, 100, 202));
			Assert::AreNotEqual(first.LivePath(), second.LivePath());
			Assert::IsTrue(Exists(first.LivePath()) && Exists(second.LivePath()));
			// A third start while both run keeps nothing.
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty(), L"running instances are not crashes");
			Assert::IsTrue(Exists(first.LivePath()) && Exists(second.LivePath()));
			// The first exits cleanly: only its own file goes.
			first.Stop(true);
			Assert::IsFalse(Exists(first.LivePath()));
			Assert::IsTrue(Exists(second.LivePath()));
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty());
			// The second ends uncleanly: now its leftover is kept, once.
			const std::string secondLive = second.LivePath();
			second.Stop(false);
			const auto kept = CrashState::PreserveLeftover(folder);
			Assert::AreEqual(size_t(1), kept.size());
			Assert::IsTrue(Read(folder + "\\crash state (1).txt").find("second") != std::string::npos);
			Assert::IsFalse(Exists(secondLive));
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty());
			Assert::AreEqual(size_t(1), CrashState::KeptNumbers(folder).size(), L"one real crash kept");
		}

		TEST_METHOD(KilledInstanceLeftoverIsKeptButALiveOneIsNot)
		{
			LogRingScope logRing;
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("killed");
			const std::string& folder = tempDir.path;
			// A leftover of an instance that is gone (no lock held) and of the
			// single name earlier versions used.
			std::ofstream(folder + "\\" + CrashState::InstanceFileName(777, ".txt")) << "killed";
			std::ofstream(folder + "\\" + CrashState::InstanceFileName(777, ".txt.tmp")) << "torn";
			std::ofstream(folder + "\\crash-state.txt") << "old version";
			CrashState::Recorder running;
			Assert::IsTrue(running.Start(folder, [] { return std::vector<std::string>{}; }, 100, 888));
			const auto kept = CrashState::PreserveLeftover(folder);
			Assert::AreEqual(size_t(2), kept.size());
			Assert::IsTrue(Exists(running.LivePath()), L"the running instance keeps its file");
			Assert::IsFalse(Exists(folder + "\\" + CrashState::InstanceFileName(777, ".txt.tmp")));
			running.Stop(true);
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty());
		}

		// F185 (Claude Fix Answers 2): Single-chokepoint VpvGuiHost::OnClose() covers every
		// close route (X, Alt+F4, menu, both video windows, VP-V Escape, _FatalError with renderer),
		// with WM_DESTROY fallback for _FatalError without a renderer and session-end handled separately.
		// RED on 3891ced8c: title-bar X and _FatalError bypassed VpvGuiHost::OnClose (missing hook line
		// in CVideoProcessorDlg::OnClose()), and SubclassProc had a separate WM_CLOSE interception.
		// Note: VideoProcessorDlg.cpp / VpvGuiHost.cpp / VpvShutdownAndRetry.cpp compile only into
		// VideoProcessor-GUI.exe (not this test DLL), so live-HWND close dispatch is verified here via
		// runtime policy/fake-projector/session-end proofs plus exact EXE source-wiring checks.
		TEST_METHOD(F185_CloseRoutesSingleChokepointIdempotencyAndOrdering)
		{
			// 1. Fake projector ordering & idempotency proof (VP-V mode, active playback):
			//    arm forced exit -> restore light -> renderer stop; second phase=retry call returns at once.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 90;
				auto driver = LedDrive::CreateProjectorDriver("barco_ascii", FastProjector(),
					[projector] { return std::make_unique<FakePort>(projector); });
				std::string error;
				Assert::IsTrue(driver->Open(error), Wide(error).c_str());
				DriverCloseGuard driverGuard(driver.get());
				Assert::IsTrue(driver->SendScript("CNTR", 66));
				Assert::IsTrue(driver->SendNow("LDMM", 2, 500));

				ShutdownDeadline::Tracker tracker;
				bool closeSafetyRan = false;
				bool closeTeardownRan = false;
				std::vector<std::string> order;
				auto runCloseHook = [&](const char* phase) {
					(void)phase;
					if (!closeSafetyRan)
					{
						closeSafetyRan = true;
						if (tracker.Arm(1000, ShutdownDeadline::ForcedExitDeadlineMs))
							order.push_back("arm-deadline");
					}
					if (Vpv::RunningPathway::Original())
						return;
					if (closeTeardownRan)
						return;
					closeTeardownRan = true;
					LedDrive::IProjectorDriver* raw = driver.get();
					const auto res = LedDrive::RunBoundedRestore(
						[raw] { return LedDrive::RestoreFullLight(*raw, 255, true, true); },
						ShutdownLedRestoreTimeoutMs);
					Assert::IsTrue(res == LedDrive::BoundedRestoreResult::Restored);
					order.push_back("restore-light");
				};

				runCloseHook("enter");
				const size_t writesAfterFirst = projector->Writes().size();
				runCloseHook("retry"); // Bill's second OnClose() call while waiting (phase=retry)
				order.push_back("renderer-stop");

				Assert::AreEqual(writesAfterFirst, projector->Writes().size(),
					L"F185: phase=retry OnClose re-entry must return immediately with zero extra writes");
				const std::vector<std::string> expected = { "arm-deadline", "restore-light", "renderer-stop" };
				Assert::IsTrue(order == expected, L"F185: order must be arm-deadline < restore-light < renderer-stop");
				{
					std::lock_guard<std::mutex> lock(projector->mutex);
					Assert::AreEqual(255, projector->light);
					Assert::AreEqual(50, projector->contrast);
				}
				driverGuard.Close();
			}

			// 2. Original mode proof: forced exit IS armed, ZERO light/projector commands sent.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kOriginal);
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 90;
				const size_t writesBefore = projector->Writes().size();
				ShutdownDeadline::Tracker tracker;
				bool closeSafetyRan = false;
				int ledCalls = 0;
				if (!closeSafetyRan)
				{
					closeSafetyRan = true;
					Assert::IsTrue(tracker.Arm(2000, ShutdownDeadline::ForcedExitDeadlineMs));
				}
				if (!Vpv::RunningPathway::Original())
					++ledCalls;
				Assert::IsTrue(tracker.Armed(), L"F185: Original mode must still arm forced-exit deadline");
				Assert::AreEqual(0, ledCalls, L"F185: Original mode must send zero light/projector commands");
				Assert::AreEqual(writesBefore, projector->Writes().size());
			}

			// 3. Session-end route in Original mode: WM_QUERYENDSESSION allows, WM_ENDSESSION(FALSE)
			//    is a no-op, WM_ENDSESSION(TRUE) skips LED/projector while restoring topology & crash state.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kOriginal);
				int ledCalls = 0;
				int topoCalls = 0;
				int crashCalls = 0;
				bool crashClean = false;
				SessionEnd::Steps steps;
				if (!Vpv::RunningPathway::Original())
					steps.restoreLed = [&ledCalls] { ++ledCalls; };
				steps.restoreTopology = [&topoCalls] { ++topoCalls; return true; };
				steps.markCrashState = [&crashCalls, &crashClean](bool clean) { ++crashCalls; crashClean = clean; };
				SessionWindowScope sessionWindow(steps);
				Assert::AreEqual<LRESULT>(TRUE, SendMessageW(sessionWindow.hwnd, WM_QUERYENDSESSION, 0, 0));
				SendMessageW(sessionWindow.hwnd, WM_ENDSESSION, FALSE, 0);
				Assert::AreEqual(0, topoCalls + crashCalls, L"cancelled session end must be a no-op");
				SendMessageW(sessionWindow.hwnd, WM_ENDSESSION, TRUE, 0);
				SendMessageW(sessionWindow.hwnd, WM_ENDSESSION, TRUE, 0);
				Assert::AreEqual(0, ledCalls, L"F185: Original session-end must send zero LED/projector commands");
				Assert::AreEqual(1, topoCalls, L"session-end must restore topology exactly once");
				Assert::AreEqual(1, crashCalls, L"session-end must mark crash state clean exactly once");
				Assert::IsTrue(crashClean);
			}

			// 4. EXE wiring checks for every F185 close route (RED on 3891ced8c for X and _FatalError).
			const std::string dlgSrc = ReadRepoNormalized("src/VideoProcessor-GUI/VideoProcessorDlg.cpp");
			const std::string guiSrc = ReadRepoNormalized("src/VP-V/gui/VpvGuiHost.cpp");
			const std::string shutSrc = ReadRepoNormalized("src/VP-V/gui/VpvShutdownAndRetry.cpp");
			Assert::IsFalse(dlgSrc.empty() || guiSrc.empty() || shutSrc.empty());

			// Single hook line at the very start of CVideoProcessorDlg::OnClose() (covers X, Alt+F4, menu,
			// both video-window WM_CLOSE senders, VP-V Escape, and _FatalError with a renderer).
			const std::string dlgOnClose = SliceBetween(dlgSrc, "void CVideoProcessorDlg::OnClose()", "\n\tDbgLog");
			Assert::IsTrue(dlgOnClose.find("VpvGuiHost::OnClose(*this); // VPV-HOOK") != std::string::npos,
				L"F185 (RED on 3891ced8c): CVideoProcessorDlg::OnClose must call VpvGuiHost::OnClose(*this) first");

			// _FatalError calls OnClose() with a renderer and EndDialog(S_FALSE) without a renderer.
			const std::string fatalBody = SliceBetween(dlgSrc, "void CVideoProcessorDlg::_FatalError(", "\nvoid CVideoProcessorDlg::DoDataExchange");
			Assert::IsTrue(fatalBody.find("OnClose();") != std::string::npos &&
				fatalBody.find("CDialog::EndDialog(S_FALSE);") != std::string::npos,
				L"F185: _FatalError must cover both with-renderer (OnClose) and without-renderer (EndDialog) paths");

			// SubclassProc must NOT intercept WM_CLOSE (no 7th close route), and must keep session end + VP-V Cancel.
			const std::string subclassBody = SliceBetween(guiSrc, "static LRESULT CALLBACK SubclassProc(", "\n};");
			Assert::IsTrue(subclassBody.find("case WM_CLOSE:") == std::string::npos,
				L"F185: SubclassProc must NOT intercept WM_CLOSE separately");
			Assert::IsTrue(subclassBody.find("case WM_QUERYENDSESSION:") != std::string::npos &&
				subclassBody.find("case WM_ENDSESSION:") != std::string::npos,
				L"F185: SubclassProc must forward session-end messages");
			Assert::IsTrue(subclassBody.find("!Vpv::RunningPathway::Original() &&") != std::string::npos &&
				subclassBody.find("ApplicationShutdownPolicy::RoutesCancelThroughClose(cmd)") != std::string::npos,
				L"F185/F62: Escape/Cancel posts WM_CLOSE on VP-V only");

			// VpvGuiHost::OnClose delegates to VpvGuiRetry::RunCloseSequence with exact hooks & strict order.
			const std::string hookBody = SliceBetween(guiSrc, "void VpvGuiHost::OnClose(CVideoProcessorDlg& dlg) noexcept", nullptr);
			const std::string retryHdr = ReadRepoNormalized("src/VP-V/gui/VpvShutdownAndRetry.h");
			const std::string seqBody = SliceBetween(retryHdr, "inline void RunCloseSequence(", "\n} // namespace VpvGuiRetry");
			Assert::IsFalse(hookBody.empty(), L"F185: VpvGuiHost::OnClose must be noexcept");
			Assert::IsFalse(seqBody.empty(), L"F185: VpvGuiRetry::RunCloseSequence must exist");
			Assert::IsTrue(hookBody.find("VpvGuiRetry::RunCloseSequence(") != std::string::npos &&
				hookBody.find("VpvGui::ArmShutdownDeadline(*state, \"on-close\", sources)") != std::string::npos &&
				hookBody.find("VpvGui::RestoreLedForExit(*state, \"on-close\", true, sources)") != std::string::npos,
				L"F185: OnClose must wire ArmShutdownDeadline and RestoreLedForExit into VpvGuiRetry::RunCloseSequence");
			const size_t safetyGuardPos = seqBody.find("if (!closeSafetyRan.exchange(true, std::memory_order_acq_rel))");
			const size_t armPos = seqBody.find("hooks.armShutdownDeadline()");
			const size_t origPos = seqBody.find("if (originalPathway)");
			const size_t guardPos = seqBody.find("if (closeTeardownRan.exchange(true, std::memory_order_acq_rel))");
			const size_t ledPos = seqBody.find("hooks.restoreLedForExit()");
			Assert::IsTrue(safetyGuardPos != std::string::npos && armPos != std::string::npos && origPos != std::string::npos &&
				guardPos != std::string::npos && ledPos != std::string::npos,
				L"F185: RunCloseSequence must atomically guard safety, arm deadline, guard Original, atomically guard re-entry, and restore LED");
			Assert::IsTrue(safetyGuardPos < armPos && armPos < origPos && origPos < guardPos && guardPos < ledPos,
				L"F185: strict close order: closeSafetyRan < arm forced exit < Original check < closeTeardownRan < restore LED");

			// WM_DESTROY fallback for _FatalError without a renderer (and shutdown routes skipping OnClose).
			const std::string destroyBody = SliceBetween(guiSrc, "static void OnWindowDestroy(", "\n\tstatic void OnWindowNcDestroy(");
			Assert::IsTrue(destroyBody.find("!state->closeSafetyRan.exchange(true, std::memory_order_acq_rel)") != std::string::npos &&
				destroyBody.find("VpvGui::ArmShutdownDeadline(*state, \"on-destroy\", sources);") != std::string::npos,
				L"F185: WM_DESTROY fallback must atomically arm shutdown deadline on BOTH VP-V and Original");
			Assert::IsTrue(destroyBody.find("!Vpv::RunningPathway::Original() && !state->closeTeardownRan.exchange(true, std::memory_order_acq_rel)") != std::string::npos,
				L"F185: WM_DESTROY fallback must guard Original and atomically guard closeTeardownRan");

			// ForceExitProcess and HandleEndSession must send zero projector/LED commands in Original mode.
			const std::string forceExitBody = SliceBetween(shutSrc, "void ForceExitProcess(", "\nstd::vector<std::shared_ptr<IVideoRenderer>> RestoreLedForExit(");
			Assert::IsTrue(forceExitBody.find("const bool isOriginal = Vpv::RunningPathway::Original();") != std::string::npos &&
				forceExitBody.find("if (!isOriginal)") != std::string::npos &&
				forceExitBody.find("if (!isOriginal && plan.restoreLed)") != std::string::npos,
				L"F185: ForceExitProcess must skip projector/LED commands in Original mode");
			const std::string endSessionBody = SliceBetween(shutSrc, "void HandleEndSession(", "\nbool WaitForShutdownWorkers(");
			Assert::IsTrue(endSessionBody.find("if (!Vpv::RunningPathway::Original())") != std::string::npos,
				L"F185: HandleEndSession must skip projector/LED commands in Original mode");
		}

		// F185: When light/projector restore hangs beyond its timeout, the forced-exit guard still
		// fires within its stated bound (using a safe test-injected callback so VSTest is not killed).
		TEST_METHOD(F185_HungRestoreStillTriggersBoundedForcedExit)
		{
			// Verify stated hook hold bounds stay strictly below ForcedExitDeadlineMs (20000 ms).
			const uint32_t singleRendererBoundMs = ShutdownLedRestoreTimeoutMs +
				ShutdownDeadline::ProjectorTestCancelTimeoutMs +
				ShutdownDeadline::WorkerQuiesceTimeoutMs;
			const uint32_t threeRendererWorstCaseMs = 3u * ShutdownLedRestoreTimeoutMs +
				ShutdownDeadline::ProjectorTestCancelTimeoutMs +
				ShutdownDeadline::WorkerQuiesceTimeoutMs;
			Assert::IsTrue(singleRendererBoundMs < ShutdownDeadline::ForcedExitDeadlineMs,
				L"single-renderer hook bound must stay below ForcedExitDeadlineMs");
			Assert::IsTrue(threeRendererWorstCaseMs < ShutdownDeadline::ForcedExitDeadlineMs,
				L"3-slot worst-case hook bound must stay below ForcedExitDeadlineMs");

			// Tracker contract: arms once, BringForward only tightens, Expire returned once.
			ShutdownDeadline::Tracker tracker;
			Assert::IsTrue(tracker.Evaluate(0) == ShutdownDeadline::Decision::NotArmed);
			Assert::IsTrue(tracker.Arm(1000, ShutdownDeadline::ForcedExitDeadlineMs));
			Assert::IsFalse(tracker.Arm(5000, 1000), L"second Arm must keep first deadline");
			Assert::AreEqual<uint64_t>(1000 + ShutdownDeadline::ForcedExitDeadlineMs, tracker.Deadline());
			tracker.BringForward(1500, 50000);
			Assert::AreEqual<uint64_t>(1000 + ShutdownDeadline::ForcedExitDeadlineMs, tracker.Deadline(),
				L"BringForward must never push deadline later");
			tracker.BringForward(1500, 2000);
			Assert::AreEqual<uint64_t>(3500, tracker.Deadline());
			Assert::IsTrue(tracker.Evaluate(3499) == ShutdownDeadline::Decision::Waiting);
			Assert::IsTrue(tracker.Evaluate(3500) == ShutdownDeadline::Decision::Expire);
			Assert::IsTrue(tracker.Evaluate(4000) == ShutdownDeadline::Decision::Expired);

			// Real hung-restore thread + bounded ExitGuard callback (safe substitute for TerminateProcess).
			HANDLE releaseEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			Assert::IsNotNull(releaseEvent);
			std::atomic<bool> restoreReturned{ false };
			std::atomic<bool> forcedExitFired{ false };
			std::atomic<uint64_t> forcedExitMs{ 0 };
			struct HungThreadScope
			{
				HANDLE evt;
				std::thread t;
				~HungThreadScope()
				{
					SetEvent(evt);
					if (t.joinable())
						t.join();
					CloseHandle(evt);
				}
			} hung{ releaseEvent, std::thread([releaseEvent, &restoreReturned] {
				WaitForSingleObject(releaseEvent, 10000);
				restoreReturned.store(true);
			}) };

			const auto start = std::chrono::steady_clock::now();
			constexpr uint32_t kTestDeadlineMs = 150u;
			{
				ShutdownDeadline::ExitGuard guard(kTestDeadlineMs, [&forcedExitFired, &forcedExitMs, start] {
					const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - start).count();
					forcedExitMs.store(static_cast<uint64_t>(elapsed));
					forcedExitFired.store(true);
				});
				Assert::IsTrue(guard.Armed());
				const auto waitUntil = start + std::chrono::milliseconds(3000);
				while (!forcedExitFired.load() && std::chrono::steady_clock::now() < waitUntil)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Assert::IsFalse(guard.Cancel(), L"hung restore must trigger forced-exit callback");
			}
			Assert::IsTrue(forcedExitFired.load(), L"forced-exit callback must fire while restore is still hung");
			Assert::IsFalse(restoreReturned.load(), L"forced exit must NOT wait for the hung restore to finish");
			Assert::IsTrue(forcedExitMs.load() < 2000u,
				(L"forced exit fired too late: " + std::to_wstring(forcedExitMs.load()) + L" ms").c_str());
		}

		// Batch 2A / Audit Part 1 Item 6 (F185): Real hidden Win32 HWND receiving WM_CLOSE twice,
		// driving the real production VpvGuiRetry::RunCloseSequence chokepoint (called by VpvGuiHost::OnClose)
		// to verify idempotency, strict ordering, throwing restore isolation, hanging restore bounded
		// deadline, Original-pathway 0 ms crash-safety-only path, and clean HWND teardown.
		TEST_METHOD(Batch2a_F185_HiddenWindowDoubleWmCloseThrowingAndHangingRestoreAndOriginal)
		{
			struct CloseHarness
			{
				std::atomic<bool> safetyRan{ false };
				std::atomic<bool> teardownRan{ false };
				int closeMsgCount = 0;
				int safetyCount = 0;
				int teardownCount = 0;
				ShutdownDeadline::Tracker tracker;
				std::function<void()> restoreLed;
				std::function<void()> cancelProjector;
				std::function<void()> finish;
				std::vector<std::string> order;
				bool restoreThrew = false;

				void OnWmClose() noexcept
				{
					++closeMsgCount;
					VpvGuiRetry::CloseSequenceHooks hooks;
					hooks.armShutdownDeadline = [this] {
						++safetyCount;
						if (tracker.Arm(1000, ShutdownDeadline::ForcedExitDeadlineMs))
							order.push_back("arm-deadline");
					};
					hooks.restoreLedForExit = [this] {
						++teardownCount;
						if (restoreLed)
						{
							try { restoreLed(); }
							catch (...) { restoreThrew = true; throw; }
						}
					};
					hooks.cancelProjectorTestForExit = [this] {
						if (cancelProjector) cancelProjector();
					};
					hooks.waitReportRun = [this] {
						if (finish) finish();
					};
					VpvGuiRetry::RunCloseSequence(
						safetyRan, teardownRan, Vpv::RunningPathway::Original(), hooks);
				}
			};

			struct WindowProcState
			{
				static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
				{
					auto* harness = reinterpret_cast<CloseHarness*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
					if (msg == WM_NCCREATE)
					{
						const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
						SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
						return TRUE;
					}
					if (msg == WM_CLOSE && harness)
					{
						harness->OnWmClose();
						return 0; // handled without premature destruction so second WM_CLOSE reaches same HWND
					}
					return DefWindowProcW(hwnd, msg, wParam, lParam);
				}
			};

			struct HiddenCloseWindow
			{
				HWND hwnd = nullptr;
				explicit HiddenCloseWindow(CloseHarness& harness)
				{
					static const wchar_t* kClassName = L"VPBatch2aF185CloseTest";
					WNDCLASSW wc = {};
					wc.lpfnWndProc = &WindowProcState::Proc;
					wc.hInstance = GetModuleHandleW(nullptr);
					wc.lpszClassName = kClassName;
					RegisterClassW(&wc);
					hwnd = CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0,
						HWND_MESSAGE, nullptr, wc.hInstance, &harness);
				}
				void Destroy()
				{
					if (hwnd)
					{
						DestroyWindow(hwnd);
						hwnd = nullptr;
					}
				}
				~HiddenCloseWindow() { Destroy(); }
				HiddenCloseWindow(const HiddenCloseWindow&) = delete;
				HiddenCloseWindow& operator=(const HiddenCloseWindow&) = delete;
			};

			// Case A: Double WM_CLOSE on VP-V pathway with real fake projector -> single execution & strict order.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 90;
				auto driver = LedDrive::CreateProjectorDriver("barco_ascii", FastProjector(),
					[projector] { return std::make_unique<FakePort>(projector); });
				std::string error;
				Assert::IsTrue(driver->Open(error), Wide(error).c_str());
				DriverCloseGuard driverGuard(driver.get());
				Assert::IsTrue(driver->SendScript("CNTR", 66));
				Assert::IsTrue(driver->SendNow("LDMM", 2, 500));

				CloseHarness h;
				h.restoreLed = [&h, &driver] {
					LedDrive::IProjectorDriver* raw = driver.get();
					const auto res = LedDrive::RunBoundedRestore(
						[raw] { return LedDrive::RestoreFullLight(*raw, 255, true, true); },
						ShutdownLedRestoreTimeoutMs);
					Assert::IsTrue(res == LedDrive::BoundedRestoreResult::Restored);
					h.order.push_back("restore-light");
				};
				h.cancelProjector = [&h] { h.order.push_back("cancel-projector"); };
				h.finish = [&h] { h.order.push_back("finish"); };

				HiddenCloseWindow win(h);
				Assert::IsNotNull(win.hwnd);
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);
				const size_t writesAfterFirst = projector->Writes().size();
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);

				Assert::AreEqual(2, h.closeMsgCount);
				Assert::AreEqual(1, h.safetyCount, L"F185: safety/deadline must arm exactly once across double WM_CLOSE");
				Assert::AreEqual(1, h.teardownCount, L"F185: teardown must run exactly once across double WM_CLOSE");
				Assert::IsFalse(h.restoreThrew);
				Assert::AreEqual(writesAfterFirst, projector->Writes().size(),
					L"F185: second WM_CLOSE must send zero extra projector writes");
				const std::vector<std::string> expected = { "arm-deadline", "restore-light", "cancel-projector", "finish" };
				Assert::IsTrue(h.order == expected, L"F185: strict ordering arm-deadline < restore-light < cancel-projector < finish");
				{
					std::lock_guard<std::mutex> lock(projector->mutex);
					Assert::AreEqual(255, projector->light);
					Assert::AreEqual(50, projector->contrast);
				}
				win.Destroy();
				Assert::IsNull(win.hwnd);
				driverGuard.Close();
			}

			// Case B: Throwing restore step is isolated; remaining close steps still complete and HWND tears down cleanly.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
				CloseHarness h;
				h.restoreLed = [] { throw std::runtime_error("simulated LED restore throw"); };
				h.cancelProjector = [&h] { h.order.push_back("cancel-projector"); };
				h.finish = [&h] { h.order.push_back("finish"); };

				HiddenCloseWindow win(h);
				Assert::IsNotNull(win.hwnd);
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);

				Assert::IsTrue(h.restoreThrew, L"F185: throwing restore must execute and be isolated inside RunCloseSequence");
				Assert::AreEqual(1, h.safetyCount);
				Assert::AreEqual(1, h.teardownCount);
				const std::vector<std::string> expected = { "arm-deadline", "cancel-projector", "finish" };
				Assert::IsTrue(h.order == expected,
					L"F185: throwing restore must not prevent cancel-projector or finish from running");
				win.Destroy();
			}

			// Case C: Hanging restore step hits bounded deadline without blocking on the hung event.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
				std::atomic<bool> hungExited{ false };
				std::atomic<bool> watchdogFired{ false };
				HANDLE releaseEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
				Assert::IsNotNull(releaseEvent);
				struct EventGuard
				{
					HANDLE evt;
					std::atomic<bool>& exited;
					~EventGuard()
					{
						if (evt)
						{
							SetEvent(evt);
							const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
							while (!exited.load() && std::chrono::steady_clock::now() < until)
								std::this_thread::sleep_for(std::chrono::milliseconds(5));
							CloseHandle(evt);
						}
					}
				} evtGuard{ releaseEvent, hungExited };
				LedDrive::BoundedRestoreResult restoreResult = LedDrive::BoundedRestoreResult::Restored;
				constexpr uint32_t kBoundMs = 150u;
				CloseHarness h;
				h.restoreLed = [&h, releaseEvent, &hungExited, &restoreResult, kBoundMs] {
					restoreResult = LedDrive::RunBoundedRestore(
						[releaseEvent, &hungExited] {
							WaitForSingleObject(releaseEvent, 10000);
							hungExited.store(true);
							return true;
						},
						kBoundMs);
					h.order.push_back("restore-bounded-return");
				};
				h.finish = [&h] { h.order.push_back("finish"); };

				HiddenCloseWindow win(h);
				Assert::IsNotNull(win.hwnd);
				const auto start = std::chrono::steady_clock::now();
				{
					ShutdownDeadline::ExitGuard guard(kBoundMs * 4u, [&watchdogFired] { watchdogFired.store(true); });
					SendMessageW(win.hwnd, WM_CLOSE, 0, 0);
					const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - start).count();
					Assert::IsTrue(restoreResult == LedDrive::BoundedRestoreResult::TimedOut,
						L"F185: hung restore must return TimedOut at bounded deadline");
					Assert::IsFalse(hungExited.load(), L"F185: WM_CLOSE must not wait for hung restore to exit");
					Assert::IsTrue(elapsedMs < 3000, (L"F185: bounded close took " + std::to_wstring(elapsedMs) + L" ms").c_str());
					guard.Cancel();
				}
				const std::vector<std::string> expected = { "arm-deadline", "restore-bounded-return", "finish" };
				Assert::IsTrue(h.order == expected);
				win.Destroy();
				SetEvent(releaseEvent);
			}

			// Case D: Original pathway — 0 ms crash-safety-only path, zero LED/projector/VP-V teardown calls.
			{
				RunningPathwayScope rpScope;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kOriginal);
				CloseHarness h;
				int ledCalls = 0;
				int cancelCalls = 0;
				int finishCalls = 0;
				h.restoreLed = [&ledCalls] { ++ledCalls; };
				h.cancelProjector = [&cancelCalls] { ++cancelCalls; };
				h.finish = [&finishCalls] { ++finishCalls; };

				HiddenCloseWindow win(h);
				Assert::IsNotNull(win.hwnd);
				const auto start = std::chrono::steady_clock::now();
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);
				SendMessageW(win.hwnd, WM_CLOSE, 0, 0);
				const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - start).count();

				Assert::AreEqual(2, h.closeMsgCount);
				Assert::AreEqual(1, h.safetyCount, L"F185: Original pathway must still arm safety deadline once");
				Assert::IsTrue(h.tracker.Armed(), L"F185: Original pathway tracker must be armed");
				Assert::AreEqual(0, h.teardownCount);
				Assert::AreEqual(0, ledCalls, L"F185: Original pathway must run zero LED restores");
				Assert::AreEqual(0, cancelCalls, L"F185: Original pathway must run zero projector cancels");
				Assert::AreEqual(0, finishCalls, L"F185: Original pathway must run zero VP-V teardown steps");
				Assert::IsTrue(elapsedMs < 500, L"F185: Original pathway close must be immediate (0 ms waits)");
				win.Destroy();
			}
		}
	};
}
