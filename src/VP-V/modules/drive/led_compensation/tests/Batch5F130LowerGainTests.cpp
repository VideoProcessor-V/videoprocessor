// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LedDriveTests
{
	namespace
	{
		LedDrive::RawMeasurement MakeUniformFrame(double code, uint32_t blocks = 10000)
		{
			LedDrive::RawMeasurement raw{};
			const int bin = (std::max)(0, (std::min)(255, static_cast<int>(code)));
			raw.histogram[bin] = blocks;
			raw.blocks = blocks;
			raw.sum = static_cast<uint32_t>(code * blocks * LedDrive::SUM_SCALE);
			return raw;
		}

		LedDrive::ProjectorConfig MakeF130ProjectorConfig()
		{
			LedDrive::ProjectorConfig proj = FastBarcoPortConfig();
			proj.readBack = true;
			proj.ledLatencyMs = 0;
			proj.ledSettleMs = 0;
			proj.cntrLatencyMs = 0;
			proj.cntrSettleMs = 0;
			proj.minCommandGapMs = 0;
			proj.maxLevelsPerCommand = 0;
			return proj;
		}

		LedDrive::LedDriveConfig MakeF130LedConfig(double ratePerSec = 6000.0)
		{
			LedDrive::LedDriveConfig led;
			led.enabled = true;
			led.mode = LedDrive::Mode::Compensate;
			led.adaptiveGamma = true;
			led.ledFloor = 60;
			led.ledFloorReactive = 60;
			led.ledCeiling = 255;
			led.rateGainUp = 0.0;
			led.rateGainDown = 0.0;
			led.rateUp = ratePerSec;
			led.rateDown = ratePerSec;
			led.aplPersistMs = 0;
			led.cntrAssist = false;
			led.maxCutDip = 0.0;
			led.shapedRecovery = false;
			led.blackPreliftMax = 255;
			led.deadband = 0;
			led.lookahead = false;
			return led;
		}

		struct F130ClockStopGuard
		{
			LedDrive::LedDriveModule& mod;
			TestClock& clk;
			std::shared_ptr<FakeProjector> proj;
			double stepMs;
			bool stopped = false;

			void Stop()
			{
				if (stopped)
					return;
				stopped = true;
				if (proj)
				{
					std::lock_guard<std::mutex> guard(proj->mutex);
					proj->holdReplies = false;
					proj->readCloses = false;
					proj->writeFails = false;
					proj->changed.notify_all();
				}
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

			~F130ClockStopGuard() { Stop(); }
		};
	}

	TEST_CLASS(Batch5F130LowerGainTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(UpwardMidCommandLinkLossSelectsLowerInFlightGainAboveOne)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UpwardMidCommandLinkLossSelectsLowerInFlightGainAboveOne)
		{
			// B5-CRIT-01 / F130 (fix-answers-4.md:19):
			// Confirmed dim level = 130 (gain ~1.9615 > 1.0), then mid-command link loss while
			// rising to level = 200 (in-flight gain = 255/200 = 1.275 > 1.0).
			// Must return the LOWER of the two real gains (~1.275): never flashes high (~1.96)
			// and never collapses to 1.0 when both gains exceed 1.0.
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::LedDriveModule module(
				MakeF130ProjectorConfig(),
				MakeF130LedConfig(6000.0),
				[projector] { return std::make_unique<FakePort>(projector); },
				clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			F130ClockStopGuard stopGuard{ module, clock, projector, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			LedDrive::CompensationGain confirmedGain;
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				module.SubmitMeasurement(MakeUniformFrame(26.0), seq);
				timeMs += periodMs;
				confirmedGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::AreEqual(130, module.ProjectorStatus().lastLight,
				L"Precondition: LPW1 130 must be confirmed before mid-command link loss");
			const double expectedConfirmed = 255.0 / 130.0;
			Assert::AreEqual(expectedConfirmed, confirmedGain.gain, 0.05,
				L"Precondition: confirmed gain at LPW1 130 must be ~1.96");

			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = true;
			}
			++seq;
			module.SubmitMeasurement(MakeUniformFrame(40.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(clock.RunUntil([&] { return module.ProjectorStatus().linkLost; }, 2000.0),
				L"Mid-command read failure must engage linkLost");
			Assert::AreEqual(130, module.ProjectorStatus().lastLight,
				L"Precondition: in-flight LPW1 200 must remain unconfirmed (lastLight stays 130)");

			++seq;
			timeMs += periodMs;
			const LedDrive::CompensationGain lostGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
			const double expectedLower = 255.0 / 200.0;
			Assert::IsTrue(lostGain.active, L"F130: active must stay true when lower of two gains exceeds 1.0");
			Assert::IsTrue(lostGain.domain == LedDrive::GainDomain::Linear);
			Assert::AreEqual(0.0, lostGain.veil, 1e-12, L"F130: link-loss gain must clear stale veil");
			Assert::AreEqual(expectedLower, lostGain.gain, 0.05,
				L"F130 upward loss: must return lower in-flight gain (~1.275), neither 1.0 nor ~1.96");
			Assert::IsTrue(lostGain.gain > 1.15,
				L"B5-CRIT-01: must NOT drop to 1.0 when both confirmed and in-flight gains exceed 1.0");
			Assert::IsTrue(confirmedGain.gain / expectedLower > 1.5,
				L"Negative control: holding dim gain during upward command creates >1.5x flash hazard");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DownwardMidCommandLinkLossSelectsLowerConfirmedGainAboveOne)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DownwardMidCommandLinkLossSelectsLowerConfirmedGainAboveOne)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::LedDriveModule module(
				MakeF130ProjectorConfig(),
				MakeF130LedConfig(6000.0),
				[projector] { return std::make_unique<FakePort>(projector); },
				clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			F130ClockStopGuard stopGuard{ module, clock, projector, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			LedDrive::CompensationGain confirmedGain;
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				module.SubmitMeasurement(MakeUniformFrame(40.0), seq);
				timeMs += periodMs;
				confirmedGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::AreEqual(200, module.ProjectorStatus().lastLight,
				L"Precondition: LPW1 200 must be confirmed before mid-command link loss");
			const double expectedConfirmed = 255.0 / 200.0;
			Assert::AreEqual(expectedConfirmed, confirmedGain.gain, 0.05,
				L"Precondition: confirmed gain at LPW1 200 must be ~1.275");

			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = true;
			}
			++seq;
			module.SubmitMeasurement(MakeUniformFrame(26.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(clock.RunUntil([&] { return module.ProjectorStatus().linkLost; }, 2000.0),
				L"Mid-command read failure must engage linkLost");
			Assert::AreEqual(200, module.ProjectorStatus().lastLight,
				L"Precondition: in-flight LPW1 130 must remain unconfirmed (lastLight stays 200)");

			++seq;
			timeMs += periodMs;
			const LedDrive::CompensationGain lostGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(lostGain.active, L"F130: active must stay true when lower of two gains exceeds 1.0");
			Assert::AreEqual(expectedConfirmed, lostGain.gain, 0.05,
				L"F130 downward loss: must return lower confirmed gain (~1.275), neither 1.0 nor ~1.96");
			Assert::IsTrue(lostGain.gain > 1.15,
				L"B5-CRIT-01: must NOT drop to 1.0 when both confirmed and in-flight gains exceed 1.0");
			const double inFlightDimGain = 255.0 / 130.0;
			Assert::IsTrue(inFlightDimGain / lostGain.gain > 1.5,
				L"Negative control: applying in-flight dim gain during downward loss creates >1.5x flash hazard");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MidCommandLinkLossToFullLightAvoidsTwoPointFiveTimesFlash)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MidCommandLinkLossToFullLightAvoidsTwoPointFiveTimesFlash)
		{
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::LedDriveModule module(
				MakeF130ProjectorConfig(),
				MakeF130LedConfig(12000.0),
				[projector] { return std::make_unique<FakePort>(projector); },
				clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			F130ClockStopGuard stopGuard{ module, clock, projector, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			LedDrive::CompensationGain confirmedGain;
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				module.SubmitMeasurement(MakeUniformFrame(20.0), seq);
				timeMs += periodMs;
				confirmedGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::AreEqual(100, module.ProjectorStatus().lastLight);
			Assert::IsTrue(confirmedGain.gain > 2.5, L"Precondition: confirmed gain at LPW1 100 exceeds 2.5x");

			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = true;
			}
			++seq;
			module.SubmitMeasurement(MakeUniformFrame(100.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(clock.RunUntil([&] { return module.ProjectorStatus().linkLost; }, 2000.0));

			++seq;
			timeMs += periodMs;
			const LedDrive::CompensationGain lostGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsFalse(lostGain.active, L"F130: lower gain == 1.0 must deactivate compensation");
			Assert::AreEqual(1.0, lostGain.gain, 1e-12,
				L"F130: must select 1.0 rather than 2.55 to prevent ~2.5x bright flash");
			Assert::IsTrue(confirmedGain.gain > 2.0 * lostGain.gain,
				L"Negative control: holding dim gain would flash >2x too bright if light rose to 255");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentMultiCommandInFlightNeverOverwritesLowerGainWithHigher)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentMultiCommandInFlightNeverOverwritesLowerGainWithHigher)
		{
			// Concurrent in-flight writes hazard:
			// Confirmed at LPW1 130 (gain ~1.96). Issue LPW1 255 (gain 1.0) while replies are held,
			// then BEFORE LPW1 255 is confirmed, issue LPW1 130 (gain ~1.96). On link loss, inFlightGain
			// MUST stay min(1.0, 1.96) = 1.0 — NEVER overwritten back up to 1.96 (which would flash 2x)!
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::ProjectorConfig proj = MakeF130ProjectorConfig();
			proj.ackTimeoutMs = 500;
			LedDrive::LedDriveModule module(
				proj,
				MakeF130LedConfig(12000.0),
				[projector] { return std::make_unique<FakePort>(projector); },
				clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			F130ClockStopGuard stopGuard{ module, clock, projector, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			// 1. Settle and confirm LPW1 130 (gain ~1.96).
			for (int f = 0; f < 10; ++f)
			{
				++seq;
				module.SubmitMeasurement(MakeUniformFrame(26.0), seq);
				timeMs += periodMs;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::AreEqual(130, module.ProjectorStatus().lastLight);
			const size_t writesBefore = projector->Writes().size();

			// 2. Hold replies so LPW1 255 stays in flight (written to wire, unconfirmed).
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->holdReplies = true;
			}
			++seq;
			module.SubmitMeasurement(MakeUniformFrame(100.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(projector->WaitForWrites(writesBefore + 1, 2000),
				L"Precondition: LPW1 255 must be written to wire while reply is held");
			Assert::AreEqual(130, module.ProjectorStatus().lastLight,
				L"Precondition: LPW1 255 is still unconfirmed");

			// 3. While LPW1 255 is still unconfirmed, queue a dimmer LPW1 130 (gain ~1.96) and sever link.
			++seq;
			module.SubmitMeasurement(MakeUniformFrame(26.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->replies.clear();
				projector->readCloses = true;
				projector->holdReplies = false;
				projector->changed.notify_all();
			}
			Assert::IsTrue(clock.RunUntil([&] { return module.ProjectorStatus().linkLost; }, 2000.0),
				L"Severed link during held in-flight command must mark linkLost");

			++seq;
			timeMs += periodMs;
			const LedDrive::CompensationGain lostGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsFalse(lostGain.active, L"F130 concurrent writes: lower gain == 1.0 must stay inactive");
			Assert::AreEqual(1.0, lostGain.gain, 1e-12,
				L"F130 concurrent writes: later dim target must NEVER overwrite in-flight 1.0 gain with 1.96");

			stopGuard.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StepFadeToBlackLeavingLinkLossTracksInFlightGainAndQueuedLight)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StepFadeToBlackLeavingLinkLossTracksInFlightGainAndQueuedLight)
		{
			// Verify StepFadeToBlackLocked tracks inFlightGain and queuedLight when leaving FadeToBlack::Deep
			// to a brighter scene and link dies mid-command.
			auto projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::LedDriveConfig led = MakeF130LedConfig(12000.0);
			led.ledFloorBlack = 60;
			led.ftbCustomDim = LedDrive::FtbCustomDim::Together;
			led.ftbBlackMs = 50;
			led.ftbStepMs = 20;
			led.lookahead = true;

			LedDrive::ProjectorConfig proj = MakeF130ProjectorConfig();
			proj.ledLatencyMs = 17; // 1 frame at 60p so look-ahead covers command landing and FTB can engage.
			LedDrive::LedDriveModule module(
				proj,
				led,
				[projector] { return std::make_unique<FakePort>(projector); },
				clock);
			Bind(clock, module, projector);
			module.SetSceneReaderForTesting(NoSceneCuts());
			F130ClockStopGuard stopGuard{ module, clock, projector, 50.0 };

			module.Start();
			Assert::IsTrue(clock.RunUntil([&] { return module.DrivingProjector() && projector->light == 255; }, 5000.0));

			const double periodMs = 1000.0 / 60.0;
			double timeMs = clock.Ms();
			uint64_t seq = 0;

			// 1. Enter FadeToBlack::Deep at LPW1 60 (confirmed gain = 255/60 = 4.25).
			module.SetLookaheadDepth(3);
			for (int f = 0; f < 12 && !module.CustomDimEngaged(); ++f)
			{
				++seq;
				LedDrive::FrameStats blackPred = MakeSyntheticFrameStats(16.0, 16);
				blackPred.sceneKnown = true;
				module.SubmitPrediction(seq + 1, blackPred);
				module.SubmitMeasurement(MakeUniformFrame(16.0), seq);
				timeMs += periodMs;
				(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
				Assert::IsTrue(clock.Settle());
			}
			Assert::IsTrue(module.CustomDimEngaged(), L"Precondition: must enter FadeToBlack::Deep");
			Assert::AreEqual(60, module.ProjectorStatus().lastLight, L"Precondition: LPW1 60 confirmed before FTB exit");

			// 2. Picture returns to bright mid-scene (APL 40 -> LPW1 200, gain 1.275) while link dies mid-command.
			{
				std::lock_guard<std::mutex> guard(projector->mutex);
				projector->readCloses = true;
			}
			++seq;
			LedDrive::FrameStats brightPred = MakeSyntheticFrameStats(40.0, 40);
			brightPred.sceneKnown = true;
			module.SubmitPrediction(seq + 1, brightPred);
			module.SubmitMeasurement(MakeUniformFrame(40.0), seq);
			timeMs += periodMs;
			(void)BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(clock.RunUntil([&] { return module.ProjectorStatus().linkLost; }, 2000.0),
				L"Link loss during FadeToBlack exit must mark linkLost");

			++seq;
			timeMs += periodMs;
			const LedDrive::CompensationGain lostGain = BeginFrameOn(clock, module, seq, timeMs, 60.0);
			Assert::IsTrue(lostGain.gain <= (255.0 / 200.0) + 0.05,
				L"F130 FTB exit: must track in-flight LPW1 200 gain (~1.275), never flash at LPW1 60 gain (4.25)");
			Assert::IsTrue(lostGain.gain > 1.15,
				L"F130 FTB exit: must preserve lower real gain (~1.275) above 1.0");

			stopGuard.Stop();
		}
	};
}
