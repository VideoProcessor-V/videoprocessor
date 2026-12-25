// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LedDriveTests
{
	namespace
	{
		LedDrive::RawMeasurement MakeF20UniformFrame(double code, uint32_t blocks = 10000)
		{
			LedDrive::RawMeasurement raw{};
			const int bin = (std::max)(0, (std::min)(255, static_cast<int>(code)));
			raw.histogram[bin] = blocks;
			raw.blocks = blocks;
			raw.sum = static_cast<uint32_t>(code * blocks * LedDrive::SUM_SCALE);
			return raw;
		}

		struct F20ClockStopGuard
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

			~F20ClockStopGuard() { Stop(); }
		};

		double RunBrightCutAt60p(size_t lookaheadDepth, int ledLatencyMs, double& lightBeforeCutOut, double& lightAfterCutOut)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;

			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = ledLatencyMs;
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
			led.maxCutDip = 0.0;
			led.shapedRecovery = false;
			led.blackPreliftMax = 255;
			led.cutJump = true;
			led.brightCutDump = true;
			led.earlyRamp = false;
			led.lookahead = true;

			LedDrive::LedDriveModule module(
				proj, led, [projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);

			const uint64_t cutSeq = 20;
			SceneVerdicts verdicts;
			verdicts.Cut(cutSeq);
			module.SetSceneReaderForTesting(verdicts.Reader());
			F20ClockStopGuard stopGuard{ module, clock, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();

			// Pre-populate look-ahead predictions across the dark scene and bright cut at cutSeq.
			if (lookaheadDepth > 0)
			{
				module.SetLookaheadDepth(lookaheadDepth);
				for (uint64_t s = 1; s <= cutSeq + 6; ++s)
				{
					LedDrive::FrameStats pred = MakeSyntheticFrameStats(s < cutSeq ? 20.0 : 120.0, s < cutSeq ? 20 : 120);
					pred.sceneKnown = true;
					pred.cut = (s == cutSeq);
					module.SubmitPrediction(s, pred);
				}
			}
			else
			{
				module.SetLookaheadDepth(0);
			}

			double lightAtCut = 0.0;
			lightBeforeCutOut = 0.0;
			lightAfterCutOut = 0.0;
			for (uint64_t s = 1; s <= cutSeq + 6; ++s)
			{
				if (lookaheadDepth > 0)
					module.SetLookaheadDepth(lookaheadDepth);
				module.SubmitMeasurement(MakeF20UniformFrame(s < cutSeq ? 20.0 : 120.0), s);
				timeMs += periodMs;
				(void)BeginFrameOn(clock, module, s, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
				if (s == cutSeq - 1) lightBeforeCutOut = module.ModelledLight();
				if (s == cutSeq) lightAtCut = module.ModelledLight();
				if (s == cutSeq + 6) lightAfterCutOut = module.ModelledLight();
			}

			stopGuard.Stop();
			return lightAtCut;
		}
	}

	TEST_CLASS(Batch5F20LeadCheckTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SixFrameAheadCeilingAt60pLandsBrightCutOnTimeAndReactiveLags)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SixFrameAheadCeilingAt60pLandsBrightCutOnTimeAndReactiveLags)
		{
			// F20 (fix-answers-4.md:20): keep the canonical 6-frame ahead ceiling (VpSkeleton::kAheadCeiling == 6).
			// At 60p (16.67 ms/frame), 6 frames = 100 ms lead covers an 80 ms LED latency so a bright cut lands
			// AT the cut frame; with depth 0 (reactive), the same cut lags behind the cut frame.
			Assert::AreEqual(static_cast<uint16_t>(6), VpSkeleton::kAheadCeiling,
				L"F20: canonical kAheadCeiling must remain 6 (do not raise unilaterally)");

			double beforeWithCap = 0.0, afterWithCap = 0.0;
			const double atCutWithCap = RunBrightCutAt60p(
				static_cast<size_t>(VpSkeleton::kAheadCeiling), 80, beforeWithCap, afterWithCap);
			Assert::IsTrue(beforeWithCap < 120.0,
				L"F20 precondition: scene before bright cut must be dimmed (< 120)");
			Assert::IsTrue(atCutWithCap >= 240.0,
				L"F20: 6-frame look-ahead at 60p must dispatch early enough for light to land AT the bright cut");

			// Negative control 1: with look-ahead depth = 0 (Low Latency / reactive), light is STILL dim AT the cut.
			double beforeReactive = 0.0, afterReactive = 0.0;
			const double atCutReactive = RunBrightCutAt60p(0, 80, beforeReactive, afterReactive);
			Assert::IsTrue(atCutReactive < 120.0,
				L"F20 negative control: depth 0 (reactive) cannot raise light by the cut frame");
			Assert::IsTrue(afterReactive >= 240.0,
				L"F20 negative control: reactive path still catches up after latency elapses");

			// Negative control 2 (fix-answers-4.md:20): a 250 ms command-to-light latency at 60p requires
			// 15 frames (> kAheadCeiling = 6), proving 6 frames cannot cover 250 ms at 60p.
			LedDrive::ProjectorConfig slowProj = FastBarcoPortConfig();
			slowProj.ledLatencyMs = 250;
			LedDrive::LedDriveConfig slowLed;
			slowLed.enabled = true;
			slowLed.mode = LedDrive::Mode::Compensate;
			LedDrive::LedDriveModule slowMod(slowProj, slowLed);
			(void)slowMod.BeginFrameAt(1, 16.67, 60.0);
			Assert::IsTrue(slowMod.CommandLatencySourceFrames() > static_cast<int>(VpSkeleton::kAheadCeiling),
				L"F20 negative control: 250 ms latency at 60p exceeds the 6-frame ahead ceiling");
		}
	};
}
