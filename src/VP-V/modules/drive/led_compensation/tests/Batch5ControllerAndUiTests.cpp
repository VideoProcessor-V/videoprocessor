// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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
		LedDrive::RawMeasurement MakeUniformRaw(double code, uint32_t blocks = 10000)
		{
			LedDrive::RawMeasurement raw{};
			const int bin = (std::max)(0, (std::min)(255, static_cast<int>(code)));
			raw.histogram[bin] = blocks;
			raw.blocks = blocks;
			raw.sum = static_cast<uint32_t>(code * blocks * LedDrive::SUM_SCALE);
			return raw;
		}

		LedDrive::RawMeasurement MakeHighlightRaw(double baseCode, uint32_t brightBlocks, int highlightCode)
		{
			const uint32_t blocks = 10000;
			LedDrive::RawMeasurement raw{};
			raw.histogram[static_cast<int>(baseCode)] += blocks - brightBlocks;
			raw.histogram[highlightCode] += brightBlocks;
			raw.blocks = blocks;
			raw.sum = static_cast<uint32_t>((baseCode * (blocks - brightBlocks) + highlightCode * brightBlocks) * LedDrive::SUM_SCALE);
			return raw;
		}

		struct ControllerClockStopGuard
		{
			LedDrive::LedDriveModule& mod;
			TestClock& clk;
			double stepMs;
			bool stopped = false;

			void Stop()
			{
				if (stopped)
					return;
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
				mod.Stop();
				done.store(true, std::memory_order_release);
				ticker.join();
			}

			~ControllerClockStopGuard() { Stop(); }
		};

		struct SimpleFrameInputs
		{
			pl_frame image{};
			pl_frame target{};
			pl_render_params params = pl_render_default_params;
			CustomHookChain::TemplateValues templates;
			std::string range = "limited";
			HdrPeakAnalysisCrop::TrustedPicture trusted;
			LedDrive::DynamicDriveFrameInputs in;

			SimpleFrameInputs()
			{
				image.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
				image.color = pl_color_space_bt709;
				target.crop = image.crop;
				target.color = pl_color_space_bt709;
				in.image = &image;
				in.target = &target;
				in.screen = &target;
				in.params = &params;
				in.hookTemplates = &templates;
				in.sourceRange = &range;
				in.displayGamma = 2.2;
				in.nominalSourceRateHz = 60.0;
				in.trustedPicture = &trusted;
				in.sourceSequence = 1;
				in.compensationSlotRuns = true;
				in.measureSlotRuns = true;
			}
		};

		bool HasFallbackId(const FallbackStatus::Registry& reg, const char* id)
		{
			const std::vector<FallbackStatus::Entry> entries = reg.Entries();
			for (size_t i = 0; i < entries.size(); ++i)
				if (entries[i].id == id)
					return true;
			return false;
		}
	}

	TEST_CLASS(Batch5ControllerAndUiTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(F127_AsymptoticReturnToCntr50NeverTooDarkBeyondPointOnePercent)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F127_AsymptoticReturnToCntr50NeverTooDarkBeyondPointOnePercent)
		{
			LedDrive::CntrPairing pairing;
			pairing.Configure(2.2, 74, true, false);
			pairing.Reset(51);

			// Target compensation at 1.0005 (within 0.1% design choice downward return to CNTR 50).
			const double target = 1.0005;
			const int chosen = pairing.NeedCntr(target, 1.0);
			Assert::AreEqual(50, chosen, L"F127: must return to CNTR 50 within 0.1% tolerance");
			Assert::IsTrue(pairing.Light(chosen) / target >= 0.999,
				L"F127: picture must never be too dark by > 0.1%");

			// Negative control 1: above 0.1% tolerance (1.002), NeedCntr must NOT drop to 50.
			Assert::AreEqual(51, pairing.NeedCntr(1.002, 1.0),
				L"Negative control: > 0.1% above unity must still select CNTR 51");

			// Negative control 2: upward anti-chatter threshold (1.02) in Update() must remain untouched.
			pairing.Reset(50);
			Assert::AreEqual(-1, pairing.Update(1.01, 1.0, -1),
				L"Upward 1.02 anti-chatter threshold must not shift");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F137_HdrPqAndHlgHoldPhysicalLedAndGainAtOneAndReleaseOnSdrOrOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F137_HdrPqAndHlgHoldPhysicalLedAndGainAtOneAndReleaseOnSdrOrOff)
		{
			// F137 (fix-answers-4.md:21): HDR output (PQ and HLG) without a measured projector HDR curve
			// must hold BOTH the physical projector LED at ledCeiling AND p.gain at 1.0, and visibly
			// engage "HDR output" — releasing cleanly on SDR or when Dynamic Drive turns off (!frameBlock).
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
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
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.lookahead = false;

			auto module = std::make_shared<LedDrive::LedDriveModule>(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, *module, projector);
			module->SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ *module, clock, 50.0 };

			module->Start();
			Assert::IsTrue(clock.RunUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 5000.0));

			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			static pl_hook s_stubCompHook{};
			CustomHookChain::Loader stubLoader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &s_stubCompHook; },
				[](const pl_hook*& hook) { hook = nullptr; } };
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, stubLoader);
			frame.PublishModule(module);

			SimpleFrameInputs facts;
			OutputSegments::ColourFrame colour;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			// 1. SDR negative control: projector physically dims and gain > 1.5; "HDR output" NOT engaged.
			facts.target.color.transfer = PL_COLOR_TRC_BT_1886;
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(26.0), seq);
				timeMs += 1000.0 / 60.0;
				clock.To(timeMs);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Settle());
			}
			Assert::IsTrue(projector->light < 160, L"SDR negative control: projector must physically dim on dark SDR");
			Assert::IsTrue(colour.compensation.gain > 1.5, L"SDR negative control: gain must compensate dimmed LED");
			Assert::IsFalse(module->HdrHoldActive(), L"SDR negative control: HdrHoldActive must be false");
			Assert::IsFalse(HasFallbackId(fallbacks, "HDR output"), L"SDR negative control: HDR fallback must stay off");

			// 2. HDR PQ output: physical LED jumps and holds at 255, gain == 1.0, "HDR output" engaged.
			facts.target.color.transfer = PL_COLOR_TRC_PQ;
			for (int f = 0; f < 5; ++f)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
				timeMs += 1000.0 / 60.0;
				clock.To(timeMs);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Settle());
			}
			Assert::IsTrue(module->HdrHoldActive(), L"F137 PQ: HdrHoldActive must engage before BeginFrame");
			Assert::AreEqual(255, projector->light, L"F137 PQ: physical projector LED must hold at full ledCeiling (255)");
			Assert::AreEqual(1.0, colour.compensation.gain, 1e-12, L"F137 PQ: compensation gain must be 1.0");
			Assert::IsTrue(HasFallbackId(fallbacks, "HDR output"), L"F137 PQ: 'HDR output' fallback must be engaged");

			// 3. HDR HLG output: also holds physical LED at 255 and gain == 1.0 with fallback engaged.
			facts.target.color.transfer = PL_COLOR_TRC_HLG;
			++seq;
			facts.in.sourceSequence = seq;
			module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
			timeMs += 1000.0 / 60.0;
			clock.To(timeMs);
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			Assert::IsTrue(clock.Settle());
			Assert::IsTrue(module->HdrHoldActive(), L"F137 HLG: HdrHoldActive must stay true");
			Assert::AreEqual(255, projector->light, L"F137 HLG: physical LED must stay at 255");
			Assert::AreEqual(1.0, colour.compensation.gain, 1e-12, L"F137 HLG: compensation gain must stay 1.0");
			Assert::IsTrue(HasFallbackId(fallbacks, "HDR output"), L"F137 HLG: 'HDR output' fallback must stay engaged");

			// 4. Return to SDR: hold and fallback release, dimming resumes.
			facts.target.color.transfer = PL_COLOR_TRC_BT_1886;
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(26.0), seq);
				timeMs += 1000.0 / 60.0;
				clock.To(timeMs);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Settle());
			}
			Assert::IsFalse(module->HdrHoldActive(), L"F137: returning to SDR must release HdrHoldActive");
			Assert::IsFalse(HasFallbackId(fallbacks, "HDR output"), L"F137: returning to SDR must release 'HDR output' fallback");
			Assert::IsTrue(projector->light < 160, L"F137: returning to SDR must resume dimming");

			// 5. Re-engage on PQ, then clear module (!frameBlock early return): fallback must release cleanly.
			facts.target.color.transfer = PL_COLOR_TRC_PQ;
			++seq;
			facts.in.sourceSequence = seq;
			timeMs += 1000.0 / 60.0;
			clock.To(timeMs);
			frame.DecideFrame(facts.in, colour);
			Assert::IsTrue(HasFallbackId(fallbacks, "HDR output"));
			frame.Clear();
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			Assert::IsFalse(HasFallbackId(fallbacks, "HDR output"),
				L"F137: !frameBlock (Dynamic Drive off) must release 'HDR output' fallback and never engage it without a module");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LE02_FallbackPlainTextUsesDynamicDriveName)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LE02_FallbackPlainTextUsesDynamicDriveName)
		{
			const std::string driveText = FallbackPlainText::Sentence("LED drive");
			Assert::IsTrue(driveText.find("Dynamic Drive") != std::string::npos,
				L"LE-02: LED drive sentence must say Dynamic Drive");
			Assert::IsTrue(driveText.find("LED drive") == std::string::npos,
				L"LE-02: LED drive sentence must not say LED drive");

			const std::string connText = FallbackPlainText::Sentence("projector connection");
			Assert::IsTrue(connText.find("Dynamic Drive") != std::string::npos,
				L"LE-02: projector connection sentence must say Dynamic Drive");

			const std::string hdrText = FallbackPlainText::Sentence("HDR output");
			Assert::IsTrue(hdrText.find("Dynamic Drive") != std::string::npos,
				L"F137 / LE-02: HDR output fallback sentence must be registered and say Dynamic Drive");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LE06_ReactiveNoticeFiresWhenLookaheadNeverStartedAndClearsOnWalk)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LE06_ReactiveNoticeFiresWhenLookaheadNeverStartedAndClearsOnWalk)
		{
			// LE-06 + D-S4 + Audit B S8:
			// 1. Wait 1.0 s before raising "look-ahead never started" (eliminates startup false alarm).
			// 2. After 1.0 s without a queue walk, fire "look-ahead never started (reactive)".
			// 3. Once a walk + prediction arrive, switch to "look-ahead over N queued frame(s)".
			// 4. When depth drops to 0 (Low Latency), fire "Low Latency, reactive".
			// 5. Surface LookaheadWarning() on DynamicDriveHost::StatusText() (Ctrl+I status line).
			TestClock clock;
			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.lookahead = true;

			LedDrive::LedDriveModule mod(proj, led, [] { return std::unique_ptr<LedDrive::ISerialPort>(); }, clock);
			mod.SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ mod, clock, 50.0 };
			mod.Start();
			Assert::IsTrue(clock.Settle());

			// D-S4 startup grace window (< 1.0 s): NO false alarm before the first queue walk.
			double timeMs = clock.Ms() + 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 1);
			(void)BeginFrameOn(clock, mod, 1, timeMs, 60.0);
			Assert::IsTrue(mod.LookaheadWarning().empty(),
				L"D-S4 / LE-06: first frame at startup (< 1.0 s) must NOT emit 'look-ahead never started' false alarm");

			timeMs += 500.0;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 2);
			(void)BeginFrameOn(clock, mod, 2, timeMs, 60.0);
			Assert::IsTrue(mod.LookaheadWarning().empty(),
				L"D-S4 / LE-06: 500 ms (< 1.0 s) without walk must still hold off startup false alarm");

			// Past 1.0 s with still no walk: now emits "look-ahead never started (reactive)".
			timeMs += 550.0;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 3);
			(void)BeginFrameOn(clock, mod, 3, timeMs, 60.0);
			const std::string neverStarted = mod.LookaheadWarning();
			Assert::IsTrue(neverStarted.find("never started") != std::string::npos &&
				neverStarted.find("reactive") != std::string::npos,
				L"LE-06: after >= 1.0 s with lastWalkWallMs < 0 must emit 'look-ahead never started (reactive)'");

			// Negative control: once SetLookaheadDepth(3) + a prediction arrive, warning leaves reactive state.
			mod.SetLookaheadDepth(3);
			LedDrive::FrameStats pred = MakeSyntheticFrameStats(40.0, 40);
			pred.sceneKnown = true;
			mod.SubmitPrediction(5, pred);
			timeMs += 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 4);
			(void)BeginFrameOn(clock, mod, 4, timeMs, 60.0);
			const std::string activeWalk = mod.LookaheadWarning();
			Assert::IsTrue(activeWalk.find("look-ahead over 3 queued frame(s)") != std::string::npos,
				L"LE-06 negative control: active walk must report queued frame count (not reactive)");
			Assert::IsTrue(activeWalk.find("reactive") == std::string::npos,
				L"LE-06 negative control: active walk warning must not say reactive");

			// Low Latency transition (depth = 0 after walk started) fires Low Latency reactive notice.
			mod.SetLookaheadDepth(0);
			timeMs += 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 5);
			(void)BeginFrameOn(clock, mod, 5, timeMs, 60.0);
			const std::string lowLatency = mod.LookaheadWarning();
			Assert::IsTrue(lowLatency.find("Low Latency, reactive") != std::string::npos,
				L"LE-06: depth == 0 after walk must report Low Latency reactive");

			stopGuard.Stop();

			// Audit B S8: verify DynamicDriveHost::StatusText() (Ctrl+I status line) surfaces LookaheadWarning().
			{
				char dir[MAX_PATH]{}, file[MAX_PATH]{};
				GetTempPathA(MAX_PATH, dir);
				GetTempFileNameA(dir, "le6", 0, file);
				const std::string cfgPath(file);
				std::ofstream(cfgPath, std::ios::trunc)
					<< "[projector.default]\nprotocol: none\n"
					<< "[led_drive.default]\nenabled: on\nmode: compensate\nlookahead: on\n";
				auto hostCfg = std::make_shared<ConfigFile>();
				Assert::IsTrue(hostCfg->Load(cfgPath));

				std::mutex stateMutex;
				std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
				LedDrive::DynamicDriveShared shared(walkObserver);
				LedDrive::DynamicDriveHost host(stateMutex);
				LedDrive::HostContext ctx;
				ctx.frame = &shared;
				ctx.projectorAllowed = true;
				{
					std::lock_guard<std::mutex> lock(stateMutex);
					host.ApplySnapshot(hostCfg, std::string(), ctx);
				}
				const std::shared_ptr<LedDrive::LedDriveModule> hostMod = host.Module();
				Assert::IsNotNull(hostMod.get());
				hostMod->SetSceneReaderForTesting(NoSceneCuts());
				hostMod->SetLookaheadDepth(0);
				hostMod->SubmitMeasurement(MakeUniformRaw(40.0), 1);
				(void)hostMod->BeginFrame(1, 60.0);
				const std::string statusLow = host.StatusText();
				Assert::IsTrue(statusLow.find("Low Latency, reactive") != std::string::npos,
					L"Audit B S8: DynamicDriveHost::StatusText() must surface Low Latency reactive LookaheadWarning()");

				hostMod->SetLookaheadDepth(4);
				LedDrive::FrameStats p4 = MakeSyntheticFrameStats(40.0, 40);
				p4.sceneKnown = true;
				hostMod->SubmitPrediction(3, p4);
				hostMod->SubmitMeasurement(MakeUniformRaw(40.0), 2);
				(void)hostMod->BeginFrame(2, 60.0);
				const std::string statusWalk = host.StatusText();
				Assert::IsTrue(statusWalk.find("look-ahead over 4 queued frame(s)") != std::string::npos,
					L"Audit B S8: DynamicDriveHost::StatusText() must update when look-ahead walk becomes active");

				host.StopForShutdown(ctx);
				shared.Clear();
				DeleteFileA(cfgPath.c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_HostIdleRestoreRepaintsNeutralBeforeRaisingLightAndMenusDoNotResetTimer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_HostIdleRestoreRepaintsNeutralBeforeRaisingLightAndMenusDoNotResetTimer)
		{
			// Must-Fix #7 (F131):
			// 1. Menu / pause redraws (nonVideoRedraw = true) must NOT reset the idle timer and must
			//    preserve the paused picture's compensation gain before the idle timeout expires.
			// 2. When led_idle_restore_s fires with NO new video frames, the module requests one host
			//    repaint marked non-video WITHOUT raising projector light yet (zero flash!).
			// 3. The neutral non-video redraw emits gain = 1.0, and ONLY AFTER it is shown
			//    (CollectMeasurements / NotifyNeutralRedrawShown) does the projector light raise.
			// 4. On video resume when restoreLevel < ledCeiling (preVpLight = 120 < 255), the first
			//    resumed video frame uses its real needed gain (~2.125), NOT forced gain = 1.0!
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 120; // pre-VP light < ceiling (255) to verify resume uses real gain (not forced 1.0)
			projector->contrast = 50;
			TestClock clock;
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 0;
			proj.ledSettleMs = 0;
			proj.minCommandGapMs = 0;
			proj.maxLevelsPerCommand = 0;

			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.adaptiveGamma = true;
			led.ledCeiling = 255;
			led.ledFloor = 60;
			led.ledFloorReactive = 60;
			// Match LedDriveCompensateTests::Compensate(): the built-in curve floors at 100 for APL <= 20,
			// which would clamp non-black APL 20 at 100 instead of dimming below 100.
			led.curve = { { 0, 60 }, { 20, 60 }, { 40, 200 }, { 70, 230 }, { 100, 255 }, { 255, 255 } };
			led.maxCutDip = 0.0;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.lookahead = false;
			led.idleRestoreS = 1;
			led.tickMs = 100;

			auto module = std::make_shared<LedDrive::LedDriveModule>(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, *module, projector);
			module->SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ *module, clock, 50.0 };

			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			static pl_hook s_stubCompHook{};
			CustomHookChain::Loader stubLoader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &s_stubCompHook; },
				[](const pl_hook*& hook) { hook = nullptr; } };
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, stubLoader);
			frame.PublishModule(module);

			// Host repaint callback captures exact projector light AT the moment repaint is requested.
			std::atomic<int> repaintRequests{ 0 };
			std::atomic<int> lightAtRepaintRequest{ -1 };
			module->SetIdleRepaintCallback([&]
			{
				lightAtRepaintRequest.store(projector->light, std::memory_order_release);
				repaintRequests.fetch_add(1, std::memory_order_acq_rel);
			});

			module->Start();
			Assert::IsTrue(clock.RunUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 5000.0));

			SimpleFrameInputs facts;
			OutputSegments::ColourFrame colour;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			// 1. Play dark SDR video frames long enough for the 100 ms tick loop to settle:
			//    projector dims below 100 and gain rises above 2.0 (keep tickMs = 100, idleRestoreS = 1).
			for (int f = 0; f < 30; ++f)
			{
				++seq;
				facts.in.sourceSequence = seq;
				facts.in.nonVideoRedraw = false;
				module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
				timeMs += 1000.0 / 60.0;
				clock.To(timeMs);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				frame.CollectMeasurements();
				Assert::IsTrue(clock.Settle());
			}
			const int dimmedLight = projector->light;
			const double settledGain = colour.compensation.gain;
			{
				const std::wstring lightMsg =
					L"F131 precondition: projector must dim (< 100) before pause; actual dimmedLight=" +
					std::to_wstring(dimmedLight) + L", gain=" + std::to_wstring(settledGain);
				Assert::IsTrue(dimmedLight < 100, lightMsg.c_str());
				const std::wstring gainMsg =
					L"F131 precondition: gain must be > 2.0 before pause; actual dimmedLight=" +
					std::to_wstring(dimmedLight) + L", gain=" + std::to_wstring(settledGain);
				Assert::IsTrue(settledGain > 2.0, gainMsg.c_str());
			}

			// 2. Pause (NO new video frames). Trigger menu redraws at +400 ms and +700 ms.
			Assert::IsTrue(clock.Run(400.0, 50.0));
			facts.in.nonVideoRedraw = true;
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			frame.CollectMeasurements();
			Assert::IsTrue(colour.compensation.gain > 2.0,
				L"F131: menu redraw before 1 s idle timeout must keep paused compensation gain");
			Assert::AreEqual(0, repaintRequests.load(),
				L"F131 negative control: idle repaint must not fire before idleRestoreS elapses");

			Assert::IsTrue(clock.Run(300.0, 50.0)); // +700 ms since last real video frame
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			frame.CollectMeasurements();
			Assert::IsTrue(colour.compensation.gain > 2.0,
				L"F131: second menu redraw before idle timeout must still keep compensation gain");
			Assert::AreEqual(0, repaintRequests.load(),
				L"F131 negative control: still < 1.0 s since last video frame");

			// 3. Advance another 450 ms (+1150 ms since last real video frame, only 450 ms since last menu redraw).
			//    Idle timeout MUST fire (proving menu redraws did NOT reset the idle timer), and MUST NOT
			//    raise projector light until the neutral non-video redraw is shown!
			Assert::IsTrue(clock.Run(450.0, 50.0));
			Assert::AreEqual(1, repaintRequests.load(),
				L"F131: menu redraws must NOT reset the idle timer; idle repaint callback must fire at 1 s");
			Assert::AreEqual(dimmedLight, lightAtRepaintRequest.load(),
				L"F131: projector light must STILL be dimmed when neutral repaint is requested (no flash!)");
			Assert::AreEqual(dimmedLight, projector->light,
				L"F131: projector light must NOT raise before the neutral non-video frame is shown");
			Assert::IsTrue(module->IdleRestoreAwaitingNeutralRedraw(),
				L"F131: module must await neutral non-video redraw presentation");

			// 4. Host performs the requested neutral non-video repaint (still NO new video frames!).
			facts.in.nonVideoRedraw = true;
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(1.0, colour.compensation.gain, 1e-12,
				L"F131: idle-restore neutral non-video redraw must emit gain == 1.0");
			Assert::AreEqual(dimmedLight, projector->light,
				L"F131: projector light must STILL be dimmed during neutral render before present/submit");

			// Neutral frame presented (CollectMeasurements / NotifyNeutralRedrawShown): NOW projector light raises!
			frame.CollectMeasurements();
			Assert::IsTrue(clock.RunUntil([&] { return projector->light == 120; }, 2000.0, 20.0),
				L"F131: projector light must raise to restore level (120) strictly AFTER neutral non-video frame is shown");
			Assert::IsFalse(module->IdleRestoreAwaitingNeutralRedraw(),
				L"F131: awaiting-neutral-redraw latch must clear once presented");

			// 5. Video resumes: first resumed video frame must use its REAL needed gain for level 120 (~2.125),
			//    NOT a forced gain = 1.0 dark flash!
			++seq;
			facts.in.sourceSequence = seq;
			facts.in.nonVideoRedraw = false;
			timeMs = clock.Ms() + 1000.0 / 60.0;
			clock.To(timeMs);
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			Assert::IsTrue(colour.compensation.gain > 1.8,
				L"F131: first resumed video frame with restored level 120 < ceiling 255 must use real gain (~2.125), not forced 1.0");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_NeutralRepaintFailureRetriesThenRaisesLight)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_NeutralRepaintFailureRetriesThenRaisesLight)
		{
			// S1 (F131): if the neutral repaint fails / is never shown (minimised, swap chain refuses,
			// device lost), the module retries requesting repaint once after 2 control-loop ticks and
			// then raises projector light anyway so the projector never stays dim forever.
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 120;
			projector->contrast = 50;
			TestClock clock;
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 0;
			proj.ledSettleMs = 0;
			proj.minCommandGapMs = 0;
			proj.maxLevelsPerCommand = 0;

			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.adaptiveGamma = true;
			led.ledCeiling = 255;
			led.ledFloor = 60;
			led.ledFloorReactive = 60;
			// Match LedDriveCompensateTests::Compensate(): the built-in curve floors at 100 for APL <= 20,
			// which would clamp non-black APL 20 at 100 instead of dimming below 100.
			led.curve = { { 0, 60 }, { 20, 60 }, { 40, 200 }, { 70, 230 }, { 100, 255 }, { 255, 255 } };
			led.maxCutDip = 0.0;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.lookahead = false;
			led.idleRestoreS = 1;
			led.tickMs = 100;

			auto module = std::make_shared<LedDrive::LedDriveModule>(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, *module, projector);
			module->SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ *module, clock, 50.0 };

			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			static pl_hook s_stubCompHook{};
			CustomHookChain::Loader stubLoader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &s_stubCompHook; },
				[](const pl_hook*& hook) { hook = nullptr; } };
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, stubLoader);
			frame.PublishModule(module);

			std::atomic<int> repaintRequests{ 0 };
			module->SetIdleRepaintCallback([&]
			{
				repaintRequests.fetch_add(1, std::memory_order_acq_rel);
				// Intentionally do NOT call NotifyNeutralRedrawShown() to simulate failed repaint.
			});

			// Capture DebugLog lines to verify the retry-exhaustion fallback log line is visibly emitted.
			static std::mutex s_logMu;
			static std::vector<std::string> s_logLines;
			{
				std::lock_guard<std::mutex> lk(s_logMu);
				s_logLines.clear();
			}
			struct ScopedExternalLogSink
			{
				ScopedExternalLogSink()
				{
					DebugLog::SetExternalSink([](const char* msg) {
						if (!msg) return;
						std::lock_guard<std::mutex> lk(s_logMu);
						s_logLines.emplace_back(msg);
					});
				}
				~ScopedExternalLogSink() { DebugLog::SetExternalSink(nullptr); }
			} logGuard;

			module->Start();
			Assert::IsTrue(clock.RunUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 5000.0));

			SimpleFrameInputs facts;
			OutputSegments::ColourFrame colour;
			double timeMs = clock.Ms();
			for (uint64_t s = 1; s <= 30; ++s)
			{
				facts.in.sourceSequence = s;
				facts.in.nonVideoRedraw = false;
				module->SubmitMeasurement(MakeUniformRaw(20.0), s);
				timeMs += 1000.0 / 60.0;
				clock.To(timeMs);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				frame.CollectMeasurements();
				Assert::IsTrue(clock.Settle());
			}
			const int dimmedLight = projector->light;
			Assert::IsTrue(dimmedLight < 100,
				(L"F131 S1 precondition: projector must dim (< 100); actual=" + std::to_wstring(dimmedLight)).c_str());

			// Initial request at ~1 s: still dimmed and awaiting neutral repaint.
			Assert::IsTrue(clock.RunUntil([&] { return repaintRequests.load() == 1; }, 1500.0, 50.0),
				L"F131 S1: initial neutral repaint request must fire at idleRestoreS");
			Assert::AreEqual(dimmedLight, projector->light,
				L"F131 S1: projector must stay dimmed while awaiting first repaint");
			Assert::IsTrue(module->IdleRestoreAwaitingNeutralRedraw(),
				L"F131 S1: awaiting flag must be set after initial request");

			// After 2 ticks (200 ms) without confirmation: retry fires (attempt 2).
			Assert::IsTrue(clock.RunUntil([&] { return repaintRequests.load() == 2; }, 500.0, 50.0),
				L"F131 S1: failed neutral repaint must retry after 2 control-loop ticks");
			Assert::AreEqual(dimmedLight, projector->light,
				L"F131 S1: projector must still be dimmed immediately upon retry request");

			// After another 2 ticks (200 ms) with retry also unshown: raise light to 120 anyway!
			Assert::IsTrue(clock.RunUntil([&] { return projector->light == 120; }, 1000.0, 50.0),
				L"F131 S1: projector must raise light to restore level (120) after retry fails (never stuck dim)");
			Assert::IsFalse(module->IdleRestoreAwaitingNeutralRedraw(),
				L"F131 S1: awaiting flag must clear after fallback light raise");
			Assert::AreEqual(2, repaintRequests.load(),
				L"F131 S1: repaint must stop retrying once fallback raises the light");

			bool sawExhaustedLog = false;
			{
				std::lock_guard<std::mutex> lk(s_logMu);
				for (const std::string& line : s_logLines)
				{
					if (line.find("neutral idle repaint not shown after 2 attempt(s); raising LED to 120, CNTR 50 anyway") != std::string::npos)
					{
						sawExhaustedLog = true;
						break;
					}
				}
			}
			Assert::IsTrue(sawExhaustedLog,
				L"F131 S1: retry exhaustion must emit visible fallback log line naming 2 attempt(s) and LED 120");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AuditCS1_ActivePictureFromStatsReleasesOldBarsOnFullFrameAndHoldsDark)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AuditCS1_ActivePictureFromStatsReleasesOldBarsOnFullFrameAndHoldsDark)
		{
			// B4 (Audit C S1 / M3): test through real StatsAccumulator -> ActivePictureFromStats ->
			// ActiveRectSettler (no synthetic valid=true full-frame bypass!).
			namespace SS = VpUnit::SourceStats;
			constexpr int kW = 320;
			constexpr int kH = 180;
			constexpr uint32_t kHW = kW / 2; // 160
			constexpr uint32_t kHH = kH / 2; // 90

			auto makeRecord = [&](auto pixelFn) -> SS::Record {
				std::vector<uint16_t> half(size_t(kHW) * size_t(kHH));
				for (uint32_t y = 0; y < kHH; ++y)
					for (uint32_t x = 0; x < kHW; ++x)
						half[size_t(y) * kHW + x] = static_cast<uint16_t>(pixelFn(x, y));
				SS::Record rec{};
				Assert::IsTrue(SS::ComputeRecord(half.data(), kHW, kHH,
					reinterpret_cast<uint8_t*>(&rec), sizeof(rec)));
				return rec;
			};

			// 2.39:1 letterbox: uniform dark bars (8-bit code 16) + bright picture (code 180).
			const SS::Record scopeRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				(void)x;
				return (y < 12u || y >= 78u) ? (16u * 256u) : (180u * 256u);
			});
			// Unreadable all-black frame.
			const SS::Record blackRec = makeRecord([](uint32_t, uint32_t) -> uint32_t { return 0u; });
			// Unreadable very dark low-contrast frame (p99 - p01 = 2 eight-bit codes <= 8).
			const SS::Record darkLowContrastRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				return ((x + y) % 2u == 0u) ? (10u * 256u) : (12u * 256u);
			});
			// Small bright title card on uniform dark bars (< 50% active area).
			const SS::Record titleCardRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				const bool inCard = (x >= 55u && x < 105u && y >= 32u && y < 58u);
				return inCard ? (200u * 256u) : (16u * 256u);
			});
			// Readable full 16:9 picture with content reaching every edge (no black bars).
			const SS::Record full16x9Rec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				return (64u + ((x * 3u + y * 5u) % 140u)) * 256u;
			});

			const SS::ValidatedActivePicture scopePic = SS::ActivePictureFromStats(scopeRec, kW, kH);
			Assert::IsTrue(scopePic.valid && !scopePic.readableNoBars && scopePic.top > 0 && scopePic.bottom < kH,
				L"B4 precondition: 2.39:1 letterbox stats must report valid cropped bars");

			const SS::ValidatedActivePicture blackPic = SS::ActivePictureFromStats(blackRec, kW, kH);
			Assert::IsFalse(blackPic.valid, L"B4: all-black frame must not report cropped bars");
			Assert::IsFalse(blackPic.readableNoBars, L"B4: all-black frame must be unreadable (hold old bars)");

			const SS::ValidatedActivePicture darkPic = SS::ActivePictureFromStats(darkLowContrastRec, kW, kH);
			Assert::IsFalse(darkPic.valid, L"B4: low-contrast dark frame must not report cropped bars");
			Assert::IsFalse(darkPic.readableNoBars, L"B4: low-contrast dark frame must be unreadable (hold old bars)");

			const SS::ValidatedActivePicture cardPic = SS::ActivePictureFromStats(titleCardRec, kW, kH);
			Assert::IsFalse(cardPic.valid, L"B4: small title card must not report cropped bars");
			Assert::IsFalse(cardPic.readableNoBars, L"B4: small title card on uniform dark bars must hold old bars");

			const SS::ValidatedActivePicture fullPic = SS::ActivePictureFromStats(full16x9Rec, kW, kH);
			Assert::IsFalse(fullPic.valid, L"B4: full 16:9 frame has no bars (valid stays false for bar-crop callers)");
			Assert::IsTrue(fullPic.readableNoBars, L"B4: full 16:9 frame must be flagged readableNoBars");

			SS::ActiveRectSettler settler;
			auto feed = [&](const SS::ValidatedActivePicture& pic, bool cut) {
				return settler.Update(pic.valid, pic.left, pic.top, pic.right, pic.bottom,
					kW, kH, cut, false, pic.readableNoBars);
			};

			// Settle 2.39:1 scope bars over 3 frames.
			SS::ValidatedActivePicture r{};
			for (int i = 0; i < 3; ++i)
				r = feed(scopePic, false);
			Assert::IsTrue(r.valid && r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: 3 scope frames settle 2.39:1 bars");

			// Negative control: unreadable / dark / title-card frames MUST hold old 2.39:1 bars.
			r = feed(blackPic, false);
			Assert::IsTrue(r.valid && r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: all-black unreadable frame must hold old bars");
			r = feed(darkPic, false);
			Assert::IsTrue(r.valid && r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: dark low-contrast frame must hold old bars");
			r = feed(cardPic, false);
			Assert::IsTrue(r.valid && r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: small lit title card on uniform bars must hold old bars");

			// Full 16:9 without cut: holds on frames 1 & 2, releases on frame 3.
			r = feed(fullPic, false);
			Assert::IsTrue(r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: readable full frame 1 without cut must hold old bars");
			r = feed(fullPic, false);
			Assert::IsTrue(r.top == scopePic.top && r.bottom == scopePic.bottom,
				L"B4: readable full frame 2 without cut must hold old bars");
			r = feed(fullPic, false);
			Assert::IsTrue(r.valid && r.left == 0 && r.top == 0 && r.right == kW && r.bottom == kH,
				L"B4: readable full frame 3 without cut must release old bars to full raster");

			// Re-settle 2.39:1 bars, then confirmed scene cut to full 16:9 releases IMMEDIATELY.
			r = feed(scopePic, true);
			Assert::IsTrue(r.valid && r.top == scopePic.top && r.bottom == scopePic.bottom);
			r = feed(fullPic, true);
			Assert::IsTrue(r.valid && r.left == 0 && r.top == 0 && r.right == kW && r.bottom == kH,
				L"B4: confirmed scene cut to readable full frame must release old bars immediately");

			// Host-adapter path check via DynamicDriveFrame::DecideFrame.
			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, led);
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});
			frame.PublishModule(mod);

			SimpleFrameInputs facts;
			facts.trusted.rasterWidth = kW;
			facts.trusted.rasterHeight = kH;
			facts.trusted.available = true;
			facts.trusted.left = scopePic.left;
			facts.trusted.top = scopePic.top;
			facts.trusted.right = scopePic.right;
			facts.trusted.bottom = scopePic.bottom;
			OutputSegments::ColourFrame colour;
			for (uint64_t s = 1; s <= 3; ++s)
			{
				facts.in.sourceSequence = s;
				facts.in.sceneCut = false;
				facts.in.readableNoBars = false;
				frame.DecideFrame(facts.in, colour);
			}
			Assert::AreEqual(scopePic.top, frame.SettledActivePicture().top);

			// Unreadable frame holds bars.
			facts.trusted.available = false;
			facts.in.sourceSequence = 4;
			facts.in.readableNoBars = blackPic.readableNoBars;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(scopePic.top, frame.SettledActivePicture().top);

			// Full readable frame WITHOUT cut (feeding fullPic.readableNoBars directly from ActivePictureFromStats):
			// holds on frames 1 & 2, releases on frame 3.
			facts.trusted.available = fullPic.valid;
			facts.in.sceneCut = false;
			facts.in.readableNoBars = fullPic.readableNoBars;
			facts.in.sourceSequence = 5;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(scopePic.top, frame.SettledActivePicture().top,
				L"B4 DynamicDriveFrame: readable full frame 1 without cut must hold old bars");
			facts.in.sourceSequence = 6;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(scopePic.top, frame.SettledActivePicture().top,
				L"B4 DynamicDriveFrame: readable full frame 2 without cut must hold old bars");
			facts.in.sourceSequence = 7;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(0, frame.SettledActivePicture().top,
				L"B4 DynamicDriveFrame: readable full frame 3 without cut must release old bars");
			Assert::AreEqual(kH, frame.SettledActivePicture().bottom,
				L"B4 DynamicDriveFrame: readable full frame 3 without cut must restore full bottom");

			// Re-settle 2.39:1 bars, then full readable frame on scene cut releases bars immediately in DynamicDriveFrame.
			facts.trusted.available = scopePic.valid;
			facts.trusted.left = scopePic.left;
			facts.trusted.top = scopePic.top;
			facts.trusted.right = scopePic.right;
			facts.trusted.bottom = scopePic.bottom;
			facts.in.sceneCut = true;
			facts.in.readableNoBars = scopePic.readableNoBars;
			facts.in.sourceSequence = 8;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(scopePic.top, frame.SettledActivePicture().top,
				L"B4 DynamicDriveFrame: scene cut back to 2.39:1 must re-settle bars");

			facts.trusted.available = fullPic.valid;
			facts.in.sourceSequence = 9;
			facts.in.sceneCut = true;
			facts.in.readableNoBars = fullPic.readableNoBars;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(0, frame.SettledActivePicture().top);
			Assert::AreEqual(kH, frame.SettledActivePicture().bottom);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F137_ScriptModeHdrHoldSendsCeilingAndCntr50OnceThenNothingUntilRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F137_ScriptModeHdrHoldSendsCeilingAndCntr50OnceThenNothingUntilRelease)
		{
			// D-S1 (F137 Script mode): the Script thread is the single owner of serial commands.
			// When HDR hold engages, Script mode sends ceiling light (LPW1 255) and CNTR 50 ONCE,
			// then sends NOTHING else until HDR hold releases (returning to SDR resumes dimming).
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 255;
			projector->contrast = 50;
			TestClock clock;

			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 0;
			proj.ledSettleMs = 0;
			proj.cntrLatencyMs = 0;
			proj.cntrSettleMs = 0;
			proj.minCommandGapMs = 0;
			proj.maxLevelsPerCommand = 0;

			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Script;
			led.scriptPacing = false;
			led.scriptLookahead = false;
			led.tickMs = 100;
			led.ledCeiling = 255;
			led.ledFloor = 60;
			led.ledFloorReactive = 60;

			auto module = std::make_shared<LedDrive::LedDriveModule>(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, *module, projector);
			module->SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ *module, clock, 50.0 };

			module->Start();
			Assert::IsTrue(clock.RunUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 5000.0));

			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			static pl_hook s_stubCompHook{};
			CustomHookChain::Loader stubLoader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &s_stubCompHook; },
				[](const pl_hook*& hook) { hook = nullptr; } };
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, stubLoader);
			frame.PublishModule(module);

			SimpleFrameInputs facts;
			OutputSegments::ColourFrame colour;
			uint64_t seq = 0;

			// 1. SDR dark scene: Script thread dims light < 200 and raises CNTR > 50.
			facts.target.color.transfer = PL_COLOR_TRC_BT_1886;
			for (int i = 0; i < 15 && !(projector->light < 200 && projector->contrast > 50); ++i)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Run(350.0, 50.0));
			}
			Assert::IsTrue(projector->light < 200 && projector->contrast > 50,
				L"D-S1 precondition: Script mode must dim light and raise CNTR > 50 on dark SDR");

			// 2. Engage HDR PQ: Script thread sends LPW1 255 and CNTR 50 once, then NOTHING else.
			facts.target.color.transfer = PL_COLOR_TRC_PQ;
			++seq;
			facts.in.sourceSequence = seq;
			module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
			colour = OutputSegments::ColourFrame{};
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(1.0, colour.compensation.gain, 1e-12, L"D-S1: HDR hold gain must be 1.0");
			Assert::IsTrue(HasFallbackId(fallbacks, "HDR output"), L"D-S1: 'HDR output' fallback must engage");
			Assert::IsTrue(clock.RunUntil([&] { return projector->light == 255 && projector->contrast == 50; }, 3000.0, 50.0),
				L"D-S1: Script thread must send ceiling light (255) and CNTR 50 when hdrHold engages");

			const size_t writesAfterHold = projector->Writes().size();
			// Feed multiple dark HDR frames over > 1 s: ZERO additional commands may be written!
			for (int i = 0; i < 6; ++i)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Run(250.0, 50.0));
			}
			Assert::AreEqual(writesAfterHold, projector->Writes().size(),
				L"D-S1: Script thread must send ZERO commands while hdrHold stays engaged");
			Assert::AreEqual(255, projector->light, L"D-S1: light must remain held at ceiling 255");
			Assert::AreEqual(50, projector->contrast, L"D-S1: contrast must remain held at CNTR 50");

			// 3. Release back to SDR: fallback clears and Script mode resumes dimming.
			facts.target.color.transfer = PL_COLOR_TRC_BT_1886;
			for (int i = 0; i < 15 && projector->light >= 200; ++i)
			{
				++seq;
				facts.in.sourceSequence = seq;
				module->SubmitMeasurement(MakeUniformRaw(20.0), seq);
				colour = OutputSegments::ColourFrame{};
				frame.DecideFrame(facts.in, colour);
				Assert::IsTrue(clock.Run(350.0, 50.0));
			}
			Assert::IsFalse(HasFallbackId(fallbacks, "HDR output"), L"D-S1: SDR return must release HDR fallback");
			Assert::IsTrue(projector->light < 200, L"D-S1: Script mode must resume dimming after HDR hold releases");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F138_OrdinaryDefaultFadeAllowsDownwardContrastAndTracksHeldGain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F138_OrdinaryDefaultFadeAllowsDownwardContrastAndTracksHeldGain)
		{
			// D-S2 (F138 at defaults: ftbCustomDim == Off):
			// During an ordinary fade-to-black hold (out.holdGain == true, CustomDimEngaged() == false),
			// CNTR assist must step DOWN toward 50 as highlights disappear ("never above need") without
			// pumping upward, AND heldGain must track contrastModel so contrastModel * gain stays steady.
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 255;
			projector->contrast = 50;
			TestClock clock;

			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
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
			led.ledFloorBlack = 40;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.highlightPersistMs = 0;
			led.highlightReleaseMs = 1;
			led.cntrAssist = true;
			led.cntrAssistMax = 62;
			led.ftbCustomDim = LedDrive::FtbCustomDim::Off; // DEFAULT: ordinary fade, NO custom dim!
			led.lookahead = false;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			SceneVerdicts verdicts;
			for (uint64_t s = 15; s <= 35; ++s)
				verdicts.Fade(s);
			module.SetSceneVerdictReaderForTesting(verdicts.VerdictReader());
			ControllerClockStopGuard stopGuard{ module, clock, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			double timeMs = clock.Ms();
			uint64_t seq = 0;
			// 1. Dark scene with sustained highlights drives LED down and raises CNTR assist > 50.
			for (int f = 0; f < 14; ++f)
			{
				++seq;
				module.SubmitMeasurement(MakeHighlightRaw(24.0, 200, 225), seq);
				timeMs += 1000.0 / 60.0;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			const int peakCntr = module.AssistContrast();
			Assert::IsTrue(peakCntr > 50,
				L"D-S2 precondition: CNTR assist must rise above 50 on dark scene with highlights");

			// 2. Ordinary fade-to-black (ftbCustomDim == Off): highlights fade away; CNTR must descend to 50
			//    and contrastModel * heldGain must stay continuous across the descent.
			double entryProduct = 0.0;
			bool enteredFade = false;
			int maxCntrDuringFade = peakCntr;
			for (int f = 0; f < 16; ++f)
			{
				++seq;
				const double baseCode = (std::max)(16.0, 22.0 - static_cast<double>(f) * 1.0);
				const int hiCode = (std::max)(16, 200 - f * 25);
				module.SubmitMeasurement(f < 2 ? MakeHighlightRaw(baseCode, 200, hiCode) : MakeUniformRaw(baseCode), seq);
				timeMs += 1000.0 / 60.0;
				const LedDrive::CompensationGain g = BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
				Assert::IsFalse(module.CustomDimEngaged(),
					L"D-S2 precondition: ordinary default fade must NOT engage custom dim");
				maxCntrDuringFade = (std::max)(maxCntrDuringFade, module.AssistContrast());
				const double product = module.ModelledContrastLight() * g.gain;
				if (f == 0)
					continue; // frame 0 enters the fade from highlight peak; hold latches from frame 1 onward
				if (!enteredFade)
				{
					entryProduct = product;
					enteredFade = true;
				}
				else
				{
					Assert::AreEqual(entryProduct, product, 1e-3,
						L"D-S2: contrastModel * heldGain must remain continuous when CNTR steps down during ordinary fade");
				}
			}
			Assert::IsTrue(maxCntrDuringFade <= peakCntr,
				L"D-S2: contrast must never pump upward during ordinary fade hold");
			Assert::AreEqual(50, module.AssistContrast(),
				L"D-S2: ordinary default fade hold must allow downward-only CNTR steps all the way to 50");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F133_RepeatDrawDoesNotDropPendingFadeHold)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F133_RepeatDrawDoesNotDropPendingFadeHold)
		{
			// D-S3 (F133): cadence / pause repeat draws of the same sourceSequence must NOT clear
			// the fade hold (gain stays held across repeats even as the LED continues ramping down).
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 255;
			projector->contrast = 50;
			TestClock clock;

			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 0;
			proj.ledSettleMs = 0;
			proj.minCommandGapMs = 0;
			proj.maxLevelsPerCommand = 0;

			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.adaptiveGamma = true;
			led.ledCeiling = 255;
			led.ledFloor = 80;
			led.ledFloorReactive = 80;
			led.ledFloorBlack = 40;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 600.0;
			led.rateDown = 600.0;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.lookahead = false;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			SceneVerdicts verdicts;
			verdicts.Fade(11);
			verdicts.Fade(12);
			module.SetSceneVerdictReaderForTesting(verdicts.VerdictReader());
			ControllerClockStopGuard stopGuard{ module, clock, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			double timeMs = clock.Ms();
			// Warm up at mid-bright APL so LED is well above ledFloorBlack.
			for (uint64_t s = 1; s <= 10; ++s)
			{
				module.SubmitMeasurement(MakeUniformRaw(60.0), s);
				timeMs += 1000.0 / 60.0;
				(void)BeginFrameOn(clock, module, s, timeMs, 24.0);
				Assert::IsTrue(clock.Settle());
			}
			// Fade step 1 (seq 11 -> seq 12, darkening APL 50 -> 30).
			module.SubmitMeasurement(MakeUniformRaw(50.0), 11);
			timeMs += 1000.0 / 60.0;
			(void)BeginFrameOn(clock, module, 11, timeMs, 24.0);
			Assert::IsTrue(clock.Settle());

			module.SubmitMeasurement(MakeUniformRaw(30.0), 12);
			timeMs += 1000.0 / 60.0;
			const LedDrive::CompensationGain fadeDraw0 = BeginFrameOn(clock, module, 12, timeMs, 24.0);
			Assert::IsTrue(clock.Settle());
			const double ledAtDraw0 = module.ModelledLight();

			// Two cadence/pause repeat draws of seq = 12 (same sourceSequence, no new SubmitMeasurement):
			// gain MUST remain held at fadeDraw0.gain (must NOT drop the fade hold and follow led down).
			timeMs += 1000.0 / 60.0;
			const LedDrive::CompensationGain fadeRepeat1 = BeginFrameOn(clock, module, 12, timeMs, 24.0);
			Assert::IsTrue(clock.Settle());
			timeMs += 1000.0 / 60.0;
			const LedDrive::CompensationGain fadeRepeat2 = BeginFrameOn(clock, module, 12, timeMs, 24.0);
			Assert::IsTrue(clock.Settle());

			Assert::IsTrue(module.ModelledLight() < ledAtDraw0,
				L"F133 precondition: LED must keep ramping down during fade so an unheld gain would rise");
			Assert::AreEqual(fadeDraw0.gain, fadeRepeat1.gain, 1e-6,
				L"F133: first cadence/pause repeat draw must preserve held fade gain");
			Assert::AreEqual(fadeDraw0.gain, fadeRepeat2.gain, 1e-6,
				L"F133: second cadence/pause repeat draw must preserve held fade gain");

			// Negative control: once a NEW non-fading source frame (seq 13) arrives, the hold releases
			// and gain rises to match the lower modelled LED level.
			module.SubmitMeasurement(MakeUniformRaw(30.0), 13);
			timeMs += 1000.0 / 60.0;
			const LedDrive::CompensationGain afterFade = BeginFrameOn(clock, module, 13, timeMs, 24.0);
			Assert::IsTrue(clock.Settle());
			Assert::IsTrue(afterFade.gain > fadeDraw0.gain + 0.05,
				L"F133 negative control: a new non-fading source frame must release the fade hold");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AuditCS1_ActiveRectSettlerHoldsThroughDarkGlitchAndSwitchesOnCutOrSteadyChange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AuditCS1_ActiveRectSettlerHoldsThroughDarkGlitchAndSwitchesOnCutOrSteadyChange)
		{
			// Audit C S1: ActiveRectSettler requires 3 consecutive agreeing frames (within +/-4 px) or
			// an immediate confirmed scene cut to switch active rect, and holds the last valid rect
			// through unreadable/dark frames so dark night scenes never pump projector light.
			VpUnit::SourceStats::ActiveRectSettler settler;
			const int W = 1920, H = 1080;

			// 1. Cold start: 1 or 2 frames of 2.39:1 scope bars do NOT settle yet; 3rd agreeing frame settles.
			auto r = settler.Update(true, 0, 140, 1920, 940, W, H, false);
			Assert::IsFalse(r.valid, L"Audit C S1: 1 frame must not settle on cold start without cut");
			r = settler.Update(true, 0, 142, 1920, 938, W, H, false); // within +-4 px tolerance
			Assert::IsFalse(r.valid, L"Audit C S1: 2 frames must not settle yet");
			r = settler.Update(true, 0, 140, 1920, 940, W, H, false);
			Assert::IsTrue(r.valid && r.top == 140 && r.bottom == 940,
				L"Audit C S1: 3 consecutive agreeing frames must settle scope active rect");

			// 2. 1-frame (and 2-frame) dark night glitch reporting deeper bars must NOT move settled rect!
			r = settler.Update(true, 0, 280, 1920, 800, W, H, false);
			Assert::IsTrue(r.valid && r.top == 140 && r.bottom == 940,
				L"Audit C S1: 1-frame dark night glitch must NOT move settled measurement rect");
			r = settler.Update(true, 0, 280, 1920, 800, W, H, false);
			Assert::IsTrue(r.valid && r.top == 140 && r.bottom == 940,
				L"Audit C S1: 2-frame dark night glitch must NOT move settled measurement rect");

			// 3. Unreadable / all-dark frames (candidateValid == false) must HOLD last valid rect!
			r = settler.Update(false, 0, 0, 0, 0, W, H, false);
			Assert::IsTrue(r.valid && r.top == 140 && r.bottom == 940,
				L"Audit C S1: unreadable/dark frame must hold last valid settled rect");

			// 4. Confirmed scene cut to full 16:9 switches IMMEDIATELY on the cut frame.
			r = settler.Update(true, 0, 0, 1920, 1080, W, H, true);
			Assert::IsTrue(r.valid && r.top == 0 && r.bottom == 1080,
				L"Audit C S1: confirmed scene cut must switch settled rect immediately");

			// 5. Steady 3-frame aspect change WITHOUT cut flag to 4:3 pillarbox switches on frame 3.
			r = settler.Update(true, 240, 0, 1680, 1080, W, H, false);
			Assert::AreEqual(0, r.left, L"Audit C S1: steady change frame 1 holds prior rect");
			r = settler.Update(true, 240, 0, 1680, 1080, W, H, false);
			Assert::AreEqual(0, r.left, L"Audit C S1: steady change frame 2 holds prior rect");
			r = settler.Update(true, 240, 0, 1680, 1080, W, H, false);
			Assert::IsTrue(r.valid && r.left == 240 && r.right == 1680,
				L"Audit C S1: steady 3-frame aspect change must settle on frame 3");

			// 6. Wired host path through DynamicDriveFrame::DecideFrame: 1-frame dark glitch does not move
			//    SettledActivePicture(), while a confirmed cut switches immediately.
			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, led);
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});
			frame.PublishModule(mod);

			SimpleFrameInputs facts;
			facts.trusted.rasterWidth = 1920;
			facts.trusted.rasterHeight = 1080;
			facts.trusted.available = true;
			facts.trusted.left = 0; facts.trusted.top = 140; facts.trusted.right = 1920; facts.trusted.bottom = 940;
			OutputSegments::ColourFrame colour;
			for (uint64_t s = 1; s <= 3; ++s)
			{
				facts.in.sourceSequence = s;
				facts.in.sceneCut = false;
				frame.DecideFrame(facts.in, colour);
			}
			Assert::IsTrue(frame.SettledActivePicture().valid && frame.SettledActivePicture().top == 140,
				L"Audit C S1 host path: 3 agreeing frames settle scope rect in DynamicDriveFrame");

			// 1-frame dark night glitch: must NOT move SettledActivePicture().
			facts.in.sourceSequence = 4;
			facts.in.sceneCut = false;
			facts.trusted.top = 290; facts.trusted.bottom = 790;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(140, frame.SettledActivePicture().top,
				L"Audit C S1 host path: 1-frame dark night glitch must not move DynamicDriveFrame active rect");

			// Confirmed scene cut to full 16:9: switches immediately.
			facts.in.sourceSequence = 5;
			facts.in.sceneCut = true;
			facts.trusted.top = 0; facts.trusted.bottom = 1080;
			frame.DecideFrame(facts.in, colour);
			Assert::AreEqual(0, frame.SettledActivePicture().top,
				L"Audit C S1 host path: confirmed scene cut must switch DynamicDriveFrame active rect immediately");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F138_ContrastStepsDownDuringFadeToBlackWithoutPumpingUp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F138_ContrastStepsDownDuringFadeToBlackWithoutPumpingUp)
		{
			// F138: while leaving custom-dim fade-to-black with CNTR > 50, contrast is allowed to step
			// DOWN toward 50 without pumping upward.
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 17; // 1 frame at 60p so look-ahead covers command landing and FTB engages.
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
			led.ledFloorBlack = 60;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.highlightPersistMs = 0;
			led.cntrAssist = true;
			led.cntrAssistMax = 62;
			led.ftbCustomDim = LedDrive::FtbCustomDim::Together;
			led.ftbBlackMs = 50;
			led.ftbStepMs = 50;
			led.lookahead = true;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ module, clock, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			double timeMs = clock.Ms();
			uint64_t seq = 0;
			// 1. Drive dark scene with sustained highlights so CNTR assist rises > 50 while LED dims to 60.
			module.SetLookaheadDepth(3);
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				LedDrive::FrameStats pred = MakeSyntheticFrameStats(16.0, 16);
				pred.sceneKnown = true;
				module.SubmitPrediction(seq + 1, pred);
				module.SubmitMeasurement(MakeHighlightRaw(16.0, 200, 225), seq);
				timeMs += 1000.0 / 60.0;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			const int peakCntr = module.AssistContrast();

			// 2. Drive true black for >= ftbBlackMs so FadeToBlack engages and contrast never pumps upward.
			bool ftbEngaged = false;
			int maxCntrDuringFtb = peakCntr;
			for (int f = 0; f < 15; ++f)
			{
				++seq;
				LedDrive::FrameStats pred = MakeSyntheticFrameStats(16.0, 16);
				pred.sceneKnown = true;
				module.SubmitPrediction(seq + 1, pred);
				module.SubmitMeasurement(MakeUniformRaw(16.0), seq);
				timeMs += 1000.0 / 60.0;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
				if (module.CustomDimEngaged())
					ftbEngaged = true;
				maxCntrDuringFtb = (std::max)(maxCntrDuringFtb, module.AssistContrast());
			}
			Assert::IsTrue(ftbEngaged, L"F138 precondition: FadeToBlack::Deep must engage");
			Assert::IsTrue(maxCntrDuringFtb <= peakCntr,
				L"F138: contrast must never pump upward during fade-to-black");
			Assert::AreEqual(50, module.AssistContrast(),
				L"F138: contrast must step cleanly down to 50 during fade-to-black");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(R3S4_SubtitleInLowerBarHoldsExistingBars_OppositeEdgesRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(R3S4_SubtitleInLowerBarHoldsExistingBars_OppositeEdgesRelease)
		{
			namespace SS = VpUnit::SourceStats;
			constexpr int kW = 320;
			constexpr int kH = 180;
			constexpr uint32_t kHW = kW / 2; // 160
			constexpr uint32_t kHH = kH / 2; // 90

			auto makeRecord = [&](auto pixelFn) -> SS::Record {
				std::vector<uint16_t> half(size_t(kHW) * size_t(kHH));
				for (uint32_t y = 0; y < kHH; ++y)
					for (uint32_t x = 0; x < kHW; ++x)
						half[size_t(y) * kHW + x] = static_cast<uint16_t>(pixelFn(x, y));
				SS::Record rec{};
				Assert::IsTrue(SS::ComputeRecord(half.data(), kHW, kHH,
					reinterpret_cast<uint8_t*>(&rec), sizeof(rec)));
				return rec;
			};

			// 2.39:1 letterbox: uniform black bars (y < 12, y >= 78) and bright picture.
			const SS::Record scopeRec = makeRecord([](uint32_t, uint32_t y) -> uint32_t {
				return (y < 12u || y >= 78u) ? (16u * 256u) : (180u * 256u);
			});
			// 2.39:1 letterbox WITH a bright subtitle inside the lower black bar only (top bar stays dark).
			const SS::Record subShallowRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				if (y < 12u)
					return 16u * 256u;
				if (y >= 78u)
					return (y >= 80u && y < 86u && x >= 50u && x < 110u) ? (220u * 256u) : (16u * 256u);
				return 180u * 256u;
			});
			// 2.39:1 letterbox WITH a subtitle touching the very bottom edge (expanding rectY1 to hh while top bar stays dark).
			const SS::Record subEdgeRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				if (y < 12u)
					return 16u * 256u;
				if (y >= 78u)
					return (x >= 40u && x < 120u) ? (230u * 256u) : (16u * 256u);
				return 180u * 256u;
			});
			// 4:3 pillarbox baseline (clean dark bars on left x < 20 and right x >= 140).
			const SS::Record pillarRec = makeRecord([](uint32_t x, uint32_t) -> uint32_t {
				return (x < 20u || x >= 140u) ? (16u * 256u) : (180u * 256u);
			});
			// 4:3 pillarbox WITH a bright logo in the left bar only (right bar stays dark).
			const SS::Record pillarLogoRec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				if (x >= 140u)
					return 16u * 256u;
				if (x < 20u)
					return (y >= 30u && y < 55u) ? (220u * 256u) : (16u * 256u);
				return 180u * 256u;
			});
			// Real full-frame 16:9 picture carrying content on ALL four edges (opposite pairs both lit).
			const SS::Record full16x9Rec = makeRecord([](uint32_t x, uint32_t y) -> uint32_t {
				return (64u + ((x * 3u + y * 5u) % 140u)) * 256u;
			});

			const SS::ValidatedActivePicture scopePic = SS::ActivePictureFromStats(scopeRec, kW, kH);
			Assert::IsTrue(scopePic.valid && scopePic.top > 0 && scopePic.bottom < kH);
			const SS::ValidatedActivePicture pillarPic = SS::ActivePictureFromStats(pillarRec, kW, kH);
			Assert::IsTrue(pillarPic.valid && pillarPic.left > 0 && pillarPic.right < kW);

			// Negative-control proof: both subtitle cases DO perturb lower-bar cells above kBarMaxBlackQ6/kBarMaxSpreadQ6,
			// and pillarLogoRec DOES perturb left-bar cells above kBarMaxBlackQ6/kBarMaxSpreadQ6.
			auto hasLitRowCell = [&](const SS::Record& rec, uint32_t r0, uint32_t r1) -> bool {
				for (uint32_t gy = r0; gy < r1; ++gy)
					for (uint32_t gx = 0; gx < SS::kGridCols; ++gx)
					{
						const uint32_t c = rec.cells[gy * SS::kGridCols + gx];
						if (c > SS::kBarMaxBlackQ6 || c > rec.p01 + SS::kBarMaxSpreadQ6)
							return true;
					}
				return false;
			};
			auto hasLitColCell = [&](const SS::Record& rec, uint32_t c0, uint32_t c1) -> bool {
				for (uint32_t gx = c0; gx < c1; ++gx)
					for (uint32_t gy = 0; gy < SS::kGridRows; ++gy)
					{
						const uint32_t c = rec.cells[gy * SS::kGridCols + gx];
						if (c > SS::kBarMaxBlackQ6 || c > rec.p01 + SS::kBarMaxSpreadQ6)
							return true;
					}
				return false;
			};
			const uint32_t botBarStart = uint32_t((uint64_t(scopeRec.rectY1) * uint64_t(SS::kGridRows) + kHH - 1u) / kHH);
			const uint32_t leftBarEnd = uint32_t((uint64_t(pillarRec.rectX0) * uint64_t(SS::kGridCols)) / kHW);
			Assert::IsFalse(hasLitRowCell(scopeRec, botBarStart, SS::kGridRows),
				L"R3-S4 baseline: clean letterbox lower bar must have no lit cells");
			Assert::IsTrue(hasLitRowCell(subShallowRec, botBarStart, SS::kGridRows),
				L"R3-S4 negative control: shallow subtitle must perturb lower-bar cells above kBarMaxBlackQ6/kBarMaxSpreadQ6");
			Assert::IsTrue(hasLitRowCell(subEdgeRec, botBarStart, SS::kGridRows),
				L"R3-S4 negative control: edge-touching subtitle must perturb lower-bar cells above kBarMaxBlackQ6/kBarMaxSpreadQ6");
			Assert::IsFalse(hasLitColCell(pillarRec, 0u, leftBarEnd),
				L"R3-S4 baseline: clean pillarbox left bar must have no lit cells");
			Assert::IsTrue(hasLitColCell(pillarLogoRec, 0u, leftBarEnd),
				L"R3-S4 negative control: left-bar logo must perturb left-bar cells above kBarMaxBlackQ6/kBarMaxSpreadQ6");

			Assert::IsFalse(SS::IsReadableNoBarsFrame(subShallowRec, kHW, kHH),
				L"R3-S4: subtitle in lower letterbox bar must NOT count as no-bars (top bar still dark)");
			Assert::IsFalse(SS::IsReadableNoBarsFrame(subEdgeRec, kHW, kHH),
				L"R3-S4: edge-touching subtitle in lower bar must NOT count as no-bars (top bar still dark)");
			Assert::IsFalse(SS::IsReadableNoBarsFrame(pillarLogoRec, kHW, kHH),
				L"R3-S4: logo in left pillarbox bar only must NOT count as no-bars (right bar still dark)");
			Assert::IsTrue(SS::IsReadableNoBarsFrame(full16x9Rec, kHW, kHH),
				L"R3-S4: full 16:9 picture with content on both opposite edges MUST release bars");

			// End-to-end through ActiveRectSettler: settle 2.39:1 bars, play 5 subtitle frames (and on a cut), bars MUST hold!
			SS::ActiveRectSettler settler;
			SS::ValidatedActivePicture settled{};
			for (int i = 0; i < 3; ++i)
				settled = settler.Update(scopePic.valid, scopePic.left, scopePic.top, scopePic.right, scopePic.bottom,
					kW, kH, false, false, scopePic.readableNoBars);
			Assert::AreEqual(scopePic.top, settled.top);
			Assert::AreEqual(scopePic.bottom, settled.bottom);

			const SS::ValidatedActivePicture subShallowPic = SS::ActivePictureFromStats(subShallowRec, kW, kH);
			const SS::ValidatedActivePicture subEdgePic = SS::ActivePictureFromStats(subEdgeRec, kW, kH);
			for (int i = 0; i < 5; ++i)
			{
				settled = settler.Update(subShallowPic.valid, subShallowPic.left, subShallowPic.top, subShallowPic.right, subShallowPic.bottom,
					kW, kH, i == 0, false, subShallowPic.readableNoBars);
				Assert::AreEqual(scopePic.top, settled.top, L"R3-S4: shallow subtitle must hold settled top bar");
				Assert::AreEqual(scopePic.bottom, settled.bottom, L"R3-S4: shallow subtitle must hold settled bottom bar");
				settled = settler.Update(subEdgePic.valid, subEdgePic.left, subEdgePic.top, subEdgePic.right, subEdgePic.bottom,
					kW, kH, i == 0, false, subEdgePic.readableNoBars);
				Assert::AreEqual(scopePic.top, settled.top, L"R3-S4: edge-touching subtitle must hold settled top bar");
				Assert::AreEqual(scopePic.bottom, settled.bottom, L"R3-S4: edge-touching subtitle must hold settled bottom bar");
			}

			// End-to-end pillarbox logo check through ActiveRectSettler: settle 4:3 bars, play 5 left-logo frames (and on a cut), bars MUST hold!
			SS::ActiveRectSettler pillarSettler;
			SS::ValidatedActivePicture pillarSettled{};
			for (int i = 0; i < 3; ++i)
				pillarSettled = pillarSettler.Update(pillarPic.valid, pillarPic.left, pillarPic.top, pillarPic.right, pillarPic.bottom,
					kW, kH, false, false, pillarPic.readableNoBars);
			Assert::AreEqual(pillarPic.left, pillarSettled.left);
			Assert::AreEqual(pillarPic.right, pillarSettled.right);
			const SS::ValidatedActivePicture pillarLogoPic = SS::ActivePictureFromStats(pillarLogoRec, kW, kH);
			for (int i = 0; i < 5; ++i)
			{
				pillarSettled = pillarSettler.Update(pillarLogoPic.valid, pillarLogoPic.left, pillarLogoPic.top, pillarLogoPic.right, pillarLogoPic.bottom,
					kW, kH, i == 0, false, pillarLogoPic.readableNoBars);
				Assert::AreEqual(pillarPic.left, pillarSettled.left, L"R3-S4: left-bar logo must hold settled left pillarbox bar");
				Assert::AreEqual(pillarPic.right, pillarSettled.right, L"R3-S4: left-bar logo must hold settled right pillarbox bar");
			}

			// Contrast check: real 16:9 picture with content on both opposite edges releases bars on frame 3 (and immediately on cut).
			const SS::ValidatedActivePicture fullPic = SS::ActivePictureFromStats(full16x9Rec, kW, kH);
			Assert::IsTrue(fullPic.readableNoBars);
			for (int i = 0; i < 3; ++i)
				settled = settler.Update(fullPic.valid, fullPic.left, fullPic.top, fullPic.right, fullPic.bottom,
					kW, kH, false, false, fullPic.readableNoBars);
			Assert::AreEqual(0, settled.top);
			Assert::AreEqual(kH, settled.bottom);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(R3S5_PreCompCaptureHookSkippedOnIdentityAndIdleOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(R3S5_PreCompCaptureHookSkippedOnIdentityAndIdleOff)
		{
			// 1. LedDriveModule::IdleRestoreEnabled() mirrors led_idle_restore_s > 0.
			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig ledOff;
			ledOff.enabled = true;
			ledOff.mode = LedDrive::Mode::Compensate;
			ledOff.idleRestoreS = 0;
			LedDrive::LedDriveModule modOff(proj, ledOff);
			Assert::IsFalse(modOff.IdleRestoreEnabled(), L"S5: idleRestoreS == 0 must report IdleRestoreEnabled() == false");

			LedDrive::LedDriveConfig ledOn = ledOff;
			ledOn.idleRestoreS = 10;
			LedDrive::LedDriveModule modOn(proj, ledOn);
			Assert::IsTrue(modOn.IdleRestoreEnabled(), L"S5: idleRestoreS > 0 must report IdleRestoreEnabled() == true");
			Assert::IsTrue(modOn.Reconfigure(proj, ledOff));
			Assert::IsFalse(modOn.IdleRestoreEnabled(), L"S5: Reconfigure(idleRestoreS = 0) must clear IdleRestoreEnabled()");

			// 2. OutputColourSegment::Collect skips preCompCaptureHook on pure identity compensation
			//    and emits it ONLY when a non-identity gain/boost/lift pass actually runs.
			static pl_hook s_captureHook{};
			s_captureHook.stages = PL_HOOK_PRE_OUTPUT;
			static pl_hook s_compHook{};
			s_compHook.stages = PL_HOOK_PRE_OUTPUT;
			CustomHookChain::Loader compLoader{
				[](const std::string&, std::string& src, std::string&) { src = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &s_compHook; },
				[](const pl_hook*& h) { h = nullptr; } };
			CustomHookChain::Loader noopLoader;
			CustomHookChain::Chain toneChain(noopLoader), dvChain(noopLoader), compChain(compLoader);
			ConfiguredShaderRule compRule;
			compRule.name = "led_compensation";
			compRule.filename = "LED compensation.glsl";
			compChain.Configure({ compRule });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 64; tv.outputHeight = 36;
			tv.sourceWidth = 64; tv.sourceHeight = 36;
			compChain.Ensure(tv);
			LedDrive::MeasurementHook measureHook;
			CalibrationLutStage::Hook lutHook;
			OutputSegments::OutputColourSegment seg(toneChain, dvChain, measureHook, compChain, lutHook);
			PipelineSlots::Registry slots;
			std::vector<const pl_hook*> hooks;

			OutputSegments::ColourFrame identityFrame;
			identityFrame.ledBlock = true;
			identityFrame.ledCompensation = true;
			identityFrame.preCompCaptureHook = &s_captureHook;
			identityFrame.compensation.gain = 1.0;
			identityFrame.compensation.boost = 1.0;
			identityFrame.compensation.shadowLift = 0.0;
			identityFrame.compensation.veil = 0.0;
			const auto idCounts = seg.Collect(identityFrame, slots, hooks, [](size_t, PipelineSlots::Id) {});
			Assert::AreEqual(size_t(0), hooks.size(), L"S5: identity compensation must NOT push preCompCaptureHook");
			Assert::AreEqual(size_t(1), idCounts.ledCompensationLoaded, L"S5: loaded count still reflects shader availability");

			hooks.clear();
			OutputSegments::ColourFrame activeFrame = identityFrame;
			activeFrame.compensation.gain = 1.5;
			const auto activeCounts = seg.Collect(activeFrame, slots, hooks, [](size_t, PipelineSlots::Id) {});
			Assert::AreEqual(size_t(2), hooks.size(), L"S5: active compensation must push preCompCaptureHook + compensation hook");
			Assert::IsTrue(hooks[0] == &s_captureHook, L"S5: preCompCaptureHook must run immediately BEFORE compensation");
			Assert::IsTrue(hooks[1] == &s_compHook);
			Assert::AreEqual(size_t(1), activeCounts.ledCompensationLoaded, L"S5: preCompCaptureHook must NOT inflate ledCompensationLoaded");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F55F74_DynamicDriveFrameHonoursResolvedOutputBitDepth)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F55F74_DynamicDriveFrameHonoursResolvedOutputBitDepth)
		{
			// Publish a live LedDriveModule so DecideFrame runs the compensation block (without one,
			// DecideFrame returns early and leaves CompensationParams at its 10-bit struct defaults).
			LedDrive::ProjectorConfig proj;
			proj.protocol = "none";
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, led);
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});
			frame.PublishModule(mod);

			SimpleFrameInputs facts;
			facts.target.repr.sys = PL_COLOR_SYSTEM_RGB;
			facts.target.repr.levels = PL_COLOR_LEVELS_LIMITED;
			facts.target.repr.bits.sample_depth = 10;
			facts.target.repr.bits.color_depth = 10;
			facts.in.sourceSequence = 1;

			// Negative control: override 0 uses 10-bit target repr (codeSpan = 876, floor = -60/876).
			facts.in.resolvedOutputBitDepth = 0;
			OutputSegments::ColourFrame tenBit;
			frame.DecideFrame(facts.in, tenBit);
			Assert::IsTrue(tenBit.ledBlock, L"F55/F74 precondition: DecideFrame must execute compensation block");
			Assert::AreEqual(876.0, tenBit.compensation.codeSpan, 1e-6);
			Assert::AreEqual(-60.0 / 876.0, tenBit.compensation.extendedFloor, 1e-9);
			Assert::AreEqual(955.0 / 876.0, tenBit.compensation.extendedCeiling, 1e-9);

			// F55/F74: override 8 forces 8-bit code domain inside the 10-bit container (codeSpan = 219, floor = -15/219).
			facts.in.resolvedOutputBitDepth = 8;
			facts.in.sourceSequence = 2;
			OutputSegments::ColourFrame eightBit;
			frame.DecideFrame(facts.in, eightBit);
			Assert::IsTrue(eightBit.ledBlock, L"F55/F74 precondition: DecideFrame must execute compensation block");
			Assert::AreEqual(219.0, eightBit.compensation.codeSpan, 1e-6,
				L"F55/F74: resolvedOutputBitDepth=8 must select 8-bit codeSpan=219");
			Assert::AreEqual(-15.0 / 219.0, eightBit.compensation.extendedFloor, 1e-9);
			Assert::AreEqual(238.0 / 219.0, eightBit.compensation.extendedCeiling, 1e-9);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_LastFrameNeutralSkipsIdleRepaintCallbackAndRestoresImmediately)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_LastFrameNeutralSkipsIdleRepaintCallbackAndRestoresImmediately)
		{
			// Must-Fix #3a (F131): when the last rendered frame was already neutral (gain == 1,
			// boost == 1, no shadow lift * veil), LedDriveModule skips requesting the idle repaint
			// callback and restores immediately. Negative control: when non-neutral, it requests repaint.
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 120;
			projector->contrast = 50;
			TestClock clock;
			LedDrive::ProjectorConfig proj;
			proj.protocol = "jvc";
			proj.readBack = false;
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Script;
			led.idleRestoreS = 1;
			led.tickMs = 50;

			auto module = std::make_shared<LedDrive::LedDriveModule>(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, *module, projector);
			ControllerClockStopGuard stopGuard{ *module, clock, 50.0 };
			std::atomic<int> repaintRequests{ 0 };
			module->SetIdleRepaintCallback([&] { repaintRequests.fetch_add(1, std::memory_order_acq_rel); });

			module->Start();
			module->NoteLastFrameNeutral(true);
			(void)module->BeginFrameAt(1, clock.Ms(), 24.0);
			Assert::IsTrue(clock.Run(1200.0, 50.0));
			Assert::AreEqual(0, repaintRequests.load(),
				L"F131 #3a: already-neutral last frame must NOT request idle repaint");
			Assert::IsFalse(module->IdleRestoreAwaitingNeutralRedraw(),
				L"F131 #3a: already-neutral last frame must NOT await neutral redraw");

			// Negative control: non-neutral frame MUST request idle repaint once at 1000 ms (and retry once 2 ticks later).
			module->NoteLastFrameNeutral(false);
			(void)module->BeginFrameAt(2, clock.Ms(), 24.0);
			Assert::IsTrue(clock.Run(1050.0, 50.0));
			Assert::AreEqual(1, repaintRequests.load(),
				L"F131 #3a negative control: non-neutral last frame must request idle repaint");
			Assert::IsTrue(module->IdleRestoreAwaitingNeutralRedraw());
			Assert::IsTrue(clock.Run(150.0, 50.0));
			Assert::AreEqual(2, repaintRequests.load(),
				L"F131 #3a negative control: unshown repaint retries once after 2 ticks");

			stopGuard.Stop();
		}
	};
}
