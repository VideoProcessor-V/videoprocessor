// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// O#2 (L1): Red Team adversarial tests for LED fade migration to shared U7 SceneOf verdict.
// Pure CPU; proves:
//   1. Default StatsBuilder::Build acquires cut/fade/fadeKeep via SceneRecordReader::AcquireScene -> IExternalDemand::SceneOf
//      in both store-on and store-off (live) modes, with clean RAII teardown of ExtensionHub & SourceFrameTap.
//   2. Private APL-slope fade detection is completely gone (steep 120 -> 20 drop over 600 ms with U7 fade=false stays false).
//   3. U7 fade=true + fadeKeep applies on frame 1 with zero history.
//   4. Unavailable U7 (sequence == 0 or SceneOf !known) reports visible sceneKnown=false, sceneWhy, SceneMissing(), and fade=false.
//   5. CompensateController::Tick with U7 fade=true on brightening fade-in never targets ledFloorBlack or holds gain, whereas
//      the exact same U7 fade=true on darkening fade-out targets ledFloorBlack and sets holdGain=true.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>

#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

namespace
{
	RawMeasurement UniformRaw(double code, uint32_t blocks = 1000)
	{
		RawMeasurement raw{};
		const int bin = (std::max)(0, (std::min)(static_cast<int>(code), HISTOGRAM_BINS - 1));
		raw.histogram[bin] = blocks;
		raw.blocks = blocks;
		raw.sum = static_cast<uint32_t>(code * static_cast<double>(SUM_SCALE) * static_cast<double>(blocks) + 0.5);
		raw.maximum = static_cast<uint32_t>(code * static_cast<double>(SUM_SCALE) + 0.5);
		return raw;
	}

	LedDriveConfig FadeTestConfig()
	{
		LedDriveConfig config;
		config.enabled = true;
		config.mode = Mode::Compensate;
		config.ledFloor = 60;
		config.ledFloorReactive = 60;
		config.ledFloorBlack = 20;
		ParseCurve("0:60, 20:60, 40:120, 60:175, 80:220, 100:255, 255:255", config.curve);
		config.rateGainUp = config.rateGainDown = 0.0;
		config.cntrAssist = false;
		config.maxCutDip = 0.0;
		config.shapedRecovery = false;
		config.blackPreliftMax = 255;
		config.aplPersistMs = 0;
		return config;
	}

	class FakeSceneDemand : public Vpv::Skeleton::IExternalDemand
	{
	public:
		void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
			const std::vector<VpSkeleton::ProductId>&) override {}
		void ClearExternalDemand(const void*, const void*) override {}

		void SetStore(const void* host, FrameAnalysis::Store* store)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			storeHost_ = host;
			store_ = store;
		}

		void SetLiveAnswer(uint64_t seq, const Vpv::Skeleton::SceneAnswer& answer)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			live_[seq] = answer;
		}

		Vpv::Skeleton::SceneAnswer SceneOf(const void* host, uint64_t seq) const override
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (store_ != nullptr && host == storeHost_)
			{
				FrameAnalysis::Scene scene;
				if (store_->PeekScene(seq, scene))
				{
					Vpv::Skeleton::SceneAnswer a;
					a.known = true;
					a.cut = scene.cut;
					a.fade = scene.fade;
					a.fadeKeep = scene.fadeKeep;
					a.confirmed = scene.confirmed;
					a.from = Vpv::Skeleton::SceneAnswer::From::Store;
					return a;
				}
			}
			const auto it = live_.find(seq);
			if (it != live_.end())
				return it->second;
			Vpv::Skeleton::SceneAnswer missing;
			missing.known = false;
			missing.why = "test: p4 pair not sealed";
			return missing;
		}

	private:
		mutable std::mutex mutex_;
		const void* storeHost_ = nullptr;
		FrameAnalysis::Store* store_ = nullptr;
		std::map<uint64_t, Vpv::Skeleton::SceneAnswer> live_;
	};

	class FakeSceneDemandModule : public Vpv::Hub::ISkeletonModule
	{
	public:
		explicit FakeSceneDemandModule(FakeSceneDemand* demandIn) : demand_(demandIn) {}
		const char* Name() const override { return "test.led_fade_u7.demand"; }
		void* Query(const char* iid) override
		{
			return iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0
				? static_cast<Vpv::Skeleton::IExternalDemand*>(demand_) : nullptr;
		}

	private:
		FakeSceneDemand* demand_;
	};

	struct HubScope
	{
		explicit HubScope(FakeSceneDemand* demand)
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(
				std::unique_ptr<Vpv::Hub::ISkeletonModule>(new FakeSceneDemandModule(demand)));
		}
		~HubScope()
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
		}
	};

	struct TapOwnerScope
	{
		const void* owner = nullptr;
		TapOwnerScope(const void* ownerIn, FrameAnalysis::Store* store) : owner(ownerIn)
		{
			VpFrameAnalysis::SourceFrameTap::SetStore(owner, store);
		}
		~TapOwnerScope()
		{
			Clear();
		}
		void Clear()
		{
			if (owner != nullptr)
			{
				VpFrameAnalysis::SourceFrameTap::SetStore(owner, nullptr);
				owner = nullptr;
			}
		}
	};
}

namespace VideoProcessorTest
{
	TEST_CLASS(LedFadeU7Tests)
	{
	public:
		// Real IExternalDemand::SceneOf hub integration (both store-on and store-off/live).
		TEST_METHOD(DefaultStatsBuilderReadsSharedU7SceneThroughHubStoreOnAndOff)
		{
			FakeSceneDemand demand;
			HubScope hub(&demand);
			FrameAnalysis::Store store(16);
			const int ownerTag = 0;
			const void* const owner = &ownerTag;
			demand.SetStore(owner, &store);
			TapOwnerScope tap(owner, &store);

			// 1. Store ON: publish U7 cut/fade/fadeKeep into FrameAnalysis::Store.
			store.SetEnabled(true);
			{
				FrameAnalysis::Identity id;
				id.seq = 10;
				Assert::IsTrue(store.Begin(id, FrameAnalysis::kScene) != 0);
				FrameAnalysis::Scene scene;
				scene.cut = false;
				scene.fade = true;
				scene.fadeKeep = 0.78f;
				scene.confirmed = true;
				Assert::IsTrue(store.PublishScene(10, scene));

				id.seq = 11;
				Assert::IsTrue(store.Begin(id, FrameAnalysis::kScene) != 0);
				FrameAnalysis::Scene cutScene;
				cutScene.cut = true;
				cutScene.fade = false;
				cutScene.fadeKeep = 1.0f;
				cutScene.confirmed = true;
				Assert::IsTrue(store.PublishScene(11, cutScene));
			}

			// Peek-only SceneRecordReader::SceneOf reads the store when enabled.
			{
				VpSkeleton::SceneRecordReader::SceneVerdict peeked;
				Assert::IsTrue(VpSkeleton::SceneRecordReader::SceneOf(10, peeked));
				Assert::IsFalse(peeked.cut);
				Assert::IsTrue(peeked.fade);
				Assert::AreEqual(0.78f, peeked.fadeKeep, 1e-6f);
			}

			StatsBuilder builder(FadeTestConfig());
			const FrameStats s10 = builder.Build(UniformRaw(80.0), 0.0, 0.0, 10);
			Assert::IsTrue(s10.sceneKnown, L"store-on AcquireScene must succeed");
			Assert::IsFalse(s10.cut);
			Assert::IsTrue(s10.fade);
			Assert::AreEqual(0.78f, s10.fadeKeep, 1e-6f);

			const FrameStats s11 = builder.Build(UniformRaw(80.0), 1000.0 / 24.0, 0.0, 11);
			Assert::IsTrue(s11.sceneKnown);
			Assert::IsTrue(s11.cut);
			Assert::IsFalse(s11.fade);
			Assert::AreEqual(1.0f, s11.fadeKeep, 1e-6f);

			// 2. Store OFF (live): PeekScene returns false, but default StatsBuilder::Build uses AcquireScene -> SceneOf live path.
			store.SetEnabled(false);
			{
				VpSkeleton::SceneRecordReader::SceneVerdict peeked;
				Assert::IsFalse(VpSkeleton::SceneRecordReader::SceneOf(20, peeked), L"store-off PeekScene must return false");
			}
			Vpv::Skeleton::SceneAnswer liveFade;
			liveFade.known = true;
			liveFade.cut = false;
			liveFade.fade = true;
			liveFade.fadeKeep = 0.64f;
			liveFade.from = Vpv::Skeleton::SceneAnswer::From::Live;
			demand.SetLiveAnswer(20, liveFade);

			const FrameStats s20 = builder.Build(UniformRaw(60.0), 2000.0 / 24.0, 0.0, 20);
			Assert::IsTrue(s20.sceneKnown, L"store-off live AcquireScene must still succeed");
			Assert::IsFalse(s20.cut);
			Assert::IsTrue(s20.fade);
			Assert::AreEqual(0.64f, s20.fadeKeep, 1e-6f);
			Assert::AreEqual<uint64_t>(3, builder.SceneFromRecord());
			Assert::AreEqual<uint64_t>(0, builder.SceneMissing());

			// Negative control: remove single store owner -> AcquireScene fails visibly with "no store owner".
			tap.Clear();
			const FrameStats missing = builder.Build(UniformRaw(40.0), 3000.0 / 24.0, 0.0, 20);
			Assert::IsFalse(missing.sceneKnown, L"without registered store owner, sceneKnown must be false");
			Assert::IsFalse(missing.fade);
			Assert::IsFalse(missing.cut);
			Assert::AreEqual(-1.0f, missing.fadeKeep, 1e-6f);
			Assert::AreEqual(std::string("no store owner"), std::string(missing.sceneWhy));
			Assert::AreEqual<uint64_t>(1, builder.SceneMissing());
		}

		// Negative control 1: steep monotonic APL drop (120 -> 20 over 600 ms) with U7 fade=false must NEVER trigger stats.fade.
		TEST_METHOD(PrivateAplDeclineNeverTriggersFadeWithoutU7Verdict)
		{
			const LedDriveConfig config = FadeTestConfig();
			const int totalFrames = 15; // 600 ms at 24p (far past fadeMs=250 ms, slope ~166 APL/s >> fadeMinSlope=12)
			const double stepMs = 600.0 / static_cast<double>(totalFrames - 1);

			// Unprotected/opposing inputs: exact same steep APL drop fed to two builders.
			StatsBuilder noFadeBuilder(config);
			SceneVerdicts noFadeVerdicts;
			noFadeBuilder.SetSceneVerdictReader(noFadeVerdicts.VerdictReader());

			StatsBuilder u7FadeBuilder(config);
			SceneVerdicts u7FadeVerdicts;
			for (uint64_t seq = 1; seq <= static_cast<uint64_t>(totalFrames); ++seq)
				u7FadeVerdicts.Fade(seq, 0.82f);
			u7FadeBuilder.SetSceneVerdictReader(u7FadeVerdicts.VerdictReader());

			for (int i = 0; i < totalFrames; ++i)
			{
				const double apl = 120.0 - 100.0 * static_cast<double>(i) / static_cast<double>(totalFrames - 1);
				const uint64_t seq = static_cast<uint64_t>(i + 1);
				const RawMeasurement raw = UniformRaw(apl);

				const FrameStats withoutU7 = noFadeBuilder.Build(raw, i * stepMs, stepMs, seq);
				Assert::IsTrue(withoutU7.sceneKnown);
				Assert::IsFalse(withoutU7.fade, L"Steep monotonic APL drop without U7 fade must never trip a private fade detector");
				Assert::AreEqual(-1.0f, withoutU7.fadeKeep, 1e-6f);

				// Opposing control on the EXACT same raw frame & timestamp: U7 fade=true DOES fire.
				const FrameStats withU7 = u7FadeBuilder.Build(raw, i * stepMs, stepMs, seq);
				Assert::IsTrue(withU7.sceneKnown);
				Assert::IsTrue(withU7.fade, L"Opposing control: U7 fade=true must propagate to FrameStats");
				Assert::AreEqual(0.82f, withU7.fadeKeep, 1e-6f);
			}
		}

		// Negative control 2: U7 fade=true + fadeKeep=0.85f on frame 1 (zero prior history).
		TEST_METHOD(U7FadeVerdictAppliesOnFirstFrameWithZeroHistory)
		{
			const LedDriveConfig config = FadeTestConfig();
			const RawMeasurement frame1 = UniformRaw(80.0);

			StatsBuilder verdictBuilder(config);
			SceneVerdicts verdicts;
			verdicts.Fade(1, 0.85f);
			verdictBuilder.SetSceneVerdictReader(verdicts.VerdictReader());

			const FrameStats stats = verdictBuilder.Build(frame1, 0.0, 0.0, 1);
			Assert::IsTrue(stats.sceneKnown);
			Assert::IsFalse(stats.cut);
			Assert::IsTrue(stats.fade, L"U7 fade=true must fire on frame 1 with zero APL history");
			Assert::AreEqual(0.85f, stats.fadeKeep, 1e-6f);
			Assert::AreEqual<uint64_t>(1, verdictBuilder.SceneFromRecord());

			// Negative control on exact same frame 1: legacy cut-only SceneCutFn never reports fade.
			StatsBuilder cutOnlyBuilder(config);
			cutOnlyBuilder.SetSceneReader(verdicts.Reader());
			const FrameStats cutOnly = cutOnlyBuilder.Build(frame1, 0.0, 0.0, 1);
			Assert::IsTrue(cutOnly.sceneKnown);
			Assert::IsFalse(cutOnly.fade, L"Legacy cut-only reader must leave fade=false");
			Assert::AreEqual(-1.0f, cutOnly.fadeKeep, 1e-6f);
		}

		// Negative control 3: unavailable U7 (sequence == 0 AND SceneOf returning !known with explicit cause).
		TEST_METHOD(UnavailableU7SceneReportsVisibleCauseAndZeroFade)
		{
			FakeSceneDemand demand;
			HubScope hub(&demand);
			FrameAnalysis::Store store(8);
			const int ownerTag = 0;
			demand.SetStore(&ownerTag, &store);
			TapOwnerScope tap(&ownerTag, &store);

			StatsBuilder builder(FadeTestConfig());

			// Case A: sequence == 0 -> visible "no frame sequence", fade=false, SceneMissing incremented.
			const FrameStats seqZero = builder.Build(UniformRaw(120.0), 0.0, 0.0, 0);
			Assert::IsFalse(seqZero.sceneKnown);
			Assert::IsFalse(seqZero.fade);
			Assert::IsFalse(seqZero.cut);
			Assert::AreEqual(-1.0f, seqZero.fadeKeep, 1e-6f);
			Assert::AreEqual(std::string("no frame sequence"), std::string(seqZero.sceneWhy));
			Assert::AreEqual<uint64_t>(1, builder.SceneMissing());

			// Case B: sequence != 0, SceneOf returns !known with explicit cause even across a 100-code APL plunge.
			const FrameStats unknown = builder.Build(UniformRaw(20.0), 100.0, 0.0, 12);
			Assert::IsFalse(unknown.sceneKnown);
			Assert::IsFalse(unknown.fade, L"Unavailable U7 must not fabricate fade");
			Assert::IsFalse(unknown.cut, L"Unavailable U7 must not fabricate cut");
			Assert::AreEqual(-1.0f, unknown.fadeKeep, 1e-6f);
			Assert::AreEqual(std::string("test: p4 pair not sealed"), std::string(unknown.sceneWhy));
			Assert::AreEqual(std::string("test: p4 pair not sealed"), std::string(builder.LastSceneWhy()));
			Assert::IsFalse(builder.LastSceneFromRecord());
			Assert::AreEqual<uint64_t>(2, builder.SceneMissing());
		}

		// Negative control 4: CompensateController::Tick with U7 fade=true on brightening fade-in vs darkening fade-out.
		TEST_METHOD(CompensateControllerBrighteningFadeInDoesNotTargetBlackOrHoldGain)
		{
			const LedDriveConfig config = FadeTestConfig();

			// Leg A (brightening fade-in): APL rises 20 -> 40 -> 60 -> 80 with U7 stats.fade=true on every frame.
			CompensateController fadeInController(config);
			StatsBuilder fadeInBuilder(config);
			SceneVerdicts fadeInVerdicts;
			for (uint64_t s = 11; s <= 14; ++s)
				fadeInVerdicts.Fade(s, 0.85f);
			fadeInBuilder.SetSceneVerdictReader(fadeInVerdicts.VerdictReader());

			// Settle controller at APL 20.
			for (uint64_t s = 1; s <= 10; ++s)
				fadeInController.Tick(fadeInBuilder.Build(UniformRaw(20.0), static_cast<double>(s) * 40.0, 0.0, s), 40);

			const double risingApls[4] = { 40.0, 60.0, 80.0, 100.0 };
			for (int i = 0; i < 4; ++i)
			{
				const uint64_t seq = static_cast<uint64_t>(11 + i);
				const FrameStats stats = fadeInBuilder.Build(UniformRaw(risingApls[i]), static_cast<double>(seq) * 40.0, 0.0, seq);
				Assert::IsTrue(stats.fade, L"U7 fade=true must be active on fade-in frame");
				const ControllerOutput out = fadeInController.Tick(stats, 40);
				Assert::IsFalse(out.holdGain, L"Brightening fade-in must NOT hold compensation gain");
				Assert::IsTrue(out.lightTarget > config.ledFloorBlack,
					L"Brightening fade-in must follow curve target and NEVER target ledFloorBlack");
			}

			// Leg B (opposing negative control: darkening fade-out): exact same config & U7 stats.fade=true, APL drops 120 -> 100 -> 80 -> 60.
			CompensateController fadeOutController(config);
			StatsBuilder fadeOutBuilder(config);
			SceneVerdicts fadeOutVerdicts;
			for (uint64_t s = 11; s <= 14; ++s)
				fadeOutVerdicts.Fade(s, 0.85f);
			fadeOutBuilder.SetSceneVerdictReader(fadeOutVerdicts.VerdictReader());

			// Settle controller at APL 120.
			for (uint64_t s = 1; s <= 10; ++s)
				fadeOutController.Tick(fadeOutBuilder.Build(UniformRaw(120.0), static_cast<double>(s) * 40.0, 0.0, s), 40);

			const double fallingApls[4] = { 100.0, 80.0, 60.0, 40.0 };
			for (int i = 0; i < 4; ++i)
			{
				const uint64_t seq = static_cast<uint64_t>(11 + i);
				const FrameStats stats = fadeOutBuilder.Build(UniformRaw(fallingApls[i]), static_cast<double>(seq) * 40.0, 0.0, seq);
				Assert::IsTrue(stats.fade, L"U7 fade=true must be active on fade-out frame");
				const ControllerOutput out = fadeOutController.Tick(stats, 40);
				Assert::IsTrue(out.holdGain, L"Darkening fade-out MUST hold compensation gain");
				Assert::AreEqual(config.ledFloorBlack, out.lightTarget,
					L"Darkening fade-out MUST target ledFloorBlack");
			}
		}

		// Visible fallback causes when multiple renderer owners are registered ("renderer ambiguous")
		// or when no skeleton module is registered on the ExtensionHub ("no skeleton module").
		TEST_METHOD(RendererAmbiguousAndNoSkeletonModuleReportVisibleCauses)
		{
			StatsBuilder builder(FadeTestConfig());

			// Case A: two registered renderer owners -> "renderer ambiguous".
			{
				FakeSceneDemand demand;
				HubScope hub(&demand);
				FrameAnalysis::Store storeA(8);
				FrameAnalysis::Store storeB(8);
				const int ownerTagA = 1;
				const int ownerTagB = 2;
				TapOwnerScope tapA(&ownerTagA, &storeA);
				TapOwnerScope tapB(&ownerTagB, &storeB);

				const FrameStats ambig = builder.Build(UniformRaw(80.0), 0.0, 0.0, 10);
				Assert::IsFalse(ambig.sceneKnown, L"Two registered owners must report sceneKnown=false");
				Assert::IsFalse(ambig.fade);
				Assert::IsFalse(ambig.cut);
				Assert::AreEqual(-1.0f, ambig.fadeKeep, 1e-6f);
				Assert::AreEqual(std::string("renderer ambiguous"), std::string(ambig.sceneWhy));
				Assert::AreEqual<uint64_t>(1, builder.SceneMissing());
			}

			// Case B: single owner registered, but ExtensionHub has no skeleton module -> "no skeleton module".
			{
				struct EmptyHubScope
				{
					EmptyHubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
					~EmptyHubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				} emptyHub;

				FrameAnalysis::Store store(8);
				const int ownerTag = 3;
				TapOwnerScope tap(&ownerTag, &store);

				const FrameStats noMod = builder.Build(UniformRaw(80.0), 40.0, 0.0, 11);
				Assert::IsFalse(noMod.sceneKnown, L"Missing skeleton module must report sceneKnown=false");
				Assert::IsFalse(noMod.fade);
				Assert::IsFalse(noMod.cut);
				Assert::AreEqual(-1.0f, noMod.fadeKeep, 1e-6f);
				Assert::AreEqual(std::string("no skeleton module"), std::string(noMod.sceneWhy));
				Assert::AreEqual<uint64_t>(2, builder.SceneMissing());
			}
		}

		// Pass A HIGH-2 regression test: 24p @ 60Hz repeated output frames during a brightening fade-in
		// must preserve latched brightening direction (holdGain=false, lightTarget > ledFloorBlack),
		// while darkening fade-out repeated frames hold gain and target ledFloorBlack, and a single
		// post-Reset() fade=true frame preserves darkening-compatible holdGain=true.
		TEST_METHOD(CompensateControllerLatchesFadeDirectionAcrossRepeated24pAt60HzFrames)
		{
			const LedDriveConfig config = FadeTestConfig();
			constexpr double kTickMs = 1000.0 / 60.0;

			// Leg A: 24p @ 60Hz brightening fade-in (repeated output frames where stats.apl == previousApl).
			{
				CompensateController controller(config);
				StatsBuilder builder(config);
				SceneVerdicts verdicts;
				for (uint64_t s = 11; s <= 19; ++s)
					verdicts.Fade(s, 0.85f);
				builder.SetSceneVerdictReader(verdicts.VerdictReader());

				for (uint64_t s = 1; s <= 10; ++s)
					controller.Tick(builder.Build(UniformRaw(20.0), static_cast<double>(s) * kTickMs, 0.0, s), kTickMs);

				const double repeatedRising[9] = { 30.0, 30.0, 30.0, 40.0, 40.0, 40.0, 50.0, 50.0, 50.0 };
				for (int i = 0; i < 9; ++i)
				{
					const uint64_t seq = static_cast<uint64_t>(11 + i);
					const FrameStats stats = builder.Build(UniformRaw(repeatedRising[i]), static_cast<double>(seq) * kTickMs, 0.0, seq);
					Assert::IsTrue(stats.fade);
					const ControllerOutput out = controller.Tick(stats, kTickMs);
					Assert::IsFalse(out.holdGain, L"Repeated brightening fade-in frame must NOT transiently hold gain");
					Assert::IsTrue(out.lightTarget > config.ledFloorBlack,
						L"Repeated brightening fade-in frame must NEVER clamp lightTarget to ledFloorBlack");
				}
			}

			// Leg B (negative control): exact same 24p @ 60Hz cadence on a darkening fade-out.
			{
				CompensateController controller(config);
				StatsBuilder builder(config);
				SceneVerdicts verdicts;
				for (uint64_t s = 11; s <= 19; ++s)
					verdicts.Fade(s, 0.85f);
				builder.SetSceneVerdictReader(verdicts.VerdictReader());

				for (uint64_t s = 1; s <= 10; ++s)
					controller.Tick(builder.Build(UniformRaw(120.0), static_cast<double>(s) * kTickMs, 0.0, s), kTickMs);

				const double repeatedFalling[9] = { 100.0, 100.0, 100.0, 80.0, 80.0, 80.0, 60.0, 60.0, 60.0 };
				for (int i = 0; i < 9; ++i)
				{
					const uint64_t seq = static_cast<uint64_t>(11 + i);
					const FrameStats stats = builder.Build(UniformRaw(repeatedFalling[i]), static_cast<double>(seq) * kTickMs, 0.0, seq);
					Assert::IsTrue(stats.fade);
					const ControllerOutput out = controller.Tick(stats, kTickMs);
					Assert::IsTrue(out.holdGain, L"Repeated darkening fade-out frame MUST hold gain");
					Assert::AreEqual(config.ledFloorBlack, out.lightTarget,
						L"Repeated darkening fade-out frame MUST target ledFloorBlack");
				}

				// Leg C: post-Reset() single fade=true frame preserves darkening-compatible holdGain=true.
				controller.Reset(255);
				FrameStats postReset = builder.Build(UniformRaw(80.0), 20.0 * kTickMs, 0.0, 20);
				postReset.fade = true;
				const ControllerOutput resetOut = controller.Tick(postReset, kTickMs);
				Assert::IsTrue(resetOut.holdGain, L"First fade=true tick after Reset() must preserve holdGain=true");
				Assert::AreEqual(config.ledFloorBlack, resetOut.lightTarget,
					L"First fade=true tick after Reset() must target ledFloorBlack");
			}
		}

		// W4-6.9 (T2#6): P7 camera-pan damping cuts LED window-pan excursion by >= 50% (vs panValid=false negative control)
		// while NEVER delaying bright scene cuts or upward highlight-ceiling safety!
		TEST_METHOD(W4T2PanDampingCutsWindowPumpWithoutDelayingBrightCutsOrHighlightSafety)
		{
			LedDriveConfig config = FadeTestConfig();
			config.rateUp = 60.0;
			config.rateDown = 60.0;
			config.deadband = 0.0;
			config.cutJump = true;
			config.brightCutDump = true;
			Assert::IsFalse(config.cameraUseDrive, L"B8 M-2: cameraUseDrive must default OFF");
			config.cameraUseDrive = true;

			auto makeStats = [](double apl, double highlight, bool panValid, float panSpeedPx, int width = 1920)
			{
				FrameStats s{};
				s.apl = apl;
				s.sustainedApl = apl;
				s.highlight = highlight;
				s.sustainedHighlight = highlight;
				s.blocks = 1000;
				const int bin = (std::max)(0, (std::min)(255, static_cast<int>(highlight)));
				s.histogram[bin] = 200;
				s.histogram[static_cast<int>((std::max)(0.0, (std::min)(255.0, apl)))] += 800;
				s.panValid = panValid;
				s.panSpeedPxPerFrame = panSpeedPx;
				s.panFrameWidth = width;
				return s;
			};

			// 1. Bright window panning across dark room (highlights = 130 well within headroom -> exceeds == false):
			CompensateController naiveCtrl(config), dampedCtrl(config);
			naiveCtrl.Reset(60);
			dampedCtrl.Reset(60);
			for (int i = 0; i < 4; ++i)
			{
				naiveCtrl.Tick(makeStats(20.0, 40.0, false, 0.0f), 40.0, nullptr, true, true);
				dampedCtrl.Tick(makeStats(20.0, 40.0, false, 0.0f), 40.0, nullptr, true, true);
			}
			const double startLevel = dampedCtrl.Level();
			for (int i = 0; i < 8; ++i)
			{
				naiveCtrl.Tick(makeStats(75.0, 130.0, false, 80.0f), 40.0, nullptr, true, true);
				dampedCtrl.Tick(makeStats(75.0, 130.0, true, 80.0f), 40.0, nullptr, true, true);
			}
			const double naiveExcursion = naiveCtrl.Level() - startLevel;
			const double dampedExcursion = dampedCtrl.Level() - startLevel;
			Assert::IsTrue(naiveExcursion > 15.0,
				(L"Negative control: panValid=false must pump LED > 15 levels across panning window (got " +
					std::to_wstring(naiveExcursion) + L")").c_str());
			Assert::IsTrue(dampedCtrl.LastPanDamping() < 0.10, L"80 px/frame pan @ 1920 must engage strong P7 pan damping");
			Assert::IsTrue(dampedExcursion <= 0.50 * naiveExcursion,
				(L"W4-6.9 P7 pan damping must cut LED excursion by >= 50% (damped=" +
					std::to_wstring(dampedExcursion) + L" vs naive=" + std::to_wstring(naiveExcursion) + L")").c_str());

			// Sub-threshold slow camera drift (5 px/frame @ 1920 -> panNorm = 0.0026 <= 0.005) leaves damping at 1.0:
			dampedCtrl.Tick(makeStats(75.0, 130.0, true, 5.0f), 40.0, nullptr, true, true);
			Assert::AreEqual(1.0, dampedCtrl.LastPanDamping(), 1e-12, L"panNorm <= 0.005 must not damp normal slow camera drift");

			// 2. Safety Negative Control A: bright scene cut (stats.cut = true) jumps IMMEDIATELY with zero pan delay!
			for (bool pred : { true, false })
			{
				CompensateController cutCtrl(config);
				cutCtrl.Reset(60);
				FrameStats cutStats = makeStats(95.0, 220.0, true, 120.0f);
				cutStats.cut = true;
				const ControllerOutput cutOut = cutCtrl.Tick(cutStats, 40.0, nullptr, pred, pred);
				Assert::IsTrue(cutOut.jump, L"Bright scene cut during fast pan must still jump immediately");
				Assert::AreEqual(cutOut.lightTarget, cutOut.light, L"Bright scene cut must reach full target on tick 1 (zero delay)");
			}

			// 3. Safety Negative Control B: sustained highlight breach (exceeds == true) rises at 100% full maxUp rate!
			CompensateController breachPan(config), breachNoPan(config);
			breachPan.Reset(60);
			breachNoPan.Reset(60);
			for (int i = 0; i < 6; ++i)
			{
				breachPan.Tick(makeStats(45.0, 235.0, true, 100.0f), 40.0, nullptr, true, true);
				breachNoPan.Tick(makeStats(45.0, 235.0, false, 100.0f), 40.0, nullptr, true, true);
			}
			Assert::AreEqual(breachNoPan.Level(), breachPan.Level(), 1e-9,
				L"Highlight ceiling breach must completely override panDampUp (zero highlight-safety delay)");
		}

		// W4-6.9 (T2#6): continuous U7 fadeKeep in [0, 1] modulates fade-out follow smoothly, while fadeKeep < 0 is bit-identical to legacy.
		TEST_METHOD(W4T2ContinuousFadeKeepModulatesFadeOutAndNegativePreservesLegacyExact)
		{
			LedDriveConfig config = FadeTestConfig();
			config.rateDown = 80.0;
			CompensateController legacy(config), keep0(config), keepHalf(config), keepOne(config);
			for (CompensateController* c : { &legacy, &keep0, &keepHalf, &keepOne })
			{
				c->Reset(255);
				FrameStats warm = StatsBuilder(config).Build(UniformRaw(120.0), 0.0, 0.0, 1);
				warm.fade = false;
				c->Tick(warm, 40.0);
			}

			const double falling[4] = { 105.0, 92.0, 80.0, 68.0 };
			double prevOne = keepOne.Level();
			for (int i = 0; i < 4; ++i)
			{
				auto stepWithKeep = [&](CompensateController& c, float fk)
				{
					FrameStats s{};
					s.apl = falling[i];
					s.sustainedApl = falling[i];
					s.highlight = falling[i];
					s.sustainedHighlight = falling[i];
					s.blocks = 1000;
					s.fade = true;
					s.fadeKeep = fk;
					return c.Tick(s, 40.0);
				};
				stepWithKeep(legacy, -1.0f);
				stepWithKeep(keep0, 0.0f);
				stepWithKeep(keepHalf, 0.5f);
				stepWithKeep(keepOne, 1.0f);

				Assert::AreEqual(legacy.Level(), keep0.Level(), 0.0,
					L"fadeKeep == 0.0 must equal legacy fadeKeep < 0 bit-for-bit");
				Assert::IsTrue(keepOne.Level() > keepHalf.Level() && keepHalf.Level() > keep0.Level(),
					L"continuous fadeKeep in [0, 1] must smoothly damp fade-out step");
				Assert::IsTrue(keepOne.Level() < prevOne, L"fadeKeep == 1.0 must never stall fade-out");
				prevOne = keepOne.Level();
			}
		}

		// W4-6.9 (T2#6): P11 fast lookahead matches MeasureRawFrame within <= 1.0 code on unmasked 4K P010 frames
		// and visibly falls back (incrementing P11LookaheadFallbacks + setting LastP11LookaheadFallback) when masked.
		TEST_METHOD(W4T2P11FastLookaheadMatchesMeasureRawFrameAndCountsMaskedFallbacks)
		{
			const int W = 3840, H = 2160, B = 32;
			const int gw = W / B, gh = H / B;   // 120 x 68 P11 blocks
			std::vector<uint16_t> p010(static_cast<size_t>(W) * (H + H / 2), static_cast<uint16_t>(512u << 6));
			std::vector<float> blockMeanY(static_cast<size_t>(gw) * gh, 64.0f);
			std::vector<float> blockCov(static_cast<size_t>(gw) * gh, 1.0f);

			const int activeTop = 256, activeBottom = H - 256;
			for (int by = 0; by < gh; ++by)
			{
				const int y0 = by * B;
				const bool inBar = (y0 + B <= activeTop) || (y0 >= activeBottom);
				for (int bx = 0; bx < gw; ++bx)
				{
					// Multi-zone 4K scene: dark room + horizontal ramp + bright window patch in center-right
					double code10 = 140.0 + 3.0 * static_cast<double>(bx);
					if (bx >= 70 && bx < 95 && by >= 20 && by < 45)
						code10 = 760.0;
					if (inBar)
						code10 = 64.0;
					const uint16_t lane = static_cast<uint16_t>(static_cast<int>(code10) << 6);
					for (int dy = 0; dy < B; ++dy)
						for (int dx = 0; dx < B; ++dx)
							p010[static_cast<size_t>(y0 + dy) * W + (bx * B + dx)] = lane;
					const size_t bi = static_cast<size_t>(by) * gw + bx;
					blockMeanY[bi] = static_cast<float>(code10);
					blockCov[bi] = inBar ? 0.0f : 1.0f;
				}
			}

			AnalysisLumaSource luma;
			luma.data = reinterpret_cast<const uint8_t*>(p010.data());
			luma.dataBytes = p010.size() * sizeof(uint16_t);
			luma.width = W;
			luma.height = H;
			luma.rowBytes = static_cast<size_t>(W) * sizeof(uint16_t);
			luma.chromaRowBytes = static_cast<size_t>(W) * sizeof(uint16_t);
			luma.format = AnalysisLumaFormat::P010;
			luma.colorspace = ColorSpace::REC_709;
			Assert::IsTrue(luma.IsValid());

			QueuedFrameStatistics::PictureRect rect;
			rect.left = 0; rect.top = activeTop; rect.right = W; rect.bottom = activeBottom;

			RawTransfer transfer(RAW_TRANSFER_SIZE);
			for (int i = 0; i < RAW_TRANSFER_SIZE; ++i)
				transfer[static_cast<size_t>(i)] = static_cast<float>(std::pow(static_cast<double>(i) / (RAW_TRANSFER_SIZE - 1), 1.1));

			P11BlockStats p11;
			p11.blockMeanY = blockMeanY.data();
			p11.blockCoverage = blockCov.data();
			p11.gridW = gw; p11.gridH = gh; p11.blockSize = B;
			p11.frameW = W; p11.frameH = H; p11.fullRange = false;

			RawMeasureOptions opts{};
			opts.peakFullCoverage = false;
			RawMeasurement rawCpu{}, rawP11{};
			std::string fbWhy = "stale";
			Assert::IsTrue(MeasureRawFrame(luma, rect, transfer, rawCpu, 0, &opts));
			Assert::IsTrue(MeasureFromP11Blocks(p11, rect, transfer, rawP11, 0, &opts, &fbWhy));
			Assert::IsTrue(fbWhy.empty(), L"successful P11 lookahead must clear fallbackReason");

			const double aplCpu = static_cast<double>(rawCpu.sum) / (static_cast<double>(rawCpu.blocks) * SUM_SCALE);
			const double aplP11 = static_cast<double>(rawP11.sum) / (static_cast<double>(rawP11.blocks) * SUM_SCALE);
			Assert::IsTrue(std::fabs(aplCpu - aplP11) <= 1.0,
				(L"W4-6.9 P11 lookahead APL must match MeasureRawFrame within <= 1.0 code (cpu=" +
					std::to_wstring(aplCpu) + L", p11=" + std::to_wstring(aplP11) + L")").c_str());

			// Explicit fallback checks on peakFullCoverage and null P11:
			RawMeasureOptions fullPeakOpts = opts;
			fullPeakOpts.peakFullCoverage = true;
			Assert::IsFalse(MeasureFromP11Blocks(p11, rect, transfer, rawP11, 0, &fullPeakOpts, &fbWhy));
			Assert::IsTrue(fbWhy.find("full-coverage") != std::string::npos);

			// LookaheadObserver end-to-end hit vs masked fallback + P7 pan propagation:
			struct P11TestSink : IPredictionSink
			{
				LedDriveConfig cfg;
				std::shared_ptr<const RawTransfer> tr;
				std::vector<float> mean, cov;
				int gw = 0, gh = 0, B = 32, W = 0, H = 0;
				float panSpeed = 52.0f;
				SceneVerdicts verdicts;
				std::map<uint64_t, FrameStats> submitted;

				bool WantsPredictions() const override { return true; }
				uint64_t ConfigGeneration() const override { return 1; }
				LedDriveConfig Config() const override { return cfg; }
				uint64_t LookaheadEpoch() const override { return 1; }
				std::shared_ptr<const RawTransfer> CurrentRawTransfer() const override { return tr; }
				void SetLookaheadDepth(size_t) override {}
				double DisplayGamma() const override { return 2.2; }
				int SourceRange() const override { return 0; }
				double SourceFramePeriodMs() const override { return 1000.0 / 24.0; }
				SceneCutFn SceneReader() const override { return verdicts.Reader(); }
				void SubmitPrediction(uint64_t sequence, const FrameStats& predicted) override { submitted[sequence] = predicted; }
				bool ReadP11Blocks(uint64_t, P11BlockStats& out, std::vector<float>& sMean, std::vector<float>&, std::vector<float>& sCov) const override
				{
					sMean = mean;
					sCov = cov;
					out.blockMeanY = sMean.data();
					out.blockCoverage = sCov.data();
					out.gridW = gw; out.gridH = gh; out.blockSize = B;
					out.frameW = W; out.frameH = H; out.fullRange = false;
					return true;
				}
				bool ReadPanSpeed(uint64_t, float& speedOut, int& widthOut) const override
				{
					speedOut = panSpeed;
					widthOut = W;
					return true;
				}
			};

			P11TestSink sink;
			sink.cfg = FadeTestConfig();
			sink.cfg.gammaBoost = false;
			sink.cfg.peakFullCoverage = false;
			sink.cfg.pictureOnly = true;
			sink.tr = std::make_shared<const RawTransfer>(transfer);
			sink.mean = blockMeanY; sink.cov = blockCov;
			sink.gw = gw; sink.gh = gh; sink.B = B; sink.W = W; sink.H = H;

			LookaheadObserver observer(sink);
			observer.BeginWalk(2);
			Assert::IsTrue(observer.WantsFrame(10));
			observer.ObserveFrame(10, 1, luma, rect);
			Assert::AreEqual(1ull, observer.P11LookaheadHits(), L"unmasked frame must hit P11 fast lookahead");
			Assert::AreEqual(0ull, observer.P11LookaheadFallbacks());
			Assert::IsTrue(observer.LastP11LookaheadFallback().empty());
			Assert::AreEqual(size_t{ 1 }, sink.submitted.count(10));
			Assert::IsTrue(sink.submitted[10].panValid);
			Assert::AreEqual(52.0f, sink.submitted[10].panSpeedPxPerFrame, 1e-5f);
			Assert::AreEqual(W, sink.submitted[10].panFrameWidth);
			Assert::IsTrue(std::fabs(sink.submitted[10].apl - aplCpu) <= 1.0);

			// Paint a bright white subtitle box over the bright window [70*B..95*B, 20*B..45*B] and mask it:
			// P11 fast path must visibly decline ("masks") and fall back to MeasureRawFrame (excluding the masked window!).
			const PixelRect subMask{ 70.0 * B, 20.0 * B, 95.0 * B, 45.0 * B };
			observer.SetPictureGeometry(W, H, &subMask, 1);
			Assert::IsTrue(observer.WantsFrame(11));
			observer.ObserveFrame(11, 2, luma, rect);
			Assert::AreEqual(1ull, observer.P11LookaheadHits(), L"masked frame must NOT increment P11LookaheadHits");
			Assert::AreEqual(1ull, observer.P11LookaheadFallbacks(), L"masked frame must increment P11LookaheadFallbacks");
			Assert::IsTrue(observer.LastP11LookaheadFallback().find("masks") != std::string::npos);
			Assert::AreEqual(size_t{ 1 }, sink.submitted.count(11));
			// Negative control: masking out the 760-code window drops APL by > 8 codes compared to unmasked frame 10!
			Assert::IsTrue(sink.submitted[10].apl - sink.submitted[11].apl > 8.0,
				L"masked fallback to MeasureRawFrame must genuinely exclude the masked bright region");
		}

		// W4-SEAL-FIX (H-2 + M-2 + M-3):
		//  - H-2: SkeletonMemo::PublishedCpuBytes returns 0 when absent and exact byte size when published,
		//    and LedDriveModule visibly surfaces P11LookaheadFallbacks / LastP11LookaheadFallback.
		//  - M-2: MeasureFromP11Blocks honors p11.fullRange (studio [64..940]) even when source range == 1 (full-range),
		//    keeping studio black at code 16.0 instead of lifting it to 6.25%.
		//  - M-3: CompensateController declines pan damping when panFrameWidth <= 0 (no hardcoded 1920.0) and uses
		//    exact resolution-independent quadratic energy attenuation (kPanThreshold / panNorm)^2.
		TEST_METHOD(W4SealH2M2M3DynamicDriveP11ZeroAllocRangeAndPanPhysics)
		{
			// 1. H-2: PublishedCpuBytes non-allocating size query on SkeletonMemo + LedDriveModule fallback visibility.
			{
				VpSkeleton::SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				Assert::AreEqual(size_t{ 0 }, memo.PublishedCpuBytes(VpSkeleton::kP11RegionBlockStats, 500),
					L"PublishedCpuBytes must return 0 when no CPU P11 entry is published");
				Assert::IsFalse(memo.HasReadyCpu(VpSkeleton::kP11RegionBlockStats, 500));

				const size_t kExactBytes = 192u;
				VpSkeleton::OwnerFill fill;
				fill.fill = [kExactBytes](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.bytes.assign(kExactBytes, 0u);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(fill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);
				const VpSkeleton::AcquireResult ar = memo.Acquire(VpSkeleton::kP11RegionBlockStats, 501, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(ar.Ok());
				Assert::AreEqual(kExactBytes, memo.PublishedCpuBytes(VpSkeleton::kP11RegionBlockStats, 501),
					L"PublishedCpuBytes must return exact byte count of Ready CPU P11 entry");

				// LedDriveModule visibly surfaces P11 lookahead fallbacks & SetSourceFrameWidth.
				ProjectorConfig proj;
				proj.port.clear();
				LedDriveConfig cfg = FadeTestConfig();
				cfg.mode = Mode::Compensate;
				cfg.lookahead = true;
				cfg.peakFullCoverage = false;
				LedDriveModule module(proj, cfg);
				module.SetSourceFrameWidth(3840);
				Assert::AreEqual(3840, module.SourceFrameWidth());
				module.SetRawTransfer(std::make_shared<const RawTransfer>(IdentityRawTransfer()));
				const int W = 64, H = 64;
				std::vector<uint16_t> p010(static_cast<size_t>(W) * H, static_cast<uint16_t>(200u << 6));
				AnalysisLumaSource luma{};
				luma.data = reinterpret_cast<const uint8_t*>(p010.data());
				luma.dataBytes = p010.size() * sizeof(uint16_t);
				luma.width = W;
				luma.height = H;
				luma.rowBytes = static_cast<size_t>(W) * sizeof(uint16_t);
				luma.chromaRowBytes = static_cast<size_t>(W) * sizeof(uint16_t);
				luma.format = AnalysisLumaFormat::P010;
				luma.colorspace = ColorSpace::REC_709;
				QueuedFrameStatistics::PictureRect rect{ 0, 0, W, H };
				module.Lookahead().BeginWalk(1);
				module.Lookahead().ObserveFrame(10, 1, luma, rect);
				Assert::AreEqual(1ull, module.P11LookaheadFallbacks(),
					L"H-2: LedDriveModule must visibly expose P11LookaheadFallbacks()");
				Assert::IsFalse(module.LastP11LookaheadFallback().empty(),
					L"H-2: LedDriveModule must visibly expose LastP11LookaheadFallback()");
			}

			// 2. M-2: studio P11 codes (p11.fullRange = false) under full-range capture source (range == 1)
			// must NOT lift studio black (64) to 6.25%! Negative control: p11.fullRange = true DOES map 64/1023.
			{
				const RawTransfer transfer = IdentityRawTransfer();
				std::vector<float> studioBlack(16u, 64.0f);
				std::vector<float> fullCov(16u, 1.0f);
				P11BlockStats p11{};
				p11.blockMeanY = studioBlack.data();
				p11.blockCoverage = fullCov.data();
				p11.gridW = 4; p11.gridH = 4; p11.blockSize = 16; p11.frameW = 64; p11.frameH = 64;
				p11.fullRange = false;
				QueuedFrameStatistics::PictureRect rect{ 0, 0, 64, 64 };
				RawMeasureOptions opts{};
				opts.peakFullCoverage = false;

				RawMeasurement studioUnderFullSource{};
				std::string why;
				Assert::IsTrue(MeasureFromP11Blocks(p11, rect, transfer, studioUnderFullSource, /*range=*/1, &opts, &why));
				const double studioApl = static_cast<double>(studioUnderFullSource.sum) / (static_cast<double>(studioUnderFullSource.blocks) * SUM_SCALE);
				Assert::AreEqual(16.0, studioApl, 0.05,
					L"M-2: studio P11 black (64) under full-range source (range=1) must stay at exact video black 16.0 (no 6.25% lift)");

				// Same-input negative control: p11.fullRange = true genuinely decodes 64 / 1023 (~29.7 code).
				p11.fullRange = true;
				RawMeasurement fullRangeP11{};
				Assert::IsTrue(MeasureFromP11Blocks(p11, rect, transfer, fullRangeP11, /*range=*/1, &opts, &why));
				const double fullApl = static_cast<double>(fullRangeP11.sum) / (static_cast<double>(fullRangeP11.blocks) * SUM_SCALE);
				Assert::IsTrue(fullApl > 25.0,
					L"M-2 negative control: fullRange=true P11 with code 64 must decode above 25.0");
			}

			// 3. M-3 + B8 M-2: unknown panFrameWidth <= 0 declines pan damping (NO hardcoded 1920.0);
			// cameraUseDrive defaults OFF (LastPanDamping == 1.0 even on fast pans); when enabled,
			// known width uses exact quadratic energy attenuation (kPanThreshold / panNorm)^2 across resolutions.
			{
				LedDriveConfig cfgOff = FadeTestConfig();
				Assert::IsFalse(cfgOff.cameraUseDrive, L"B8 M-2: cameraUseDrive defaults OFF");
				CompensateController ctrlOff(cfgOff);
				ctrlOff.Reset(60);

				auto makePanStats = [](float panPx, int width) {
					FrameStats s{};
					s.apl = 75.0; s.sustainedApl = 75.0;
					s.highlight = 120.0; s.sustainedHighlight = 120.0;
					s.blocks = 1000;
					s.histogram[75] = 800; s.histogram[120] = 200;
					s.panValid = true;
					s.panSpeedPxPerFrame = panPx;
					s.panFrameWidth = width;
					return s;
				};

				// Mandatory B8 M-2 negative control: fast pan with default cameraUseDrive=false keeps LastPanDamping == 1.0
				// and omits pan-damp from log.
				const ControllerOutput offOut = ctrlOff.Tick(makePanStats(40.0f, 1920), 40.0, nullptr, true, true, true);
				Assert::AreEqual(1.0, ctrlOff.LastPanDamping(), 1e-12,
					L"B8 M-2 negative control: cameraUseDrive=false must leave pan damping at 1.0 bit-identically");
				Assert::IsTrue(offOut.log.find("pan-damp=") == std::string::npos,
					L"B8 M-2 negative control: cameraUseDrive=false must not report pan-damp in log");

				// Enable cameraUseDrive on the exact same frame -> exact (0.005 / (40/1920))^2 = 0.0576 and visible log tag.
				LedDriveConfig cfg = FadeTestConfig();
				cfg.cameraUseDrive = true;
				CompensateController ctrl(cfg);
				ctrl.Reset(60);
				const ControllerOutput onOut = ctrl.Tick(makePanStats(40.0f, 1920), 40.0, nullptr, true, true, true);
				const double expected1080 = (0.005 / (40.0 / 1920.0)) * (0.005 / (40.0 / 1920.0));
				Assert::AreEqual(expected1080, ctrl.LastPanDamping(), 1e-6,
					L"B8 M-2: cameraUseDrive=true on 40 px/frame @ 1920 must equal (0.005 / (40/1920))^2 = 0.0576");
				Assert::IsTrue(onOut.log.find("pan-damp=") != std::string::npos,
					L"B8 M-2: active pan damping must appear in controller log");

				ctrl.Tick(makePanStats(80.0f, 0), 40.0, nullptr, true, true);
				Assert::AreEqual(1.0, ctrl.LastPanDamping(), 1e-12,
					L"M-3: panFrameWidth == 0 must decline pan damping (never assume 1920.0)");

				ctrl.Tick(makePanStats(40.0f, 4000), 40.0, nullptr, true, true);
				const double damp4k = ctrl.LastPanDamping();
				Assert::AreEqual(0.25, damp4k, 1e-12,
					L"M-3: 40 px/frame @ 4000 (2x threshold) must equal exact quadratic energy ratio (0.005/0.01)^2 = 0.25");

				ctrl.Tick(makePanStats(20.0f, 2000), 40.0, nullptr, true, true);
				Assert::AreEqual(damp4k, ctrl.LastPanDamping(), 1e-12,
					L"M-3: identical normalized pan speed across resolutions must yield identical pan damping");
			}
		}
	};
}
