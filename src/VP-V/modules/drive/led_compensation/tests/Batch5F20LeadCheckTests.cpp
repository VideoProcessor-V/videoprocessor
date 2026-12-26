// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/lib/QueuedFrameStatistics.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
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
		struct F20TempConfig
		{
			std::string path;
			std::shared_ptr<ConfigFile> config = std::make_shared<ConfigFile>();
			explicit F20TempConfig(const std::string& contents)
			{
				char directory[MAX_PATH]{}, file[MAX_PATH]{};
				GetTempPathA(MAX_PATH, directory);
				GetTempFileNameA(directory, "f20", 0, file);
				path = file;
				std::ofstream(path, std::ios::trunc) << contents;
				Assert::IsTrue(config->Load(path));
			}
			~F20TempConfig() { DeleteFileA(path.c_str()); }
		};

		struct F20UyvyFrame
		{
			static constexpr int W = 64;
			static constexpr int H = 32;
			std::vector<uint8_t> pixels;
			VpvAnalysisLumaSource luma;
			QueuedFrameStatistics::PictureRect rect;

			explicit F20UyvyFrame(uint8_t yCode)
				: pixels(static_cast<size_t>(W) * H * 2, 128)
			{
				for (int row = 0; row < H; ++row)
					for (int x = 0; x < W; ++x)
						pixels[static_cast<size_t>(row) * W * 2 + static_cast<size_t>(x) * 2 + 1] = yCode;
				luma.data = pixels.data();
				luma.dataBytes = pixels.size();
				luma.width = W;
				luma.height = H;
				luma.rowBytes = W * 2;
				luma.format = AnalysisLumaFormat::NativeYuv422;
				luma.encoding = VideoFrameEncoding::UYVY;
				rect = { 0, 0, W, H };
			}
		};

		bool WaitForHostCond(const std::function<bool()>& pred, int timeoutMs = 5000)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
			while (std::chrono::steady_clock::now() < deadline)
			{
				if (pred())
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return pred();
		}

		struct F20HostRunResult
		{
			size_t observedDepth = 0;
			bool cutPredicted = false;
			double predictedCutApl = 0.0;
			double lightBeforeCut = 0.0;
			double lightAtCut = 0.0;
		};

		F20HostRunResult RunHostWalkBrightCut(bool performHostWalk)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->light = 255;
			projector->contrast = 50;

			F20TempConfig cfg(
				"[projector.default]\n"
				"protocol: barco_ascii\n"
				"port: COM9\n"
				"ack_timeout_ms: 60\n"
				"min_command_gap_ms: 0\n"
				"max_levels_per_command: 0\n"
				"led_latency_ms: 80\n"
				"led_settle_ms: 0\n"
				"cntr_latency_ms: 0\n"
				"cntr_settle_ms: 0\n"
				"terminator: cr\n"
				"read_back: on\n"
				"[led_drive.default]\n"
				"enabled: on\n"
				"mode: compensate\n"
				"adaptive_gamma: on\n"
				"led_ceiling: 255\n"
				"led_floor: 60\n"
				"led_floor_reactive: 60\n"
				"rate_gain_up: 0\n"
				"rate_gain_down: 0\n"
				"rate_up: 6000\n"
				"rate_down: 6000\n"
				"apl_persist_ms: 0\n"
				"cntr_assist: off\n"
				"max_cut_dip: 0\n"
				"shaped_recovery: off\n"
				"black_prelift_max: 255\n"
				"cut_jump: on\n"
				"bright_cut_dump: on\n"
				"early_ramp: off\n"
				"lookahead: on\n");

			std::mutex stateMutex;
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			LedDrive::DynamicDriveShared shared(walkObserver);
			LedDrive::DynamicDriveHost host(stateMutex);
			struct HostShutdownGuard
			{
				LedDrive::DynamicDriveHost& h;
				LedDrive::DynamicDriveShared& s;
				~HostShutdownGuard()
				{
					LedDrive::HostContext ctx;
					ctx.frame = &s;
					h.StopForShutdown(ctx);
					s.Clear();
				}
			} shutdownGuard{ host, shared };

			host.SetPortFactoryForTest([projector] { return std::make_unique<FakePort>(projector); });
			LedDrive::HostContext ctx;
			ctx.frame = &shared;
			ctx.projectorAllowed = true;
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				host.ApplySnapshot(cfg.config, std::string(), ctx);
			}

			const std::shared_ptr<LedDrive::LedDriveModule> mod = host.Module();
			Assert::IsNotNull(mod.get(), L"F20 host path: DynamicDriveHost must create LedDriveModule");
			Assert::IsNotNull(shared.WalkObserver().get(),
				L"F20 host path: DynamicDriveHost must publish the look-ahead walkObserver onto DynamicDriveShared");
			Assert::IsTrue(shared.WantedLookaheadFrames() > 0,
				L"F20 host path: WantedLookaheadFrames() must be > 0 when lookahead is enabled");

			const uint64_t cutSeq = 20;
			SceneVerdicts verdicts;
			verdicts.Cut(cutSeq);
			mod->SetSceneReaderForTesting(verdicts.Reader());

			Assert::IsTrue(WaitForHostCond([&] { return mod->DrivingProjector() && projector->light == 255; }),
				L"F20 host path: module must open and reach startup baseline");

			const F20UyvyFrame darkFrame(20);
			const F20UyvyFrame brightFrame(160);
			const size_t aheadCount = static_cast<size_t>(VpSkeleton::kAheadCeiling); // 6 frames (cinema gate stays closed)
			const double periodMs = 1000.0 / 60.0;
			double timeMs = 100.0;

			F20HostRunResult result;
			for (uint64_t s = 1; s <= cutSeq + 4; ++s)
			{
				if (performHostWalk)
				{
					std::vector<LedDrive::DynamicDriveShared::AheadWalkEntry> entries;
					entries.reserve(aheadCount);
					for (size_t k = 1; k <= aheadCount; ++k)
					{
						const uint64_t aheadSeq = s + static_cast<uint64_t>(k);
						const F20UyvyFrame& f = aheadSeq < cutSeq ? darkFrame : brightFrame;
						entries.push_back({ aheadSeq, &f.luma, f.rect });
					}
					const size_t walked = shared.RunLookaheadWalk(entries.data(), entries.size());
					Assert::AreEqual(aheadCount, walked,
						L"F20 host path: RunLookaheadWalk must feed all queued ahead frames through walkObserver");
				}

				mod->SubmitMeasurement(MakeF20UniformFrame(s < cutSeq ? 20.0 : 160.0), s);
				timeMs += periodMs;
				(void)mod->BeginFrameAt(s, timeMs, 60.0);
				// Allow async BarcoAsciiDriver worker to flush any queued LPW1 write cleanly.
				Assert::IsTrue(WaitForHostCond([&] { return !mod->ProjectorStatus().busy; }, 1000));

				if (s == cutSeq - 1)
				{
					result.observedDepth = mod->LookaheadDepth();
					LedDrive::FrameStats pred;
					result.cutPredicted = mod->PredictionFor(cutSeq, pred);
					result.predictedCutApl = pred.apl;
					result.lightBeforeCut = mod->ModelledLight();
				}
				if (s == cutSeq)
				{
					result.lightAtCut = mod->ModelledLight();
				}
			}
			return result;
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

		BEGIN_TEST_METHOD_ATTRIBUTE(F20_HostWalkObserverFeedsRealLookaheadDepthAndBrightCut)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F20_HostWalkObserverFeedsRealLookaheadDepthAndBrightCut)
		{
			// Must-Fix #3 (F20): walking queued frames through DynamicDriveHost/DynamicDriveShared's
			// published walkObserver (BeginWalk -> WantsFrame -> ObserveFrame) feeds real look-ahead
			// depth > 0 and bright-cut predictions into the controller (cinema gate stays at 6).
			const F20HostRunResult withWalk = RunHostWalkBrightCut(true);
			Assert::AreEqual(static_cast<size_t>(VpSkeleton::kAheadCeiling), withWalk.observedDepth,
				L"F20 host path: walking queued frames through walkObserver must report LookaheadDepth == 6");
			Assert::IsTrue(withWalk.cutPredicted && withWalk.predictedCutApl > 100.0,
				L"F20 host path: walkObserver must populate bright-cut prediction without manual SubmitPrediction");
			Assert::IsTrue(withWalk.lightBeforeCut < 120.0,
				L"F20 host path precondition: scene before bright cut must dim (< 120)");
			Assert::IsTrue(withWalk.lightAtCut >= 240.0,
				L"F20 host path: real walked look-ahead must dispatch bright-cut jump so light lands AT cut");

			// Negative control: removing the host walk call drops LookaheadDepth to 0 and lags the bright cut.
			const F20HostRunResult withoutWalk = RunHostWalkBrightCut(false);
			Assert::AreEqual<size_t>(0, withoutWalk.observedDepth,
				L"F20 negative control: omitting host walk call must leave LookaheadDepth == 0");
			Assert::IsFalse(withoutWalk.cutPredicted,
				L"F20 negative control: omitting host walk call must produce no look-ahead predictions");
			Assert::IsTrue(withoutWalk.lightAtCut < 120.0,
				L"F20 negative control: without host walk, light is still dim AT the bright cut");
		}
	};
}
