#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/drive/projector_control/BarcoAsciiDriver.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/projector_control/ProjectorDriver.h>
#include <VP-V/modules/drive/projector_control/ConnectionTest.h>
#include <VP-V/modules/output/calibration_lut/calibration/LedRun.h>

#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <algorithm>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

namespace
{
	ProjectorConfig FastConfig()
	{
		return FastBarcoPortConfig();
	}

	std::unique_ptr<IProjectorDriver> OpenDriver(std::shared_ptr<FakeProjector> projector,
		ProjectorConfig config = FastConfig())
	{
		auto driver = CreateProjectorDriver("barco_ascii", config,
			[projector] { return std::make_unique<FakePort>(projector); });
		std::string error;
		Assert::IsTrue(driver->Open(error), std::wstring(error.begin(), error.end()).c_str());
		return driver;
	}

	// Flaky-test fix 2026-10-18: the driver on the test's manual clock (command
	// gaps, back-offs and write times); Open runs while the clock moves, as its
	// queries keep the command gap. The fake projector stamps writes on it too.
	std::unique_ptr<IProjectorDriver> OpenDriver(std::shared_ptr<FakeProjector> projector,
		ProjectorConfig config, TestClock& clock)
	{
		projector->clock = clock.clock;
		auto driver = CreateProjectorDriver("barco_ascii", config,
			[projector] { return std::make_unique<FakePort>(projector); }, clock);
		std::string error;
		bool opened = false;
		Assert::IsTrue(clock.During([&] { opened = driver->Open(error); }));
		Assert::IsTrue(opened, std::wstring(error.begin(), error.end()).c_str());
		IProjectorDriver* raw = driver.get();
		clock.driverIdle = [raw]
		{
			const DriverStatus status = raw->Status();
			return !status.busy && !status.contrastBusy && !status.sequenceBusy;
		};
		return driver;
	}

	// audit 2026-10-16 (second pass)
	bool WaitFor(const std::function<bool()>& condition, int timeoutMs = 10000)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	std::vector<std::string> LightCommands(const std::vector<std::string>& writes)
	{
		std::vector<std::string> lights;
		for (const auto& write : writes)
			if ((write.rfind(":LPW1", 0) == 0 || write.rfind(":lpw1", 0) == 0) &&
				write.find('?') == std::string::npos)
				lights.push_back(write);
		return lights;
	}

	struct DriverCloseGuard
	{
		IProjectorDriver* driver = nullptr;
		void Disarm() { driver = nullptr; }
		~DriverCloseGuard()
		{
			if (driver)
				driver->Close();
		}
	};

	struct PortThreadGuard
	{
		FakeProjector* proj = nullptr;
		std::thread thread;
		void Join()
		{
			if (thread.joinable())
				thread.join();
		}
		~PortThreadGuard()
		{
			if (proj)
				proj->Release();
			if (thread.joinable())
				thread.join();
		}
	};

	struct TemporaryConfig
	{
		std::string path;
		explicit TemporaryConfig(const std::string& contents)
		{
			char directory[MAX_PATH]{}, file[MAX_PATH]{};
			GetTempPathA(MAX_PATH, directory);
			GetTempFileNameA(directory, "vpl", 0, file);
			path = file;
			std::ofstream(path, std::ios::trunc) << contents;
		}
		~TemporaryConfig() { DeleteFileA(path.c_str()); }
	};
}

namespace VideoProcessorTest
{
	TEST_CLASS(LedDriveProtocolTests)
	{
		// RS-232 connection test (LED drive page): LED 60, read back, wait,
		// LED 255 (or the projector's maximum), read back, pass/fail.
		TEST_METHOD(ConnectionTestPassesFailsAndExplains)
		{
			ConnectionTestPlan plan;
			plan.holdMs = 20;
			plan.commandTimeoutMs = 500;
			auto run = [&](std::shared_ptr<FakeProjector> projector, ProjectorConfig config)
			{
				return RunConnectionTestOnNewConnection(config,
					[projector] { return std::make_unique<FakePort>(projector); }, plan);
			};
			ProjectorConfig config = FastConfig();
			config.readBack = false;   // the saved setting; the test turns it on itself
			{
				auto projector = std::make_shared<FakeProjector>();
				const ConnectionTestResult result = run(projector, config);
				Assert::IsTrue(result.pass, std::wstring(result.summary.begin(), result.summary.end()).c_str());
				Assert::IsTrue(result.summary.rfind("PASS", 0) == 0);
				const auto lights = LightCommands(projector->Writes());
				Assert::IsTrue(lights.size() >= 2);
				Assert::IsTrue(lights.front().rfind(":LPW160", 0) == 0 && lights.back().rfind(":LPW1255", 0) == 0);
				Assert::AreEqual(255, projector->light, L"The light must end at 255");
			}
			{
				// A projector whose maximum is below 255: the test ends there.
				auto projector = std::make_shared<FakeProjector>();
				projector->maximum = 200;
				const ConnectionTestResult result = run(projector, config);
				Assert::IsTrue(result.pass && projector->light == 200,
					std::wstring(result.summary.begin(), result.summary.end()).c_str());
			}
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->silent = true;
				const ConnectionTestResult result = run(projector, config);
				Assert::IsFalse(result.pass);
				Assert::IsTrue(result.summary.find("did not answer") != std::string::npos,
					std::wstring(result.summary.begin(), result.summary.end()).c_str());
			}
			{
				auto projector = std::make_shared<FakeProjector>();
				projector->openFails = true;
				const ConnectionTestResult result = run(projector, config);
				Assert::IsFalse(result.pass);
				Assert::IsTrue(result.summary.find("could not open") != std::string::npos,
					std::wstring(result.summary.begin(), result.summary.end()).c_str());
			}
			{
				// A projector that acknowledges but reports another level.
				struct Stubborn : IProjectorDriver
				{
					int light = 150;
					const char* Protocol() const override { return "test"; }
					bool Open(std::string&) override { return true; }
					LightRange QueryLightRange() override { return {}; }
					ProjectorState ReadState() override { ProjectorState st; st.lightKnown = true; st.light = light; return st; }
					void SetLight(int) override {}
					bool SetLightNow(int, int) override { return true; }
					bool SetContrast(int) override { return true; }
					void Close() override {}
					DriverStatus Status() const override { return {}; }
				} stubborn;
				int slept = 0;
				const ConnectionTestResult result = RunConnectionTest(stubborn, [&](int ms) { slept += ms; }, plan);
				Assert::IsFalse(result.pass);
				Assert::IsTrue(result.summary.find("reports 150") != std::string::npos,
					std::wstring(result.summary.begin(), result.summary.end()).c_str());
				Assert::AreEqual(0, slept, L"No wait after a failed first step");
			}
		}

	public:
		TEST_METHOD(ReplyParserAcceptsOnlyBarcoReplies)
		{
			std::string mnemonic;
			int value = 0;
			Assert::IsTrue(BarcoAsciiDriver::ParseReply("%001 LPW1 000255", mnemonic, value));
			Assert::AreEqual(std::string("LPW1"), mnemonic);
			Assert::AreEqual(255, value);
			Assert::IsTrue(BarcoAsciiDriver::ParseReply("%001 CNTR 000050", mnemonic, value));
			Assert::AreEqual(50, value);
			for (const char* bad : { "", "LPW1 000255", "%01 LPW1 000255", "%001 LPW1",
				"%001 LPW1 00x255", "%001 LPW12 000255", "%001 LPW1 000255 extra" })
				Assert::IsFalse(BarcoAsciiDriver::ParseReply(bad, mnemonic, value));
		}

		TEST_METHOD(HandshakeFindsCrFramingRangeAndStateThenRestoresKnownState)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			const auto status = driver->Status();
			Assert::AreEqual(std::string("cr"), status.framing);
			Assert::IsTrue(status.acknowledged);
			const auto range = driver->QueryLightRange();
			Assert::IsTrue(range.known);
			Assert::AreEqual(60, range.minimum);
			Assert::AreEqual(255, range.maximum);
			const auto state = driver->ReadState();
			Assert::IsTrue(state.lightKnown && state.contrastKnown);
			Assert::AreEqual(120, state.light);
			Assert::AreEqual(74, state.contrast, L"The old script can leave contrast at 74");

			const std::string summary = BringToKnownState(*driver, 255);
			Assert::AreEqual(255, projector->light);
			Assert::AreEqual(50, projector->contrast, L"Startup must put CNTR back to 50");
			Assert::IsTrue(summary.find("contrast=74") != std::string::npos);
			const auto writes = projector->Writes();
			Assert::AreEqual(std::string(":ECHO1\r"), writes.front());
			Assert::IsTrue(std::find(writes.begin(), writes.end(), ":LPW1255\r") != writes.end());
			Assert::IsTrue(std::find(writes.begin(), writes.end(), ":CNTR50\r") != writes.end());
		}

		TEST_METHOD(ContrastIsOnlyWrittenAtStartupAndOnlyWhenNot50)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			auto driver = OpenDriver(projector);
			BringToKnownState(*driver, 255);
			for (int level : { 200, 150, 100 }) driver->SetLightNow(level, 500);
			for (const auto& write : projector->Writes())
				Assert::IsFalse(write.rfind(":CNTR", 0) == 0 && write != ":CNTR?\r",
					L"CNTR must not be driven");
		}

		TEST_METHOD(LiteralCrFramingIsDetectedWhenPlainCrIsNotAnswered)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->acceptedSuffix = "cr\r";
			auto driver = OpenDriver(projector);
			Assert::AreEqual(std::string("literal_cr"), driver->Status().framing);
			Assert::IsTrue(driver->SetLightNow(200, 500));
			Assert::AreEqual(200, projector->light);
			Assert::AreEqual(std::string(":LPW1200cr\r"), LightCommands(projector->Writes()).back());
		}

		TEST_METHOD(SilentProjectorGetsTheOldScriptsExactBytes)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->silent = true;
			auto driver = OpenDriver(projector);
			const auto status = driver->Status();
			Assert::AreEqual(std::string("script"), status.framing);
			Assert::IsFalse(status.acknowledged);
			Assert::IsFalse(driver->QueryLightRange().known);
			Assert::IsTrue(driver->SetLightNow(200, 1000));
			const auto lights = LightCommands(projector->Writes());
			Assert::IsFalse(lights.empty());
			Assert::AreEqual(std::string(":lpw1200cr\r\n"), lights.back());
		}

		TEST_METHOD(LevelsAreClampedToTheReportedRangeAndOverrides)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			driver->SetLightNow(10, 500);
			Assert::AreEqual(60, projector->light);
			driver->SetLightNow(400, 500);
			Assert::AreEqual(255, projector->light);

			auto overridden = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.lightMin = 80;
			config.lightMax = 230;
			auto clamped = OpenDriver(overridden, config);
			clamped->SetLightNow(60, 500);
			Assert::AreEqual(80, overridden->light);
			clamped->SetLightNow(255, 500);
			Assert::AreEqual(230, overridden->light);
			for (const auto& write : overridden->Writes())
				Assert::IsTrue(write.find(" ?N") == std::string::npos && write.find(" ?M") == std::string::npos,
					L"Configured limits replace the range queries");
		}

		TEST_METHOD(NewerTargetsReplaceOnesNotYetSent)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			const size_t before = projector->Writes().size();
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			driver->SetLight(150);
			Assert::IsTrue(projector->WaitForWrites(before + 1));
			driver->SetLight(140);
			driver->SetLight(130);
			projector->Release();
			Assert::IsTrue(projector->WaitForWrites(before + 2));
			Assert::IsTrue(WaitFor([&] { return !driver->Status().busy; }));
			const auto lights = LightCommands(projector->Writes());
			Assert::AreEqual(size_t{ 2 }, lights.size(), L"The stale 140 must be skipped");
			Assert::AreEqual(std::string(":LPW1150\r"), lights[0]);
			Assert::AreEqual(std::string(":LPW1130\r"), lights[1]);
			Assert::AreEqual(130, driver->Status().lastLight);
			driver->Close();
		}

		TEST_METHOD(ReadBackOffOnlySendsTheScriptsBytes)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.readBack = false;
			auto driver = OpenDriver(projector, config);
			// No point-in-time "no writes yet" assert (the driver thread's start-up is not ordered
			// against this thread); the exact two-write list below proves no ECHO and no queries.
			Assert::IsFalse(driver->Status().acknowledged);
			BringToKnownState(*driver, 255);
			const auto writes = projector->Writes();
			Assert::AreEqual(size_t{ 2 }, writes.size());
			Assert::AreEqual(std::string(":lpw1255cr\r\n"), writes[0], L"The old script's exact bytes");
			Assert::AreEqual(std::string(":cntr50cr\r\n"), writes[1], L"Contrast reset sent blind, as the script did");
			Assert::IsFalse(driver->ReadState().lightKnown, L"Never asked");
			driver->SetLight(120);
			Assert::IsTrue(projector->WaitForWrites(3));
			for (const auto& write : projector->Writes())
				Assert::IsTrue(write.find('?') == std::string::npos);
			Assert::AreEqual(120, driver->Status().lastSentLight);
			Assert::AreEqual(2, driver->Status().lightSends);
		}

		TEST_METHOD(CommandsKeepTheGapAndTheOptionalPause)
		{
			auto measure = [](int burst)
			{
				auto projector = std::make_shared<FakeProjector>();
				ProjectorConfig config = FastConfig();
				config.readBack = false;
				config.minCommandGapMs = 120;
				config.burstCommands = burst;
				config.burstPauseMs = 600;
				TestClock clock;
				auto driver = OpenDriver(projector, config, clock);
				// The controller asks every 10 ms (on the driver's clock) for 1.7 s;
				// only some targets go out.
				for (int level = 100; level < 270; ++level)
				{
					driver->SetLight(100 + level % 100);
					Assert::IsTrue(clock.Run(10.0, 10.0, 0));
				}
				driver->Close();
				return projector->WriteTimes();
			};
			auto gapMs = [](const std::vector<std::chrono::steady_clock::time_point>& times, size_t i)
			{
				return std::chrono::duration<double, std::milli>(times[i] - times[i - 1]).count();
			};
			const auto steady = measure(0);
			Assert::IsTrue(steady.size() >= 10, std::to_wstring(steady.size()).c_str());
			for (size_t i = 1; i < steady.size(); ++i)
				Assert::IsTrue(gapMs(steady, i) >= 118.0, L"Never closer than min_command_gap_ms");
			const auto paused = measure(3);
			Assert::IsTrue(paused.size() >= 5);
			for (size_t i = 1; i < paused.size(); ++i)
				Assert::IsTrue(gapMs(paused, i) >= (i % 3 == 0 ? 598.0 : 118.0),
					(L"gap " + std::to_wstring(i) + L" = " + std::to_wstring(gapMs(paused, i))).c_str());
		}

		TEST_METHOD(ClosingDoesNotWaitOutAPause)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.readBack = false;
			config.burstCommands = 1;
			config.burstPauseMs = 5000;
			auto driver = OpenDriver(projector, config);
			driver->SetLight(150);
			Assert::IsTrue(projector->WaitForWrites(1));
			driver->SetLight(140);
			const auto start = std::chrono::steady_clock::now();
			driver->Close();
			Assert::IsTrue(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
			Assert::AreEqual(size_t{ 1 }, projector->Writes().size(), L"140 was still inside the pause");
		}

		TEST_METHOD(ExitRestoreIsNeverOvertakenByADimCommand)
		{
			// Audit (stage7-step1-protocol.md): a dim target the driver thread is
			// sending, or still holds, must not land after the full-light restore,
			// and the restore stays within its second even with a long reply wait.
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.ackTimeoutMs = 3000;
			auto driver = OpenDriver(projector, config);
			const size_t before = projector->Writes().size();
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			driver->SetLight(100);
			Assert::IsTrue(projector->WaitForWrites(before + 1), L"100 is on the wire, its reply held back");
			driver->SetLight(90); // queued behind it
			const auto start = std::chrono::steady_clock::now();
			RestoreFullLight(*driver, 255);
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(elapsed < 2400, (L"restore took " + std::to_wstring(elapsed) + L" ms").c_str());
			projector->Release();
			driver->Close();
			const auto lights = LightCommands(projector->Writes());
			Assert::AreEqual(std::string(":LPW1255\r"), lights.back(), L"Full light is the last level sent");
			for (const auto& light : lights)
				Assert::IsTrue(light != ":LPW190\r", L"The queued dim target was dropped");
		}

		// Bug hunt 39 #14: a read-back outside the clamped range is ignored (the wait goes on).
		TEST_METHOD(OutOfRangeLightReplyIsIgnored)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			projector->lightReplyOverride = 999;   // range is 60..255
			Assert::IsFalse(driver->SetLightNow(200, 500));
			Assert::IsTrue(driver->Status().timeouts >= 1);
			projector->lightReplyOverride = -1;
			Assert::IsTrue(driver->SetLightNow(210, 500));
			Assert::AreEqual(210, driver->Status().lastLight);
		}

		// Bug hunt 39 #14: the check is against the projector's own range, not the user's clamp.
		TEST_METHOD(ReplyInsideDeviceRangeButOutsideUserClampIsAccepted)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.lightMax = 150;
			auto driver = OpenDriver(projector, config);
			projector->lightReplyOverride = 200;   // above the user's clamp, inside 0..255
			Assert::IsTrue(driver->SetLightNow(140, 500));
			Assert::AreEqual(0, driver->Status().timeouts);
		}

		TEST_METHOD(MissingReplyIsCountedAndTheDriverCarriesOn)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			projector->silent = true;
			Assert::IsFalse(driver->SetLightNow(200, 500));
			Assert::IsTrue(driver->Status().timeouts >= 1);
			projector->silent = false;
			Assert::IsTrue(driver->SetLightNow(210, 500));
			Assert::AreEqual(210, projector->light);
			Assert::AreEqual(210, driver->Status().lastLight);
		}

		TEST_METHOD(FailedOpenNeverSendsAnything)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->openFails = true;
			auto driver = CreateProjectorDriver("barco_ascii", FastConfig(),
				[projector] { return std::make_unique<FakePort>(projector); });
			std::string error;
			Assert::IsFalse(driver->Open(error));
			Assert::IsFalse(error.empty());
			driver->SetLight(200);
			Assert::IsFalse(driver->SetLightNow(200, 100));
			Assert::IsFalse(driver->SetContrast(50));
			Assert::IsTrue(projector->Writes().empty());
		}

		TEST_METHOD(NoneProtocolLogOnlyAndDisabledNeverOpenAPort)
		{
			ProjectorConfig projectorConfig = FastConfig();
			LedDriveConfig led;
			led.enabled = true;
			led.mode = Mode::LogOnly;
			Assert::AreEqual(std::string("none"), EffectiveProtocol(projectorConfig, led));
			led.mode = Mode::Script;
			led.enabled = false;
			Assert::AreEqual(std::string("none"), EffectiveProtocol(projectorConfig, led));
			led.enabled = true;
			Assert::AreEqual(std::string("barco_ascii"), EffectiveProtocol(projectorConfig, led));
			projectorConfig.protocol = "none";
			Assert::AreEqual(std::string("none"), EffectiveProtocol(projectorConfig, led));

			int portsCreated = 0;
			auto driver = CreateProjectorDriver("none", projectorConfig,
				[&portsCreated] { ++portsCreated; return std::unique_ptr<ISerialPort>(); });
			std::string error;
			Assert::IsTrue(driver->Open(error));
			driver->SetLight(180);
			Assert::IsTrue(BringToKnownState(*driver, 255).find("light set to 255") != std::string::npos);
			Assert::IsTrue(RestoreFullLight(*driver, 255));
			driver->Close();
			Assert::AreEqual(0, portsCreated);
			Assert::AreEqual(std::string("dry-run"), driver->Status().framing);
			Assert::AreEqual(255, driver->Status().lastLight);
		}

		// Step 7b: script mode's commands are synchronous and in the script's
		// own timing - no min_command_gap_ms or burst pause - and its CNTR
		// commands really reach the projector.
		TEST_METHOD(ScriptSendsIgnoreTheCommandGapAndStopAtShutdown)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.minCommandGapMs = 500;
			config.burstCommands = 2;
			config.burstPauseMs = 5000;
			// Send-only, so Open itself sends nothing (its queries would sit
			// out the gap and pauses); the range comes from light_min.
			config.readBack = false;
			config.terminator = Terminator::Cr;
			config.lightMin = 60;
			auto driver = OpenDriver(projector, config);
			const auto start = std::chrono::steady_clock::now();
			for (const int contrast : { 73, 72, 71, 70 })
				Assert::IsTrue(driver->SendScript("CNTR", contrast));
			Assert::IsTrue(driver->SendScript("LPW1", 30)); // clamped to the projector's minimum
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(elapsed < 1200, (L"Script sends waited for the gap: " + std::to_wstring(elapsed)).c_str());
			Assert::AreEqual(70, projector->contrast);
			Assert::AreEqual(60, projector->light);
			Assert::AreEqual(60, driver->Status().lastSentLight);
			const auto writes = projector->Writes();
			Assert::AreEqual(std::string(":CNTR73\r"), writes[writes.size() - 5]);
			Assert::AreEqual(std::string(":LPW160\r"), writes.back());
			// Repeats are sent, not coalesced.
			Assert::IsTrue(driver->SendScript("CNTR", 70));
			Assert::AreEqual(std::string(":CNTR70\r"), projector->Writes().back());
			driver->BeginShutdown();
			const size_t before = projector->Writes().size();
			Assert::IsFalse(driver->SendScript("CNTR", 69));
			Assert::AreEqual(before, projector->Writes().size(), L"Nothing after the exit restore began");
			driver->Close();
		}

		TEST_METHOD(ScriptSendsUseTheScriptsBytes)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->acceptedSuffix = "cr\r\n";
			ProjectorConfig config = FastConfig();
			config.readBack = false;
			config.terminator = Terminator::Script;
			auto driver = OpenDriver(projector, config);
			Assert::IsTrue(driver->SendScript("CNTR", 61));
			Assert::IsTrue(driver->SendScript("LPW1", 230));
			const auto writes = projector->Writes();
			Assert::AreEqual(std::string(":cntr61cr\r\n"), writes[writes.size() - 2]);
			Assert::AreEqual(std::string(":lpw1230cr\r\n"), writes.back());
			driver->Close();
		}

		TEST_METHOD(ScriptStartAndExitSetContrastTo50)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			auto driver = OpenDriver(projector);
			BringToKnownState(*driver, 255);
			for (const auto& write : projector->Writes())
				Assert::AreNotEqual(std::string(":CNTR50\r"), write, L"compensate: CNTR left alone at 50");
			BringToKnownState(*driver, 255, false, true);
			Assert::AreEqual(std::string(":CNTR50\r"), projector->Writes().back(), L"script: CNTR 50 as the script did");
			Assert::IsTrue(driver->SendScript("CNTR", 66));
			Assert::IsTrue(RestoreFullLight(*driver, 255, false, true));
			const auto writes = projector->Writes();
			// Hunt 3 (LED3): the bright-cut order, CNTR before LPW1.
			Assert::AreEqual(std::string(":CNTR50\r"), writes[writes.size() - 2], L"Contrast back to 50 first");
			Assert::AreEqual(std::string(":LPW1255\r"), writes.back(), L"then light");
			Assert::AreEqual(50, projector->contrast);
			driver->Close();
		}

		TEST_METHOD(RestoreOnExitNeverBlocksForLong)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.ackTimeoutMs = 5000;
			config.minCommandGapMs = 5000;
			auto driver = OpenDriver(projector, config);
			projector->silent = true;
			const auto start = std::chrono::steady_clock::now();
			Assert::IsFalse(RestoreFullLight(*driver, 255));
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(elapsed < 3450, L"Exit restore must give up well inside the 5 s reply wait");
			Assert::AreEqual(std::string(":LPW1255\r"), LightCommands(projector->Writes()).back());
		}

		// Audit 2026-10-16: a CNTR the driver thread has taken but not yet
		// written (waiting for the port) is dropped when a hold cancels it, so
		// it cannot land after the module put its model back.
		TEST_METHOD(CancelledContrastWaitingForThePortIsNotSent)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.ackTimeoutMs = 1500;
			auto driver = OpenDriver(projector, config);
			DriverCloseGuard closeGuard{ driver.get() };
			const size_t before = projector->Writes().size();
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			// A script send holds the port while its reply is held back.
			PortThreadGuard script{ projector.get(), std::thread([&] { driver->SendScript("LPW1", 200); }) };
			Assert::IsTrue(projector->WaitForWrites(before + 1));
			driver->SetContrastAsync(51);
			Assert::IsTrue(WaitFor([&] { return driver->Status().contrastBusy; }), L"51 is waiting for the port");
			driver->SetContrastAsync(-1);
			projector->Release();
			script.Join();
			Assert::IsTrue(WaitFor([&] { return !driver->Status().contrastBusy; }));
			driver->Close();
			for (const auto& write : projector->Writes())
				Assert::AreNotEqual(std::string(":CNTR51\r"), write, L"The cancelled CNTR was sent");
			const auto status = driver->Status();
			Assert::IsFalse(status.contrastBusy);
			Assert::AreEqual(0, status.contrastSends);
		}

		// Audit 2026-10-16: a failed write is sent again (model and projector
		// stay together); after 5 failures in a row the port is closed and
		// reopened after its back-off (2 s at first).
		TEST_METHOD(FailedWritesAreRetriedAndThePortIsReopened)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->writeFails = true;
			}
			driver->SetContrastAsync(55);
			// Five failed writes 200 ms apart close the port; it reopens 2 s later.
			Assert::IsTrue(clock.Run(1300, 10.0, 0));
			Assert::AreEqual(-1, driver->Status().lastSentContrast, L"Nothing was written");
			Assert::IsTrue(driver->Status().contrastBusy, L"55 is still to be sent");
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->writeFails = false;
				Assert::AreEqual(1, projector->opens, L"Not reopened before its back-off");
			}
			auto echoes = [&]
			{
				const auto writes = projector->Writes();
				return static_cast<size_t>(std::count(writes.begin(), writes.end(), std::string(":ECHO1\r")));
			};
			const size_t echoesBefore = echoes();
			Assert::IsTrue(clock.RunUntil([&]
				{
					return driver->Status().lastSentContrast == 55 && !driver->Status().busy && echoes() != echoesBefore;
				}, 4000, 10.0, 0));
			Assert::IsTrue(clock.Run(200, 10.0, 0));
			Assert::AreEqual(55, driver->Status().lastSentContrast);
			Assert::AreEqual(55, projector->contrast);
			Assert::IsFalse(driver->Status().busy);
			// Follow-up: after the reopen, the handshake's ECHO again and the
			// believed CNTR re-sent (a power-cycled projector is at its default).
			Assert::AreEqual(echoesBefore + 1, echoes(), L"ECHO repeated after the reopen");
			const auto writes = projector->Writes();
			const auto echo = std::find(writes.rbegin(), writes.rend(), std::string(":ECHO1\r"));
			Assert::IsTrue(std::find(writes.rbegin(), echo, std::string(":CNTR55\r")) != echo,
				L"CNTR re-sent after the handshake");
			std::lock_guard<std::mutex> guard(projector->mutex);
			Assert::AreEqual(2, projector->opens, L"Closed after 5 failures and reopened once");
		}

		// Audit 2026-10-16: script sends skip the command gap but keep
		// Barco's 2 s after a missing reply.
		TEST_METHOD(ScriptSendsKeepTheNoReplyBackoff)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			projector->silent = true;
			Assert::IsFalse(driver->SendScript("CNTR", 60));
			projector->silent = false;
			const double start = clock.Ms();
			bool sent = false;
			Assert::IsTrue(clock.During([&] { sent = driver->SendScript("CNTR", 61); }));
			Assert::IsTrue(sent);
			const double elapsed = clock.Ms() - start;
			Assert::IsTrue(elapsed >= 2000.0 - TestClock::TOLERANCE_MS,
				(L"sent after only " + std::to_wstring(elapsed) + L" ms").c_str());
			driver->Close();
		}

		// audit 2026-10-16 (second pass): script sends fail 5 times (closing
		// the port); the port is reopened by a later script send.
		static void FailScriptSendsUntilClosed(std::shared_ptr<FakeProjector> projector, IProjectorDriver& driver,
			int contrast)
		{
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->writeFails = true;
			}
			for (int i = 0; i < 5; ++i)
				Assert::IsFalse(driver.SendScript("CNTR", contrast));
			std::lock_guard<std::mutex> guard(projector->mutex);
			projector->writeFails = false;
		}

		static size_t LastIndexOf(const std::vector<std::string>& writes, const std::string& write)
		{
			for (size_t i = writes.size(); i > 0; --i)
				if (writes[i - 1] == write) return i - 1;
			return std::string::npos;
		}

		// audit 2026-10-16 (second pass, 1): after an outage in script mode the
		// resync re-sends the value the script intended (50, which the script
		// controller believes), not the last value that reached the port (58).
		TEST_METHOD(ScriptResyncAfterFailedWritesSendsTheIntendedValue)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			Assert::IsTrue(driver->SendScript("CNTR", 58));
			Assert::IsTrue(driver->SendScript("LPW1", 150));
			FailScriptSendsUntilClosed(projector, *driver, 50);
			Assert::AreEqual(58, driver->Status().lastSentContrast, L"58 is the last value written");
			Assert::IsTrue(clock.Run(2100, 10.0, 0));   // the reopen back-off
			const size_t before = projector->Writes().size();
			Assert::IsTrue(driver->SendScript("LPW1", 200), L"Reopens the port");
			Assert::IsTrue(WaitFor([&] { const auto s = driver->Status(); return s.contrastSends > 1 && !s.busy && !s.contrastBusy; }));
			Assert::IsTrue(clock.Run(150, 10.0, 0));
			const auto writes = projector->Writes();
			const std::vector<std::string> after(writes.begin() + before, writes.end());
			Assert::IsTrue(std::find(after.begin(), after.end(), std::string(":ECHO1\r")) != after.end(), L"Handshake ECHO");
			Assert::IsTrue(std::find(after.begin(), after.end(), std::string(":CNTR50\r")) != after.end(),
				L"The intended CNTR 50 re-sent");
			Assert::IsTrue(std::find(after.begin(), after.end(), std::string(":CNTR58\r")) == after.end(),
				L"Never the stale 58 (CNTR left above the need)");
			Assert::AreEqual(50, projector->contrast);
			Assert::AreEqual(200, projector->light);
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 1): a resync target still waiting is
		// dropped by a newer script send, so it cannot overwrite it. While the
		// resync CNTR waits, contrastBusy is set (the module's pairing does not
		// snap back to a stale lastSentContrast meanwhile).
		TEST_METHOD(ResyncNeverOvertakesANewerScriptSend)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			Assert::IsTrue(driver->SendScript("CNTR", 58));
			FailScriptSendsUntilClosed(projector, *driver, 55);
			Assert::IsTrue(clock.Run(2100, 10.0, 0));
			auto echoes = [&]
			{
				const auto writes = projector->Writes();
				return static_cast<size_t>(std::count(writes.begin(), writes.end(), std::string(":ECHO1\r")));
			};
			const size_t echoesBefore = echoes();
			// Unanswered, so the resync's ECHO is unanswered too and its targets
			// wait out Barco's 2 s after it.
			projector->silent = true;
			Assert::IsFalse(driver->SendScript("LPW1", 200), L"Reopened; no reply");
			// Hunt 3: the clock moves only while the driver thread is parked on it (it
			// waits out Barco's 2 s there); otherwise the resync is being written in
			// real time. Moving it without that check let 4 s of clock pass before a
			// loaded machine ran the driver thread at all (flaky under load).
			{
				const double end = clock.Ms() + 4000.0;
				const auto realDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
				while (echoes() <= echoesBefore && clock.Ms() < end &&
					std::chrono::steady_clock::now() < realDeadline)
				{
					if (clock.clock->SettledCount() >= 1)
						clock.To(clock.Ms() + 10.0);
					else
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			}
			Assert::IsTrue(echoes() > echoesBefore, L"The resync's ECHO");
			Assert::IsTrue(clock.Run(150, 10.0, 0));
			Assert::IsTrue(driver->Status().contrastBusy, L"The resync CNTR (55) is waiting");
			projector->silent = false;
			bool sent = false;
			// Two parked on the clock: this send (Barco's 2 s) and the driver thread
			// holding the resync targets for the same 2 s.
			Assert::IsTrue(clock.During([&] { sent = driver->SendScript("CNTR", 47); }, 10.0, 1));
			Assert::IsTrue(sent, L"The script's newer value");
			Assert::IsTrue(clock.Run(400, 10.0, 0));
			const auto writes = projector->Writes();
			const size_t newest = LastIndexOf(writes, ":CNTR47\r");
			Assert::AreNotEqual(std::string::npos, newest);
			for (size_t i = newest + 1; i < writes.size(); ++i)
				Assert::IsTrue(writes[i].rfind(":CNTR", 0) != 0, L"No CNTR after the script's newer one");
			Assert::IsTrue(std::find(writes.begin(), writes.end(), std::string(":CNTR55\r")) == writes.end(),
				L"The superseded resync value was never sent");
			Assert::AreEqual(47, projector->contrast);
			Assert::IsFalse(driver->Status().contrastBusy);
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 2): a read that closes the port ends
		// the reply wait at once (no spin holding the port until ack timeout),
		// and the port is reopened only after its back-off, which grows.
		TEST_METHOD(ReadSideCloseEndsTheReplyWaitAndBacksOff)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.ackTimeoutMs = 1500;
			TestClock clock;
			auto driver = OpenDriver(projector, config, clock);
			auto opens = [&]
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				return projector->opens;
			};
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = true;
			}
			// The reply wait itself is real time (ack_timeout_ms 1500): it ends at once.
			const auto start = std::chrono::steady_clock::now();
			Assert::IsFalse(driver->SetLightNow(200, 0));
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(elapsed < config.ackTimeoutMs / 2, (L"reply wait lasted " + std::to_wstring(elapsed) + L" ms").c_str());
			Assert::AreEqual(1, opens());
			// After the 2 s back-off (and Barco's 2 s no-reply gap) one reopen;
			// the read closes it again: the back-off doubles to 4 s. On the clock.
			bool lit = true;
			Assert::IsTrue(clock.During([&] { lit = driver->SetLightNow(210, 0); }));
			Assert::IsFalse(lit);
			Assert::AreEqual(2, opens(), L"Reopened once after the back-off");
			Assert::IsTrue(clock.Run(2500, 10.0, 0));
			Assert::AreEqual(2, opens(), L"Not reopened within the doubled back-off (the resync retries are refused)");
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = false;
			}
			Assert::IsTrue(clock.RunUntil([&] { return opens() == 3; }, 3000, 10.0, 0), L"Reopened after the 4 s back-off");
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 3) + P7-16: the exit restore's three commands
		// (LDMM 0, LPW1, CNTR 50) keep Barco's exact 500 ms command gap on deterministic TestClock.
		TEST_METHOD(ExitRestoreKeepsTheCommandGap)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.minCommandGapMs = 500;
			config.ackTimeoutMs = 200;
			config.lightMin = 60;    // no range queries at Open
			config.lightMax = 255;
			TestClock clock;
			auto driver = OpenDriver(projector, config, clock);
			bool sent = false;
			Assert::IsTrue(clock.During([&] { sent = driver->SendScript("CNTR", 66); }, 10.0));
			Assert::IsTrue(sent);
			bool restored = false;
			Assert::IsTrue(clock.During([&] { restored = RestoreFullLight(*driver, 255, true, true); }, 10.0));
			Assert::IsTrue(restored);
			const auto writes = projector->Writes();
			const auto times = projector->WriteTimes();
			Assert::IsTrue(writes.size() >= 3);
			const size_t n = writes.size();
			Assert::AreEqual(std::string(":LDMM0\r"), writes[n - 3]);
			Assert::AreEqual(std::string(":CNTR50\r"), writes[n - 2], L"Hunt 3 (LED3): CNTR before LPW1");
			Assert::AreEqual(std::string(":LPW1255\r"), writes[n - 1]);
			for (size_t i = n - 2; i < n; ++i)
			{
				const double gap = std::chrono::duration<double, std::milli>(times[i] - times[i - 1]).count();
				Assert::IsTrue(gap >= 500.0 - 1e-6, (L"restore commands " + std::to_wstring(gap) + L" ms apart (expected >= 500 ms on TestClock)").c_str());
			}
			Assert::AreEqual(255, projector->light);
			Assert::AreEqual(50, projector->contrast);
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 3): CNTR is restored only when needed.
		TEST_METHOD(ExitRestoreSkipsContrastAlreadyAt50)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			Assert::IsTrue(driver->SendScript("CNTR", 50));
			const size_t before = projector->Writes().size();
			Assert::IsTrue(RestoreFullLight(*driver, 255, false, true));
			const auto writes = projector->Writes();
			Assert::AreEqual(before + 1, writes.size());
			Assert::AreEqual(std::string(":LPW1255\r"), writes.back());
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 6) + P7-16: no target is queued after the
		// exit restore began; Close() joins deterministically with 0 ms wall sleep.
		TEST_METHOD(TargetsAfterShutdownAreRefused)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			driver->BeginShutdown();
			driver->SetLight(150);
			driver->SetLightJump(140);
			const auto status = driver->Status();
			Assert::IsFalse(status.busy, L"Nothing pending after BeginShutdown");
			driver->Close();
			Assert::IsTrue(LightCommands(projector->Writes()).empty());
		}

		// audit 2026-10-16 (second pass, 7): the exit restore tries one Open
		// even during the reopen back-off.
		TEST_METHOD(ExitRestoreReopensDuringTheBackoff)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			FailScriptSendsUntilClosed(projector, *driver, 60);
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				Assert::AreEqual(1, projector->opens);
			}
			Assert::IsTrue(RestoreFullLight(*driver, 255), L"Restored within the back-off");
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				Assert::AreEqual(2, projector->opens);
			}
			Assert::AreEqual(std::string(":LPW1255\r"), LightCommands(projector->Writes()).back());
			Assert::AreEqual(255, projector->light);
			driver->Close();
		}

		// audit 2026-10-16 (second pass, 8) + P7-16: a driver-thread command waiting
		// out Barco's 2 s after a missing reply (holding the port) gives way to
		// the exit restore instead of locking it out (deterministic TestClock sync).
		TEST_METHOD(ExitRestoreIsNotLockedOutByAWaitingCommand)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			projector->silent = true;
			Assert::IsFalse(driver->SendScript("CNTR", 60), L"No reply: 2 s before the next command");
			projector->silent = false;
			const size_t before = projector->Writes().size();
			Assert::IsTrue(driver->QueueSequence({ { "LDCR", 10 } }, 100));
			Assert::IsTrue(WaitFor([&] { return clock.clock->SettledCount() >= 1; }),
				L"The sequence command must park on Barco's 2 s wait while holding the port");
			Assert::IsTrue(driver->Status().sequenceBusy, L"The sequence command holds the port, waiting");
			const auto start = std::chrono::steady_clock::now();
			Assert::IsTrue(clock.During([&] { RestoreFullLight(*driver, 255); }, 10.0));
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(elapsed < 1900, (L"restore took " + std::to_wstring(elapsed) + L" ms").c_str());
			driver->Close();
			const auto writes = projector->Writes();
			const std::vector<std::string> after(writes.begin() + before, writes.end());
			Assert::IsTrue(std::find(after.begin(), after.end(), std::string(":LPW1255\r")) != after.end(),
				L"The restore was sent");
			Assert::IsTrue(std::find(after.begin(), after.end(), std::string(":LDCR10\r")) == after.end(),
				L"The waiting sequence command was dropped");
		}

		// audit 2026-10-16 (second pass): SetLightNow cancels an LPW1 the
		// driver thread has taken but not yet written (waiting for the port).
		TEST_METHOD(SetLightNowCancelsATakenTarget)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.ackTimeoutMs = 1500;
			auto driver = OpenDriver(projector, config);
			DriverCloseGuard closeGuard{ driver.get() };
			const size_t before = projector->Writes().size();
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			PortThreadGuard script{ projector.get(), std::thread([&] { driver->SendScript("CNTR", 60); }) };
			Assert::IsTrue(projector->WaitForWrites(before + 1));
			driver->SetLight(100);
			Assert::IsTrue(WaitFor([&] { return driver->Status().busy; }), L"100 is waiting for the port");
			const uint64_t genBefore = driver->Status().lightGeneration;
			PortThreadGuard now{ projector.get(), std::thread([&] { driver->SetLightNow(255, 0); }) };
			// Synchronize deterministically on real driver state: wait until SetLightNow has acquired
			// stateMutex and bumped lightGeneration (superseding 100) before releasing the held port.
			Assert::IsTrue(WaitFor([&] { return driver->Status().lightGeneration > genBefore; }),
				L"SetLightNow must supersede the queued target before releasing the port");
			projector->Release();
			script.Join();
			now.Join();
			driver->Close();
			const auto lights = LightCommands(projector->Writes());
			Assert::IsTrue(std::find(lights.begin(), lights.end(), std::string(":LPW1100\r")) == lights.end(),
				L"The replaced target was not sent");
			Assert::AreEqual(std::string(":LPW1255\r"), lights.back());
			Assert::AreEqual(255, projector->light);
		}

		// Audit 2026-10-16: the ranges the module relies on.
		TEST_METHOD(ValidationRejectsTablesAndRangesTheModuleCannotUse)
		{
			std::vector<std::pair<double, double>> flux;
			Assert::IsTrue(ParseFluxTable("60:0.55, 80:0.78, 100:1.00", flux));
			Assert::IsFalse(ParseFluxTable("60:0.55, 80:0.50, 100:1.00", flux), L"Falling flux");
			Assert::IsFalse(ParseFluxTable("60:0.55, 80:0.55, 100:1.00", flux), L"Flat flux");
			StepTable steps;
			Assert::IsFalse(ParseStepTable("100:5, 50:0, 0:1", steps), L"A step of 0");
			int clip = 0;
			Assert::IsTrue(ParseDmdClipCntr("-1", clip));
			Assert::AreEqual(-1, clip);
			Assert::IsTrue(ParseDmdClipCntr("61", clip));
			Assert::AreEqual(61, clip);
			Assert::IsFalse(ParseDmdClipCntr("0", clip));
			Assert::IsFalse(ParseDmdClipCntr("49", clip));
			std::string error;
			for (const char* good : {
				"[projector.Default]\ndmd_clip_cntr: -1\n",
				"[led_drive.Default]\nrate_min_up: 10\nrate_max_up: 10\n",
				"[led_drive.Default]\nrate_preset: compensated\n" })
			{
				TemporaryConfig file(good);
				ConfigFile accepted;
				Assert::IsTrue(accepted.Load(file.path));
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(accepted, error), std::wstring(error.begin(), error.end()).c_str());
			}
			Assert::AreEqual(-1, [&]
				{
					TemporaryConfig file("[projector.Default]\ndmd_clip_cntr: -1\n");
					ConfigFile read;
					Assert::IsTrue(read.Load(file.path));
					return ReadProjectorConfig(read).dmdClipCntr;
				}());
			for (const char* bad : {
				"[projector.Default]\nflux_table: 60:0.6, 80:0.5, 100:1.0\n",
				"[projector.Default]\ndmd_clip_cntr: 49\n",
				"[led_drive.Default]\nsteps_down: 100:5, 50:0, 0:1\n",
				"[led_drive.Default]\nrate_min_up: 30\nrate_max_up: 20\n",
				"[led_drive.Default]\nrate_min_down: 20\n" })   // above the default rate_max_down 12.5
			{
				TemporaryConfig file(bad);
				ConfigFile rejected;
				Assert::IsTrue(rejected.Load(file.path));
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(rejected, error),
					std::wstring(bad, bad + strlen(bad)).c_str());
			}
		}

		TEST_METHOD(ConfigurationDefaultsMatchTheScriptAndValidationIsStrict)
		{
			const LedDriveConfig defaults;
			Assert::IsFalse(defaults.enabled);
			Assert::IsTrue(defaults.mode == Mode::LogOnly);
			Assert::AreEqual(7, defaults.stepsUpDark.StepFor(100));
			Assert::AreEqual(5, defaults.stepsUpDark.StepFor(99));
			Assert::AreEqual(4, defaults.stepsUpBright.StepFor(50));
			Assert::AreEqual(2, defaults.stepsUpBright.StepFor(25));
			Assert::AreEqual(1, defaults.stepsUpDark.StepFor(24), L"The script steps 1 for distance 10-24");
			Assert::AreEqual(1, defaults.stepsUpBright.StepFor(3));
			Assert::AreEqual(5, defaults.stepsDown.StepFor(150));
			Assert::AreEqual(3, defaults.stepsDown.StepFor(60));
			Assert::AreEqual(2, defaults.stepsDown.StepFor(30));
			Assert::AreEqual(1, defaults.stepsDown.StepFor(0));
			Assert::AreEqual(0.114, defaults.aplWeights[0], 1e-12);
			Assert::AreEqual(0.299, defaults.aplWeights[2], 1e-12);

			TemporaryConfig good("[projector.Default]\nprotocol: barco_ascii\nport: COM3\nbaud: 19200\n"
				"light_min: auto\nlight_max: 240\nack_timeout_ms: 300\nmin_command_gap_ms: 100\necho: on\n"
				"read_back: on\nburst_commands: 20\nburst_pause_ms: 5000\n"
				"terminator: literal_cr\n"
				"[led_drive.Default]\nenabled: false\nmode: log_only\ntick_ms: 400\nled_floor: 100\n"
				"led_floor_black: 60\nled_ceiling: 255\ncurve: 0:100, 20:100, 40:200, 70:230, 100:255, 255:255\n"
				"steps_up_dark: 100:7, 50:5, 25:4, 10:1, 0:1\nsteps_down: 100:5, 50:3, 25:2, 10:1, 0:1\n"
				"apl_weights: 0.299, 0.587, 0.114\ncompensation_eotf: 2.2\n");
			ConfigFile config;
			Assert::IsTrue(config.Load(good.path));
			std::string error;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(config, error),
				std::wstring(error.begin(), error.end()).c_str());
			Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedSection("projector.default"));
			Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedSection("led_drive.default"));
			Assert::IsTrue(MainConfigSchema::SchemaHooks::OwnsSection("projector.default"));
			Assert::IsTrue(MainConfigSchema::SchemaHooks::OwnsSection("led_drive.default"));
			Assert::IsFalse(MainConfigSchema::OwnsSection("projector.default"),
				L"Bill purity negative control: Bill's startup schema must not own [projector.default]");
			Assert::IsFalse(MainConfigSchema::OwnsSection("led_drive.default"),
				L"Bill purity negative control: Bill's startup schema must not own [led_drive.default]");
			const ProjectorConfig projector = ReadProjectorConfig(config);
			Assert::AreEqual(std::string("COM3"), projector.port);
			Assert::AreEqual(-1, projector.lightMin);
			Assert::AreEqual(240, projector.lightMax);
			Assert::IsTrue(projector.terminator == Terminator::LiteralCr);
			Assert::IsTrue(projector.readBack);
			Assert::AreEqual(20, projector.burstCommands);
			Assert::AreEqual(5000, projector.burstPauseMs);
			const ProjectorConfig projectorDefaults;
			Assert::AreEqual(200, projectorDefaults.minCommandGapMs, L"The old script's proven pace (Barco documents 500)");
			Assert::AreEqual(0, projectorDefaults.burstCommands, L"No pause unless asked for");
			Assert::IsFalse(projectorDefaults.readBack, L"Send-only, like the old script");
			const LedDriveConfig led = ReadLedDriveConfig(config);
			Assert::IsTrue(led.mode == Mode::LogOnly);
			Assert::AreEqual(0.299, led.aplWeights[0], 1e-12);
			Assert::AreEqual(size_t{ 6 }, led.curve.size());

			TemporaryConfig commented("[projector.Default]\nprotocol: barco_ascii        # barco_ascii | none\n");
			ConfigFile withComment;
			Assert::IsTrue(withComment.Load(commented.path));
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(withComment, error), L"Inline comments as in the guide");

			// B8 M-1: retired fade keys load cleanly in schema validation and do not alter parsed LedDriveConfig.
			{
				TemporaryConfig retiredFade("[led_drive.Default]\nfade_ms: 999\nfade_min_slope: 88.5\nfade_frames: 15\nfade_min_step: 4.5\n");
				ConfigFile retiredCfg;
				Assert::IsTrue(retiredCfg.Load(retiredFade.path));
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(retiredCfg, error),
					std::wstring(error.begin(), error.end()).c_str());
				const LedDriveConfig parsed = ReadLedDriveConfig(retiredCfg);
				Assert::AreEqual(defaults.fadeMs, parsed.fadeMs, L"B8 M-1: retired fade_ms must not alter parsed config");
				Assert::AreEqual(defaults.fadeMinSlope, parsed.fadeMinSlope, 1e-12, L"B8 M-1: retired fade_min_slope must not alter parsed config");
				Assert::AreEqual(defaults.fadeFrames, parsed.fadeFrames, L"B8 M-1: retired fade_frames must not alter parsed config");
				Assert::AreEqual(defaults.fadeMinStepPerFrame, parsed.fadeMinStepPerFrame, 1e-12, L"B8 M-1: retired fade_min_step must not alter parsed config");
			}

			for (const char* bad : {
				"[led_drive.Default]\nmode: contrast\n",
				"[led_drive.Default]\nled_floor: 200\nled_ceiling: 150\n",
				"[led_drive.Default]\nsteps_down: 100:5, 50:3\n",
				"[led_drive.Default]\nsteps_down: 10:1, 50:3, 0:1\n",
				"[led_drive.Default]\napl_weights: 0.5, 0.5, 0.5\n",
				"[led_drive.Default]\nunknown_key: 1\n",
				"[projector.Default]\nport: LPT1\n" })
			{
				TemporaryConfig file(bad);
				ConfigFile rejected;
				Assert::IsTrue(rejected.Load(file.path));
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(rejected, error),
					std::wstring(bad, bad + strlen(bad)).c_str());
			}
		}

		// Bug hunt 2026-10-17: CancelLight (leaving compensate) drops the rest
		// of a split dimming drop, so it does not keep landing under the next
		// mode; a value already being written may still go out.
		TEST_METHOD(CancelLightStopsASplitDrop)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.minCommandGapMs = 100;
			config.maxLevelsPerCommand = 10;
			TestClock clock;
			auto driver = OpenDriver(projector, config, clock);
			bool lit = false;
			Assert::IsTrue(clock.During([&] { lit = driver->SetLightNow(255, 0); }));
			Assert::IsTrue(lit);
			const size_t before = LightCommands(projector->Writes()).size();
			driver->SetLight(100);   // split: 245, 235, ... one per command gap
			Assert::IsTrue(clock.RunUntil([&] { return LightCommands(projector->Writes()).size() >= before + 2; },
				5000, 10.0, 0));
			driver->CancelLight();
			const size_t atCancel = LightCommands(projector->Writes()).size();
			Assert::IsTrue(clock.Run(600, 10.0, 0));
			const size_t after = LightCommands(projector->Writes()).size();
			Assert::IsTrue(after <= atCancel + 1, (L"LPW1 writes after the cancel: " +
				std::to_wstring(after - atCancel)).c_str());
			Assert::IsTrue(projector->light >= 215, L"the drop stopped near where it was");
			Assert::IsFalse(driver->Status().busy, L"nothing left waiting");
			driver->Close();
		}

		// Post-merge audit 2026-10-17 (B1): SendScript reports whether the write itself
		// happened - a missing reply is written, a failed write is not.
		TEST_METHOD(SendScriptReportsWhetherTheWriteHappened)
		{
			auto projector = std::make_shared<FakeProjector>();
			auto driver = OpenDriver(projector);
			bool written = true;
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->writeFails = true;
			}
			Assert::IsFalse(driver->SendScript("CNTR", 60, &written));
			Assert::IsFalse(written, L"a failed write: not written");
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->writeFails = false;
			}
			projector->silent = true;
			written = false;
			Assert::IsFalse(driver->SendScript("CNTR", 61, &written), L"no reply");
			Assert::IsTrue(written, L"a missing reply: the write happened");
			projector->silent = false;
			Assert::IsTrue(driver->SendScript("CNTR", 62, &written));
			Assert::IsTrue(written);
			driver->Close();
		}

		// Post-merge audit 2026-10-17 (B3): the worker took an LPW1 while another command
		// held the port, then waits its command gap inside Transact; interrupt runs the
		// interruption (CancelLight or SetLightNow) during that wait. The LPW1 is never sent.
		static void LightInsideTheGapWait(const std::function<bool(IProjectorDriver&, TestClock&)>& interrupt,
			std::shared_ptr<FakeProjector>& projectorOut, std::unique_ptr<IProjectorDriver>& driverOut,
			TestClock& clock)
		{
			auto projector = std::make_shared<FakeProjector>();
			ProjectorConfig config = FastConfig();
			config.minCommandGapMs = 800;
			config.ackTimeoutMs = 600;
			auto driver = OpenDriver(projector, config, clock);
			DriverCloseGuard closeGuard{ driver.get() };
			Assert::IsTrue(clock.Run(900, 10.0, 0));   // Open's gap has passed (on the clock)
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			const size_t writesBefore = projector->Writes().size();
			PortThreadGuard busy{ projector.get(), std::thread([&] { driver->SetContrast(60); }) };   // holds the port for its reply
			// Integration round 4: wait (real time, bounded) until SetContrast is on the
			// wire, instead of a fixed 80 ms. Under a loaded machine the thread could start
			// late, the light worker took the port first and the test then failed and hung.
			Assert::IsTrue(projector->WaitForWrites(writesBefore + 1, 10000), L"SetContrast did not reach the port");
			driver->SetLight(200);   // the worker takes it and enters the 800 ms gap wait once SetContrast finishes
			Assert::IsTrue(driver->Status().busy, L"SetLight(200) must mark the driver busy");
			projector->Release();    // SetContrast's reply: stamps nextSendAllowed (+800 ms) before releasing portMutex
			busy.Join();
			// Deterministically wait until the worker thread is parked inside the 800 ms gap wait on ManualClock (waiters = 1).
			Assert::IsTrue(clock.clock->Settled(1));
			Assert::IsTrue(interrupt(*driver, clock));
			Assert::IsTrue(clock.Run(1200, 10.0, 0));
			projectorOut = projector;
			closeGuard.Disarm();
			driverOut = std::move(driver);
		}

		TEST_METHOD(CancelLightStopsAnLpw1InsideTheGapWait)
		{
			TestClock clock;
			std::shared_ptr<FakeProjector> projector;
			std::unique_ptr<IProjectorDriver> driver;
			LightInsideTheGapWait([](IProjectorDriver& d, TestClock&) { d.CancelLight(); return true; }, projector, driver,
				clock);
			const auto writes = projector->Writes();
			Assert::IsTrue(std::find(writes.begin(), writes.end(), std::string(":LPW1200\r")) == writes.end(),
				L"the cancelled LPW1 200 was not sent");
			Assert::IsFalse(driver->Status().busy);
			driver->Close();
		}

		TEST_METHOD(SetLightNowStopsAnLpw1InsideTheGapWait)
		{
			TestClock clock;
			std::shared_ptr<FakeProjector> projector;
			std::unique_ptr<IProjectorDriver> driver;
			LightInsideTheGapWait([](IProjectorDriver& d, TestClock& c)
				{
					// SetLightNow keeps the command gap itself, on the clock.
					bool lit = false;
					return c.During([&] { lit = d.SetLightNow(150, 0); }) && lit;
				}, projector, driver, clock);
			const auto writes = projector->Writes();
			Assert::IsTrue(std::find(writes.begin(), writes.end(), std::string(":LPW1200\r")) == writes.end(),
				L"the replaced LPW1 200 was not sent");
			Assert::AreEqual(150, projector->light);
			driver->Close();
		}

		// GEM-205: each BeginShutdown() must grant one forced Open attempt
		// ahead of the reopen back-off (pre-fix left shutdownOpenTried true
		// after the first shutdown so a second BeginShutdown() refused to try).
		TEST_METHOD(TwoConsecutiveBeginShutdownsDuringBackoffEachForceReopen)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			auto driver = OpenDriver(projector, FastConfig(), clock);
			auto opens = [&]
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				return projector->opens;
			};
			Assert::AreEqual(1, opens());

			// Drive the port closed after 5 failed writes -> 2 s reopen backoff.
			FailScriptSendsUntilClosed(projector, *driver, 60);
			Assert::AreEqual(1, opens());
			// Move past the 200 ms failed-write gap while staying well inside the 2 s reopen backoff.
			Assert::IsTrue(clock.Run(250, 10.0, 0));

			// Negative control (no BeginShutdown): sends during backoff must NOT attempt Open.
			Assert::IsFalse(driver->SetLightNow(255, 500));
			Assert::AreEqual(1, opens(), L"Backoff must hold without BeginShutdown");
			Assert::IsTrue(clock.Run(250, 10.0, 0));

			// First BeginShutdown during backoff: forces one Open attempt even though Open fails
			// (extending the backoff to 4 s).
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->openFails = true;
			}
			driver->BeginShutdown();
			Assert::IsFalse(driver->SetLightNow(255, 500));
			Assert::AreEqual(2, opens(), L"First BeginShutdown must force one Open attempt during backoff");

			// A second send within the SAME shutdown must respect the new 4 s backoff (once per shutdown).
			Assert::IsTrue(clock.Run(250, 10.0, 0));
			Assert::IsFalse(driver->SetLightNow(255, 500));
			Assert::AreEqual(2, opens(), L"Only one forced Open per BeginShutdown");

			// Second BeginShutdown during the active 4 s backoff (outage ended):
			// must grant a fresh forced Open attempt and restore full light.
			Assert::IsTrue(clock.Run(250, 10.0, 0));
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->openFails = false;
			}
			driver->BeginShutdown();
			Assert::IsTrue(driver->SetLightNow(255, 500),
				L"Second BeginShutdown during backoff must force a second Open and restore light");
			Assert::AreEqual(3, opens(), L"Second BeginShutdown must attempt Open a second time");
			Assert::AreEqual(255, projector->light);
			driver->Close();
		}

		// GEM-195: unbounded SendNow (timeoutMs == 0) must record sentLight /
		// sentContrast in DriverStatus just like bounded SendNow (timeoutMs > 0).
		TEST_METHOD(UnboundedSendNowRecordsSentLightAndContrastStatus)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->minimum = 0;   // allow 42 inside device light range [0..255]
			auto driver = OpenDriver(projector);

			const auto initial = driver->Status();
			Assert::AreEqual(0, initial.lightSends);
			Assert::AreEqual(-1, initial.lastSentLight);
			Assert::AreEqual(0, initial.contrastSends);
			Assert::AreEqual(-1, initial.lastSentContrast);

			// Unbounded SendNow (timeoutMs == 0): pre-fix omitted sentLight / sentContrast,
			// leaving lastSentLight, lightSends, lastSentContrast, contrastSends unupdated.
			Assert::IsTrue(driver->SendNow("LPW1", 42, 0), L"Unbounded SendNow LPW1 42 must succeed");
			Assert::IsTrue(driver->SendNow("CNTR", 55, 0), L"Unbounded SendNow CNTR 55 must succeed");
			const auto unbounded = driver->Status();
			Assert::AreEqual(42, unbounded.lastSentLight, L"Unbounded SendNow must record lastSentLight");
			Assert::IsTrue(unbounded.lightSends >= 1, L"Unbounded SendNow must increment lightSends");
			Assert::IsTrue(unbounded.lastLightSentAt.time_since_epoch().count() != 0,
				L"Unbounded SendNow must stamp lastLightSentAt");
			Assert::AreEqual(55, unbounded.lastSentContrast, L"Unbounded SendNow must record lastSentContrast");
			Assert::IsTrue(unbounded.contrastSends >= 1, L"Unbounded SendNow must increment contrastSends");
			Assert::IsTrue(unbounded.lastContrastSentAt.time_since_epoch().count() != 0,
				L"Unbounded SendNow must stamp lastContrastSentAt");
			Assert::AreEqual(42, projector->light);
			Assert::AreEqual(55, projector->contrast);

			// Negative control / parity comparison: bounded SendNow (timeoutMs > 0) records
			// sent values consistently, while a non-LPW1/CNTR command (LDMM) leaves them untouched.
			Assert::IsTrue(driver->SendNow("LPW1", 77, 500), L"Bounded SendNow LPW1 77 must succeed");
			Assert::IsTrue(driver->SendNow("CNTR", 60, 500), L"Bounded SendNow CNTR 60 must succeed");
			const auto bounded = driver->Status();
			Assert::AreEqual(77, bounded.lastSentLight);
			Assert::AreEqual(unbounded.lightSends + 1, bounded.lightSends);
			Assert::AreEqual(60, bounded.lastSentContrast);
			Assert::AreEqual(unbounded.contrastSends + 1, bounded.contrastSends);
			Assert::AreEqual(77, projector->light);
			Assert::AreEqual(60, projector->contrast);

			Assert::IsTrue(driver->SendNow("LDMM", 0, 0), L"Unbounded SendNow LDMM 0 must succeed");
			const auto afterLdmm = driver->Status();
			Assert::AreEqual(bounded.lightSends, afterLdmm.lightSends);
			Assert::AreEqual(bounded.lastSentLight, afterLdmm.lastSentLight);
			Assert::AreEqual(bounded.contrastSends, afterLdmm.contrastSends);
			Assert::AreEqual(bounded.lastSentContrast, afterLdmm.lastSentContrast);

			driver->Close();
		}

		// GEM-189: start-of-run restore (beginShutdown = false / DriverProjectorControl::RestoreForRun)
		// restores ceiling light, neutral contrast (50), and standard dim mode (LDMM 0) while leaving
		// the driver worker active for subsequent async SetLight / SendScript commands, contrasted
		// against shutdown restore (beginShutdown = true) which stops async sending.
		TEST_METHOD(RestoreForRunDoesNotEnterShutdownState)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 120;
			projector->contrast = 74;
			auto driver = OpenDriver(projector);

			// 1) Non-shutdown restore (beginShutdown = false): restores ceiling, CNTR 50, LDMM 0.
			RestoreOutcome runOutcome;
			Assert::IsTrue(RestoreFullLight(*driver, 255, true, true, &runOutcome, false),
				L"Non-shutdown RestoreFullLight must succeed");
			Assert::IsTrue(runOutcome.Confirmed(), L"LDMM 0, CNTR 50, and LPW1 255 must all be confirmed");
			Assert::AreEqual(255, projector->light);
			Assert::AreEqual(50, projector->contrast);

			// Driver worker must remain active (not in shuttingDown state): async SetLight and
			// SendScript must continue working after the start-of-run restore.
			driver->SetLight(180);
			Assert::IsTrue(WaitFor([&]
				{
					const auto status = driver->Status();
					return projector->light == 180 && status.lastSentLight == 180 && !status.busy;
				}),
				L"Async SetLight must still be processed after non-shutdown restore");
			Assert::IsTrue(driver->SendScript("CNTR", 52),
				L"SendScript must remain accepted after non-shutdown restore");
			Assert::AreEqual(52, projector->contrast);

			// 2) Negative control (same driver & projector): shutdown restore (beginShutdown = true)
			// restores ceiling/neutral contrast AND enters shutdown state, stopping async sending.
			RestoreOutcome exitOutcome;
			Assert::IsTrue(RestoreFullLight(*driver, 255, true, true, &exitOutcome, true),
				L"Shutdown RestoreFullLight must succeed");
			Assert::IsTrue(exitOutcome.Confirmed());
			Assert::AreEqual(255, projector->light);
			Assert::AreEqual(50, projector->contrast);

			driver->SetLight(140);
			Assert::IsFalse(driver->Status().busy, L"Shutdown restore must refuse queued async SetLight");
			Assert::IsFalse(driver->SendScript("CNTR", 54), L"Shutdown restore must refuse SendScript");
			// Deterministically join the driver worker via Close() (no fixed sleep_for) and verify zero post-shutdown writes.
			driver->Close();
			Assert::AreEqual(255, projector->light, L"Async SetLight must not execute after shutdown restore");
			Assert::AreEqual(50, projector->contrast);

			// 3) DriverProjectorControl::RestoreForRun end-to-end check: restores ceiling/neutral
			// contrast at start-of-run and allows subsequent SetLight/SetContrast and final Restore.
			auto runProjector = std::make_shared<FakeProjector>();
			runProjector->light = 120;
			runProjector->contrast = 74;
			Calibration::DriverProjectorControl control(FastConfig(),
				[runProjector] { return std::make_unique<FakePort>(runProjector); });
			std::string error, report;
			Assert::IsTrue(control.Open(error), std::wstring(error.begin(), error.end()).c_str());
			Assert::IsTrue(control.RestoreForRun(255, report), std::wstring(report.begin(), report.end()).c_str());
			Assert::AreEqual(255, runProjector->light);
			Assert::AreEqual(50, runProjector->contrast);
			double sentAt = 0.0;
			Assert::IsTrue(control.SetLight(180, sentAt));
			Assert::IsTrue(control.SetContrast(55, sentAt));
			Assert::AreEqual(180, runProjector->light);
			Assert::AreEqual(55, runProjector->contrast);
			Assert::IsTrue(control.Restore(255, report), std::wstring(report.begin(), report.end()).c_str());
			Assert::AreEqual(255, runProjector->light);
			Assert::AreEqual(50, runProjector->contrast);
			control.Close();
		}

		// GEM-192: auto-framing downgrade from Terminator::Auto (with readBack = true) to
		// unacknowledged "script" framing on a silent projector must set
		// DriverStatus::framingDowngraded = true and engage LedDriveModule::kFramingFallbackId
		// ("projector framing"), while acknowledging ports and explicit Terminator::Script
		// keep framingDowngraded = false and never engage the fallback.
		TEST_METHOD(AutoFramingDowngradeToScriptSetsFramingDowngradedAndModuleFallback)
		{
			struct DriverCloseGuard
			{
				std::unique_ptr<IProjectorDriver> driver;
				explicit DriverCloseGuard(std::unique_ptr<IProjectorDriver> driverIn)
					: driver(std::move(driverIn))
				{
				}
				DriverCloseGuard(const DriverCloseGuard&) = delete;
				DriverCloseGuard& operator=(const DriverCloseGuard&) = delete;
				~DriverCloseGuard()
				{
					if (driver)
						driver->Close();
				}
			};
			struct ModuleStopGuard
			{
				std::unique_ptr<LedDriveModule> mod;
				TestClock* clock;
				ModuleStopGuard(std::unique_ptr<LedDriveModule> modIn, TestClock* clockIn)
					: mod(std::move(modIn)), clock(clockIn)
				{
				}
				ModuleStopGuard(const ModuleStopGuard&) = delete;
				ModuleStopGuard& operator=(const ModuleStopGuard&) = delete;
				~ModuleStopGuard()
				{
					if (mod)
					{
						if (clock && !mod->DrivingProjector())
							clock->To(clock->Ms() + 60000.0);
						mod->Stop();
					}
				}
			};

			auto advanceModuleReady = [](TestClock& clock, LedDriveModule& mod) -> bool
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (std::chrono::steady_clock::now() < deadline)
				{
					if (mod.DrivingProjector() && clock.clock->SettledCount() >= 1)
						return true;
					if (clock.clock->SettledCount() >= 1)
						clock.To(clock.Ms() + 50.0);
					else
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				return mod.DrivingProjector() && clock.clock->SettledCount() >= 1;
			};

			auto findFallbackReason = [](const std::vector<FallbackStatus::Entry>& entries, const char* id,
				std::string& reasonOut) -> bool
			{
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

			// 1. Negative control 1 (acknowledging projector under Terminator::Auto + readBack = true):
			// answers LPW1? with CR framing -> framing == "cr" and framingDowngraded == false.
			{
				auto ackProjector = std::make_shared<FakeProjector>();
				ProjectorConfig cfg = FastConfig();
				cfg.terminator = Terminator::Auto;
				cfg.readBack = true;
				TestClock clock;
				DriverCloseGuard guard{ OpenDriver(ackProjector, cfg, clock) };
				const DriverStatus status = guard.driver->Status();
				Assert::AreEqual(std::string("cr"), status.framing,
					L"negative control 1: acknowledging projector must select cr framing");
				Assert::IsTrue(status.acknowledged,
					L"negative control 1: acknowledging projector must set acknowledged = true");
				Assert::IsFalse(status.framingDowngraded,
					L"negative control 1: acknowledging projector must set framingDowngraded = false");
			}

			// 2. Negative control 2 (explicit Terminator::Script): explicitly configured script mode
			// is a deliberate choice, NOT a downgrade -> framing == "script" and framingDowngraded == false.
			{
				auto scriptProjector = std::make_shared<FakeProjector>();
				ProjectorConfig cfg = FastConfig();
				cfg.terminator = Terminator::Script;
				cfg.readBack = true;
				TestClock clock;
				DriverCloseGuard guard{ OpenDriver(scriptProjector, cfg, clock) };
				const DriverStatus status = guard.driver->Status();
				Assert::AreEqual(std::string("script"), status.framing,
					L"negative control 2: explicit Terminator::Script must select script framing");
				Assert::IsFalse(status.acknowledged,
					L"negative control 2: explicit Terminator::Script is unacknowledged");
				Assert::IsFalse(status.framingDowngraded,
					L"negative control 2: explicit Terminator::Script must NOT set framingDowngraded");
			}

			// 3. Negative control 3 (send-only readBack = false with Terminator::Auto): send-only
			// deliberately uses script bytes without probing -> framing == "script" and framingDowngraded == false.
			{
				auto sendOnlyProjector = std::make_shared<FakeProjector>();
				ProjectorConfig cfg = FastConfig();
				cfg.terminator = Terminator::Auto;
				cfg.readBack = false;
				TestClock clock;
				DriverCloseGuard guard{ OpenDriver(sendOnlyProjector, cfg, clock) };
				const DriverStatus status = guard.driver->Status();
				Assert::AreEqual(std::string("script"), status.framing,
					L"negative control 3: readBack=false Terminator::Auto uses script framing");
				Assert::IsFalse(status.framingDowngraded,
					L"negative control 3: send-only readBack=false must NOT set framingDowngraded");
			}

			// 4. Fix proof (silent projector under Terminator::Auto + readBack = true):
			// no replies to cr or literal_cr probes -> downgrades to script with framingDowngraded == true.
			{
				auto silentProjector = std::make_shared<FakeProjector>();
				silentProjector->silent = true;
				ProjectorConfig cfg = FastConfig();
				cfg.terminator = Terminator::Auto;
				cfg.readBack = true;
				TestClock clock;
				DriverCloseGuard guard{ OpenDriver(silentProjector, cfg, clock) };
				const DriverStatus status = guard.driver->Status();
				Assert::AreEqual(std::string("script"), status.framing,
					L"silent projector under Terminator::Auto must fall back to script framing");
				Assert::IsFalse(status.acknowledged,
					L"downgraded script framing must have acknowledged = false");
				Assert::IsTrue(status.framingDowngraded,
					L"silent projector auto-framing downgrade must set framingDowngraded = true");
			}

			// 5. Module-level verification: LedDriveModule surfaces kFramingFallbackId ("projector framing")
			// on the silent auto-framing downgrade port, and does NOT surface it on the acknowledging port.
			Assert::AreEqual(std::string("projector framing"), std::string(LedDriveModule::kFramingFallbackId),
				L"kFramingFallbackId must be \"projector framing\"");

			LedDriveConfig ledCfg;
			ledCfg.enabled = true;
			ledCfg.mode = Mode::Script;

			ProjectorConfig modPort = FastConfig();
			modPort.terminator = Terminator::Auto;
			modPort.readBack = true;

			// Negative-control module: acknowledging port -> no kFramingFallbackId entry.
			{
				TestClock clock;
				auto ackProjector = std::make_shared<FakeProjector>();
				ModuleStopGuard guard{
					std::make_unique<LedDriveModule>(modPort, ledCfg,
						[ackProjector] { return std::make_unique<FakePort>(ackProjector); }, clock),
					&clock };
				Bind(clock, *guard.mod, ackProjector);
				guard.mod->Start();
				Assert::IsTrue(advanceModuleReady(clock, *guard.mod),
					L"negative control: acknowledging LedDriveModule must finish startup");
				Assert::AreEqual(std::string("cr"), guard.mod->ProjectorStatus().framing);
				Assert::IsFalse(guard.mod->ProjectorStatus().framingDowngraded,
					L"negative control: acknowledging LedDriveModule must not report framingDowngraded");
				std::string reason;
				Assert::IsFalse(findFallbackReason(guard.mod->FallbackEntries(), LedDriveModule::kFramingFallbackId, reason),
					L"negative control: acknowledging LedDriveModule must NOT surface kFramingFallbackId");
			}

			// Fix-proof module: silent port -> surfaces kFramingFallbackId ("projector framing") in FallbackEntries().
			{
				TestClock clock;
				auto silentProjector = std::make_shared<FakeProjector>();
				silentProjector->silent = true;
				ModuleStopGuard guard{
					std::make_unique<LedDriveModule>(modPort, ledCfg,
						[silentProjector] { return std::make_unique<FakePort>(silentProjector); }, clock),
					&clock };
				Bind(clock, *guard.mod, silentProjector);
				guard.mod->Start();
				Assert::IsTrue(advanceModuleReady(clock, *guard.mod),
					L"silent LedDriveModule must finish auto-framing downgrade startup");
				Assert::AreEqual(std::string("script"), guard.mod->ProjectorStatus().framing);
				Assert::IsTrue(guard.mod->ProjectorStatus().framingDowngraded,
					L"silent LedDriveModule must report framingDowngraded = true");
				std::string reason;
				Assert::IsTrue(findFallbackReason(guard.mod->FallbackEntries(), LedDriveModule::kFramingFallbackId, reason),
					L"silent LedDriveModule must surface kFramingFallbackId in FallbackEntries()");
				Assert::IsFalse(reason.empty(),
					L"kFramingFallbackId entry must carry a non-empty reason");
			}
		}

		// AD#2 (Pass-B LOW #5): explicit terminator: script on a silent barco_ascii port with read_back: on
		// produces framing == "script" and acknowledged == false, yet must NOT engage kFramingFallbackId
		// ("projector framing") on LedDriveModule because it is a deliberate choice (framingDowngraded == false),
		// proving LedDriveModule gates on framingDowngraded rather than framing == "script".
		TEST_METHOD(ExplicitScriptTerminatorDoesNotEngageFramingDowngradeFallbackOnModule)
		{
			struct ModuleStopGuard
			{
				std::unique_ptr<LedDriveModule> mod;
				TestClock* clock;
				ModuleStopGuard(std::unique_ptr<LedDriveModule> modIn, TestClock* clockIn)
					: mod(std::move(modIn)), clock(clockIn)
				{
				}
				ModuleStopGuard(const ModuleStopGuard&) = delete;
				ModuleStopGuard& operator=(const ModuleStopGuard&) = delete;
				~ModuleStopGuard()
				{
					if (mod)
					{
						if (clock && !mod->DrivingProjector())
							clock->To(clock->Ms() + 60000.0);
						mod->Stop();
					}
				}
			};

			auto advanceModuleReady = [](TestClock& clock, LedDriveModule& mod) -> bool
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (std::chrono::steady_clock::now() < deadline)
				{
					if (mod.DrivingProjector() && clock.clock->SettledCount() >= 1)
						return true;
					if (clock.clock->SettledCount() >= 1)
						clock.To(clock.Ms() + 50.0);
					else
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				return mod.DrivingProjector() && clock.clock->SettledCount() >= 1;
			};

			auto findFallbackReason = [](const std::vector<FallbackStatus::Entry>& entries, const char* id,
				std::string& reasonOut) -> bool
			{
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

			Assert::AreEqual(std::string("projector framing"), std::string(LedDriveModule::kFramingFallbackId),
				L"kFramingFallbackId must be \"projector framing\"");

			LedDriveConfig ledCfg;
			ledCfg.enabled = true;
			ledCfg.mode = Mode::Script;

			// Exact same silent FakeProjector port shared across negative control and fix proof.
			auto silentProjector = std::make_shared<FakeProjector>();
			silentProjector->silent = true;

			// 1. In-test Negative Control: terminator: auto + read_back: on on this silent port
			// downgrades to script framing and MUST engage kFramingFallbackId ("projector framing").
			{
				ProjectorConfig autoPort = FastConfig();
				autoPort.protocol = "barco_ascii";
				autoPort.terminator = Terminator::Auto;
				autoPort.readBack = true;

				TestClock clock;
				ModuleStopGuard guard{
					std::make_unique<LedDriveModule>(autoPort, ledCfg,
						[silentProjector] { return std::make_unique<FakePort>(silentProjector); }, clock),
					&clock };
				Bind(clock, *guard.mod, silentProjector);
				guard.mod->Start();
				Assert::IsTrue(advanceModuleReady(clock, *guard.mod),
					L"negative control: terminator: auto on silent port must finish startup");
				const DriverStatus status = guard.mod->ProjectorStatus();
				Assert::AreEqual(std::string("script"), status.framing,
					L"negative control: silent port under terminator: auto must fall back to script framing");
				Assert::IsFalse(status.acknowledged,
					L"negative control: auto-downgraded script framing must have acknowledged = false");
				Assert::IsTrue(status.framingDowngraded,
					L"negative control: silent port under terminator: auto must set framingDowngraded = true");
				std::string reason;
				Assert::IsTrue(findFallbackReason(guard.mod->FallbackEntries(), LedDriveModule::kFramingFallbackId, reason),
					L"negative control: terminator: auto on silent port MUST engage kFramingFallbackId (\"projector framing\")");
				Assert::IsFalse(reason.empty(),
					L"negative control: engaged kFramingFallbackId entry must carry a non-empty reason");
			}

			// 2. Fix proof: explicit terminator: script + read_back: on on the exact same silent port
			// also uses unacknowledged script framing, but framingDowngraded == false and
			// kFramingFallbackId must NOT be engaged in FallbackEntries().
			{
				ProjectorConfig scriptPort = FastConfig();
				scriptPort.protocol = "barco_ascii";
				scriptPort.terminator = Terminator::Script;
				scriptPort.readBack = true;

				TestClock clock;
				ModuleStopGuard guard{
					std::make_unique<LedDriveModule>(scriptPort, ledCfg,
						[silentProjector] { return std::make_unique<FakePort>(silentProjector); }, clock),
					&clock };
				Bind(clock, *guard.mod, silentProjector);
				guard.mod->Start();
				Assert::IsTrue(advanceModuleReady(clock, *guard.mod),
					L"explicit terminator: script LedDriveModule on silent port must finish startup");
				const DriverStatus status = guard.mod->ProjectorStatus();
				Assert::AreEqual(std::string("script"), status.framing,
					L"explicit terminator: script must report framing == \"script\"");
				Assert::IsFalse(status.acknowledged,
					L"explicit terminator: script must report acknowledged = false");
				Assert::IsFalse(status.framingDowngraded,
					L"explicit terminator: script must report framingDowngraded = false");
				std::string reason;
				Assert::IsFalse(findFallbackReason(guard.mod->FallbackEntries(), LedDriveModule::kFramingFallbackId, reason),
					L"explicit terminator: script must NOT engage kFramingFallbackId (LedDriveModule must check framingDowngraded, not framing == \"script\")");
			}
		}
	};
}
