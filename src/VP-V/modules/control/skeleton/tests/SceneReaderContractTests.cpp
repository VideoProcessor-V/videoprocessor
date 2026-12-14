// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// O#1 (L0 One Scene Reader): contract tests for Vpv::Skeleton::IExternalDemand::SceneFactsOf,
// IExternalDemand::SceneOf, and VpSkeleton::SceneRecordReader::AcquireScene agreeing through
// the ONE IExternalDemand* facade across Store-ON, Store-OFF (live), cut, fade, fadeKeep,
// and negative controls (unknown renderer, no analysis lane, seq < 2, default stub, store-off peek).
// Pure CPU; built without PCH.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SceneReaderContractTestsNs
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Vpv::Resync::ResyncExtension;
	using Vpv::Skeleton::IExternalDemand;
	using Vpv::Skeleton::SceneAnswer;
	using Vpv::Skeleton::SceneFacts;
	using Vpv::Skeleton::SkeletonModule;
	using VpSkeleton::SourceFrameView;

	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-scene-reader-contract-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out << text;
		}
		~TempCfg() { std::remove(path.c_str()); }
		Vpv::Skeleton::ConfigLoader Loader() const
		{
			const std::string p = path;
			return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
		}
	};

	std::string LaneCfg(const char* mode)
	{
		return std::string("[vpv.skeleton]\nanalysis_lane=") + mode + "\n";
	}

	struct FakeRenderer
	{
		VpResync::Shadow resync;
		VpResync::Drive resyncDrive;
		Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
	};

	struct SceneRig
	{
		explicit SceneRig(const std::string& cfgText, size_t frames = 64)
			: cfg(cfgText)
			, sk(cfg.Loader(), [this]() { return base.load() + calls.fetch_add(1); })
			, store(frames * kW * kH)
			, count(frames)
		{
			uint32_t x = 777u;
			for (size_t i = 0; i < store.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				store[i] = uint16_t((x >> 12) & 1023u);
			}
		}

		~SceneRig()
		{
			Life(RE::Lifecycle::GpuReleased);
		}

		TempCfg cfg;
		std::atomic<uint64_t> base{ 1000 };
		std::atomic<uint64_t> calls{ 0 };
		SkeletonModule sk;
		ResyncExtension resync;
		FakeRenderer r;
		std::vector<uint16_t> store;
		size_t count;

		const void* Host() const { return &r; }

		void Life(RE::Lifecycle kind, int code = 0, double value = 0.0)
		{
			RE::LifecycleFacts f;
			f.host = &r;
			f.kind = kind;
			f.code = code;
			f.value = value;
			sk.OnLifecycle(f);
		}

		void ResyncApply(const char* mode)
		{
			RE::LifecycleFacts f;
			f.host = &r;
			f.kind = RE::Lifecycle::SettingsApplied;
			f.subject = mode;
			resync.OnLifecycle(f);
		}

		void Ingress(int64_t seq)
		{
			RE::IngressContext c;
			c.host = &r;
			c.seq = seq;
			c.queueGeneration = 1;
			c.stateKey = 0x1000;
			c.formatKey = 7;
			c.frameCounter = seq;
			c.timestamp = seq * 1000;
			c.ticksPerSecond = 24000;
			c.measuredRateHz = 24.0;
			resync.OnIngress(c);
		}

		SourceFrameView View(uint64_t seq) const
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = store.data() + size_t(seq % count) * kW * kH;
			v.width = kW;
			v.height = kH;
			v.strideSamples = kW;
			v.msbShift = 6;
			return v;
		}

		bool Deliver(uint64_t seq) { return Tap::Deliver(&r, View(seq)); }

		void Begin(int64_t seq)
		{
			base += 40000;
			RE::FrameContext c;
			c.host = &r;
			c.phase = RE::FramePhase::Begin;
			c.seq = seq;
			resync.OnFrame(c);
			Assert::IsFalse(sk.OnFrame(c));
		}

		void After(int64_t seq)
		{
			RE::FrameContext c;
			c.host = &r;
			c.phase = RE::FramePhase::AfterRender;
			c.seq = seq;
			Assert::IsFalse(sk.OnFrame(c));
		}
	};

	// Non-owning hub forwarder so Vpv::Skeleton::Demand() resolves to our local SkeletonModule.
	class ForwardingDemandModule : public Vpv::Hub::ISkeletonModule
	{
	public:
		explicit ForwardingDemandModule(SkeletonModule* sk) : sk_(sk) {}
		const char* Name() const override { return "scene_reader_test_forwarder"; }
		void* Query(const char* iid) override { return sk_ ? sk_->Query(iid) : nullptr; }

	private:
		SkeletonModule* sk_ = nullptr;
	};

	struct DemandHubScope
	{
		explicit DemandHubScope(SkeletonModule* sk)
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			if (sk)
				Vpv::Hub::ExtensionHub::Instance().AddModule(
					std::unique_ptr<Vpv::Hub::ISkeletonModule>(new ForwardingDemandModule(sk)));
		}
		~DemandHubScope()
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
		}
	};

	struct StoreTapGuard
	{
		const void* host = nullptr;
		StoreTapGuard(const void* h, FrameAnalysis::Store* s) : host(h)
		{
			Tap::SetStore(host, s);
		}
		~StoreTapGuard()
		{
			if (host)
				Tap::SetStore(host, nullptr);
		}
	};

	// Minimal IExternalDemand stub leaving SceneOf and SceneFactsOf at their base defaults.
	class DefaultStubDemand : public IExternalDemand
	{
	public:
		void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
			const std::vector<VpSkeleton::ProductId>&) override {}
		void ClearExternalDemand(const void*, const void*) override {}
	};

	FrameAnalysis::Identity IdOf(uint64_t seq)
	{
		FrameAnalysis::Identity id;
		id.seq = seq;
		return id;
	}

	// Synthetic two-still-shots sequence with a hard cut at frame kCutFrame (12).
	constexpr uint64_t kCutFrame = 12;
	void ShapeTwoStillShots(SceneRig& rig)
	{
		for (size_t s = 0; s < rig.count; ++s)
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					const bool second = s >= kCutFrame;
					const uint32_t v = second
						? 900u - (y * 700u) / kH + ((x * 3u + y) & 7u)
						: 150u + (x * 700u) / kW + ((x + y) & 7u);
					rig.store[s * kW * kH + size_t(y) * kW + x] = uint16_t(v);
				}
	}

	// Synthetic slow fade starting after frame 4 (clean affine ramp so U7 v5 576-cell fade law triggers with partial fadeKeep < 1).
	void ShapeSlowFade(SceneRig& rig)
	{
		for (int s = 0; s < int(rig.count); ++s)
		{
			const double g = s <= 4 ? 1.0 : (std::max)(0.10, 1.0 - 0.90 * (s - 4) / 24.0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					const double base = 128.0 + 10.0 * x + 3.0 * y;
					const double v = 64.0 + g * (base - 64.0);
					rig.store[size_t(s) * kW * kH + y * kW + x] =
						uint16_t((std::min)(1023.0, (std::max)(0.0, std::floor(v + 0.5))));
				}
		}
	}

	TEST_CLASS(SceneReaderContractTests)
	{
	public:
		TEST_METHOD(CutParityAcrossExternalDemandSceneOfSceneFactsOfAndAcquireSceneStoreOnAndOff)
		{
			// ---- 1. Store ON ----
			SceneAnswer storeA12, storeA13, storeA6;
			SceneFacts storeF12, storeF6;
			VpSkeleton::SceneRecordReader::SceneVerdict storeV13, storeV6;
			{
				SceneRig rig(LaneCfg("on"));
				ShapeTwoStillShots(rig);
				FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
				StoreTapGuard tapGuard(rig.Host(), &store);
				DemandHubScope hub(&rig.sk);

				IExternalDemand* demand = Vpv::Skeleton::Demand();
				Assert::IsNotNull(demand, L"Demand() must return the skeleton's IExternalDemand*");

				rig.ResyncApply("on");
				rig.Life(RE::Lifecycle::GpuCreated);
				for (int64_t s = 1; s <= int64_t(kCutFrame + 1); ++s)
				{
					rig.Ingress(s);
					if (s == 1)
						rig.Deliver(1);
					rig.Deliver(uint64_t(s) + 1);
					store.Begin(IdOf(uint64_t(s)), FrameAnalysis::kScene);
					rig.Begin(s);
					if (s == 6)
					{
						storeA6 = demand->SceneOf(rig.Host(), 6);
						Assert::IsTrue(demand->SceneFactsOf(rig.Host(), 6, storeF6));
						const char* why = nullptr;
						Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(6, storeV6, &why));
					}
					if (s == int64_t(kCutFrame + 1))
					{
						storeA12 = demand->SceneOf(rig.Host(), kCutFrame);
						storeA13 = demand->SceneOf(rig.Host(), kCutFrame + 1);
						Assert::IsTrue(demand->SceneFactsOf(rig.Host(), kCutFrame, storeF12));
						const char* why = nullptr;
						Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(kCutFrame + 1, storeV13, &why));
					}
					rig.After(s);
				}

				Assert::IsTrue(storeA12.known && storeA12.from == SceneAnswer::From::Store);
				Assert::IsTrue(storeF12.valid && storeF12.cut && storeF12.confirmed,
					L"IExternalDemand::SceneFactsOf must report confirmed cut at frame 12");
				Assert::AreEqual(storeF12.cut, storeA12.cutHere);
				Assert::AreEqual(storeF12.confirmed, storeA12.confirmed);
				Assert::AreEqual(storeF12.fade, storeA12.fade);
				Assert::AreEqual(double(storeF12.fadeKeep), double(storeA12.fadeKeep), 1e-6);

				Assert::IsTrue(storeA13.known && storeA13.from == SceneAnswer::From::Store);
				Assert::IsTrue(storeA13.cut && storeA13.cutLate,
					L"confirmed cut is delivered on frame 13");
				Assert::AreEqual(storeA13.cut, storeV13.cut);
				Assert::AreEqual(storeA13.fade, storeV13.fade);
				Assert::AreEqual(double(storeA13.fadeKeep), double(storeV13.fadeKeep), 1e-6);

				// Negative control (still frame inside shot 1): cut must be false across all three readers.
				Assert::IsTrue(storeA6.known && !storeA6.cut && !storeA6.cutHere);
				Assert::IsTrue(storeF6.valid && !storeF6.cut);
				Assert::IsFalse(storeV6.cut);
			}

			// ---- 2. Store OFF (Live path through the exact same IExternalDemand* facade) ----
			{
				SceneRig rig(LaneCfg("on"));
				ShapeTwoStillShots(rig);
				FrameAnalysis::Store disabledStore(FrameAnalysis::RingDepth(4, 4));
				disabledStore.SetEnabled(false);
				StoreTapGuard tapGuard(rig.Host(), &disabledStore);
				DemandHubScope hub(&rig.sk);

				IExternalDemand* demand = Vpv::Skeleton::Demand();
				Assert::IsNotNull(demand);

				rig.ResyncApply("on");
				rig.Life(RE::Lifecycle::GpuCreated);
				SceneAnswer liveA12, liveA13;
				SceneFacts liveF12;
				VpSkeleton::SceneRecordReader::SceneVerdict liveV13;
				for (int64_t s = 1; s <= int64_t(kCutFrame + 1); ++s)
				{
					rig.Ingress(s);
					if (s == 1)
						rig.Deliver(1);
					rig.Deliver(uint64_t(s) + 1);
					rig.Begin(s);
					if (s == int64_t(kCutFrame))
						(void)demand->SceneOf(rig.Host(), kCutFrame);   // prime render-order fill as store-on seal did
					if (s == int64_t(kCutFrame + 1))
					{
						// In-test negative control: peek-only store reader fails when store is disabled.
						VpSkeleton::SceneRecordReader::SceneVerdict peeked;
						Assert::IsFalse(VpSkeleton::SceneRecordReader::SceneOf(kCutFrame + 1, peeked),
							L"negative control: store-off peek SceneRecordReader::SceneOf must return false");

						liveA13 = demand->SceneOf(rig.Host(), kCutFrame + 1);
						liveA12 = demand->SceneOf(rig.Host(), kCutFrame);
						Assert::IsTrue(demand->SceneFactsOf(rig.Host(), kCutFrame, liveF12));
						const char* why = nullptr;
						Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(kCutFrame + 1, liveV13, &why),
							L"AcquireScene must succeed via live IExternalDemand::SceneOf when store is off");
					}
					rig.After(s);
				}

				Assert::IsTrue(liveA13.known && liveA13.from == SceneAnswer::From::Live);
				Assert::IsTrue(liveA12.known && liveA12.from == SceneAnswer::From::Live);
				Assert::AreEqual(storeA13.cut, liveA13.cut, L"Store-OFF live SceneOf must agree with Store-ON cut delivery");
				Assert::AreEqual(storeF12.cut, liveF12.cut, L"Store-OFF SceneFactsOf must agree with Store-ON cut verdict");
				Assert::AreEqual(storeA12.cutHere, liveA12.cutHere);
				Assert::AreEqual(storeV13.cut, liveV13.cut, L"AcquireScene must agree across Store-ON and Store-OFF");
				Assert::AreEqual(double(storeV13.fadeKeep), double(liveV13.fadeKeep), 1e-6);
			}
		}

		TEST_METHOD(FadeAndFadeKeepParityBetweenStoreLiveAndSceneFactsOf)
		{
			constexpr int64_t kFrames = 26;
			std::vector<bool> storeFade(size_t(kFrames + 1), false);
			std::vector<float> storeKeep(size_t(kFrames + 1), 1.0f);
			int detectedFadeFrames = 0;

			// ---- Store ON ----
			{
				SceneRig rig(LaneCfg("on"));
				ShapeSlowFade(rig);
				FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
				StoreTapGuard tapGuard(rig.Host(), &store);
				DemandHubScope hub(&rig.sk);
				IExternalDemand* demand = Vpv::Skeleton::Demand();
				Assert::IsNotNull(demand);

				rig.ResyncApply("on");
				rig.Life(RE::Lifecycle::GpuCreated);
				for (int64_t s = 1; s <= kFrames; ++s)
				{
					rig.Ingress(s);
					if (s == 1)
						rig.Deliver(1);
					rig.Deliver(uint64_t(s) + 1);
					store.Begin(IdOf(uint64_t(s)), FrameAnalysis::kScene);
					rig.Begin(s);
					if (s >= 2)
					{
						const SceneAnswer a = demand->SceneOf(rig.Host(), uint64_t(s));
						Assert::IsTrue(a.known && a.from == SceneAnswer::From::Store);
						SceneFacts f;
						Assert::IsTrue(demand->SceneFactsOf(rig.Host(), uint64_t(s), f));
						VpSkeleton::SceneRecordReader::SceneVerdict v;
						const char* why = nullptr;
						Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(uint64_t(s), v, &why));

						Assert::AreEqual(f.fade, a.fade, L"SceneFactsOf and SceneOf must agree on fade");
						Assert::AreEqual(double(f.fadeKeep), double(a.fadeKeep), 1e-6,
							L"SceneFactsOf and SceneOf must agree on fadeKeep");
						Assert::AreEqual(a.fade, v.fade, L"AcquireScene must agree on fade");
						Assert::AreEqual(double(a.fadeKeep), double(v.fadeKeep), 1e-6,
							L"AcquireScene must agree on fadeKeep");

						storeFade[size_t(s)] = a.fade;
						storeKeep[size_t(s)] = a.fadeKeep;
						if (a.fade && a.fadeKeep < 1.0f)
							++detectedFadeFrames;
					}
					rig.After(s);
				}
			}

			// Non-vacuous check: the synthetic slow fade actually fired with fadeKeep < 1, while static frame 3 did not.
			Assert::IsTrue(detectedFadeFrames > 0, L"synthetic slow fade must trigger fade with partial fadeKeep < 1");
			Assert::IsFalse(storeFade[3], L"negative control: static frame 3 before fade must not trigger fade");
			Assert::AreEqual(1.0, double(storeKeep[3]), 1e-6, L"negative control: static frame 3 fadeKeep must be 1.0");

			// ---- Store OFF (Live) parity ----
			{
				SceneRig rig(LaneCfg("on"));
				ShapeSlowFade(rig);
				FrameAnalysis::Store disabledStore(FrameAnalysis::RingDepth(4, 4));
				disabledStore.SetEnabled(false);
				StoreTapGuard tapGuard(rig.Host(), &disabledStore);
				DemandHubScope hub(&rig.sk);
				IExternalDemand* demand = Vpv::Skeleton::Demand();
				Assert::IsNotNull(demand);

				rig.ResyncApply("on");
				rig.Life(RE::Lifecycle::GpuCreated);
				for (int64_t s = 1; s <= kFrames; ++s)
				{
					rig.Ingress(s);
					if (s == 1)
						rig.Deliver(1);
					rig.Deliver(uint64_t(s) + 1);
					rig.Begin(s);
					if (s >= 2)
					{
						VpSkeleton::SceneRecordReader::SceneVerdict peeked;
						Assert::IsFalse(VpSkeleton::SceneRecordReader::SceneOf(uint64_t(s), peeked),
							L"negative control: store-off peek returns false");

						const SceneAnswer live = demand->SceneOf(rig.Host(), uint64_t(s));
						Assert::IsTrue(live.known && live.from == SceneAnswer::From::Live);
						SceneFacts f;
						Assert::IsTrue(demand->SceneFactsOf(rig.Host(), uint64_t(s), f));
						VpSkeleton::SceneRecordReader::SceneVerdict v;
						const char* why = nullptr;
						Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(uint64_t(s), v, &why));

						Assert::AreEqual(static_cast<bool>(storeFade[size_t(s)]), live.fade, L"live SceneOf fade must equal Store-ON fade");
						Assert::AreEqual(static_cast<bool>(storeFade[size_t(s)]), f.fade, L"live SceneFactsOf fade must equal Store-ON fade");
						Assert::AreEqual(static_cast<bool>(storeFade[size_t(s)]), v.fade, L"live AcquireScene fade must equal Store-ON fade");
						Assert::AreEqual(double(storeKeep[size_t(s)]), double(live.fadeKeep), 1e-6);
						Assert::AreEqual(double(storeKeep[size_t(s)]), double(f.fadeKeep), 1e-6);
						Assert::AreEqual(double(storeKeep[size_t(s)]), double(v.fadeKeep), 1e-6);
					}
					rig.After(s);
				}
			}
		}

		TEST_METHOD(NegativeControlsMatchAcrossUnknownRendererNoLaneFirstFrameAndDefaultStub)
		{
			// 1. Default IExternalDemand stub returns false with "no skeleton module".
			{
				DefaultStubDemand stub;
				const int hostTag = 0;
				SceneFacts f;
				f.valid = true;   // prove SceneFactsOf resets output on failure
				Assert::IsFalse(stub.SceneFactsOf(&hostTag, 4, f));
				Assert::IsFalse(f.valid);
				Assert::AreEqual(std::string("no skeleton module"), std::string(f.why));
				const SceneAnswer a = stub.SceneOf(&hostTag, 4);
				Assert::IsFalse(a.known);
			}

			// 2. Real SkeletonModule accessed strictly through IExternalDemand*.
			SceneRig rig(LaneCfg("on"));
			DemandHubScope hub(&rig.sk);
			IExternalDemand* demand = Vpv::Skeleton::Demand();
			Assert::IsNotNull(demand);

			// Negative control: unknown renderer reports exact "unknown renderer" on BOTH SceneOf and SceneFactsOf.
			// (Pre-O#1 SceneFactsOf conflated unknown renderer with "no analysis lane".)
			{
				const int unknownHost = 0;
				const SceneAnswer a = demand->SceneOf(&unknownHost, 4);
				SceneFacts f;
				const bool ok = demand->SceneFactsOf(&unknownHost, 4, f);
				Assert::IsFalse(a.known);
				Assert::IsFalse(ok);
				Assert::IsFalse(f.valid);
				Assert::AreEqual(std::string("unknown renderer"), std::string(a.why));
				Assert::AreEqual(std::string("unknown renderer"), std::string(f.why),
					L"O#1: unknown renderer must report 'unknown renderer' on SceneFactsOf (matching SceneOf)");
			}

			// Negative control: registered host with NO analysis lane/bundle yet reports "no analysis lane" on BOTH.
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			{
				const SceneAnswer a = demand->SceneOf(rig.Host(), 4);
				SceneFacts f;
				const bool ok = demand->SceneFactsOf(rig.Host(), 4, f);
				Assert::IsFalse(a.known);
				Assert::IsFalse(ok);
				Assert::IsFalse(f.valid);
				Assert::AreEqual(std::string("no analysis lane"), std::string(a.why));
				Assert::AreEqual(std::string("no analysis lane"), std::string(f.why));
			}

			// Positive contrast + seq < 2 negative control after lane bundle exists.
			for (int64_t s = 1; s <= 3; ++s)
			{
				rig.Ingress(s);
				if (s == 1)
					rig.Deliver(1);
				rig.Deliver(uint64_t(s) + 1);
				rig.Begin(s);
				rig.After(s);
			}
			{
				// seq == 1 and seq == 0 both report "no previous frame" on SceneOf and SceneFactsOf.
				for (uint64_t s = 0; s < 2; ++s)
				{
					const SceneAnswer a = demand->SceneOf(rig.Host(), s);
					SceneFacts f;
					const bool ok = demand->SceneFactsOf(rig.Host(), s, f);
					Assert::IsFalse(a.known);
					Assert::IsFalse(ok);
					Assert::AreEqual(std::string("no previous frame"), std::string(a.why));
					Assert::AreEqual(std::string("no previous frame"), std::string(f.why));
				}

				// Positive contrast on seq == 3 proves the lane is genuinely live and answering.
				SceneFacts f3;
				Assert::IsTrue(demand->SceneFactsOf(rig.Host(), 3, f3));
				Assert::IsTrue(f3.valid);
				const SceneAnswer a3 = demand->SceneOf(rig.Host(), 3);
				Assert::IsTrue(a3.known);
			}
		}

		// W4-SEAL-FIX (M-1 + H-2): SceneRecordReader::AcquireCameraPan enforces confidence >= 0.50 (rejecting
		// low-confidence / NaN even on PostCutSeeded) and seq/pairTo match on both P7 (CRD2) and P9 (CSM1),
		// while AcquireP11BlockMeans returns false with zero PublishedCpuBytes when absent and unpacks when present.
		TEST_METHOD(W4SealM1H2CameraPanConfidenceSeqGateAndP11ZeroAlloc)
		{
			struct MemoDemand : IExternalDemand
			{
				const void* host = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == host && memo) { fm.memo = memo; fm.host = h; fm.seq = seq; }
					return fm;
				}
			};
			struct LocalHubModule : Vpv::Hub::ISkeletonModule
			{
				MemoDemand* dem = nullptr;
				explicit LocalHubModule(MemoDemand* d) : dem(d) {}
				const char* Name() const override { return "w4_seal_m1_h2_test"; }
				void* Query(const char* iid) override
				{
					return (iid && std::string(iid) == Vpv::Skeleton::kExternalDemandQueryId) ? static_cast<IExternalDemand*>(dem) : nullptr;
				}
			};

			int hostToken = 0;
			FrameAnalysis::Store dummyStore;
			StoreTapGuard tapGuard(&hostToken, &dummyStore);
			auto memoPtr = std::make_shared<VpSkeleton::SkeletonMemo>();
			VpSkeleton::SkeletonMemo& memo = *memoPtr;
			memo.SetRenderThread(std::this_thread::get_id());
			MemoDemand dem;
			dem.host = &hostToken;
			dem.memo = memoPtr;

			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			struct HubCleanup { ~HubCleanup() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubCleanup;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new LocalHubModule(&dem)));

			// Register P7 and P9 CPU fills keyed by seq to test each M-1 gate deterministically:
			//  seq 10: valid P7 (conf 0.85, pairTo 10, tx 40, width 1920) -> ACCEPT
			//  seq 11: low confidence P7 (conf 0.49, Reason::PostCutSeeded, pairTo 11) -> REJECT
			//  seq 12: NaN confidence P7 (conf NaN, pairTo 12) -> REJECT
			//  seq 13: mismatched pairTo P7 (conf 0.90, pairTo 99 != 13) -> REJECT
			//  seq 20: valid P9 CSM1 (conf 0.80, seq 20, tx 30, width 3840) -> ACCEPT
			//  seq 21: low confidence P9 CSM1 (conf 0.45, seq 21) -> REJECT
			//  seq 22: mismatched seq P9 CSM1 (conf 0.90, rec.seq 99 != 22) -> REJECT
			auto makeCam = [](uint64_t seq, uint64_t pairTo, double conf, CameraModel::Reason reason, double tx, int w) {
				CameraModel::CameraMotion c{};
				c.seq = seq;
				c.pairFrom = pairTo > 0 ? pairTo - 1 : 0;
				c.pairTo = pairTo;
				c.valid = true;
				c.confidence = conf;
				c.reason = reason;
				c.params.type = CameraModel::ModelType::Translation;
				c.params.h[2] = tx;
				c.picture = { 0, 0, w, 1080 };
				return c;
			};

			VpSkeleton::OwnerFill p7Fill;
			p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				CameraModel::CameraMotion c{};
				if (req.seq == 10) c = makeCam(10, 10, 0.85, CameraModel::Reason::Ok, 40.0, 1920);
				else if (req.seq == 11) c = makeCam(11, 11, 0.49, CameraModel::Reason::PostCutSeeded, 40.0, 1920);
				else if (req.seq == 12) c = makeCam(12, 12, std::numeric_limits<double>::quiet_NaN(), CameraModel::Reason::Ok, 40.0, 1920);
				else if (req.seq == 13) c = makeCam(13, 99, 0.90, CameraModel::Reason::Ok, 40.0, 1920);
				else return false;
				uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
				const size_t n = CameraLink::EncodeRecordPod(c, buf, sizeof(buf));
				out.bytes.assign(buf, buf + n);
				return n > 0;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			VpSkeleton::OwnerFill p9Fill;
			p9Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				CameraModel::CameraMotion c{};
				if (req.seq == 20) c = makeCam(20, 20, 0.80, CameraModel::Reason::Ok, 30.0, 3840);
				else if (req.seq == 21) c = makeCam(21, 21, 0.45, CameraModel::Reason::PostCutSeeded, 30.0, 3840);
				else if (req.seq == 22) c = makeCam(99, 99, 0.90, CameraModel::Reason::Ok, 30.0, 3840);
				else return false;
				uint8_t buf[CameraLink::kSmoothedPodMaxBytes]{};
				const size_t n = CameraLink::EncodeSmoothedPod(c, 1, buf, sizeof(buf));
				out.bytes.assign(buf, buf + n);
				return n > 0;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP9CameraSmoothed), std::move(p9Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			// Prime ready entries in memo so AcquireCameraPan exercises CopyPublished + DecodeCameraPanPod.
			for (uint64_t s : { 10ull, 11ull, 12ull, 13ull })
				Assert::IsTrue(memo.Acquire(VpSkeleton::kP7CameraFit, s, VpSkeleton::AcquireForm::Cpu).Ok());
			for (uint64_t s : { 20ull, 21ull, 22ull })
				Assert::IsTrue(memo.Acquire(VpSkeleton::kP9CameraSmoothed, s, VpSkeleton::AcquireForm::Cpu).Ok());

			float speed = 0.0f;
			int width = 0;
			Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireCameraPan(10, speed, width));
			Assert::AreEqual(40.0f, speed, 1e-4f);
			Assert::AreEqual(1920, width);
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(11, speed, width),
				L"M-1: P7 confidence 0.49 < 0.50 (even with PostCutSeeded) must be rejected");
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(12, speed, width),
				L"M-1: P7 NaN confidence must be rejected");
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(13, speed, width),
				L"M-1: P7 mismatched pairTo must be rejected");

			Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireCameraPan(20, speed, width));
			Assert::AreEqual(30.0f, speed, 1e-4f);
			Assert::AreEqual(3840, width);
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(21, speed, width),
				L"M-1: P9 CSM1 confidence 0.45 < 0.50 must be rejected");
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(22, speed, width),
				L"M-1: P9 CSM1 mismatched seq must be rejected");

			// H-2: 4K AcquireP11BlockMeans returns false cleanly when CPU P11 is absent (PublishedCpuBytes == 0),
			// and unpacks exact payload when a Ready CPU P11 entry is published.
			std::vector<float> meanY, maxY, cov;
			int gw = 0, gh = 0, bsz = 0;
			Assert::AreEqual(size_t{ 0 }, memo.PublishedCpuBytes(VpSkeleton::kP11RegionBlockStats, 30));
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireP11BlockMeans(30, 3840, 2160, meanY, maxY, cov, gw, gh, bsz));

			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(64, 64, 16);
			const size_t strideF = static_cast<size_t>(RegionEvidence::kPrecursorChannels);
			VpSkeleton::OwnerFill p11Fill;
			p11Fill.fill = [g, strideF](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				std::vector<float> payload(g.Count() * strideF, 0.0f);
				for (size_t i = 0; i < g.Count(); ++i)
				{
					payload[i * strideF + RegionEvidence::kMeanY] = 320.0f;
					payload[i * strideF + RegionEvidence::kMaxY] = 480.0f;
					payload[i * strideF + RegionEvidence::kCoverage] = 1.0f;
				}
				const size_t bytes = payload.size() * sizeof(float);
				out.bytes.resize(bytes);
				std::memcpy(out.bytes.data(), payload.data(), bytes);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.Acquire(VpSkeleton::kP11RegionBlockStats, 31, VpSkeleton::AcquireForm::Cpu).Ok());
			Assert::AreEqual(g.Count() * strideF * sizeof(float), memo.PublishedCpuBytes(VpSkeleton::kP11RegionBlockStats, 31));
			Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireP11BlockMeans(31, 64, 64, meanY, maxY, cov, gw, gh, bsz));
			Assert::AreEqual(g.gw, gw);
			Assert::AreEqual(g.gh, gh);
			Assert::AreEqual(16, bsz);
			Assert::AreEqual(320.0f, meanY[0], 1e-4f);
			Assert::AreEqual(480.0f, maxY[0], 1e-4f);
		}

		// GAP-12: Batch-3 variable-length CRD4 (totalBytes > 1024) camera-pan prefix read
		// through both SkeletonMemo::CopyPublishedPrefix and LaneLease::ReadPublishedBytes,
		// on and off the render thread, with < 645-byte truncation and BumpEpoch negative controls.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap12VariableLengthCrd4CameraPanPrefixReadAndTruncationControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap12VariableLengthCrd4CameraPanPrefixReadAndTruncationControls)
		{
			struct ScopedThreadJoin
			{
				std::thread th;
				~ScopedThreadJoin()
				{
					if (th.joinable())
						th.join();
				}
			};
			struct LeaseAndMemoDemand : IExternalDemand
			{
				const void* host = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				VpSkeleton::LaneLease p7Lease;
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == host && memo) { fm.memo = memo; fm.host = h; fm.seq = seq; }
					return fm;
				}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					if (h == host && id == VpSkeleton::kP7CameraFit)
						return p7Lease;
					return VpSkeleton::LaneLease{};
				}
			};
			struct LocalHubMod : Vpv::Hub::ISkeletonModule
			{
				LeaseAndMemoDemand* dem = nullptr;
				explicit LocalHubMod(LeaseAndMemoDemand* d) : dem(d) {}
				const char* Name() const override { return "gap12_crd4_prefix_test"; }
				void* Query(const char* iid) override
				{
					return (iid && std::string(iid) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<IExternalDemand*>(dem) : nullptr;
				}
			};

			// Build a valid CRD4 record (pairTo=7, h[2]=6, h[5]=8, h[8]=2 -> speed=hypot(3,4)=5.0f, width=1920)
			// plus an appended 32 KB block payload so totalBytes >> CameraLink::kRecordPodMaxBytes (1024).
			CameraModel::CameraMotion cam{};
			cam.seq = 7;
			cam.pairFrom = 6;
			cam.pairTo = 7;
			cam.valid = true;
			cam.confidence = 0.90;
			cam.reason = CameraModel::Reason::Ok;
			cam.params.type = CameraModel::ModelType::Homography;
			cam.params.h[0] = 1.0;
			cam.params.h[2] = 6.0;
			cam.params.h[4] = 1.0;
			cam.params.h[5] = 8.0;
			cam.params.h[8] = 2.0;
			cam.picture = { 0, 0, 1920, 1080 };

			std::vector<uint8_t> crd4Base(CameraLink::kRecordPodMaxBytes, 0u);
			const size_t baseLen = CameraLink::EncodeRecordPod(cam, crd4Base.data(), crd4Base.size());
			Assert::IsTrue(baseLen >= 645u, L"GAP-12: encoded CRD4 record must be >= 645 bytes");

			std::vector<uint8_t> crd4Large(crd4Base.begin(), crd4Base.begin() + baseLen);
			crd4Large.resize(baseLen + 32768u, 0x5Au);
			Assert::IsTrue(crd4Large.size() > CameraLink::kRecordPodMaxBytes,
				L"GAP-12: variable-length CRD4 payload must exceed kRecordPodMaxBytes (1024)");

			std::vector<uint8_t> crd4Truncated(crd4Base.begin(), crd4Base.begin() + 600u);

			int hostToken = 0;
			FrameAnalysis::Store dummyStore;
			StoreTapGuard tapGuard(&hostToken, &dummyStore);
			auto memoPtr = std::make_shared<VpSkeleton::SkeletonMemo>();
			VpSkeleton::SkeletonMemo& memo = *memoPtr;
			memo.SetRenderThread(std::this_thread::get_id());

			LeaseAndMemoDemand dem;
			dem.host = &hostToken;
			dem.memo = memoPtr;

			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			struct HubGuard { ~HubGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;
			Vpv::Hub::ExtensionHub::Instance().AddModule(
				std::unique_ptr<Vpv::Hub::ISkeletonModule>(new LocalHubMod(&dem)));

			// Part A: SkeletonMemo CopyPublishedPrefix path (on render thread & off render thread).
			VpSkeleton::OwnerFill p7Fill;
			p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				if (req.seq == 7) { out.bytes = crd4Large; return true; }
				if (req.seq == 8) { out.bytes = crd4Truncated; return true; }
				return false;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			Assert::IsTrue(memo.Acquire(VpSkeleton::kP7CameraFit, 7, VpSkeleton::AcquireForm::Cpu).Ok());
			Assert::IsTrue(memo.Acquire(VpSkeleton::kP7CameraFit, 8, VpSkeleton::AcquireForm::Cpu).Ok());
			const uint64_t unavailBefore = memo.CountersOf(VpSkeleton::kP7CameraFit).Unavailable();

			float speed = 0.0f;
			int width = 0;
			Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireCameraPan(7, speed, width),
				L"GAP-12: >32KB CRD4 in SkeletonMemo must decode via CopyPublishedPrefix on render thread");
			Assert::AreEqual(5.0f, speed, 1e-4f);
			Assert::AreEqual(1920, width);
			Assert::AreEqual(unavailBefore, memo.CountersOf(VpSkeleton::kP7CameraFit).Unavailable(),
				L"GAP-12: prefix read must not mutate SkeletonMemo unavailable counter");
			Assert::IsTrue(memo.LastCause(VpSkeleton::kP7CameraFit).empty());

			// Off-render-thread read via RAII-joined worker thread (zero Assert::* on worker).
			bool workerOk = false;
			float workerSpeed = 0.0f;
			int workerWidth = 0;
			{
				ScopedThreadJoin worker;
				worker.th = std::thread([&]() {
					workerOk = VpSkeleton::SceneRecordReader::AcquireCameraPan(7, workerSpeed, workerWidth);
				});
			}
			Assert::IsTrue(workerOk, L"GAP-12: >32KB CRD4 in SkeletonMemo must decode off render thread");
			Assert::AreEqual(5.0f, workerSpeed, 1e-4f);
			Assert::AreEqual(1920, workerWidth);
			Assert::AreEqual(unavailBefore, memo.CountersOf(VpSkeleton::kP7CameraFit).Unavailable());

			// Negative control: < 645-byte truncated CRD4 must return false without mutating failure counters.
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(8, speed, width),
				L"GAP-12 negative control: <645-byte truncated CRD4 must return false");
			Assert::AreEqual(unavailBefore, memo.CountersOf(VpSkeleton::kP7CameraFit).Unavailable());

			// Negative control: BumpEpoch invalidates memo entry (unregister fill so render thread cannot re-fill).
			memo.UnregisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit));
			memo.BumpEpoch(VpSkeleton::SkeletonMemo::InvalidateCause::Flush);
			Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(7, speed, width),
				L"GAP-12 negative control: post-BumpEpoch CRD4 must return false");
			Assert::AreEqual(unavailBefore, memo.CountersOf(VpSkeleton::kP7CameraFit).Unavailable());

			// Part B: LaneLease ReadPublishedBytes path with >32KB CRD4 slot vs <645-byte truncated slot.
			{
				VpSkeleton::Graph g;
				VpSkeleton::Node np7;
				np7.id = VpSkeleton::kP7CameraFit;
				np7.backend = VpSkeleton::Backend::Cpu;
				np7.ring = 4;
				np7.bufferBytes = crd4Large.size();
				g.nodes.push_back(np7);

				VpSkeleton::SlotTable table(g);
				table.SeedFrom(7);
				VpSkeleton::CpuBuffers bytes(np7);
				VpSkeleton::SlotSet* slotSet = table.Find(VpSkeleton::kP7CameraFit);
				Assert::IsNotNull(slotSet);
				VpSkeleton::LaneTicket ticket;
				Assert::IsTrue(slotSet->Claim(7, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket)
					== VpSkeleton::ClaimResult::Claimed);
				std::memcpy(bytes.Ring(static_cast<size_t>(ticket.slot)), crd4Large.data(), crd4Large.size());
				Assert::IsTrue(slotSet->Publish(ticket) == VpSkeleton::PublishResult::Published);

				dem.p7Lease = VpSkeleton::LaneLease::Borrow(&table, &bytes, nullptr);
				float leaseSpeed = 0.0f;
				int leaseWidth = 0;
				Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireCameraPan(7, leaseSpeed, leaseWidth),
					L"GAP-12: >32KB CRD4 in LaneLease slot must decode on render thread");
				Assert::AreEqual(5.0f, leaseSpeed, 1e-4f);
				Assert::AreEqual(1920, leaseWidth);

				bool leaseWorkerOk = false;
				float leaseWorkerSpeed = 0.0f;
				int leaseWorkerWidth = 0;
				{
					ScopedThreadJoin worker;
					worker.th = std::thread([&]() {
						leaseWorkerOk = VpSkeleton::SceneRecordReader::AcquireCameraPan(7, leaseWorkerSpeed, leaseWorkerWidth);
					});
				}
				Assert::IsTrue(leaseWorkerOk, L"GAP-12: >32KB CRD4 in LaneLease slot must decode off render thread");
				Assert::AreEqual(5.0f, leaseWorkerSpeed, 1e-4f);
				Assert::AreEqual(1920, leaseWorkerWidth);
				dem.p7Lease = VpSkeleton::LaneLease{};
			}
			{
				// Negative control: LaneLease slot smaller than 645 bytes must fail DecodeCameraPanPod.
				VpSkeleton::Graph gSmall;
				VpSkeleton::Node np7Small;
				np7Small.id = VpSkeleton::kP7CameraFit;
				np7Small.backend = VpSkeleton::Backend::Cpu;
				np7Small.ring = 4;
				np7Small.bufferBytes = crd4Truncated.size();
				gSmall.nodes.push_back(np7Small);

				VpSkeleton::SlotTable tableSmall(gSmall);
				tableSmall.SeedFrom(7);
				VpSkeleton::CpuBuffers bytesSmall(np7Small);
				VpSkeleton::SlotSet* slotSet = tableSmall.Find(VpSkeleton::kP7CameraFit);
				Assert::IsNotNull(slotSet);
				VpSkeleton::LaneTicket ticket;
				Assert::IsTrue(slotSet->Claim(7, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket)
					== VpSkeleton::ClaimResult::Claimed);
				std::memcpy(bytesSmall.Ring(static_cast<size_t>(ticket.slot)), crd4Truncated.data(), crd4Truncated.size());
				Assert::IsTrue(slotSet->Publish(ticket) == VpSkeleton::PublishResult::Published);

				dem.p7Lease = VpSkeleton::LaneLease::Borrow(&tableSmall, &bytesSmall, nullptr);
				Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireCameraPan(7, speed, width),
					L"GAP-12 negative control: <645-byte CRD4 in LaneLease slot must return false");
				dem.p7Lease = VpSkeleton::LaneLease{};
			}
		}
	};
}
