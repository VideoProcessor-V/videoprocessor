// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A7 Independent Red Team CPU Tests (Blueprint 6 Section 6.5, OD:1125, OD:1184, OD:1189):
// 6-Ahead TD Option adversarial verification with mandatory in-test negative controls on identical inputs:
//   1. TdEpochResetsWhenLookaheadSwitches4To6WhileActive
//   2. TdSixAheadDeclaresNeedToQueueWindowAndRespectsCeiling
//   3. DelayBudgetHonoursSixAheadAt60pWithoutExceeding250MsAt24p
//   4. TdDoesNotStartMotionEngine
//   5. TdLookaheadSettingsValidationAndOriginalBitIdentical
//
// Pure deterministic CPU tests. No GPU device, no disk config I/O, no worker threads.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include "TdHostTestSupport.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TdLookaheadSixTestsNs
{
	namespace RE = RendererExtension;
	using TdHostTestSupport::RecordingDemand;
	using TdHostTestSupport::RecordingProducts;
	using TdV2::TdHostConnection;
	using Vpv::Skeleton::SkeletonModule;

	constexpr int kWidth = 1920;
	constexpr int kHeight = 1080;

	// Extends RecordingDemand to also observe ahead-demand declarations and WindowBoardOf lookups.
	struct AheadRecordingDemand : public RecordingDemand
	{
		unsigned long long setRaisingWithAhead = 0;
		unsigned long long windowBoardQueries = 0;
		uint16_t lastAheadNeed = 0;
		std::string lastAheadConsumer;

		unsigned long long AllCalls() const
		{
			return TotalCalls() + setRaisingWithAhead + windowBoardQueries;
		}

		void SetRaisingExternalDemandWithAhead(const void* host, const void* owner,
			const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside,
			const std::string& reason, uint16_t aheadNeed, const char* aheadConsumer = nullptr) override
		{
			++setRaisingWithAhead;
			lastAheadNeed = aheadNeed;
			lastAheadConsumer = aheadConsumer != nullptr ? aheadConsumer : "";
			SetRaisingExternalDemand(host, owner, consumers, publishedOutside, reason);
		}

		const VpSkeleton::QueueWindowBoard* WindowBoardOf(const void*) const override
		{
			++const_cast<AheadRecordingDemand*>(this)->windowBoardQueries;
			return nullptr;
		}
	};

	VpvRenderer::Fields FieldsWithMode(const char* temporalDetail)
	{
		VpvRenderer::Fields f;
		f.temporalDetail = temporalDetail;
		return f;
	}

	void PublishProducts(RecordingProducts& p, uint64_t seq)
	{
		p.p15[seq] = TdHostTestSupport::P15Record(seq, QualityPattern::FrameRole::Peak, true);
		p.p16[seq] = TdHostTestSupport::P16Entry(seq, 1.25, 8.0, 0x2468u + static_cast<uint32_t>(seq));
		p.focus[seq] = TdHostTestSupport::FocusBytes(kWidth, kHeight, 2, 3,
			static_cast<uint16_t>(FocusMap::kValid | FocusMap::kChanged), 0.5f);
	}

	TdHostConnection::Frame MakeFrame(const VpvRenderer::Fields& settings, bool originalPathway,
		const void* host, uint64_t seq, int lookaheadFrames,
		Vpv::Skeleton::IExternalDemand* demand, RecordingProducts* products)
	{
		TdHostConnection::Frame f;
		f.settings = &settings;
		f.originalPathway = originalPathway;
		f.host = host;
		f.seq = seq;
		f.width = kWidth;
		f.height = kHeight;
		f.timeUs = static_cast<int64_t>(seq) * 41708;
		f.demand = demand;
		f.products = products;
		f.lookaheadFrames = lookaheadFrames;
		f.windowBoard = nullptr;
		return f;
	}

	// Deterministic pure-CPU skeleton rig (no disk config, no worker threads, no device queries).
	struct SkeletonWindowRig
	{
		uint64_t clockUs = 1000;
		int hostStorage = 0;
		SkeletonModule sk;

		SkeletonWindowRig()
			: sk([](ConfigFile&) { return false; }, [this]() { return clockUs += 40000; })
		{
			sk.SetWorkerThreadsForTesting(false);
			sk.SetCardForTesting(VpSkeleton::CardProfile{});
			sk.MemoFor(Host(), 1);
		}

		~SkeletonWindowRig()
		{
			RE::LifecycleFacts fin;
			fin.host = Host();
			fin.kind = RE::Lifecycle::Shutdown;
			sk.OnLifecycle(fin);
		}

		const void* Host() const { return &hostStorage; }

		void SetQueueAhead(uint8_t laneLeadFrames)
		{
			SkeletonModule::QueueShape q;
			q.renderAhead = 0;
			q.laneLead = laneLeadFrames;
			q.lookAheadWalk = 0;
			sk.SetQueueForTesting(Host(), q);
		}

		void Begin(int64_t seq)
		{
			RE::FrameContext c;
			c.host = Host();
			c.phase = RE::FramePhase::Begin;
			c.seq = seq;
			sk.OnFrame(c);
		}
	};

	struct ConnectionGuard
	{
		explicit ConnectionGuard(TdHostConnection& c) : conn(c) {}
		TdHostConnection& conn;
		~ConnectionGuard() { conn.Release(); }
	};

	// Pure-CPU IVectorEngine probe to verify whether SkeletonModule::CollectExternal pushes SetCameraFitWanted(true).
	struct RecordingVectorEngine : public VpMotion::IVectorEngine
	{
		bool fitWanted = false;
		int fitCalls = 0;
		int fitWantedTrueCalls = 0;

		uint64_t LatestVerifiedFieldSeq() const override { return 0; }
		uint64_t FieldEra() const override { return 1; }
		bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
		float FieldScale() const override { return 1.0f; }
		bool GlobalFromEngine() const override { return false; }
		bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
		bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
		bool FlowIsCpuResident() const override { return false; }
		bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
		void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
		void SetCameraFitWanted(bool wanted) override
		{
			fitWanted = wanted;
			++fitCalls;
			if (wanted)
				++fitWantedTrueCalls;
		}
	};

	// Pure-CPU SkeletonModule + ResyncExtension + SourceFrameTap rig to drive CollectExternal / SetCameraFitWanted.
	struct CameraFitLaneRig
	{
		static constexpr uint32_t kTapW = 64;
		static constexpr uint32_t kTapH = 48;
		static constexpr size_t kTapFrames = 8;

		struct FakeHost
		{
			VpResync::Shadow resync;
			VpResync::Drive resyncDrive;
			Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
		};

		uint64_t clockUs = 1000;
		SkeletonModule sk;
		Vpv::Resync::ResyncExtension resyncExt;
		FakeHost host;
		std::vector<uint16_t> luma;

		CameraFitLaneRig()
			: sk([](ConfigFile&) { return false; }, [this]() { return clockUs += 40000; })
			, luma(kTapFrames * kTapW * kTapH, uint16_t(512))
		{
			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0;
			sk.SetCardForTesting(card);
			sk.SetWorkerThreadsForTesting(false);
		}

		~CameraFitLaneRig()
		{
			RE::LifecycleFacts fin;
			fin.host = Host();
			fin.kind = RE::Lifecycle::Shutdown;
			sk.OnLifecycle(fin);
		}

		const void* Host() const { return &host; }

		void Activate()
		{
			RE::LifecycleFacts resyncSettings;
			resyncSettings.host = Host();
			resyncSettings.kind = RE::Lifecycle::SettingsApplied;
			resyncSettings.subject = "on";
			resyncSettings.code = 0;
			resyncSettings.value = 0.0;
			resyncExt.OnLifecycle(resyncSettings);

			RE::LifecycleFacts created;
			created.host = Host();
			created.kind = RE::Lifecycle::GpuCreated;
			sk.OnLifecycle(created);
		}

		VpSkeleton::SourceFrameView View(uint64_t seq) const
		{
			VpSkeleton::SourceFrameView v;
			v.seq = seq;
			v.luma = luma.data() + static_cast<size_t>(seq % kTapFrames) * kTapW * kTapH;
			v.width = kTapW;
			v.height = kTapH;
			v.strideSamples = kTapW;
			v.msbShift = 6;
			return v;
		}

		void RunFrame(int64_t seq)
		{
			RE::IngressContext ic;
			ic.host = Host();
			ic.seq = seq;
			ic.queueGeneration = 1;
			ic.stateKey = 0x1000;
			ic.formatKey = 7;
			ic.frameCounter = seq;
			ic.timestamp = seq * 1000;
			ic.ticksPerSecond = 24000;
			ic.measuredRateHz = 24.0;
			resyncExt.OnIngress(ic);

			if (seq == 1)
				VpFrameAnalysis::SourceFrameTap::Deliver(Host(), View(1));
			VpFrameAnalysis::SourceFrameTap::Deliver(Host(), View(static_cast<uint64_t>(seq) + 1u));

			RE::FrameContext beginCtx;
			beginCtx.host = Host();
			beginCtx.phase = RE::FramePhase::Begin;
			beginCtx.seq = seq;
			resyncExt.OnFrame(beginCtx);
			sk.OnFrame(beginCtx);

			RE::FrameContext afterCtx;
			afterCtx.host = Host();
			afterCtx.phase = RE::FramePhase::AfterRender;
			afterCtx.seq = seq;
			sk.OnFrame(afterCtx);
		}
	};

	TEST_CLASS(TdLookaheadSixTests)
	{
	public:
		// Contract 1 (Blueprint 6.5): Switching look-ahead 4 <-> 6 while TD is active starts a new GateEpoch
		// and emits exact decision text naming "6 ahead"; while TD is off, switching 4 <-> 6 keeps Key() == 0
		// with zero epoch reset (negative control).
		TEST_METHOD(TdEpochResetsWhenLookaheadSwitches4To6WhileActive)
		{
			const int kFour = DelayBudget::kDesignDepth;
			const int kSix = static_cast<int>(VpSkeleton::kAheadCeiling);
			Assert::AreEqual(4, kFour, L"contract constant: DelayBudget::kDesignDepth == 4");
			Assert::AreEqual(6, kSix, L"contract constant: VpSkeleton::kAheadCeiling == 6");

			RenderAhead::GateEpoch epoch;
			const uint64_t kGen = 1u;
			const double kCadence = 2.5;
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"initial call establishes the epoch");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"second call with identical generation/cadence is settled");

			// Negative control: while temporal_detail == "off", switching 4 <-> 6 keeps Key() == 0 and triggers zero reset.
			const RenderAhead::TdEpochState off4 = RenderAhead::TdEpochStateFor("off", kFour);
			const RenderAhead::TdEpochState off6 = RenderAhead::TdEpochStateFor("off", kSix);
			const RenderAhead::TdEpochState unknown6 = RenderAhead::TdEpochStateFor("invalid_mode", kSix);
			Assert::IsTrue(off4.mode == RenderAhead::TdEpochMode::Off, L"negative control: off@4 mode is Off");
			Assert::IsTrue(off6.mode == RenderAhead::TdEpochMode::Off, L"negative control: off@6 mode is Off");
			Assert::AreEqual(0, off4.aheadFrames, L"negative control: off@4 has 0 aheadFrames");
			Assert::AreEqual(0, off6.aheadFrames, L"negative control: off@6 has 0 aheadFrames");
			Assert::AreEqual(0u, off4.Key(), L"negative control: off@4 Key() == 0");
			Assert::AreEqual(0u, off6.Key(), L"negative control: off@6 Key() == 0");
			Assert::AreEqual(0u, unknown6.Key(), L"negative control: unknown mode Key() == 0");
			Assert::IsFalse(epoch.SetTdKey(off4.Key()), L"negative control: off@4 causes zero epoch reset");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"negative control: GateEpoch stays settled after off@4");
			Assert::IsFalse(epoch.SetTdKey(off6.Key()), L"negative control: switching off 4->6 causes zero epoch reset");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"negative control: GateEpoch stays settled after off 4->6");
			Assert::IsFalse(epoch.SetTdKey(off4.Key()), L"negative control: switching off 6->4 causes zero epoch reset");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"negative control: GateEpoch stays settled after off 6->4");

			// Enable temporal_detail = shadow at kDesignDepth (4).
			const RenderAhead::TdEpochState shadow4 = RenderAhead::TdEpochStateFor("shadow", kFour);
			Assert::IsTrue(shadow4.mode == RenderAhead::TdEpochMode::Shadow, L"shadow@4 mode");
			Assert::AreEqual(kFour, shadow4.aheadFrames, L"shadow@4 carries kDesignDepth");
			Assert::AreNotEqual(0u, shadow4.Key(), L"shadow@4 key is non-zero");
			Assert::IsTrue(epoch.SetTdKey(shadow4.Key()), L"off -> shadow@4 starts a new epoch");
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"GateEpoch reports changed on off -> shadow@4");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"GateEpoch settles after off -> shadow@4");
			Assert::IsFalse(epoch.SetTdKey(shadow4.Key()), L"re-applying shadow@4 is a no-op");
			Assert::AreEqual(
				std::string("temporal detail shadow, 4 ahead: the render-ahead gate starts again"),
				RenderAhead::TdEpochDecisionText(shadow4),
				L"shadow@4 exact decision text");

			// Switch active shadow from 4 -> 6: must change key, reset GateEpoch, and name "6 ahead".
			const RenderAhead::TdEpochState shadow6 = RenderAhead::TdEpochStateFor("shadow", kSix);
			Assert::IsTrue(shadow6.mode == RenderAhead::TdEpochMode::Shadow, L"shadow@6 mode");
			Assert::AreEqual(kSix, shadow6.aheadFrames, L"shadow@6 carries kAheadCeiling");
			Assert::AreNotEqual(shadow4.Key(), shadow6.Key(), L"shadow@6 key must differ from shadow@4 key");
			Assert::IsTrue(epoch.SetTdKey(shadow6.Key()), L"shadow 4->6 must start a new epoch");
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"GateEpoch must report changed after shadow 4->6");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"GateEpoch settles after shadow 4->6");
			const std::string text6 = RenderAhead::TdEpochDecisionText(shadow6);
			Assert::AreEqual(
				std::string("temporal detail shadow, 6 ahead: the render-ahead gate starts again"),
				text6,
				L"shadow@6 exact decision text naming 6 ahead");
			Assert::IsTrue(text6.find("6 ahead") != std::string::npos, L"decision text explicitly names '6 ahead'");

			// Switch active shadow back from 6 -> 4: starts another epoch.
			Assert::IsTrue(epoch.SetTdKey(shadow4.Key()), L"shadow 6->4 must start another epoch");
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"GateEpoch must report changed after shadow 6->4");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"GateEpoch settles after shadow 6->4");

			// Active "on" mode also distinguishes 4 vs 6 and clamps out-of-range depths to [kDesignDepth, kAheadCeiling].
			const RenderAhead::TdEpochState on4 = RenderAhead::TdEpochStateFor("on", kFour);
			const RenderAhead::TdEpochState on6 = RenderAhead::TdEpochStateFor("on", kSix);
			Assert::IsTrue(on4.mode == RenderAhead::TdEpochMode::On && on6.mode == RenderAhead::TdEpochMode::On, L"on mode preserved");
			Assert::AreNotEqual(on4.Key(), on6.Key(), L"on@4 and on@6 keys must differ");
			Assert::AreNotEqual(shadow6.Key(), on6.Key(), L"shadow@6 and on@6 keys must differ");
			Assert::IsTrue(epoch.SetTdKey(on6.Key()), L"shadow@4 -> on@6 resets epoch");
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"GateEpoch reports changed on shadow@4 -> on@6");
			Assert::AreEqual(
				std::string("temporal detail on, 6 ahead: the render-ahead gate starts again"),
				RenderAhead::TdEpochDecisionText(on6),
				L"on@6 exact decision text");
			// Discrete {4, 6} snap symmetry (ec6e8658e): intermediate depth 5 snaps discretely to 4, matching
			// TdV2::ClampLookaheadFrames so RenderAheadPolicy and TdV2Settings never diverge; 6 stays 6.
			const RenderAhead::TdEpochState shadow5 = RenderAhead::TdEpochStateFor("shadow", 5);
			Assert::AreEqual(kFour, shadow5.aheadFrames, L"intermediate depth 5 snaps discretely to kDesignDepth (4)");
			Assert::AreEqual(TdV2::ClampLookaheadFrames(5), shadow5.aheadFrames,
				L"TdEpochStateFor('shadow', 5) matches TdV2::ClampLookaheadFrames(5)");
			Assert::AreEqual(shadow4.Key(), shadow5.Key(), L"shadow@5 produces the exact same epoch key as shadow@4");
			Assert::AreNotEqual(shadow6.Key(), shadow5.Key(),
				L"negative control: shadow@6 remains distinct from snapped shadow@5");
			const RenderAhead::TdEpochState on5 = RenderAhead::TdEpochStateFor("on", 5);
			Assert::AreEqual(kFour, on5.aheadFrames, L"on@5 snaps discretely to kDesignDepth (4)");
			Assert::AreEqual(on4.Key(), on5.Key(), L"on@5 matches on@4 epoch key");
			for (int d : { -4, 0, 1, 4, 5, 6, 7, 99 })
			{
				Assert::AreEqual(TdV2::ClampLookaheadFrames(d), RenderAhead::TdEpochStateFor("shadow", d).aheadFrames,
					L"RenderAhead::TdEpochStateFor matches TdV2::ClampLookaheadFrames across all depths");
			}

			// Returning to off resets once, then off 6 <-> 4 triggers zero further resets.
			Assert::IsTrue(epoch.SetTdKey(off6.Key()), L"active -> off resets epoch once");
			Assert::IsTrue(epoch.Changed(kGen, kCadence), L"GateEpoch reports changed on active -> off");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"GateEpoch settles after active -> off");
			Assert::IsFalse(epoch.SetTdKey(off4.Key()), L"negative control: off 6->4 after deactivate triggers zero reset");
			Assert::IsFalse(epoch.Changed(kGen, kCadence), L"negative control: GateEpoch stays settled");
		}

		// Contract 2 (Blueprint 6.5): Active TdHostConnection with lookaheadFrames = 6 declares ahead demand to
		// SkeletonModule::WindowBoardOf, derives aheadCompute == 6 (consumer "temporal detail", UsableLeadE == 6)
		// when queueAhead = 8, respects kAheadCeiling, and degrades visibly ("4 of 6 ahead") when queueAhead = 4.
		// Negative control: TD off or Original declares zero external ahead demand (K#10 zero-alloc fast path preserved).
		TEST_METHOD(TdSixAheadDeclaresNeedToQueueWindowAndRespectsCeiling)
		{
			const int kFour = DelayBudget::kDesignDepth;
			const int kSix = static_cast<int>(VpSkeleton::kAheadCeiling);

			SkeletonWindowRig rig;
			RecordingProducts products;
			for (uint64_t seq = 1; seq <= 20; ++seq)
				PublishProducts(products, seq);

			TdHostConnection conn;
			ConnectionGuard guard{ conn };

			const VpvRenderer::Fields offFields = FieldsWithMode("off");
			const VpvRenderer::Fields shadowFields = FieldsWithMode("shadow");

			// Negative control 1: TD off with lookaheadFrames = 6 and queueAhead = 8 -> zero external ahead demand.
			rig.SetQueueAhead(8);
			conn.OnFrame(MakeFrame(offFields, false, rig.Host(), 1, kSix, &rig.sk, &products));
			rig.Begin(1);
			Assert::IsFalse(conn.Active(), L"negative control (off): connection inactive");
			Assert::AreEqual(0, static_cast<int>(conn.AheadDeclared()), L"negative control (off): AheadDeclared() == 0");
			Assert::AreEqual(0, conn.UsableLeadE(), L"negative control (off): UsableLeadE() == 0");
			Assert::AreEqual(size_t(0), rig.sk.ExternalEntriesOf(rig.Host()), L"negative control (off): zero external demand entries");
			Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"negative control (off): no raise reason");
			const VpSkeleton::SkeletonMemo* const memo = rig.sk.MemoOf(rig.Host());
			Assert::IsNotNull(memo, L"fixture: host memo exists");
			Assert::IsFalse(memo->HasAheadDemands(), L"negative control (off): memo has no ahead demands (K#10 fast path)");
			const VpSkeleton::QueueWindowBoard* const board = rig.sk.WindowBoardOf(rig.Host());
			Assert::IsNotNull(board, L"fixture: WindowBoardOf returns live board");
			VpSkeleton::QueueWindow bw;
			Assert::IsTrue(board->Read(&bw), L"negative control (off): board published on Begin");
			Assert::AreEqual(8, static_cast<int>(bw.ahead), L"negative control (off): queueAhead is 8");
			Assert::AreEqual(0, static_cast<int>(bw.aheadCompute), L"negative control (off): aheadCompute == 0");
			Assert::IsTrue(bw.aheadBinding == VpSkeleton::AheadBinding::NoConsumer,
				L"negative control (off): AheadBinding::NoConsumer");

			// Negative control 2: Original pathway with temporal_detail = shadow and lookaheadFrames = 6 -> zero ahead demand.
			conn.OnFrame(MakeFrame(shadowFields, true, rig.Host(), 2, kSix, &rig.sk, &products));
			rig.Begin(2);
			Assert::IsFalse(conn.Active(), L"negative control (Original): connection inactive");
			Assert::AreEqual(0, static_cast<int>(conn.AheadDeclared()), L"negative control (Original): AheadDeclared() == 0");
			Assert::AreEqual(0, conn.UsableLeadE(), L"negative control (Original): UsableLeadE() == 0");
			Assert::AreEqual(size_t(0), rig.sk.ExternalEntriesOf(rig.Host()), L"negative control (Original): zero external demand");
			Assert::IsTrue(board->Read(&bw), L"negative control (Original): board readable");
			Assert::AreEqual(0, static_cast<int>(bw.aheadCompute), L"negative control (Original): aheadCompute == 0");
			Assert::IsTrue(bw.aheadBinding == VpSkeleton::AheadBinding::NoConsumer,
				L"negative control (Original): AheadBinding::NoConsumer");

			// Active TD with lookaheadFrames = 6 and queueAhead = 8:
			// Frame 10 declares TD's external ahead demand; Begin(10) derives QueueWindow; Frame 11 reads live WindowBoardOf.
			conn.OnFrame(MakeFrame(shadowFields, false, rig.Host(), 10, kSix, &rig.sk, &products));
			Assert::IsTrue(conn.Active(), L"active TD@6: connection active");
			Assert::AreEqual(kSix, static_cast<int>(conn.AheadDeclared()), L"active TD@6: AheadDeclared() == 6");
			Assert::AreEqual(size_t(1), rig.sk.ExternalEntriesOf(rig.Host()), L"active TD@6: one external demand registered");

			rig.Begin(10);
			const VpSkeleton::QueueWindow w8 = memo->Window();
			Assert::AreEqual(8, static_cast<int>(w8.ahead), L"queueAhead = 8 propagated into memo window");
			Assert::AreEqual(kSix, static_cast<int>(w8.aheadCompute), L"queueAhead = 8 with TD@6 derives aheadCompute == 6");
			Assert::IsTrue(w8.aheadBinding == VpSkeleton::AheadBinding::Consumer, L"binding is Consumer when queue >= 6");
			Assert::AreEqual(std::string("temporal detail"), std::string(w8.aheadBy), L"binding consumer is 'temporal detail'");
			Assert::IsTrue(board->Read(&bw), L"WindowBoardOf readable after Begin(10)");
			Assert::AreEqual(kSix, static_cast<int>(bw.aheadCompute), L"WindowBoardOf aheadCompute == 6");
			Assert::IsTrue(bw.aheadBinding == VpSkeleton::AheadBinding::Consumer, L"WindowBoardOf aheadBinding == Consumer");

			conn.OnFrame(MakeFrame(shadowFields, false, rig.Host(), 11, kSix, &rig.sk, &products));
			Assert::AreEqual(kSix, conn.UsableLeadE(), L"queueAhead = 8 -> UsableLeadE() == 6");
			const std::string statusFull = conn.StatusLine();
			Assert::IsTrue(statusFull.find("lead E=6/6") != std::string::npos, L"Ctrl+I reports lead E=6/6 when satisfied");
			Assert::IsTrue(statusFull.find("of 6 ahead") == std::string::npos, L"no shortfall text when 6 of 6 ahead fits");

			// Ceiling check: an external demand requesting > kAheadCeiling (10) with queueAhead = 8 clamps at ceiling 6.
			int extraOwner = 0;
			VpSkeleton::ConsumerDecl overDecl;
			overDecl.id = 0x7F01u;
			overDecl.name = "over-ceiling probe";
			VpSkeleton::AddConsume(overDecl, VpSkeleton::kQualityPattern, 0);
			rig.sk.SetRaisingExternalDemandWithAhead(rig.Host(), &extraOwner, { overDecl }, {},
				"over-ceiling probe", 10u, "over-ceiling probe");
			rig.Begin(12);
			const VpSkeleton::QueueWindow wCeil = memo->Window();
			Assert::AreEqual(kSix, static_cast<int>(wCeil.aheadCompute), L"ceiling clamps >6 external request to kAheadCeiling == 6");
			Assert::IsTrue(wCeil.aheadBinding == VpSkeleton::AheadBinding::Ceiling, L"binding is Ceiling when request > 6 and queue == 8");
			Assert::IsTrue(VpSkeleton::AheadComputeText(wCeil).find("ceiling 6") != std::string::npos,
				L"AheadComputeText visibly names ceiling 6");
			rig.sk.ClearExternalDemand(rig.Host(), &extraOwner);

			// Shortfall check: queueAhead = 4 with TD lookaheadFrames = 6 -> aheadCompute == 4, UsableLeadE == 4,
			// Ctrl+I status visibly reports "4 of 6 ahead".
			rig.SetQueueAhead(4);
			rig.Begin(13);
			const VpSkeleton::QueueWindow w4 = memo->Window();
			Assert::AreEqual(4, static_cast<int>(w4.ahead), L"queueAhead = 4 propagated into memo window");
			Assert::AreEqual(4, static_cast<int>(w4.aheadCompute), L"queueAhead = 4 caps aheadCompute to 4");
			Assert::IsTrue(w4.aheadBinding == VpSkeleton::AheadBinding::Queue, L"binding is Queue when queueAhead < requested");
			Assert::AreEqual(std::string("temporal detail"), std::string(w4.aheadBy), L"binding consumer stays 'temporal detail'");
			Assert::IsTrue(board->Read(&bw), L"WindowBoardOf readable after Begin(13)");
			Assert::AreEqual(4, static_cast<int>(bw.aheadCompute), L"WindowBoardOf aheadCompute == 4");
			Assert::IsTrue(bw.aheadBinding == VpSkeleton::AheadBinding::Queue, L"WindowBoardOf aheadBinding == Queue");

			conn.OnFrame(MakeFrame(shadowFields, false, rig.Host(), 13, kSix, &rig.sk, &products));
			Assert::AreEqual(kSix, static_cast<int>(conn.AheadDeclared()), L"requested ahead remains 6");
			Assert::AreEqual(4, conn.UsableLeadE(), L"queueAhead = 4 -> UsableLeadE() == 4");
			const std::string statusShort = conn.StatusLine();
			Assert::AreEqual(statusShort, conn.StatusShown(), L"StatusShown matches StatusLine on shortfall");
			Assert::IsTrue(statusShort.find("lead E=4/6") != std::string::npos, L"Ctrl+I reports lead E=4/6");
			Assert::IsTrue(statusShort.find("4 of 6 ahead") != std::string::npos,
				L"Ctrl+I visibly reports shortfall '4 of 6 ahead'");

			// Switching TD request back to 4 on queueAhead = 4 clears the shortfall text.
			conn.OnFrame(MakeFrame(shadowFields, false, rig.Host(), 14, kFour, &rig.sk, &products));
			rig.Begin(14);
			conn.OnFrame(MakeFrame(shadowFields, false, rig.Host(), 15, kFour, &rig.sk, &products));
			Assert::AreEqual(kFour, static_cast<int>(conn.AheadDeclared()), L"switched to 4: AheadDeclared() == 4");
			Assert::AreEqual(kFour, conn.UsableLeadE(), L"switched to 4 on queueAhead = 4: UsableLeadE() == 4");
			Assert::IsTrue(conn.StatusLine().find("lead E=4/4") != std::string::npos, L"Ctrl+I reports lead E=4/4");
			Assert::IsTrue(conn.StatusLine().find("of 4 ahead") == std::string::npos, L"no shortfall once requested matches queue");

			// Releasing withdraws external ahead demand and restores AheadBinding::NoConsumer (K#10 fast path).
			conn.Release();
			rig.Begin(16);
			Assert::AreEqual(0, static_cast<int>(conn.AheadDeclared()), L"released: AheadDeclared() == 0");
			Assert::AreEqual(0, conn.UsableLeadE(), L"released: UsableLeadE() == 0");
			Assert::AreEqual(size_t(0), rig.sk.ExternalEntriesOf(rig.Host()), L"released: external entry withdrawn");
			Assert::IsTrue(board->Read(&bw), L"released: board updated");
			Assert::AreEqual(0, static_cast<int>(bw.aheadCompute), L"released: aheadCompute returns to 0");
			Assert::IsTrue(bw.aheadBinding == VpSkeleton::AheadBinding::NoConsumer, L"released: AheadBinding::NoConsumer");
		}

		// Contract 3 (Blueprint 6.5): DelayBudget::Compute honours maxDepth = kAheadCeiling (6) at 59.94p inside
		// 250 ms without ever exceeding budgetMs at 23.976p (floors safely to <= 4).
		// Negative control: default maxDepth = kDesignDepth (4) caps at 4 on the exact same 59.94p / 250 ms inputs,
		// and maxDepth = 99 clamps strictly at kAheadCeiling == 6.
		TEST_METHOD(DelayBudgetHonoursSixAheadAt60pWithoutExceeding250MsAt24p)
		{
			const int kFour = DelayBudget::kDesignDepth;
			const int kSix = static_cast<int>(VpSkeleton::kAheadCeiling);
			const double kRate60 = 60000.0 / 1001.0;
			const double kRate24 = 24000.0 / 1001.0;

			DelayBudget::Inputs base60;
			base60.budgetMs = 250.0;
			base60.sourceFps = kRate60;
			base60.refreshHz = kRate60;
			base60.swapchainFrames = DelayBudget::kSwapchainFrames;
			base60.displayPhaseRefreshes = 1;
			base60.processingMs = DelayBudget::kProcessingAllowanceMs;

			// Negative control: default maxDepth == kDesignDepth (4) caps at 4 on the exact same 59.94p / 250 ms inputs.
			Assert::AreEqual(kFour, base60.maxDepth, L"default DelayBudget::Inputs::maxDepth stays kDesignDepth (4)");
			const DelayBudget::Plan planDefault60 = DelayBudget::Compute(base60);
			Assert::IsTrue(planDefault60.feasible, L"negative control: 59.94p @ 250 ms is feasible");
			Assert::AreEqual(kFour, planDefault60.queueFrames,
				L"negative control: default maxDepth caps queueFrames at 4 even when 6 frames fit in 250 ms");

			// Explicit 6-ahead request at 59.94p / 250 ms yields queueFrames == 6 and fits strictly inside 250 ms.
			DelayBudget::Inputs in60 = base60;
			in60.maxDepth = kSix;
			const DelayBudget::Plan planSix60 = DelayBudget::Compute(in60);
			Assert::IsTrue(planSix60.feasible, L"6-ahead at 59.94p @ 250 ms is feasible");
			Assert::IsFalse(planSix60.degraded, L"6-ahead is not degraded");
			Assert::AreEqual(kSix, planSix60.queueFrames, L"6-ahead at 59.94p @ 250 ms yields queueFrames == 6");
			Assert::IsTrue(planSix60.queueFrames > planDefault60.queueFrames,
				L"6-ahead genuinely exceeds default design depth on identical 59.94p inputs");
			Assert::IsTrue(planSix60.fixedMs + planSix60.queueMs <= in60.budgetMs + 1e-6,
				L"6-ahead at 59.94p stays within 250 ms budget");
			Assert::IsTrue(planSix60.paddingMs >= -1e-6, L"paddingMs is non-negative");
			Assert::IsTrue(std::fabs((planSix60.fixedMs + planSix60.queueMs + planSix60.paddingMs) - in60.budgetMs) < 1e-6,
				L"fixed + queue + padding equals exact budgetMs");

			// Negative control / ceiling clamp: maxDepth = 99 clamps strictly at VpSkeleton::kAheadCeiling (6).
			DelayBudget::Inputs inOver60 = base60;
			inOver60.maxDepth = 99;
			const DelayBudget::Plan planOver60 = DelayBudget::Compute(inOver60);
			Assert::AreEqual(kSix, planOver60.queueFrames, L"maxDepth = 99 clamps strictly at kAheadCeiling == 6");
			Assert::IsTrue(planOver60.fixedMs + planOver60.queueMs <= inOver60.budgetMs + 1e-6,
				L"clamped 6-ahead stays within budget");

			// Negative / zero maxDepth guard.
			DelayBudget::Inputs inNeg = base60;
			inNeg.maxDepth = -5;
			const DelayBudget::Plan planNeg = DelayBudget::Compute(inNeg);
			Assert::IsFalse(planNeg.feasible, L"negative maxDepth is infeasible");
			Assert::AreEqual(0, planNeg.queueFrames, L"negative maxDepth produces 0 queueFrames");

			// 200 ms AVR-safe budget at 59.94p also fits 6 frames cleanly inside 200 ms.
			DelayBudget::Inputs inAvr60 = in60;
			inAvr60.budgetMs = 200.0;
			const DelayBudget::Plan planAvr60 = DelayBudget::Compute(inAvr60);
			Assert::IsTrue(planAvr60.feasible, L"6-ahead at 59.94p @ 200 ms is feasible");
			Assert::AreEqual(kSix, planAvr60.queueFrames, L"6-ahead fits inside 200 ms at 59.94p");
			Assert::IsTrue(planAvr60.fixedMs + planAvr60.queueMs <= 200.0 + 1e-6, L"never exceeds 200 ms AVR-safe budget");

			// 23.976p @ 250 ms with maxDepth = 6: must floor safely to <= 4 and NEVER exceed 250 ms!
			DelayBudget::Inputs in24 = in60;
			in24.sourceFps = kRate24;
			const DelayBudget::Plan plan24 = DelayBudget::Compute(in24);
			Assert::IsTrue(plan24.feasible, L"23.976p @ 250 ms is feasible");
			Assert::IsTrue(plan24.queueFrames <= kFour, L"23.976p @ 250 ms floors safely to <= 4 frames");
			Assert::IsTrue(plan24.queueFrames >= DelayBudget::kMinimumDepth, L"23.976p @ 250 ms stays at or above kMinimumDepth");
			Assert::IsTrue(plan24.fixedMs + plan24.queueMs <= in24.budgetMs + 1e-6,
				L"23.976p @ 250 ms total fixed + queue never exceeds budgetMs");
			Assert::IsTrue(plan24.paddingMs >= -1e-6, L"23.976p @ 250 ms paddingMs is non-negative");

			// Boundary proof: even with zero fixed overhead, 6 frames of 23.976p = 250.25 ms > 250.0 ms, so it must NOT select 6.
			DelayBudget::Inputs in24ZeroFixed;
			in24ZeroFixed.budgetMs = 250.0;
			in24ZeroFixed.sourceFps = kRate24;
			in24ZeroFixed.refreshHz = kRate60;
			in24ZeroFixed.swapchainFrames = 0;
			in24ZeroFixed.displayPhaseRefreshes = 0;
			in24ZeroFixed.processingMs = 0.0;
			in24ZeroFixed.maxDepth = kSix;
			const DelayBudget::Plan plan24ZeroFixed = DelayBudget::Compute(in24ZeroFixed);
			Assert::IsTrue(plan24ZeroFixed.queueFrames < kSix,
				L"6 frames of 23.976p (250.25 ms) exceeds 250 ms even with zero fixed cost and must floor below 6");
			Assert::IsTrue(plan24ZeroFixed.fixedMs + plan24ZeroFixed.queueMs <= 250.0 + 1e-6,
				L"zero-fixed 23.976p plan still never exceeds 250 ms");

			// Ladder walk from 6 steps down cleanly: 6 -> 5 -> 4 -> 3 -> 2 -> false.
			int cur = planSix60.queueFrames;
			for (int expected = kSix - 1; expected >= DelayBudget::kMinimumDepth; --expected)
			{
				DelayBudget::Plan lower;
				Assert::IsTrue(DelayBudget::NextLowerQueueFrames(in60, cur, &lower), L"NextLowerQueueFrames steps down from 6");
				Assert::AreEqual(expected, lower.queueFrames, L"exact monotonic step down");
				Assert::IsTrue(lower.fixedMs + lower.queueMs <= in60.budgetMs + 1e-6, L"stepped-down plan stays within budget");
				cur = lower.queueFrames;
			}
			DelayBudget::Plan belowMin;
			Assert::IsFalse(DelayBudget::NextLowerQueueFrames(in60, cur, &belowMin), L"cannot step below kMinimumDepth");
		}

		// Contract 4 (Blueprint 6.5, OD:1189): Active TD (WantsVectors() == true) does NOT start the motion engine
		// when all starters are off (Mode::Off / Reason::ReuseOnly, producer == false, estimate == false).
		// Negative control / active starter leg: on the exact same input with de-judder starter ON,
		// VectorDemand::DecideForHost serves Consumer::TemporalDetail (reuse-only).
		TEST_METHOD(TdDoesNotStartMotionEngine)
		{
			Assert::IsFalse(VectorDemand::Starts(VectorDemand::Consumer::TemporalDetail),
				L"OD:1189: Consumer::TemporalDetail is never a motion-engine starter");
			Assert::IsTrue(VectorDemand::ReuseOnly(VectorDemand::Consumer::TemporalDetail),
				L"OD:1189: Consumer::TemporalDetail is ReuseOnly");

			const int kSix = static_cast<int>(VpSkeleton::kAheadCeiling);
			const VpvRenderer::Fields shadowFields = FieldsWithMode("shadow");
			AheadRecordingDemand demand;
			RecordingProducts products;
			PublishProducts(products, 100);
			int hostStorage = 0;

			TdHostConnection conn;
			ConnectionGuard guard{ conn };
			conn.OnFrame(MakeFrame(shadowFields, false, &hostStorage, 100, kSix, &demand, &products));
			Assert::IsTrue(conn.Active(), L"fixture: TD connection is active");
			Assert::IsTrue(conn.WantsVectors(), L"fixture: active TD connection reports WantsVectors() == true");
			Assert::AreEqual(kSix, static_cast<int>(conn.AheadDeclared()), L"fixture: TD connection declared 6-ahead");

			VectorDemand::Input in;
			in.enabled = true;
			in.slotsRun = true;
			in.lowLatency = false;
			in.queueAheadCapacity = kSix;
			in.smoothMotion = false;
			in.interlaced = false;
			in.pairsExpected = true;
			in.synthesisRunsProducer = false;   // all motion starters OFF
			in.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)] = conn.WantsVectors();

			const VectorDemand::Decision dIdle = VectorDemand::DecideForHost(in);
			Assert::IsTrue(dIdle.mode == VectorDemand::Mode::Off, L"OD:1189: TD alone leaves motion engine Mode::Off");
			Assert::IsTrue(dIdle.reason == VectorDemand::Reason::ReuseOnly, L"OD:1189: reason is Reason::ReuseOnly");
			Assert::IsFalse(dIdle.producer, L"OD:1189: TD alone does not start vector producer");
			Assert::IsFalse(dIdle.estimate, L"OD:1189: TD alone does not run matcher estimate");
			Assert::IsFalse(dIdle.Serves(VectorDemand::Consumer::TemporalDetail),
				L"OD:1189: TD is not served when no starter runs the engine");
			const unsigned tdBit = 1u << static_cast<int>(VectorDemand::Consumer::TemporalDetail);
			Assert::AreEqual(tdBit, dIdle.reuseOnly & tdBit, L"TD recorded in reuseOnly mask");
			Assert::AreEqual(tdBit, dIdle.unserved & tdBit, L"TD recorded in unserved mask");

			// Negative control / active starter leg: exact same input with de-judder starter active -> TD reuses vectors.
			VectorDemand::Input inWithDejudder = in;
			inWithDejudder.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = true;
			inWithDejudder.synthesisRunsProducer = VectorDemand::SynthesisRunsProducer(
				/*dejudderPresent=*/true,
				/*dejudderEstimating=*/true,
				/*dejudderCanEngage=*/true,
				/*hiccupWanted=*/false,
				/*opticalFlow=*/true,
				/*motionAheadFrames=*/kSix,
				/*lowLatency=*/false);
			Assert::IsTrue(inWithDejudder.synthesisRunsProducer, L"control: de-judder starter runs producer");

			const VectorDemand::Decision dReuse = VectorDemand::DecideForHost(inWithDejudder);
			Assert::IsTrue(dReuse.mode == VectorDemand::Mode::Forward,
				L"active starter leg: engine runs Mode::Forward when de-judder starter is on");
			Assert::IsTrue(dReuse.producer, L"active starter leg: producer runs for starter");
			Assert::IsTrue(dReuse.Serves(VectorDemand::Consumer::TemporalDetail),
				L"active starter leg: TD reuses vectors when de-judder starter is on");
			Assert::AreEqual(0u, dReuse.reuseOnly, L"active starter leg: reuseOnly mask cleared when starter runs");

			// Non-synthesis starter leg (SigmaDelta): also serves TD as a reuse-only consumer.
			VectorDemand::Input inWithSigmaDelta = in;
			inWithSigmaDelta.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)] = true;
			const VectorDemand::Decision dSigma = VectorDemand::DecideForHost(inWithSigmaDelta);
			Assert::IsTrue(dSigma.mode == VectorDemand::Mode::Forward, L"SigmaDelta starter runs engine");
			Assert::IsTrue(dSigma.Serves(VectorDemand::Consumer::TemporalDetail), L"TD reuses vectors under SigmaDelta starter");

			// Negative control: once TD releases, WantsVectors() == false and de-judder no longer serves TD.
			conn.Release();
			Assert::IsFalse(conn.WantsVectors(), L"released TD no longer wants vectors");
			VectorDemand::Input inAfterRelease = inWithDejudder;
			inAfterRelease.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)] = conn.WantsVectors();
			const VectorDemand::Decision dNoTd = VectorDemand::DecideForHost(inAfterRelease);
			Assert::IsFalse(dNoTd.Serves(VectorDemand::Consumer::TemporalDetail),
				L"released TD is not served even while de-judder runs");

			// Direct SkeletonModule::CollectExternal check (OD:1189, commit 030b60327):
			// Active TdHostConnection declares CameraConsumer::TemporalDetail on SkeletonModule, which MUST NOT
			// raise wantsCameraFit / IVectorEngine::SetCameraFitWanted(true) when no motion starter runs.
			{
				RecordingVectorEngine engine;
				CameraFitLaneRig camRig;
				camRig.sk.SetEngineProviderForTesting([&engine](const void*) { return &engine; });

				RecordingProducts camProducts;
				for (uint64_t seq = 1; seq <= 6; ++seq)
					PublishProducts(camProducts, seq);

				TdHostConnection tdCamConn;
				ConnectionGuard tdCamGuard{ tdCamConn };
				tdCamConn.OnFrame(MakeFrame(shadowFields, false, camRig.Host(), 1, kSix, &camRig.sk, &camProducts));
				Assert::IsTrue(tdCamConn.Active(), L"fixture: TD connection active on SkeletonModule");
				Assert::AreEqual(size_t(1), camRig.sk.ExternalEntriesOf(camRig.Host()),
					L"fixture: TD registered external demand (with CameraConsumer::TemporalDetail)");

				camRig.Activate();
				camRig.RunFrame(1);
				camRig.RunFrame(2);

				Assert::IsTrue(camRig.sk.Active(camRig.Host()), L"fixture: TD raising demand activated skeleton lane");
				VpSkeleton::AnalysisLane* const lane = camRig.sk.LaneOf(camRig.Host());
				Assert::IsNotNull(lane, L"fixture: skeleton lane configured");
				const std::shared_ptr<VpSkeleton::LaneState> laneState = lane->State();
				Assert::IsTrue(laneState != nullptr && laneState->graph.valid,
					L"fixture: skeleton lane graph valid (CollectExternal ran)");
				Assert::IsFalse(engine.fitWanted,
					L"OD:1189: TD's CameraConsumer::TemporalDetail must NOT raise wantsCameraFit");
				Assert::AreEqual(0, engine.fitWantedTrueCalls,
					L"OD:1189: SetCameraFitWanted(true) must never be called for TD alone");

				RE::Context cmdCtx;
				cmdCtx.host = camRig.Host();
				std::string statusReply;
				Assert::IsTrue(camRig.sk.OnCommand(cmdCtx, "skeleton", "status", statusReply),
					L"skeleton status command succeeded");
				Assert::IsTrue(statusReply.find("camera fit wanted") == std::string::npos,
					L"OD:1189: skeleton status must not report camera fit wanted for TD alone");

				// Negative control on the exact same SkeletonModule: a non-TD starter camera consumer
				// (CameraConsumer::DejudderWarp) DOES raise wantsCameraFit / SetCameraFitWanted(true).
				int dejudderOwner = 0;
				const std::vector<VpSkeleton::ConsumerDecl> dejudderCam = {
					CameraLink::DeclarationOf(CameraLink::CameraConsumer::DejudderWarp)
				};
				camRig.sk.SetExternalDemand(camRig.Host(), &dejudderOwner, dejudderCam,
					{ VpSkeleton::kP7CameraFit, VpSkeleton::kP8CameraLabels });
				camRig.RunFrame(3);
				camRig.RunFrame(4);

				Assert::IsTrue(engine.fitWanted,
					L"negative control: non-TD DejudderWarp camera consumer DOES raise wantsCameraFit");
				Assert::IsTrue(engine.fitWantedTrueCalls > 0,
					L"negative control: SetCameraFitWanted(true) called for DejudderWarp");
				statusReply.clear();
				Assert::IsTrue(camRig.sk.OnCommand(cmdCtx, "skeleton", "status", statusReply),
					L"negative control: skeleton status command succeeded");
				Assert::IsTrue(statusReply.find("camera fit wanted") != std::string::npos,
					L"negative control: skeleton status reports camera fit wanted for DejudderWarp");

				// Withdrawing DejudderWarp while TD stays active clears SetCameraFitWanted(false).
				camRig.sk.ClearExternalDemand(camRig.Host(), &dejudderOwner);
				camRig.RunFrame(5);
				Assert::IsTrue(tdCamConn.Active(), L"TD remains active after DejudderWarp withdraws");
				Assert::IsFalse(engine.fitWanted,
					L"OD:1189: withdrawing non-TD starter while TD stays active drops wantsCameraFit to false");
			}
		}

		// Contract 5 (Blueprint 6.5): ParseTdV2Settings accepts "4" and "6", rejects "-4", "5", "8", "abc"
		// without mutating settings; Original pathway (and TD off) ignores lookaheadFrames = 6 with zero
		// demand calls, zero product reads, and zero GateEpoch changes.
		TEST_METHOD(TdLookaheadSettingsValidationAndOriginalBitIdentical)
		{
			const int kFour = DelayBudget::kDesignDepth;
			const int kSix = static_cast<int>(VpSkeleton::kAheadCeiling);

			// Defaults and helper predicates.
			TdV2::TdV2RuntimeSettings s;
			Assert::AreEqual(kFour, s.lookaheadFrames, L"default lookaheadFrames is DelayBudget::kDesignDepth (4)");
			Assert::IsTrue(TdV2::IsValidLookaheadFrames(kFour), L"4 is valid");
			Assert::IsTrue(TdV2::IsValidLookaheadFrames(kSix), L"6 is valid");
			for (int bad : { -4, 0, 2, 3, 5, 7, 8 })
				Assert::IsFalse(TdV2::IsValidLookaheadFrames(bad), L"non-{4,6} value rejected by IsValidLookaheadFrames");

			// ParseTdV2Settings accepts "6", " 6 ", and "4".
			std::string problem;
			Assert::IsTrue(TdV2::ParseTdV2Settings("td_lookahead_frames", "6", s, problem), L"accepts '6'");
			Assert::IsTrue(problem.empty(), L"no diagnostic on '6'");
			Assert::AreEqual(kSix, s.lookaheadFrames, L"stored 6");

			Assert::IsTrue(TdV2::ParseTdV2Settings("td_lookahead_frames", "4", s, problem), L"accepts '4'");
			Assert::IsTrue(problem.empty(), L"no diagnostic on '4'");
			Assert::AreEqual(kFour, s.lookaheadFrames, L"stored 4");

			Assert::IsTrue(TdV2::ParseTdV2Settings("td_lookahead_frames", " 6 ", s, problem), L"accepts trimmed ' 6 '");
			Assert::IsTrue(problem.empty(), L"no diagnostic on ' 6 '");
			Assert::AreEqual(kSix, s.lookaheadFrames, L"stored 6 from trimmed token");

			// Reject invalid tokens WITHOUT mutating settings (check from both 6 and 4 states).
			for (int initialDepth : { kSix, kFour })
			{
				s.lookaheadFrames = initialDepth;
				for (const char* badToken : { "-4", "5", "8", "abc", "", "4.0", "6.5", "0" })
				{
					problem.clear();
					const bool ok = TdV2::ParseTdV2Settings("td_lookahead_frames", badToken, s, problem);
					Assert::IsFalse(ok, L"invalid td_lookahead_frames token must be rejected");
					Assert::IsFalse(problem.empty(), L"rejected token must emit non-empty diagnostic");
					Assert::IsTrue(problem.find("td_lookahead_frames") != std::string::npos,
						L"diagnostic names td_lookahead_frames");
					Assert::AreEqual(initialDepth, s.lookaheadFrames,
						L"rejected token must NOT mutate existing lookaheadFrames");
				}
			}

			// VpvTdV2Settings helpers: ResolveLookaheadFrames, ToTdV2RuntimeSettings overload, and integer FieldRef Assign/ValueOf.
			VpvRenderer::Fields shadowFields = FieldsWithMode("shadow");
			std::string bridgeProblems;
			const TdV2::TdV2RuntimeSettings rs4 = VpvTdV2Settings::ToTdV2RuntimeSettings(shadowFields, kFour, &bridgeProblems);
			Assert::AreEqual(kFour, rs4.lookaheadFrames, L"bridge accepts 4");
			Assert::IsTrue(bridgeProblems.empty(), L"bridge emits zero problems for 4");

			const TdV2::TdV2RuntimeSettings rs6 = VpvTdV2Settings::ToTdV2RuntimeSettings(shadowFields, kSix, &bridgeProblems);
			Assert::AreEqual(kSix, rs6.lookaheadFrames, L"bridge accepts 6");
			Assert::IsTrue(bridgeProblems.empty(), L"bridge emits zero problems for 6");

			bridgeProblems.clear();
			const TdV2::TdV2RuntimeSettings rsBad = VpvTdV2Settings::ToTdV2RuntimeSettings(shadowFields, 5, &bridgeProblems);
			Assert::AreEqual(kFour, rsBad.lookaheadFrames, L"bridge falls back to default 4 on invalid 5");
			Assert::IsFalse(bridgeProblems.empty(), L"bridge visibly reports invalid lookaheadFrames 5");

			// Integer FieldRef seam (used by Wave B td_lookahead_frames): Assign/ValueOf round-trip 4 & 6 and reject 5.
			{
				VpvRenderer::Fields scratchFields;
				scratchFields.saturation = kFour;
				const VpvTdV2Settings::FieldRef intRef{ "td_lookahead_frames", nullptr, nullptr, &VpvRenderer::Fields::saturation };
				std::string assignProb;
				Assert::IsTrue(VpvTdV2Settings::Assign(scratchFields, intRef, "6", assignProb), L"integer FieldRef assigns '6'");
				Assert::AreEqual(std::string("6"), VpvTdV2Settings::ValueOf(scratchFields, intRef), L"integer FieldRef ValueOf == '6'");
				Assert::IsFalse(VpvTdV2Settings::Assign(scratchFields, intRef, "5", assignProb), L"integer FieldRef rejects '5'");
				Assert::AreEqual(kSix, scratchFields.saturation, L"rejected integer FieldRef Assign leaves field unmutated");
				Assert::IsTrue(VpvTdV2Settings::Assign(scratchFields, intRef, "4", assignProb), L"integer FieldRef assigns '4'");
				Assert::AreEqual(std::string("4"), VpvTdV2Settings::ValueOf(scratchFields, intRef), L"integer FieldRef ValueOf == '4'");
			}

			// Default-initialized TdHostConnection::Frame contract (ec6e8658e):
			// Frame::lookaheadFrames defaults to 0 (inherit from f.settings via ToTdV2RuntimeSettings) so callers like
			// LvrHostAccess.inl that leave Frame::lookaheadFrames untouched never clobber Wave B td_lookahead_frames = 6
			// back to 4; explicit non-zero values (6, 4, 5) override cleanly with discrete {4, 6} snapping.
			{
				TdHostConnection::Frame defaultFrame;
				Assert::AreEqual(0, defaultFrame.lookaheadFrames,
					L"TdHostConnection::Frame::lookaheadFrames must default to 0 (inherit from settings)");

				SkeletonWindowRig inheritRig;
				inheritRig.SetQueueAhead(8);
				RecordingProducts inheritProducts;
				for (uint64_t seq = 300; seq <= 306; ++seq)
					PublishProducts(inheritProducts, seq);

				TdHostConnection inheritConn;
				ConnectionGuard inheritGuard{ inheritConn };

				// Populate defaultFrame WITHOUT setting lookaheadFrames (remains 0): inherits ToTdV2RuntimeSettings (4).
				defaultFrame.settings = &shadowFields;
				defaultFrame.originalPathway = false;
				defaultFrame.host = inheritRig.Host();
				defaultFrame.seq = 300;
				defaultFrame.width = kWidth;
				defaultFrame.height = kHeight;
				defaultFrame.timeUs = 300 * 41708;
				defaultFrame.demand = &inheritRig.sk;
				defaultFrame.products = &inheritProducts;
				Assert::AreEqual(0, defaultFrame.lookaheadFrames, L"fixture: lookaheadFrames left at default 0");

				inheritConn.OnFrame(defaultFrame);
				inheritRig.Begin(300);
				defaultFrame.seq = 301;
				defaultFrame.timeUs = 301 * 41708;
				inheritConn.OnFrame(defaultFrame);
				Assert::AreEqual(VpvTdV2Settings::ToTdV2RuntimeSettings(shadowFields).lookaheadFrames,
					static_cast<int>(inheritConn.AheadDeclared()),
					L"default Frame (lookaheadFrames == 0) inherits rs.lookaheadFrames from f.settings");
				Assert::AreEqual(kFour, inheritConn.UsableLeadE(), L"default Frame on queueAhead = 8 yields UsableLeadE() == 4");
				Assert::IsTrue(inheritConn.StatusLine().find("lead E=4/4") != std::string::npos,
					L"default Frame Ctrl+I reports inherited 4-ahead");

				// Explicit override to 6 overrides cleanly.
				TdHostConnection::Frame override6 = defaultFrame;
				override6.seq = 302;
				override6.timeUs = 302 * 41708;
				override6.lookaheadFrames = kSix;
				inheritConn.OnFrame(override6);
				inheritRig.Begin(302);
				override6.seq = 303;
				override6.timeUs = 303 * 41708;
				inheritConn.OnFrame(override6);
				Assert::AreEqual(kSix, static_cast<int>(inheritConn.AheadDeclared()), L"explicit lookaheadFrames = 6 overrides to 6");
				Assert::AreEqual(kSix, inheritConn.UsableLeadE(), L"explicit 6-ahead on queueAhead = 8 yields UsableLeadE() == 6");
				Assert::IsTrue(inheritConn.StatusLine().find("lead E=6/6") != std::string::npos,
					L"explicit 6-ahead Ctrl+I reports lead E=6/6");

				// Explicit override to 4 overrides cleanly back to 4.
				TdHostConnection::Frame override4 = defaultFrame;
				override4.seq = 304;
				override4.timeUs = 304 * 41708;
				override4.lookaheadFrames = kFour;
				inheritConn.OnFrame(override4);
				inheritRig.Begin(304);
				override4.seq = 305;
				override4.timeUs = 305 * 41708;
				inheritConn.OnFrame(override4);
				Assert::AreEqual(kFour, static_cast<int>(inheritConn.AheadDeclared()), L"explicit lookaheadFrames = 4 overrides to 4");
				Assert::AreEqual(kFour, inheritConn.UsableLeadE(), L"explicit 4-ahead yields UsableLeadE() == 4");

				// Explicit intermediate 5 snaps discretely to 4, and returning to 0 inherits settings cleanly.
				TdHostConnection::Frame override5 = defaultFrame;
				override5.seq = 306;
				override5.timeUs = 306 * 41708;
				override5.lookaheadFrames = 5;
				inheritConn.OnFrame(override5);
				Assert::AreEqual(kFour, static_cast<int>(inheritConn.AheadDeclared()),
					L"explicit lookaheadFrames = 5 snaps discretely to kDesignDepth (4)");
			}

			// Original pathway forces Config::mode == Off even with lookaheadFrames = 6.
			Assert::IsTrue(TdV2::BuildTdV2Config(rs6, /*originalPathway=*/true).mode == TdV2::Mode::Off,
				L"Original pathway forces BuildTdV2Config mode to Off even at 6-ahead");
			Assert::IsTrue(TdV2::BuildTdV2Config(rs6, /*originalPathway=*/false).mode == TdV2::Mode::Shadow,
				L"negative control: VP-V pathway preserves Shadow mode at 6-ahead");

			// Original pathway and TD=off ignore lookaheadFrames = 6 with zero demand calls, zero reads, zero epoch changes.
			RenderAhead::GateEpoch epoch;
			Assert::IsTrue(epoch.Changed(7u, 1.0), L"establish GateEpoch");
			Assert::IsFalse(epoch.Changed(7u, 1.0), L"settle GateEpoch");

			int hostStorage = 0;
			struct Case { const char* mode; bool original; };
			const Case kInertCases[] = {
				{ "off", false },
				{ "shadow", true },
				{ "on", true },
			};
			for (const Case& c : kInertCases)
			{
				const VpvRenderer::Fields fields = FieldsWithMode(c.mode);
				AheadRecordingDemand demand;
				RecordingProducts products;
				PublishProducts(products, 200);
				PublishProducts(products, 201);

				TdHostConnection conn;
				ConnectionGuard guard{ conn };
				conn.OnFrame(MakeFrame(fields, c.original, &hostStorage, 200, kSix, &demand, &products));
				conn.OnFrame(MakeFrame(fields, c.original, &hostStorage, 201, kFour, &demand, &products));

				Assert::AreEqual(0ull, demand.AllCalls(), L"Original / off: zero skeleton demand or board calls");
				Assert::AreEqual(0ull, products.TotalReads(), L"Original / off: zero shared product reads");
				Assert::IsFalse(conn.Active(), L"Original / off: connection remains inactive");
				Assert::IsFalse(conn.WantsVectors(), L"Original / off: WantsVectors() == false");
				Assert::AreEqual(0, static_cast<int>(conn.AheadDeclared()), L"Original / off: AheadDeclared() == 0");
				Assert::AreEqual(0, conn.UsableLeadE(), L"Original / off: UsableLeadE() == 0");
				Assert::IsTrue(conn.StatusLine().empty(), L"Original / off: empty StatusLine");
				Assert::IsTrue(conn.StatusShown().empty(), L"Original / off: empty StatusShown");
				Assert::IsFalse(TdProducts::EngineRequested(), L"Original / off: TdProducts::EngineRequested() == false");

				const std::string effectiveMode = c.original ? "off" : c.mode;
				const RenderAhead::TdEpochState st6 = RenderAhead::TdEpochStateFor(effectiveMode, kSix);
				const RenderAhead::TdEpochState st4 = RenderAhead::TdEpochStateFor(effectiveMode, kFour);
				Assert::AreEqual(0u, st6.Key(), L"Original / off: TdEpochState Key() == 0 at 6-ahead");
				Assert::AreEqual(0u, st4.Key(), L"Original / off: TdEpochState Key() == 0 at 4-ahead");
				Assert::IsFalse(epoch.SetTdKey(st6.Key()), L"Original / off: zero epoch reset at 6-ahead");
				Assert::IsFalse(epoch.SetTdKey(st4.Key()), L"Original / off: zero epoch reset at 4-ahead");
				Assert::IsFalse(epoch.Changed(7u, 1.0), L"Original / off: GateEpoch stays settled");
			}

			// Negative control: exact same shadow settings and products outside Original pathway DO declare 6-ahead,
			// read products, and reset GateEpoch.
			{
				AheadRecordingDemand liveDemand;
				RecordingProducts liveProducts;
				PublishProducts(liveProducts, 200);
				TdHostConnection live;
				ConnectionGuard liveGuard{ live };
				live.OnFrame(MakeFrame(shadowFields, /*originalPathway=*/false, &hostStorage, 200, kSix, &liveDemand, &liveProducts));

				Assert::IsTrue(live.Active(), L"negative control: VP-V shadow@6 activates");
				Assert::AreEqual(kSix, static_cast<int>(live.AheadDeclared()), L"negative control: VP-V shadow@6 declares 6 ahead");
				Assert::AreEqual(1ull, liveDemand.setRaisingWithAhead, L"negative control: SetRaisingExternalDemandWithAhead called once");
				Assert::AreEqual(kSix, static_cast<int>(liveDemand.lastAheadNeed), L"negative control: aheadNeed == 6");
				Assert::AreEqual(std::string("temporal detail"), liveDemand.lastAheadConsumer, L"negative control: consumer label");
				Assert::IsTrue(liveProducts.TotalReads() > 0ull, L"negative control: shared products read");
				Assert::IsFalse(live.StatusLine().empty(), L"negative control: Ctrl+I status populated");
				const RenderAhead::TdEpochState liveEpoch = RenderAhead::TdEpochStateFor("shadow", kSix);
				Assert::AreNotEqual(0u, liveEpoch.Key(), L"negative control: live shadow@6 key is non-zero");
				Assert::IsTrue(epoch.SetTdKey(liveEpoch.Key()), L"negative control: live shadow@6 resets GateEpoch");
				Assert::IsTrue(epoch.Changed(7u, 1.0), L"negative control: GateEpoch reports changed");
			}
			Assert::IsFalse(TdProducts::EngineRequested(), L"cleanup: EngineRequested restored to false");
		}
	};
}
