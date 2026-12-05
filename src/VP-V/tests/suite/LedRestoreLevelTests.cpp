// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-DRIVE SCO-D-6 (owner OQ-3, 2026-12-05: YES): the LED drive returns the projector to the LED level it had
// before VP took it over, read at the takeover with the projector's own LPW1 "?" query (BarcoAsciiDriver::ReadState);
// when that level is unknown (no read-back), to led_ceiling, with the status line
// "restored to led_ceiling (pre-VP level unknown)" (pinned by the SW-DRIVE contract, LedDrive::ChooseRestoreLevel).
// These tests drive the real module and host through a stand-in Barco projector and need no new API, so they compile
// at the base and fail there at run time (the base restores led_ceiling always and shows no such status).
// The contract functions themselves are tested in LedRestoreLevelContractTests.cpp.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/core/lib/QueuedFrameStatistics.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <chrono>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// The status text the contract pins for an unknown pre-VP level (ChooseRestoreLevel's `status`).
		const char* const kUnknownLevelStatus = "restored to led_ceiling (pre-VP level unknown)";

		bool WaitUntil(const std::function<bool()>& condition, int timeoutMs)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
			while (std::chrono::steady_clock::now() < deadline)
			{
				if (condition())
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return condition();
		}

		// The light levels written to the port (":LPW1<n>\r"; the "?" queries excluded), in order.
		std::vector<int> LightWrites(FakeProjector& projector)
		{
			std::vector<int> levels;
			for (const std::string& write : projector.Writes())
				if (write.rfind(":LPW1", 0) == 0 && write.find('?') == std::string::npos)
					levels.push_back(std::stoi(write.substr(5)));
			return levels;
		}

		LedDrive::LedDriveConfig Compensating()
		{
			LedDrive::LedDriveConfig config;
			config.enabled = true;
			config.mode = LedDrive::Mode::Compensate;
			return config;
		}

		// The stand-in projector answers every query (read_back on): the takeover reads its LPW1.
		LedDrive::ProjectorConfig ReadBackPort()
		{
			return FastBarcoPortConfig();
		}

		// Send-only (read_back off, "\r" framing): BarcoAsciiDriver::ReadState cannot query, so the level before VP
		// is unknown. The stand-in still sees the writes.
		LedDrive::ProjectorConfig SendOnlyPort()
		{
			LedDrive::ProjectorConfig port = FastBarcoPortConfig();
			port.readBack = false;
			port.terminator = LedDrive::Terminator::Cr;
			return port;
		}

		struct ExitRun
		{
			bool started = false;
			std::vector<int> lightWrites;   // every LPW1 written, the takeover's first, the exit restore's last
			int finalLight = -1;
		};

		// Start a compensating module on the stand-in projector (its LED at `preVpLight` before VP), let the takeover
		// put it to led_ceiling, then Stop(): the exit restore.
		ExitRun RunTakeoverThenExit(const LedDrive::ProjectorConfig& port, int preVpLight)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->light = preVpLight;
			projector->contrast = 50;
			ExitRun run;
			{
				TestClock clock;
				LedDrive::LedDriveModule module(port, Compensating(),
					[projector] { return std::make_unique<FakePort>(projector); }, clock);
				Bind(clock, module, projector);
				module.Start();
				run.started = WaitUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 10000);
				module.Stop();
			}
			run.lightWrites = LightWrites(*projector);
			run.finalLight = projector->light;
			return run;
		}

		// A host-run module (the Config / Ctrl+I status line is DynamicDriveHost::StatusText) with
		// led_idle_restore_s 1: one frame, then no video, so the module performs its idle restore while still running.
		struct IdleRun
		{
			bool started = false;
			bool statusShown = false;
			bool restoredTo = false;
			std::string status;
			std::vector<int> lightWrites;
		};

		struct TempConfig
		{
			std::string path;
			std::shared_ptr<ConfigFile> config = std::make_shared<ConfigFile>();
			explicit TempConfig(const std::string& contents)
			{
				char directory[MAX_PATH]{}, file[MAX_PATH]{};
				GetTempPathA(MAX_PATH, directory);
				GetTempFileNameA(directory, "vpr", 0, file);
				path = file;
				std::ofstream(path, std::ios::trunc) << contents;
				Assert::IsTrue(config->Load(path));
			}
			~TempConfig() { DeleteFileA(path.c_str()); }
		};

		struct HostStop
		{
			LedDrive::DynamicDriveHost& host;
			LedDrive::DynamicDriveShared& shared;
			~HostStop()
			{
				LedDrive::HostContext context;
				context.frame = &shared;
				host.StopForShutdown(context);
				shared.Clear();
			}
		};

		// `readBack`: the projector answers (pre-VP level known, `preVpLight`); else send-only (unknown).
		// `waitForLevel`: the idle restore's expected LPW1 (waited for on the port).
		IdleRun RunHostIdleRestore(bool readBack, int preVpLight, int waitForLevel)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->light = preVpLight;
			projector->contrast = 50;
			const std::string projectorSection = std::string("[projector.default]\n") +
				"protocol: barco_ascii\n"
				"port: COM9\n"
				"ack_timeout_ms: 60\n"
				"min_command_gap_ms: 0\n"
				"max_levels_per_command: 0\n"
				"terminator: cr\n" +
				(readBack ? "read_back: on\n" : "read_back: off\n");
			TempConfig config(projectorSection +
				"[led_drive.default]\n"
				"enabled: on\n"
				"mode: compensate\n"
				"led_idle_restore_s: 1\n");
			IdleRun run;
			std::mutex state;
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			LedDrive::DynamicDriveShared shared(walkObserver);
			LedDrive::DynamicDriveHost host(state);
			HostStop stop{ host, shared };
			host.SetPortFactoryForTest([projector] { return std::make_unique<FakePort>(projector); });
			LedDrive::HostContext context;
			context.frame = &shared;
			context.projectorAllowed = true;
			{
				std::lock_guard<std::mutex> lock(state);
				host.ApplySnapshot(config.config, std::string(), context);
			}
			const std::shared_ptr<LedDrive::LedDriveModule> module = host.Module();
			if (!module)
				return run;
			run.started = WaitUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 10000);
			if (!run.started)
				return run;
			const size_t takeoverWrites = LightWrites(*projector).size();
			module->BeginFrame(1, 0.0);   // video came: led_idle_restore_s counts from here
			// The idle restore comes led_idle_restore_s (1 s) after the frame, at the module's next tick; 5 s bounds it.
			run.restoredTo = WaitUntil([&]
				{
					const std::vector<int> writes = LightWrites(*projector);
					return writes.size() > takeoverWrites && writes.back() == waitForLevel;
				}, 5000);
			run.statusShown = WaitUntil([&] { return host.StatusText().find(kUnknownLevelStatus) != std::string::npos; },
				run.restoredTo ? 1000 : 0);
			run.status = host.StatusText();
			run.lightWrites = LightWrites(*projector);
			return run;
		}

		std::wstring Describe(const std::vector<int>& levels)
		{
			std::wstring text;
			for (const int level : levels)
				text += std::to_wstring(level) + L" ";
			return text;
		}
	}

	TEST_CLASS(LedRestoreLevelTests)
	{
	public:
		// The projector reports LPW1 120 at the takeover (the stand-in's level before VP; led_ceiling is 255).
		// The takeover sets 255; the exit restore must send 120 back. RED at the base: it sends led_ceiling (255).
		// Negative control (rule 14): ExitRestoreUsesLedCeilingWhenThePreVpLevelIsUnknown, same module and exit,
		// sends 255 - so "the last LPW1 is 120" separates the two paths.
		TEST_METHOD(ExitRestoreReturnsTheLedToThePreVpLevel)
		{
			const ExitRun run = RunTakeoverThenExit(ReadBackPort(), 120);
			Assert::IsTrue(run.started, L"setup: the takeover must put the LED to led_ceiling (255)");
			Assert::IsTrue(run.lightWrites.size() >= 2, L"setup: a takeover LPW1 and an exit LPW1");
			Assert::AreEqual(255, run.lightWrites.front(), L"the takeover sets led_ceiling");
			Assert::AreEqual(120, run.lightWrites.back(),
				(L"the exit restore must return to the pre-VP level 120; LPW1 sent: " + Describe(run.lightWrites)).c_str());
			Assert::AreEqual(120, run.finalLight, L"the projector ends at its pre-VP level");
		}

		// Read-back off: the takeover cannot read the level, so the exit restores led_ceiling (255), as at the base.
		// GREEN at the base and after the fix (the contract's unknown branch keeps today's behaviour); it is the
		// negative control of ExitRestoreReturnsTheLedToThePreVpLevel.
		TEST_METHOD(ExitRestoreUsesLedCeilingWhenThePreVpLevelIsUnknown)
		{
			const ExitRun run = RunTakeoverThenExit(SendOnlyPort(), 120);
			Assert::IsTrue(run.started, L"setup: the takeover must put the LED to led_ceiling (255)");
			Assert::IsFalse(run.lightWrites.empty());
			Assert::AreEqual(255, run.lightWrites.back(),
				(L"unknown pre-VP level: the exit restore sends led_ceiling; LPW1 sent: " + Describe(run.lightWrites)).c_str());
		}

		// The idle restore (led_idle_restore_s) of a host-run module on a send-only port: the LED back to led_ceiling
		// and the pinned status on the Dynamic Drive status line (DynamicDriveHost::StatusText: the line Config and
		// Ctrl+I read), not only in the log. RED at the base: the status never contains the text.
		// Negative control (rule 14): IdleRestoreReturnsToTheKnownPreVpLevelWithoutTheUnknownStatus - a known level
		// must not show it, so the text is tied to the unknown branch.
		TEST_METHOD(IdleRestoreShowsTheUnknownLevelStatusOnTheStatusLine)
		{
			const IdleRun run = RunHostIdleRestore(false, 120, 255);
			Assert::IsTrue(run.started, L"setup: the host's module must take over the projector");
			Assert::IsTrue(run.restoredTo, (L"the idle restore must send led_ceiling (255); LPW1 sent: " +
				Describe(run.lightWrites)).c_str());
			const std::wstring status(run.status.begin(), run.status.end());
			Assert::IsTrue(run.statusShown, (L"the status line must say \"restored to led_ceiling (pre-VP level unknown)\"; it is: " +
				status).c_str());
		}

		// The same idle restore with read-back on: the takeover read 120, so the idle restore sends 120 and the
		// unknown-level status does not appear. RED at the base (the idle restore sends led_ceiling).
		TEST_METHOD(IdleRestoreReturnsToTheKnownPreVpLevelWithoutTheUnknownStatus)
		{
			const IdleRun run = RunHostIdleRestore(true, 120, 120);
			Assert::IsTrue(run.started, L"setup: the host's module must take over the projector");
			Assert::IsTrue(run.restoredTo, (L"the idle restore must return to the pre-VP level 120; LPW1 sent: " +
				Describe(run.lightWrites)).c_str());
			const std::wstring status(run.status.begin(), run.status.end());
			Assert::IsFalse(run.statusShown, (L"a known pre-VP level must not show the unknown-level status: " + status).c_str());
		}

		// RA2-L4: preVpLight = 100, led_ceiling = 80. Both compensate and script idle restores must clamp
		// LPW1 to 80 (with ModelledLight <= 80, visible RestoreStatus, and "LED restore" fallback engaged),
		// while Stop() exit restore still restores unbounded 100 and releases the "LED restore" fallback.
		TEST_METHOD(IdleRestoreClampsToCeilingInCompensateAndScriptWhileExitRestoresPreVp)
		{
			const std::string kClampStatus = "idle restore clamped to led_ceiling (pre-VP level above ceiling)";
			const auto makeDarkRaw = []()
			{
				LedDrive::RawMeasurement raw{};
				raw.histogram[4] = 10000;
				raw.blocks = 10000;
				raw.sum = static_cast<uint32_t>(4.0 * 10000.0 * LedDrive::SUM_SCALE);
				return raw;
			};
			const auto findFallback = [](const LedDrive::LedDriveModule& mod, const char* id, std::string& reasonOut)
			{
				const std::vector<FallbackStatus::Entry> entries = mod.FallbackEntries();
				for (const FallbackStatus::Entry& e : entries)
				{
					if (e.id == id)
					{
						reasonOut = e.reason;
						return true;
					}
				}
				return false;
			};

			// 1. Compensate mode: dim below 80, trigger idle restore -> clamped to 80, then Stop() -> unbounded 100.
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->minimum = 30;
				projector->maximum = 255;
				projector->light = 100;
				projector->contrast = 50;

				LedDrive::LedDriveConfig cfg = Compensating();
				cfg.ledCeiling = 80;
				cfg.ledFloor = 40;
				cfg.ledFloorReactive = 40;
				cfg.ledFloorBlack = 40;
				cfg.idleRestoreS = 1;
				cfg.lookahead = false;
				cfg.cntrAssist = false;
				cfg.rateGainUp = 0.0;
				cfg.rateGainDown = 0.0;
				cfg.maxCutDip = 0.0;
				cfg.rateDown = 400.0;
				cfg.rateUp = 400.0;
				cfg.curve = { { 0.0, 40.0 }, { 20.0, 40.0 }, { 40.0, 60.0 }, { 100.0, 80.0 }, { 255.0, 80.0 } };

				TestClock clock;
				LedDrive::LedDriveModule module(ReadBackPort(), cfg,
					[projector] { return std::make_unique<FakePort>(projector); }, clock);
				module.SetSceneReaderForTesting(NoSceneCuts());
				Bind(clock, module, projector);
				module.Start();
				Assert::IsTrue(WaitUntil([&] { return module.DrivingProjector() && projector->light == 80; }, 10000),
					L"compensate setup: takeover must set led_ceiling 80");
				Assert::IsTrue(clock.Settle(), L"compensate setup: clock must settle after takeover");

				const LedDrive::RawMeasurement dark = makeDarkRaw();
				double tMs = clock.Ms();
				for (uint64_t seq = 1; seq <= 30; ++seq)
				{
					tMs += 20.0;
					BeginFrameOn(clock, module, seq, tMs, 50.0);
					module.SubmitMeasurement(dark, seq);
					Assert::IsTrue(clock.Settle(), L"compensate: clock settle during dark frames");
				}
				Assert::IsTrue(projector->light < 80, L"compensate precondition: dark frames must dim LED below ceiling 80");
				const size_t writesBeforeIdle = LightWrites(*projector).size();

				Assert::IsTrue(clock.RunUntil([&]
					{
						return !module.RestoreStatus().empty() && LightWrites(*projector).size() > writesBeforeIdle;
					}, 3000.0, 50.0), L"compensate idle restore must fire after led_idle_restore_s");
				Assert::IsTrue(clock.Settle(), L"compensate: clock must settle after idle restore");

				const std::vector<int> idleWrites = LightWrites(*projector);
				Assert::IsTrue(idleWrites.size() > writesBeforeIdle, L"compensate idle restore must emit LPW1");
				Assert::AreEqual(80, idleWrites.back(), L"compensate idle restore must clamp LPW1 to led_ceiling 80");
				for (const int lvl : idleWrites)
				{
					Assert::IsTrue(lvl <= 80, L"compensate driving LPW1 must never exceed led_ceiling 80");
				}
				Assert::AreEqual(80, projector->light, L"compensate projector light must stop at clamped 80");
				Assert::IsTrue(module.ModelledLight() <= 80.0 + 1e-6,
					L"compensate ModelledLight() must stay <= led_ceiling 80 after idle restore");
				Assert::AreEqual(kClampStatus, module.RestoreStatus(),
					L"compensate RestoreStatus() must report idle clamp reason");
				std::string fbReason;
				Assert::IsTrue(findFallback(module, "LED restore", fbReason),
					L"compensate idle clamp must engage LED restore fallback");
				Assert::AreEqual(kClampStatus, fbReason, L"compensate LED restore fallback must carry clamp reason");

				// Negative control / exit restore contract: Stop() on the exact same session restores unbounded 100.
				module.Stop();
				const std::vector<int> exitWrites = LightWrites(*projector);
				Assert::AreEqual(100, exitWrites.back(), L"compensate exit restore must restore unbounded pre-VP 100");
				Assert::AreEqual(100, projector->light, L"compensate projector must end at pre-VP 100 on Stop()");
				Assert::IsTrue(module.RestoreStatus().empty(), L"compensate Stop() must clear clamp RestoreStatus");
				Assert::IsFalse(findFallback(module, "LED restore", fbReason),
					L"compensate Stop() must release LED restore fallback after restoring known pre-VP 100");
			}

			// 2. Script mode: dim below 80, trigger idle restore -> clamped to 80, then Stop() -> unbounded 100.
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->minimum = 30;
				projector->maximum = 255;
				projector->light = 100;
				projector->contrast = 50;

				LedDrive::LedDriveConfig cfg;
				cfg.enabled = true;
				cfg.mode = LedDrive::Mode::Script;
				cfg.ledCeiling = 80;
				cfg.ledFloor = 40;
				cfg.ledFloorReactive = 40;
				cfg.ledFloorBlack = 40;
				cfg.idleRestoreS = 1;
				cfg.scriptPacing = false;
				cfg.scriptLookahead = false;
				cfg.tickMs = 50;
				cfg.curve = { { 0.0, 40.0 }, { 20.0, 40.0 }, { 40.0, 60.0 }, { 100.0, 80.0 }, { 255.0, 80.0 } };

				TestClock clock;
				LedDrive::LedDriveModule module(ReadBackPort(), cfg,
					[projector] { return std::make_unique<FakePort>(projector); }, clock);
				module.SetSceneReaderForTesting(NoSceneCuts());
				Bind(clock, module, projector);
				module.Start();
				Assert::IsTrue(WaitUntil([&] { return module.DrivingProjector() && projector->light == 80; }, 10000),
					L"script setup: takeover must set led_ceiling 80");
				Assert::IsTrue(clock.Settle(), L"script setup: clock must settle after takeover");

				const LedDrive::RawMeasurement dark = makeDarkRaw();
				double tMs = clock.Ms();
				for (uint64_t seq = 1; seq <= 10; ++seq)
				{
					tMs += 60.0;
					BeginFrameOn(clock, module, seq, tMs, 50.0);
					module.SubmitMeasurement(dark, seq);
					Assert::IsTrue(clock.Settle(), L"script: clock settle during dark frames");
				}
				Assert::IsTrue(projector->light < 80, L"script precondition: dark frames must dim LED below ceiling 80");
				const size_t writesBeforeIdle = LightWrites(*projector).size();

				Assert::IsTrue(clock.RunUntil([&]
					{
						return !module.RestoreStatus().empty() && LightWrites(*projector).size() > writesBeforeIdle;
					}, 3000.0, 50.0), L"script idle restore must fire after led_idle_restore_s");
				Assert::IsTrue(clock.Settle(), L"script: clock must settle after idle restore");

				const std::vector<int> idleWrites = LightWrites(*projector);
				Assert::IsTrue(idleWrites.size() > writesBeforeIdle, L"script idle restore must emit LPW1");
				Assert::AreEqual(80, idleWrites.back(), L"script idle restore must clamp LPW1 to led_ceiling 80");
				for (const int lvl : idleWrites)
				{
					Assert::IsTrue(lvl <= 80, L"script driving LPW1 must never exceed led_ceiling 80");
				}
				Assert::AreEqual(80, projector->light, L"script projector light must stop at clamped 80");
				Assert::AreEqual(kClampStatus, module.RestoreStatus(),
					L"script RestoreStatus() must report idle clamp reason");
				std::string fbReason;
				Assert::IsTrue(findFallback(module, "LED restore", fbReason),
					L"script idle clamp must engage LED restore fallback");
				Assert::AreEqual(kClampStatus, fbReason, L"script LED restore fallback must carry clamp reason");

				// Exit restore on Stop() still restores unbounded 100 and releases fallback.
				module.Stop();
				const std::vector<int> exitWrites = LightWrites(*projector);
				Assert::AreEqual(100, exitWrites.back(), L"script exit restore must restore unbounded pre-VP 100");
				Assert::AreEqual(100, projector->light, L"script projector must end at pre-VP 100 on Stop()");
				Assert::IsTrue(module.RestoreStatus().empty(), L"script Stop() must clear clamp RestoreStatus");
				Assert::IsFalse(findFallback(module, "LED restore", fbReason),
					L"script Stop() must release LED restore fallback after restoring known pre-VP 100");
			}
		}

		// RA2-L4 host visibility check: DynamicDriveHost::StatusText() surfaces the idle clamp reason when
		// preVpLight = 100 > led_ceiling = 80, with same-host negative control preVpLight = 60 <= 80.
		TEST_METHOD(HostIdleRestoreStatusTextShowsClampAboveCeilingAndStaysClearBelow)
		{
			const std::string kClampStatus = "idle restore clamped to led_ceiling (pre-VP level above ceiling)";
			const auto runClampedHost = [&](int preVpLight, int expectedIdleLevel)
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->minimum = 30;
				projector->maximum = 255;
				projector->light = preVpLight;
				projector->contrast = 50;
				const std::string cfgText =
					"[projector.default]\n"
					"protocol: barco_ascii\n"
					"port: COM9\n"
					"ack_timeout_ms: 60\n"
					"min_command_gap_ms: 0\n"
					"max_levels_per_command: 0\n"
					"terminator: cr\n"
					"read_back: on\n"
					"[led_drive.default]\n"
					"enabled: on\n"
					"mode: compensate\n"
					"led_ceiling: 80\n"
					"led_floor: 40\n"
					"led_floor_reactive: 40\n"
					"led_floor_black: 40\n"
					"led_idle_restore_s: 1\n";
				TempConfig config(cfgText);
				IdleRun run;
				std::mutex state;
				std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
				LedDrive::DynamicDriveShared shared(walkObserver);
				LedDrive::DynamicDriveHost host(state);
				HostStop stop{ host, shared };
				host.SetPortFactoryForTest([projector] { return std::make_unique<FakePort>(projector); });
				LedDrive::HostContext context;
				context.frame = &shared;
				context.projectorAllowed = true;
				{
					std::lock_guard<std::mutex> lock(state);
					host.ApplySnapshot(config.config, std::string(), context);
				}
				const std::shared_ptr<LedDrive::LedDriveModule> module = host.Module();
				if (!module)
					return run;
				run.started = WaitUntil([&] { return module->DrivingProjector() && projector->light == 80; }, 10000);
				if (!run.started)
					return run;
				const size_t takeoverWrites = LightWrites(*projector).size();
				module->BeginFrame(1, 0.0);
				run.restoredTo = WaitUntil([&]
					{
						const std::vector<int> writes = LightWrites(*projector);
						return writes.size() > takeoverWrites && writes.back() == expectedIdleLevel;
					}, 5000);
				run.statusShown = WaitUntil([&]
					{
						return host.StatusText().find(kClampStatus) != std::string::npos;
					}, expectedIdleLevel == 80 && run.restoredTo ? 1000 : 200);
				run.status = host.StatusText();
				run.lightWrites = LightWrites(*projector);
				return run;
			};

			const IdleRun clamped = runClampedHost(100, 80);
			Assert::IsTrue(clamped.started, L"host clamp setup: takeover must reach led_ceiling 80");
			Assert::IsTrue(clamped.restoredTo,
				(L"host idle restore must send clamped 80; LPW1 sent: " + Describe(clamped.lightWrites)).c_str());
			Assert::IsTrue(clamped.statusShown,
				(L"host StatusText() must show idle clamp reason; got: " +
					std::wstring(clamped.status.begin(), clamped.status.end())).c_str());

			// Negative control: preVpLight = 60 <= led_ceiling = 80 restores 60 with NO clamp status.
			const IdleRun unclamped = runClampedHost(60, 60);
			Assert::IsTrue(unclamped.started, L"host negative control setup: takeover must reach led_ceiling 80");
			Assert::IsTrue(unclamped.restoredTo,
				(L"host negative control must restore pre-VP 60; LPW1 sent: " + Describe(unclamped.lightWrites)).c_str());
			Assert::IsFalse(unclamped.statusShown,
				(L"host negative control must not show clamp status when pre-VP <= ceiling; got: " +
					std::wstring(unclamped.status.begin(), unclamped.status.end())).c_str());
		}
	};
}
