// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/modules/colour/appearance/RoomLight.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>
#include <VP-V/modules/drive/led_compensation/LedIntentState.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/projector_control/BarcoAsciiDriver.h>
#include <VP-V/modules/drive/projector_control/LedShutdownRestore.h>
#include <VP-V/modules/drive/projector_control/ProjectorDriver.h>
#include <VP-V/modules/motion/consumers/IntentMotionState.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LedDriveTests
{
	namespace
	{
		std::string UpperAscii(const std::string& s)
		{
			std::string out = s;
			for (size_t i = 0; i < out.size(); ++i)
				out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[i])));
			return out;
		}

		int CountCommandValue(const std::vector<std::string>& writes, const char* mnemonic, int value)
		{
			const std::string needle = ":" + UpperAscii(mnemonic) + std::to_string(value);
			int count = 0;
			for (size_t i = 0; i < writes.size(); ++i)
			{
				const std::string up = UpperAscii(writes[i]);
				if (up.rfind(needle, 0) == 0 &&
					(up.size() == needle.size() || !std::isdigit(static_cast<unsigned char>(up[needle.size()]))))
				{
					++count;
				}
			}
			return count;
		}

		LedDrive::RawMeasurement MakeDimHighlightFrame(double baseCode, uint32_t brightBlocks = 600, int highlightCode = 235)
		{
			const uint32_t totalBlocks = 10000;
			LedDrive::RawMeasurement raw{};
			raw.histogram[static_cast<int>(baseCode)] += totalBlocks - brightBlocks;
			raw.histogram[highlightCode] += brightBlocks;
			raw.blocks = totalBlocks;
			raw.sum = static_cast<uint32_t>((baseCode * (totalBlocks - brightBlocks) + highlightCode * brightBlocks) * LedDrive::SUM_SCALE);
			return raw;
		}

		class FailFirstWritesPort final : public LedDrive::ISerialPort
		{
		public:
			FailFirstWritesPort(std::shared_ptr<FakeProjector> projectorIn, int failCountIn)
				: inner(std::move(projectorIn)), remainingFailures(failCountIn)
			{
			}

			bool Open(const std::string& portName, int baud, std::string& error) override
			{
				return inner.Open(portName, baud, error);
			}

			void Close() override { inner.Close(); }
			bool IsOpen() const override { return inner.IsOpen(); }
			void DiscardInput() override { inner.DiscardInput(); }

			bool Write(const std::string& bytes, std::string& error) override
			{
				if (remainingFailures > 0)
				{
					--remainingFailures;
					++failedWriteCalls;
					error = "injected transient startup write failure";
					return false;
				}
				return inner.Write(bytes, error);
			}

			bool ReadLine(int timeoutMs, std::string& line) override
			{
				return inner.ReadLine(timeoutMs, line);
			}

			int FailedWriteCalls() const { return failedWriteCalls; }

		private:
			FakePort inner;
			int remainingFailures = 0;
			int failedWriteCalls = 0;
		};

		struct Batch5ClockStopGuard
		{
			LedDrive::LedDriveModule& mod;
			TestClock& clk;
			double stepMs;
			bool stopped = false;

			bool Stop()
			{
				if (stopped)
					return true;
				stopped = true;
				std::atomic<bool> done{ false };
				std::thread ticker([&]
				{
					while (!done.load(std::memory_order_acquire))
					{
						clk.clock->Advance(stepMs);
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
					}
				});
				const bool ok = mod.Stop();
				done.store(true, std::memory_order_release);
				ticker.join();
				return ok;
			}

			~Batch5ClockStopGuard() { (void)Stop(); }
		};
	}

	TEST_CLASS(Batch5StartupAndShutdownTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(F128_StartupBaselineSentInBothModesFromDimLoopback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F128_StartupBaselineSentInBothModesFromDimLoopback)
		{
			// F128 (Owner 2026-12-24 20:51/20:57): starting light and CNTR 50 are transmitted once
			// at every startup in BOTH Script and Compensate modes, even when read-back reports CNTR 50.
			const LedDrive::Mode modes[] = { LedDrive::Mode::Script, LedDrive::Mode::Compensate };
			for (size_t i = 0; i < 2; ++i)
			{
				const LedDrive::Mode mode = modes[i];
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 40;
				projector->contrast = 50;

				TestClock clock;
				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.port = "VP_TEST_LED_LOOPBACK_PIPE";
				proj.readBack = true;

				LedDrive::LedDriveConfig led;
				led.enabled = true;
				led.mode = mode;
				led.ledCeiling = 200;

				LedDrive::LedDriveModule module(
					proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
				Bind(clock, module, projector);
				Batch5ClockStopGuard stopGuard{ module, clock, 50.0 };

				module.Start();
				Assert::IsTrue(
					clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 200; }, 5000.0),
					L"F128: module must open and set starting light level at startup");

				const std::vector<std::string> writes = projector->Writes();
				Assert::AreEqual(1, CountCommandValue(writes, "CNTR", 50),
					L"F128: CNTR 50 must be transmitted once at startup in both Script and Compensate modes");
				Assert::AreEqual(1, CountCommandValue(writes, "LPW1", 200),
					L"F128: starting light level must be transmitted once at startup");

				Assert::IsTrue(stopGuard.Stop());
			}

			// Negative control: BringToKnownState with alwaysSetContrast=false skips CNTR 50 when contrast is already 50.
			{
				auto negProjector = std::make_shared<FakeProjector>();
				negProjector->light = 40;
				negProjector->contrast = 50;
				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.readBack = true;
				LedDrive::BarcoAsciiDriver negDriver(proj, std::make_unique<FakePort>(negProjector), LedDrive::SteadyClock());
				std::string err;
				Assert::IsTrue(negDriver.Open(err));
				LedDrive::BringToKnownState(negDriver, 200, true, false, nullptr);
				negDriver.Close();
				Assert::AreEqual(0, CountCommandValue(negProjector->Writes(), "CNTR", 50),
					L"Negative control: alwaysSetContrast=false with reported CNTR 50 skips CNTR 50");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F126_FailedFirstStartupWriteRetriesUntilSuccessAndExhaustsAtThree)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F126_FailedFirstStartupWriteRetriesUntilSuccessAndExhaustsAtThree)
		{
			// Positive control: 1 failed write retries and lands LPW1 200 + CNTR 50.
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 40;
				projector->contrast = 59;
				TestClock clock;
				projector->clock = clock.clock;

				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.port = "VP_TEST_LED_LOOPBACK_PIPE";
				proj.readBack = false;
				proj.terminator = LedDrive::Terminator::Cr;

				LedDrive::BarcoAsciiDriver driver(
					proj, std::make_unique<FailFirstWritesPort>(projector, 1), clock);
				std::string err;
				Assert::IsTrue(driver.Open(err));
				std::string summary;
				Assert::IsTrue(clock.During([&]
				{
					summary = LedDrive::BringToKnownState(driver, 200, false, true, nullptr);
				}, 50.0));
				driver.Close();

				const std::vector<std::string> writes = projector->Writes();
				Assert::AreEqual(1, CountCommandValue(writes, "LPW1", 200),
					L"F126: failed first startup light write must retry and land LPW1 200");
				Assert::AreEqual(1, CountCommandValue(writes, "CNTR", 50),
					L"F126: startup CNTR 50 write must succeed");
				Assert::IsTrue(summary.find("not confirmed") == std::string::npos,
					L"F126: successful retry must confirm startup baseline");
			}

			// Negative control 1: 3 consecutive write failures exhaust the bounded retry (kMaxStartupWriteAttempts = 3)
			// so LPW1 reports "(not confirmed)" instead of looping forever, while CNTR 50 lands on attempt 4.
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 40;
				projector->contrast = 59;
				TestClock clock;
				projector->clock = clock.clock;

				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.readBack = false;
				proj.terminator = LedDrive::Terminator::Cr;

				LedDrive::BarcoAsciiDriver driver(
					proj, std::make_unique<FailFirstWritesPort>(projector, 3), clock);
				std::string err;
				Assert::IsTrue(driver.Open(err));
				std::string summary;
				Assert::IsTrue(clock.During([&]
				{
					summary = LedDrive::BringToKnownState(driver, 200, false, true, nullptr);
				}, 50.0));
				driver.Close();

				const std::vector<std::string> writes = projector->Writes();
				Assert::AreEqual(0, CountCommandValue(writes, "LPW1", 200),
					L"F126 negative control: 3 failed writes must exhaust bounded light retries");
				Assert::IsTrue(summary.find("light set to 200 (not confirmed)") != std::string::npos,
					L"F126 negative control: exhausted light retry must report unconfirmed");
				Assert::AreEqual(1, CountCommandValue(writes, "CNTR", 50),
					L"F126 negative control: CNTR 50 still lands once writes resume");
			}

			// Negative control 2: when a write succeeds on the port and only the read-back reply times out,
			// BringToKnownState must NOT spam duplicate LPW1 writes.
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 40;
				projector->contrast = 59;
				TestClock clock;
				projector->clock = clock.clock;

				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.readBack = true;
				proj.ackTimeoutMs = 20;
				proj.terminator = LedDrive::Terminator::Cr;

				LedDrive::BarcoAsciiDriver driver(
					proj, std::make_unique<FakePort>(projector), clock);
				std::string err;
				Assert::IsTrue(driver.Open(err));
				{
					std::lock_guard<std::mutex> guard(projector->mutex);
					projector->silent = true; // Writes reach the port, replies time out.
				}
				Assert::IsTrue(clock.During([&]
				{
					(void)LedDrive::BringToKnownState(driver, 200, false, true, nullptr);
				}, 50.0));
				driver.Close();

				const std::vector<std::string> writes = projector->Writes();
				Assert::AreEqual(1, CountCommandValue(writes, "LPW1", 200),
					L"F126 guard: already-written LPW1 lacking ACK must not be re-transmitted 3 times");
				Assert::AreEqual(1, CountCommandValue(writes, "CNTR", 50),
					L"F126 guard: already-written CNTR 50 lacking ACK must not be re-transmitted 3 times");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DR_X10_RepeatedRealModuleStopDuringDimHoldAlwaysEndsAtCntr50AndFullLight)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DR_X10_RepeatedRealModuleStopDuringDimHoldAlwaysEndsAtCntr50AndFullLight)
		{
			// DR X10: repeated real LedDriveModule start -> dim hold (with active CNTR assist > 50) -> Stop()
			// cycles must EVERY time restore CNTR to 50 and light to full ceiling (255) with zero stuck state.
			for (int cycle = 0; cycle < 12; ++cycle)
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->light = 255;
				projector->contrast = 50;

				TestClock clock;
				LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
				proj.port = "VP_TEST_LED_LOOPBACK_PIPE";
				proj.readBack = true;
				proj.ledLatencyMs = 0;
				proj.ledSettleMs = 0;
				proj.cntrLatencyMs = 0;
				proj.cntrSettleMs = 0;
				proj.minCommandGapMs = 0;
				proj.maxLevelsPerCommand = 0;

				LedDrive::LedDriveConfig led;
				led.enabled = true;
				led.mode = LedDrive::Mode::Compensate;
				led.adaptiveGamma = true;
				led.ledCeiling = 255;
				led.ledFloor = 60;
				led.ledFloorReactive = 60;
				led.rateGainUp = 0.0;
				led.rateGainDown = 0.0;
				led.rateUp = 3000.0;
				led.rateDown = 3000.0;
				led.aplPersistMs = 0;
				led.highlightPersistMs = 0;
				led.cntrAssist = true;
				led.cntrAssistMax = 62;
				led.lookahead = false;

				LedDrive::LedDriveModule module(
					proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
				Bind(clock, module, projector);
				module.SetSceneReaderForTesting(NoSceneCuts());
				Batch5ClockStopGuard stopGuard{ module, clock, 50.0 };

				module.Start();
				Assert::IsTrue(
					clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0),
					L"DR X10: real module must start and reach baseline");

				// Drive into an active dim state (and hold with highlight) before stopping mid-session.
				double timeMs = clock.Ms();
				for (uint64_t seq = 1; seq <= 12; ++seq)
				{
					module.SubmitMeasurement(MakeDimHighlightFrame(20.0, 200, 220), seq);
					timeMs += 1000.0 / 60.0;
					(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
					Assert::IsTrue(clock.Settle());
				}
				Assert::IsTrue(projector->light < 200, L"DR X10 precondition: module must physically dim before Stop()");

				const bool confirmed = stopGuard.Stop();
				Assert::IsTrue(confirmed, L"DR X10: Stop() exit restore must be confirmed on every cycle");
				Assert::AreEqual(50, projector->contrast, L"DR X10: final contrast must always be CNTR 50");
				Assert::AreEqual(255, projector->light, L"DR X10: final light must always be full ceiling");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F181_ModuleRecreationClearsCachedIntentFloorAndResendsLedProtect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F181_ModuleRecreationClearsCachedIntentFloorAndResendsLedProtect)
		{
			// F181: recreating LedDriveModule under unchanged led_protect / room-light limits must clear
			// the cached floor and re-send intent limits to the new module instance.
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});

			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.ledCeiling = 255;

			auto mod1 = std::make_shared<LedDrive::LedDriveModule>(proj, led);
			auto mod2 = std::make_shared<LedDrive::LedDriveModule>(proj, led);

			Vpv::LedIntentState ledIntent;
			Vpv::MotionIntentState motionIntent;
			VpvRenderer::Fields settings;
			settings.intentBlack = BlackIntentMode::LedProtect;
			RoomLight::Record lit;
			lit.smoothedLux = 40.0;
			lit.valid = true;
			lit.seq = 1;
			ledIntent.roomLight.Publish(lit);

			SceneDescriptor scene;
			DisplayProfile display;
			display.peakNits = 100.0;
			display.blackNits = 0.05;

			frame.PublishModule(mod1);
			const uint64_t gen1 = frame.ModuleGeneration();
			Assert::IsTrue(gen1 > 0u, L"F181: PublishModule must bump monotonic generation");
			Vpv::LedIntent::EvaluateBlackDisplay(ledIntent, motionIntent, settings, 0.05, frame, scene, display);
			const double floor1 = mod1->IntentFloorShareNow();
			Assert::IsTrue(floor1 > 0.0, L"F181 precondition: mod1 must receive non-zero led_protect floor");

			// Clear and publish a recreated module instance with the EXACT same limits.
			frame.Clear();
			frame.PublishModule(mod2);
			Assert::IsTrue(frame.ModuleGeneration() > gen1,
				L"F181: Clear()+PublishModule(mod2) must advance monotonic generation");
			Assert::AreEqual(0.0, mod2->IntentFloorShareNow(), 1e-12,
				L"F181 precondition: fresh recreated module starts with 0 floor");

			Vpv::LedIntent::EvaluateBlackDisplay(ledIntent, motionIntent, settings, 0.05, frame, scene, display);
			Assert::AreEqual(floor1, mod2->IntentFloorShareNow(), 1e-12,
				L"F181: recreated module must receive re-sent led_protect floor even when limits did not change");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F132_MissingPortAtStartRetriesWithExponentialBackoffAndRunsStartupBaselineOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F132_MissingPortAtStartRetriesWithExponentialBackoffAndRunsStartupBaselineOnce)
		{
			// Must-Fix #7 (F132): when the serial port is missing at startup, LedDriveModule retries
			// opening with the existing exponential reopen back-off (2 s -> 4 s -> ... -> 30 s) and
			// runs the normal startup baseline (BringToKnownState: LPW1 + CNTR 50) ONCE on success.
			auto projector = std::make_shared<FakeProjector>();
			projector->openFails = true;
			projector->light = 40;
			projector->contrast = 74;

			TestClock clock;
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.port = "COM9";
			proj.readBack = true;

			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.ledCeiling = 200;
			led.tickMs = 100;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			Batch5ClockStopGuard stopGuard{ module, clock, 50.0 };

			auto openAttempts = [&] {
				std::lock_guard<std::mutex> guard(projector->mutex);
				return projector->opens;
			};
			auto dryRunReason = [&]() -> std::string {
				for (const FallbackStatus::Entry& e : module.FallbackEntries())
					if (e.id == LedDrive::LedDriveModule::kDryRunFallbackId)
						return e.reason;
				return std::string();
			};

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return openAttempts() >= 1 && module.RetryingPortOpen(); }, 5000.0),
				L"F132: initial startup open attempt must fail and enter retry-with-backoff state");
			Assert::IsFalse(module.DrivingProjector(),
				L"F132 negative control: missing port at startup must not report DrivingProjector()");
			const std::string fb = dryRunReason();
			Assert::IsTrue(fb.find("dry run") != std::string::npos && fb.find("retrying") != std::string::npos,
				L"F132: fallback text must truthfully report dry run + retrying with back-off");
			Assert::IsTrue(fb.find("no auto-reopen") == std::string::npos,
				L"F132: fallback text must not falsely say 'no auto-reopen'");

			// Wait 1500 ms (< 2000 ms first back-off): must NOT retry early.
			Assert::IsTrue(clock.Run(1500.0, 50.0));
			Assert::AreEqual(1, openAttempts(),
				L"F132: must wait full 2000 ms initial back-off before first startup retry");

			// Advance past 2000 ms (total 2200 ms): retry #1 fires and fails, doubling back-off to 4000 ms.
			Assert::IsTrue(clock.Run(700.0, 50.0));
			Assert::AreEqual(2, openAttempts(),
				L"F132: first startup retry must occur at 2000 ms");
			Assert::IsFalse(module.DrivingProjector(),
				L"F132 negative control: still not driving while port remains missing");

			// Wait 2500 ms after retry #1 (< 4000 ms doubled back-off): must NOT retry at fixed 2 s interval.
			Assert::IsTrue(clock.Run(2500.0, 50.0));
			Assert::AreEqual(2, openAttempts(),
				L"F132: second back-off must double to 4000 ms (no retry 2500 ms after retry #1)");

			// Port now becomes available; advance past the 4000 ms back-off (another 2000 ms).
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->openFails = false;
			}
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 200; }, 3000.0, 50.0),
				L"F132: port becoming available must succeed on back-off retry and run startup baseline");
			Assert::AreEqual(3, openAttempts(),
				L"F132: retry #2 must open the port once back-off expires");
			Assert::IsFalse(module.RetryingPortOpen(),
				L"F132: RetryingPortOpen() must clear once connected");
			Assert::IsTrue(dryRunReason().empty(),
				L"F132: kDryRunFallbackId must release once port opens on retry");

			const std::vector<std::string> writes = projector->Writes();
			Assert::AreEqual(1, CountCommandValue(writes, "LPW1", 200),
				L"F132: startup baseline must transmit starting light (LPW1 200) once on retry open");
			Assert::AreEqual(1, CountCommandValue(writes, "CNTR", 50),
				L"F132: startup baseline must transmit CNTR 50 once on retry open");
			Assert::AreEqual(50, projector->contrast,
				L"F132: projector contrast must be brought to baseline 50 on retry open");

			Assert::IsTrue(stopGuard.Stop());

			// Host StatusText() check while port is missing at startup: reports retrying with back-off.
			{
				char dir[MAX_PATH]{}, file[MAX_PATH]{};
				GetTempPathA(MAX_PATH, dir);
				GetTempFileNameA(dir, "f13", 0, file);
				const std::string cfgPath(file);
				std::ofstream(cfgPath, std::ios::trunc)
					<< "[projector.default]\nprotocol: barco_ascii\nport: COM9\nread_back: off\nterminator: cr\n"
					<< "[led_drive.default]\nenabled: on\nmode: compensate\n";
				auto hostCfg = std::make_shared<ConfigFile>();
				Assert::IsTrue(hostCfg->Load(cfgPath));

				auto missingProj = std::make_shared<FakeProjector>();
				missingProj->openFails = true;
				std::mutex stateMutex;
				std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
				LedDrive::DynamicDriveShared shared(walkObserver);
				LedDrive::DynamicDriveHost host(stateMutex);
				host.SetPortFactoryForTest([missingProj] { return std::make_unique<FakePort>(missingProj); });
				LedDrive::HostContext ctx;
				ctx.frame = &shared;
				ctx.projectorAllowed = true;
				{
					std::lock_guard<std::mutex> lock(stateMutex);
					host.ApplySnapshot(hostCfg, std::string(), ctx);
				}
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				std::string status;
				while (std::chrono::steady_clock::now() < deadline)
				{
					status = host.StatusText();
					if (status.find("retrying port with back-off") != std::string::npos)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				host.StopForShutdown(ctx);
				shared.Clear();
				DeleteFileA(cfgPath.c_str());

				Assert::IsTrue(status.find("retrying port with back-off") != std::string::npos,
					L"F132: DynamicDriveHost::StatusText() must truthfully report 'retrying port with back-off'");
				Assert::IsTrue(status.find("no auto-reopen") == std::string::npos,
					L"F132: DynamicDriveHost::StatusText() must not say 'no auto-reopen'");
			}
		}

		// F140: DynamicDriveFrame::OnSeekSceneJump restarts LedDriveModule even when resync_event is off.
		BEGIN_TEST_METHOD_ATTRIBUTE(F140_SeekSceneJumpRestartsDynamicDriveWithoutResyncEvent)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F140_SeekSceneJumpRestartsDynamicDriveWithoutResyncEvent)
		{
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});

			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.ledCeiling = 255;

			auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, led);
			frame.PublishModule(mod);
			const uint64_t epochBefore = mod->LookaheadEpoch();

			// Negative control: with no seek and resync_event off (OnResync(false, false, ...)), epoch does not advance.
			Assert::IsFalse(frame.OnResync(false, false, 100, 24.0));
			Assert::AreEqual(epochBefore, mod->LookaheadEpoch(), L"no seek / no resync must not restart Dynamic Drive");

			// Positive control: seek scene-jump restarts Dynamic Drive even with resync_event off.
			Assert::IsTrue(frame.OnSeekSceneJump(200, 24.0));
			Assert::IsTrue(mod->LookaheadEpoch() > epochBefore,
				L"F140: OnSeekSceneJump must call OnSourceRestart and advance LookaheadEpoch");
		}
	};
}
