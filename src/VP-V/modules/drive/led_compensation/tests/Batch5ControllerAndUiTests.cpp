// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>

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
			LedDrive::DynamicDriveFrame frame(walkObserver, fallbacks, CustomHookChain::Loader{});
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
			// LE-06: stepping real BeginFrame when look-ahead never started (lastWalkWallMs < 0)
			// must emit the "look-ahead never started (reactive)" warning; once a walk arrives,
			// it must clear reactive mode; when depth drops to 0 (Low Latency), it fires Low Latency reactive.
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

			double timeMs = clock.Ms() + 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 1);
			(void)BeginFrameOn(clock, mod, 1, timeMs, 60.0);
			const std::string neverStarted = mod.LookaheadWarning();
			Assert::IsTrue(neverStarted.find("never started") != std::string::npos &&
				neverStarted.find("reactive") != std::string::npos,
				L"LE-06: look-ahead never started (lastWalkWallMs < 0) must emit reactive warning");

			// Negative control: once SetLookaheadDepth(3) + a prediction arrive, warning leaves reactive state.
			mod.SetLookaheadDepth(3);
			LedDrive::FrameStats pred = MakeSyntheticFrameStats(40.0, 40);
			pred.sceneKnown = true;
			mod.SubmitPrediction(3, pred);
			timeMs += 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 2);
			(void)BeginFrameOn(clock, mod, 2, timeMs, 60.0);
			const std::string activeWalk = mod.LookaheadWarning();
			Assert::IsTrue(activeWalk.find("look-ahead over 3 queued frame(s)") != std::string::npos,
				L"LE-06 negative control: active walk must report queued frame count (not reactive)");
			Assert::IsTrue(activeWalk.find("reactive") == std::string::npos,
				L"LE-06 negative control: active walk warning must not say reactive");

			// Low Latency transition (depth = 0 after walk started) fires Low Latency reactive notice.
			mod.SetLookaheadDepth(0);
			timeMs += 16.67;
			mod.SubmitMeasurement(MakeUniformRaw(40.0), 3);
			(void)BeginFrameOn(clock, mod, 3, timeMs, 60.0);
			const std::string lowLatency = mod.LookaheadWarning();
			Assert::IsTrue(lowLatency.find("Low Latency, reactive") != std::string::npos,
				L"LE-06: depth == 0 after walk must report Low Latency reactive");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_IdleRestoreLatchesNonVideoNeutralRedrawAndClearsOnConsume)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_IdleRestoreLatchesNonVideoNeutralRedrawAndClearsOnConsume)
		{
			// F131: after idle_restore_s without video frames, RestoreIdleCompensateLocked restores full light,
			// sets gain = 1.0, and latches idleRestoreRedrawPending so ConsumeIdleRestoreRedrawPending() returns
			// true once (and DynamicDriveFrame::DecideFrame emits neutral gain = 1.0 on that redraw).
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 255; // Full-light pre-VP baseline so ChooseIdleRestoreLevel(255, 255) restores 255.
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
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = 6000.0;
			led.rateDown = 6000.0;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.lookahead = false;
			led.idleRestoreS = 1;
			led.tickMs = 100;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			ControllerClockStopGuard stopGuard{ module, clock, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));
			Assert::IsFalse(module.ConsumeIdleRestoreRedrawPending(),
				L"F131 negative control: redraw latch must be false before any idle restore");

			double timeMs = clock.Ms();
			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				module.SubmitMeasurement(MakeUniformRaw(26.0), seq);
				timeMs += 1000.0 / 60.0;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::IsTrue(projector->light < 160 && module.CurrentGain().gain > 1.5,
				L"F131 precondition: module must dim before idle pause");

			// Advance past idleRestoreS (1 s) without sending any video frames.
			Assert::IsTrue(clock.Run(1300.0, 50.0));
			Assert::AreEqual(255, projector->light, L"F131: idle restore must return projector to full light");
			const LedDrive::CompensationGain idleGain = module.CurrentGain();
			Assert::IsFalse(idleGain.active, L"F131: idle restore must deactivate compensation gain");
			Assert::AreEqual(1.0, idleGain.gain, 1e-12, L"F131: idle restore gain must be 1.0");
			Assert::IsTrue(module.ConsumeIdleRestoreRedrawPending(),
				L"F131: ConsumeIdleRestoreRedrawPending() must return true once after idle restore");
			Assert::IsFalse(module.ConsumeIdleRestoreRedrawPending(),
				L"F131: second ConsumeIdleRestoreRedrawPending() must return false (one-shot latch)");

			stopGuard.Stop();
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
	};
}
