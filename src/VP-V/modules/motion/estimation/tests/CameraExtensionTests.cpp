// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CameraExtension (link/CameraExtension.*): camera_link = report. Off is inert; report builds a
// CameraLinkCore per renderer over that renderer's frame-analysis store, allocates nothing (no vector
// engine yet: no thread, no pool, no ring), shows one status line and never feeds a consumer; a missing
// store is a visible fallback; teardown is per host. The extension is driven directly next to a real
// ResyncExtension (the shared seal). CPU only.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CameraExtensionTestsNs
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Vpv::Camera::CameraExtension;
	using Vpv::Resync::ResyncExtension;

	bool Has(const std::vector<std::string>& lines, const char* part)
	{
		for (const std::string& l : lines)
			if (l.find(part) != std::string::npos)
				return true;
		return false;
	}

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-camera-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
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

	struct FakeRenderer
	{
		VpResync::Shadow resync;
		VpResync::Drive resyncDrive;
		Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
		FrameAnalysis::Store store{ FrameAnalysis::RingDepth(4, 4) };
	};

	struct Rig
	{
		explicit Rig(const std::string& text, bool withStore = true) : cfg(text), ext(cfg.Loader())
		{
			if (withStore)
				Tap::SetStore(&r, &r.store);
		}
		~Rig()
		{
			Life(RE::Lifecycle::GpuReleased);
			Tap::SetStore(&r, nullptr);
		}

		TempCfg cfg;
		CameraExtension ext;
		ResyncExtension resync;
		FakeRenderer r;

		const void* Host() const { return &r; }
		void Life(RE::Lifecycle kind, int code = 0)
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = kind; f.code = code;
			ext.OnLifecycle(f);
		}
		void ResyncApply(const char* mode)
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = RE::Lifecycle::SettingsApplied; f.subject = mode; f.code = 0; f.value = 0;
			resync.OnLifecycle(f);
		}
		void Frame(int64_t seq)
		{
			RE::IngressContext c;
			c.host = &r; c.seq = seq; c.queueGeneration = 1; c.stateKey = 0x1000; c.formatKey = 7;
			c.frameCounter = seq; c.timestamp = seq * 1000; c.ticksPerSecond = 24000; c.measuredRateHz = 24.0;
			resync.OnIngress(c);
			RE::FrameContext f;
			f.host = &r; f.phase = RE::FramePhase::Begin; f.seq = seq;
			resync.OnFrame(f);
			Assert::IsFalse(ext.OnFrame(f), L"the camera extension never takes a frame over");
			f.phase = RE::FramePhase::AfterRender;
			Assert::IsFalse(ext.OnFrame(f));
		}
		std::vector<std::string> Lines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			ext.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}
	};

	// M6 / R-L6 (fix round 3): a skeleton demand that records the leases asked of it.
	namespace
	{
	struct LeaseRecordingDemand : Vpv::Skeleton::IExternalDemand
	{
		void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
			const std::vector<VpSkeleton::ProductId>&) override {}
		void ClearExternalDemand(const void*, const void*) override {}
		VpSkeleton::LaneLease LeaseFor(const void* host, VpSkeleton::ProductId product) override
		{
			++calls;
			lastHost = host;
			lastProduct = product;
			return VpSkeleton::LaneLease();
		}
		int calls = 0;
		const void* lastHost = nullptr;
		VpSkeleton::ProductId lastProduct = VpSkeleton::kP7CameraFit;
	};
	}

	TEST_CLASS(CameraExtensionTests)
	{
	public:
		// Restored from r2/fix-camera c54a2f696. NEEDS PRODUCTION ABSENT AT c9a7 (the P-MOTION PORT2 port, r2's names):
		// Vpv::Camera::BindP8Storage / P8StorageBinding (r2 6be0c2832, M6 / R-L6).
		// M6 / R-L6: the label fill's P8 storage and the declaration's outside list follow ONE flag. Declared with a skeleton demand:
		// P8 is published outside and every use takes a fresh P8 lease from the skeleton for THIS host. Not declared, or no demand:
		// the lane bridge's table, and the skeleton is never asked.
		TEST_METHOD(TheP8StorageFollowsTheSkeletonDeclaration)
		{
			int hostTag = 0;
			const void* host = &hostTag;
			int bridgeCalls = 0;
			auto bridge = [&bridgeCalls]()
			{
				++bridgeCalls;
				return VpSkeleton::LaneLease();
			};

			LeaseRecordingDemand demand;
			Vpv::Camera::P8StorageBinding b = Vpv::Camera::BindP8Storage(true, &demand, host, bridge);
			Assert::IsTrue(b.publishedOutside, L"declared: P8 is published outside");
			Assert::IsTrue(static_cast<bool>(b.source));
			b.source();
			b.source();
			Assert::AreEqual(2, demand.calls, L"declared: a fresh skeleton lease per use");
			Assert::IsTrue(demand.lastHost == host, L"the lease is this host's");
			Assert::IsTrue(demand.lastProduct == VpSkeleton::kP8CameraLabels, L"the lease is P8's");
			Assert::AreEqual(0, bridgeCalls, L"declared: the bridge table is not the storage");

			LeaseRecordingDemand d2;
			b = Vpv::Camera::BindP8Storage(false, &d2, host, bridge);
			Assert::IsFalse(b.publishedOutside, L"not declared: P8 is not published outside");
			b.source();
			Assert::AreEqual(1, bridgeCalls, L"not declared: the bridge table");
			Assert::AreEqual(0, d2.calls, L"not declared: the skeleton is never asked");

			b = Vpv::Camera::BindP8Storage(true, nullptr, host, bridge);
			Assert::IsFalse(b.publishedOutside, L"declared without a demand entry: nothing is published outside");
			b.source();
			Assert::AreEqual(2, bridgeCalls, L"declared without a demand entry: the bridge table");
		}

		TEST_METHOD(OffIsInert)
		{
			Rig rig("[general]\nx=1\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			rig.Life(RE::Lifecycle::SettingsApplied);
			for (int64_t s = 1; s <= 4; ++s)
				rig.Frame(s);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
			Assert::AreEqual<size_t>(3, ResyncExtension::SealFor(rig.Host())->ProviderCount(), L"no reader provider was added (drive, DV, motion)");
			Assert::IsTrue(ResyncExtension::SealFor(rig.Host())->HasProvider("motion"), L"the third provider is motion (WAIVER-C2A-01)");
		}

		TEST_METHOD(ReportShowsOneLineAndAllocatesNothing)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			CameraLink::CameraLinkCore* core = rig.ext.CoreOf(rig.Host());
			Assert::IsNotNull(core);
			for (int64_t s = 1; s <= 20; ++s)
				rig.Frame(s);
			Assert::IsFalse(core->Active(), L"the fit is not wanted: no vector engine yet");
			Assert::IsFalse(core->Allocated(), L"no producer, pool or ring");
			Assert::IsFalse(core->HasThread(), L"no thread");
			const std::vector<std::string> lines = rig.Lines(RE::StatusKind::Lines);
			Assert::IsTrue(Has(lines, "camera=report mode; fit idle (no vector engine yet, P5a pending); guided matching (K4) off"));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(), L"report mode with a store is not a downgrade");
			Assert::AreEqual<size_t>(4, ResyncExtension::SealFor(rig.Host())->ProviderCount(), L"the camera reader provider");
			Assert::IsTrue(ResyncExtension::SealFor(rig.Host())->HasProvider("motion"), L"motion is among the four (WAIVER-C2A-01)");
			Assert::IsNull(rig.ext.Query("vpv.camera.v1"), L"no consumer is fed");
			RE::Context c; c.host = rig.Host();
			std::string reply;
			Assert::IsTrue(rig.ext.OnCommand(c, "camera", "status", reply));
			Assert::IsTrue(reply.find("report mode") != std::string::npos);
			Assert::IsFalse(rig.ext.OnCommand(c, "skeleton", "status", reply));
		}

		TEST_METHOD(AMissingStoreIsAVisibleFallback)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n", false);
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no frame analysis store for this renderer"));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "camera=report mode unavailable"));
		}

		TEST_METHOD(WithoutTheSharedSealItSaysSo)
		{
			// resync_event off: the seal is there but never driven; the provider still registers, nothing starts.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("off");
			rig.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 3; ++s)
				rig.Frame(s);
			CameraLink::CameraLinkCore* core = rig.ext.CoreOf(rig.Host());
			Assert::IsNotNull(core);
			Assert::IsFalse(core->Allocated());
			// The same seal-less setup with the fit wanted (camera_model on) must SAY so: a Fallbacks entry with the real wording
			// (CameraExtension.cpp, DriveFrame), never a silent idle.
			Rig wanted("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model=on\n");
			wanted.ResyncApply("off");
			wanted.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 3; ++s)
				wanted.Frame(s);
			Assert::IsTrue(wanted.ext.FitWanted(wanted.Host()), L"camera_model on wants the fit");
			Assert::IsTrue(Has(wanted.Lines(RE::StatusKind::Fallbacks), "camera_fit: camera fit waits for resync_event: turn resync_event on"),
				L"the missing seal is a named fallback, not silence");
		}

		TEST_METHOD(OriginalPathwayForcesOff)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			rig.Life(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"torn down");
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
		}

		TEST_METHOD(AnInvalidValueIsShownWhileOff)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=sideways\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: camera_link 'sideways'"));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
		}

		TEST_METHOD(AReusedRendererAddressRebuildsTheCore)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.ext.StoreOf(rig.Host()) == &rig.r.store);
			// The old Host died without GpuReleased; a new one at the same address has another store.
			FrameAnalysis::Store other(FrameAnalysis::RingDepth(4, 4));
			Tap::SetStore(rig.Host(), nullptr);
			Tap::SetStore(rig.Host(), &other);
			rig.Frame(1);   // the frame path notices
			Assert::IsTrue(rig.ext.StoreOf(rig.Host()) == &other, L"rebuilt over the current store");
			Tap::SetStore(rig.Host(), nullptr);
			Tap::SetStore(rig.Host(), &rig.r.store);
			rig.Life(RE::Lifecycle::SettingsApplied);   // and through the settings path
			Assert::IsTrue(rig.ext.StoreOf(rig.Host()) == &rig.r.store);
			// The store is gone and not replaced: no core, a visible fallback.
			Tap::SetStore(rig.Host(), nullptr);
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no frame analysis store"));
		}

		// W1-C7: a STORE-CONTRACT pin only. The camera and the skeleton hold ONE store (Tap::StoreFor), and the scene group a record gets
		// through PublishScene is visible through the identity read the camera's ReadScene starts with (Present without facts before, cut /
		// fade after). This test publishes the group itself: it does NOT show the skeleton's seal writing it or the camera consuming it (the
		// seal's end-to-end behaviour is SkeletonModuleTests; the camera switching to SceneOf is a lane C3 follow-up). The camera_scene counter has
		// no test: it is only driven by a pair description from the engine (DescribePair / DescribeAhead / hooks.p4), which the live wiring owns.
		TEST_METHOD(TheCameraAndTheSkeletonShareOneStoreForTheSceneGroup)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.ext.StoreOf(rig.Host()) == Tap::StoreFor(rig.Host()), L"one store for the camera and the skeleton");
			FrameAnalysis::Identity id;
			id.seq = 9;
			rig.r.store.Begin(id, FrameAnalysis::kScene);
			FrameAnalysis::Record rec;
			Assert::IsTrue(rig.r.store.Read(9, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec) == FrameAnalysis::ReadStatus::Ok);
			Assert::IsTrue((rec.valid & FrameAnalysis::kScene) == 0, L"present, no scene facts yet");
			FrameAnalysis::Scene scene;
			scene.cut = true;
			scene.origin = FrameAnalysis::SceneOrigin::Vp;
			Assert::IsTrue(rig.r.store.PublishScene(9, scene));
			Assert::IsTrue(rig.r.store.Read(9, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec) == FrameAnalysis::ReadStatus::Ok);
			Assert::IsTrue((rec.valid & FrameAnalysis::kScene) != 0);
			Assert::IsTrue(rec.scene.cut);
			Assert::IsFalse(rec.scene.fade);
		}

		TEST_METHOD(TeardownIsPerHost)
		{
			Rig a("[vpv.skeleton]\ncamera_link=report\n");
			struct ScopedTapStore
			{
				const void* host;
				ScopedTapStore(const void* h, FrameAnalysis::Store* s) : host(h) { Tap::SetStore(host, s); }
				~ScopedTapStore() { Tap::SetStore(host, nullptr); }
			};
			FakeRenderer other;
			const void* bh = &other;
			ScopedTapStore tapGuard(bh, &other.store);
			a.ResyncApply("on");
			a.Life(RE::Lifecycle::GpuCreated);
			RE::LifecycleFacts f;
			f.host = bh; f.kind = RE::Lifecycle::GpuCreated;
			a.ext.OnLifecycle(f);
			Assert::IsTrue(a.ext.Active(a.Host()) && a.ext.Active(bh));
			Assert::IsTrue(a.ext.CoreOf(a.Host()) != a.ext.CoreOf(bh), L"one core per renderer");
			Assert::AreEqual<size_t>(2, a.ext.HostStates());

			a.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(a.ext.Active(a.Host()));
			Assert::IsNull(a.ext.CoreOf(a.Host()));
			Assert::IsTrue(a.ext.Active(bh));
			Assert::IsNotNull(a.ext.CoreOf(bh));
			Assert::AreEqual<size_t>(1, a.ext.HostStates());

			f.kind = RE::Lifecycle::GpuReleased;
			a.ext.OnLifecycle(f);
			Assert::AreEqual<size_t>(0, a.ext.HostStates());
		}

		// GAP-06 (Batch 3): Multi-host teardown keeps surviving host's active state and core intact until the
		// last host releases, and re-creating a torn-down host cleanly restores independent state.
		BEGIN_TEST_METHOD_ATTRIBUTE(MultiHostTeardownPreservesSurvivingHostAndAllowsCleanRecreate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MultiHostTeardownPreservesSurvivingHostAndAllowsCleanRecreate)
		{
			Rig a("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model=on\ncamera_model_overlay=labels\n");
			struct ScopedTapStore
			{
				const void* host;
				ScopedTapStore(const void* h, FrameAnalysis::Store* s) : host(h) { Tap::SetStore(host, s); }
				~ScopedTapStore() { Tap::SetStore(host, nullptr); }
			};
			FakeRenderer bRenderer;
			const void* bh = &bRenderer;
			ScopedTapStore tapGuard(bh, &bRenderer.store);
			a.ResyncApply("on");
			a.Life(RE::Lifecycle::GpuCreated);
			RE::LifecycleFacts fb;
			fb.host = bh; fb.kind = RE::Lifecycle::GpuCreated;
			a.ext.OnLifecycle(fb);
			Assert::AreEqual<size_t>(2u, a.ext.HostStates());
			Assert::IsTrue(a.ext.FitWanted(a.Host()) && a.ext.FitWanted(bh));

			// Release host A: host B stays active with its own core intact.
			a.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(a.ext.Active(a.Host()));
			Assert::IsTrue(a.ext.Active(bh) && a.ext.CoreOf(bh) != nullptr);
			Assert::AreEqual<size_t>(1u, a.ext.HostStates());

			// Re-create host A: both hosts are active again with distinct cores.
			a.Life(RE::Lifecycle::GpuCreated);
			Assert::AreEqual<size_t>(2u, a.ext.HostStates());
			Assert::IsTrue(a.ext.Active(a.Host()) && a.ext.CoreOf(a.Host()) != a.ext.CoreOf(bh));

			// Release both hosts cleanly.
			fb.kind = RE::Lifecycle::GpuReleased;
			a.ext.OnLifecycle(fb);
			Assert::AreEqual<size_t>(1u, a.ext.HostStates());
			a.Life(RE::Lifecycle::GpuReleased);
			Assert::AreEqual<size_t>(0u, a.ext.HostStates());
		}
	};
}
