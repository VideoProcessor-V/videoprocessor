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

#include "CameraLinkTestSupport.h"
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitProducer.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <thread>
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

		// PROD-BUG-SKELETON-LIVE-TOGGLE-UAF (Rule-3 Red->Green):
		// Toggling camera_link report -> off destroys CameraLinkCore while the shared VpIndicator::Indicator
		// remains alive and continues observing frames. Pre-fix code captured raw `this` in
		// CameraLinkCore::RegisterReader, causing deterministic 0xC0000005 UAF on the next Indicator::Observe.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveToggleOffAndBackOnDoesNotDangleCameraIndicatorReader)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveToggleOffAndBackOnDoesNotDangleCameraIndicatorReader)
		{
			// 1. Negative control: prove Indicator::Observe actively invokes registered camera-fit
			//    reset + relatchTiming callbacks on kFull + kTiming advances (cannot pass vacuously).
			{
				VpIndicator::Indicator probeInd(1, 64);
				int resets = 0;
				int relatches = 0;
				CameraLink::CameraReaderHooks hooks;
				hooks.reset = [&resets]() { ++resets; };
				hooks.relatchTiming = [&relatches]() { ++relatches; };
				Assert::IsTrue(CameraLink::RegisterCameraReader(probeInd, "camera-fit-probe", std::move(hooks)) >= 0);
				probeInd.SealAndObserve(1);
				resets = 0;
				relatches = 0;
				probeInd.Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
				probeInd.Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
				probeInd.SealAndObserve(2);
				Assert::AreEqual(1, resets, L"negative control: kFull advance must fire camera-fit reset hook");
				Assert::AreEqual(1, relatches, L"negative control: kTiming advance must fire camera-fit relatchTiming hook");
			}

			// 2. Standalone CameraLinkCore::RegisterReader destroyed before Indicator::Observe must not UAF.
			{
				VpIndicator::Indicator ind(2, 64);
				FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
				{
					std::unique_ptr<CameraLink::CameraLinkCore> core(new CameraLink::CameraLinkCore(store));
					Assert::IsTrue(core->RegisterReader(ind) >= 0, L"standalone RegisterReader must succeed");
					ind.SealAndObserve(1);
				}   // core destroyed here while ind stays alive
				// Overwrite freed heap memory pressure before Observe fires the callback.
				std::vector<std::vector<uint8_t>> scrub;
				for (int i = 0; i < 64; ++i)
					scrub.emplace_back(2048, static_cast<uint8_t>(0xA5));
				ind.Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
				ind.Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
				ind.SealAndObserve(2);
				Assert::AreEqual(0u, ind.RejectedReaders());
			}

			// 3. Full CameraExtension + ResyncExtension FrameSeal live toggle: report -> off -> report -> GpuReleased.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			Assert::IsNotNull(rig.ext.CoreOf(rig.Host()));

			// Frame 1 seals the Indicator and registers the camera-fit reader via FrameSeal::AddProvider.
			rig.Frame(1);
			VpSeal::FrameSeal* seal = ResyncExtension::SealFor(rig.Host());
			Assert::IsNotNull(seal, L"ResyncExtension must own a FrameSeal");
			Assert::IsTrue(seal->HasProvider(CameraExtension::kName), L"camera provider must be registered on FrameSeal");
			const std::shared_ptr<VpIndicator::Indicator> ind = seal->Current();
			Assert::IsNotNull(ind.get(), L"FrameSeal must have a live Indicator after frame 1");

			// Live toggle camera_link: report -> off (destroys st->core while ind remains alive!).
			std::map<std::string, std::string> offSkel;
			offSkel["camera_link"] = "off";
			RE::AppliedVpvSections offSec;
			offSec.skeleton = &offSkel;
			RE::LifecycleFacts applyOff;
			applyOff.host = rig.Host();
			applyOff.kind = RE::Lifecycle::SettingsApplied;
			applyOff.appliedSections = &offSec;
			rig.ext.OnLifecycle(applyOff);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"camera_link=off must destroy CameraLinkCore");

			// Advance kFull + kTiming and seal frame 2 on the SAME Indicator: pre-fix code crashes 0xC0000005 here!
			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
			ind->Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
			rig.Frame(2);

			// Live toggle camera_link: off -> report in the SAME Indicator era: zero late providers, zero rejected readers.
			std::map<std::string, std::string> onSkel;
			onSkel["camera_link"] = "report";
			RE::AppliedVpvSections onSec;
			onSec.skeleton = &onSkel;
			RE::LifecycleFacts applyOn;
			applyOn.host = rig.Host();
			applyOn.kind = RE::Lifecycle::SettingsApplied;
			applyOn.appliedSections = &onSec;
			rig.ext.OnLifecycle(applyOn);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			Assert::IsNotNull(rig.ext.CoreOf(rig.Host()), L"camera_link=report must rebuild CameraLinkCore");

			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 3);
			rig.Frame(3);
			Assert::AreEqual(0u, seal->LateProviders(), L"live report -> off -> report must not add late providers");
			Assert::AreEqual(0u, ind->RejectedReaders(), L"live report -> off -> report must not reject readers");

			// GpuReleased must remove the camera provider from FrameSeal (CB-C-3 parity with SkeletonModule).
			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName),
				L"GpuReleased must remove the camera provider from FrameSeal so GPU cycles do not accumulate hooks");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffRenderThreadSettingsAppliedDefersFromInitialOffAndDrainsLiveOriginalSwitch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffRenderThreadSettingsAppliedDefersFromInitialOffAndDrainsLiveOriginalSwitch)
		{
			VideoProcessorTest::CameraLinkTest::Rig p7Rig;
			Rig rig("[vpv.skeleton]\ncamera_link=off\n");
			struct HubOriginalCleanup
			{
				const void* host;
				~HubOriginalCleanup()
				{
					Vpv::Hub::ExtensionHub::Instance().DrainOriginalPathwayRenderThread(host);
					Vpv::Hub::ExtensionHub::Instance().ForgetHost(host);
				}
			} hubCleanup{ rig.Host() };

			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			rig.Frame(1);

			VpSeal::FrameSeal* seal = ResyncExtension::SealFor(rig.Host());
			Assert::IsNotNull(seal, L"ResyncExtension must create FrameSeal on frame 1");
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"initial camera_link=off must be inactive");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"initial camera_link=off must allocate no CameraLinkCore");
			Assert::AreEqual<size_t>(0u, rig.ext.HostStates(), L"initial camera_link=off must have 0 active host states");
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName), L"initial camera_link=off must register no provider");

			// 1. BLKR-2: Real off-render-thread SettingsApplied transitioning camera_link: off -> report.
			// Must NOT synchronously allocate CameraHostState/CameraLinkCore or touch FrameSeal on the caller thread!
			std::thread offThreadEnable([&rig]() {
				std::map<std::string, std::string> onSkel;
				onSkel["camera_link"] = "report";
				RE::AppliedVpvSections onSec;
				onSec.skeleton = &onSkel;
				RE::LifecycleFacts applyOn;
				applyOn.host = rig.Host();
				applyOn.kind = RE::Lifecycle::SettingsApplied;
				applyOn.appliedSections = &onSec;
				rig.ext.OnLifecycle(applyOn);
			});
			offThreadEnable.join();

			Assert::IsFalse(rig.ext.Active(rig.Host()),
				L"off-render-thread off -> report must defer activation until render-thread OnFrame");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()),
				L"off-render-thread off -> report must not construct CameraLinkCore off the render thread");
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName),
				L"off-render-thread off -> report must not mutate FrameSeal off the render thread");

			// Render thread drains pending reconcile cleanly on Frame(2).
			rig.Frame(2);
			Assert::IsTrue(rig.ext.Active(rig.Host()), L"render-thread OnFrame must drain deferred off -> report activation");
			Assert::IsNotNull(rig.ext.CoreOf(rig.Host()), L"render-thread OnFrame must build CameraLinkCore");
			Assert::AreEqual<size_t>(1u, rig.ext.HostStates());
			Assert::IsTrue(seal->HasProvider(CameraExtension::kName), L"render-thread OnFrame must hook FrameSeal provider");
			Assert::AreEqual(1u, seal->LateProviders(),
				L"deferred off -> report after Frame(1) seal must record 1 visible late provider");

			// 2. Concurrent multi-threaded off-render-thread SettingsApplied toggles while render thread drives frames.
			const std::shared_ptr<VpIndicator::Indicator> ind = seal->Current();
			Assert::IsNotNull(ind.get());
			std::atomic<bool> stopWriter{ false };
			std::thread writer([&]() {
				for (int iter = 0; iter < 24 && !stopWriter.load(std::memory_order_relaxed); ++iter)
				{
					std::map<std::string, std::string> skelMap;
					skelMap["camera_link"] = ((iter % 2) == 0) ? "off" : "report";
					RE::AppliedVpvSections sec;
					sec.skeleton = &skelMap;
					RE::LifecycleFacts f;
					f.host = rig.Host();
					f.kind = RE::Lifecycle::SettingsApplied;
					f.appliedSections = &sec;
					rig.ext.OnLifecycle(f);
				}
			});
			for (int64_t seq = 3; seq <= 26; ++seq)
			{
				if ((seq % 4) == 0)
					ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, seq);
				if ((seq % 5) == 0)
					ind->Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, seq);
				rig.Frame(seq);
			}
			stopWriter.store(true, std::memory_order_relaxed);
			writer.join();

			// Converge deterministically back to report via off-render-thread SettingsApplied + render-thread Frame(27).
			std::thread settleOn([&rig]() {
				std::map<std::string, std::string> onSkel;
				onSkel["camera_link"] = "report";
				RE::AppliedVpvSections onSec;
				onSec.skeleton = &onSkel;
				RE::LifecycleFacts applyOn;
				applyOn.host = rig.Host();
				applyOn.kind = RE::Lifecycle::SettingsApplied;
				applyOn.appliedSections = &onSec;
				rig.ext.OnLifecycle(applyOn);
			});
			settleOn.join();
			rig.Frame(27);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			CameraLink::CameraLinkCore* activeCore = rig.ext.CoreOf(rig.Host());
			Assert::IsNotNull(activeCore);
			Assert::AreEqual(1u, seal->LateProviders(),
				L"24 concurrent off <-> report toggles must not re-add or grow late providers");
			Assert::AreEqual(0u, ind->RejectedReaders());

			// 3. Pass-A HIGH-1: Live VP-V -> Original switch (SettingsApplied with code = 1) from an off-render thread
			// while CameraFitWorker thread is actively running: must immediately stop & join worker thread off-thread
			// (zero pl_gpu calls) and schedule pending Original render-thread drain!
			CameraLink::CameraLinkSettings workerCfg;
			workerCfg.p7Wanted = true;
			workerCfg.deterministic = false;
			activeCore->OnSettings(workerCfg);
			activeCore->SetFieldSources(p7Rig.FieldSource(), VpSkeleton::LaneLeaseSource());
			activeCore->AttachGraph(p7Rig.table.get(), p7Rig.bytes.get(), p7Rig.indicator.get());
			Assert::IsTrue(activeCore->HasThread(), L"CameraFitWorker must be running before live Original pathway switch");

			std::thread offThreadOriginal([&rig]() {
				RE::LifecycleFacts toOrig;
				toOrig.host = rig.Host();
				toOrig.kind = RE::Lifecycle::SettingsApplied;
				toOrig.code = 1;
				rig.ext.OnLifecycle(toOrig);
			});
			offThreadOriginal.join();

			Assert::IsFalse(activeCore->HasThread(),
				L"off-render-thread Original pathway switch must immediately stop and join CameraFitWorker");
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().HasPendingOriginalDrain(rig.Host()),
				L"off-render-thread Original pathway switch must mark pending render-thread Original drain");

			// Render thread runs OnOriginalPathwayRenderDrain: tears down live worker/core while keeping the inert
			// per-GPU-cycle CameraHostState shell (sealHooked=true) so returning Original -> VP-V adds 0 late providers;
			// GpuReleased then releases the host slot and unhooks FrameSeal completely.
			rig.ext.OnOriginalPathwayRenderDrain(rig.Host());
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"Original render drain must deactivate CameraHostState");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"Original render drain must release CameraLinkCore");
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"Original render drain must release live camera state");
			Assert::AreEqual<size_t>(1u, rig.ext.HostStates(),
				L"Original render drain must preserve inert per-GPU-cycle shell for zero-late-provider Original -> VP-V return");
			Assert::IsTrue(seal->HasProvider(CameraExtension::kName),
				L"Original render drain must keep FrameSeal provider slot within active GPU cycle");

			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::AreEqual<size_t>(0u, rig.ext.HostStates(), L"GpuReleased must release CameraHostState slot completely");
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName),
				L"GpuReleased must remove camera provider from FrameSeal");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PostRebuildCameraLinkCoreReceivesSameEraIndicatorResetAndTimingHooks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostRebuildCameraLinkCoreReceivesSameEraIndicatorResetAndTimingHooks)
		{
			VideoProcessorTest::CameraLinkTest::Rig p7Rig;
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			rig.Frame(1);

			VpSeal::FrameSeal* seal = ResyncExtension::SealFor(rig.Host());
			Assert::IsNotNull(seal);
			const std::shared_ptr<VpIndicator::Indicator> ind = seal->Current();
			Assert::IsNotNull(ind.get());
			Assert::IsNotNull(rig.ext.CoreOf(rig.Host()));

			// Tear down CameraLinkCore via camera_link=off while keeping the same Indicator era alive.
			{
				std::map<std::string, std::string> offSkel;
				offSkel["camera_link"] = "off";
				RE::AppliedVpvSections offSec;
				offSec.skeleton = &offSkel;
				RE::LifecycleFacts applyOff;
				applyOff.host = rig.Host();
				applyOff.kind = RE::Lifecycle::SettingsApplied;
				applyOff.appliedSections = &offSec;
				rig.ext.OnLifecycle(applyOff);
			}
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
			ind->Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
			rig.Frame(2);

			// Re-enable camera_link=report in the SAME Indicator era -> builds a brand-new CameraLinkCore.
			{
				std::map<std::string, std::string> onSkel;
				onSkel["camera_link"] = "report";
				RE::AppliedVpvSections onSec;
				onSec.skeleton = &onSkel;
				RE::LifecycleFacts applyOn;
				applyOn.host = rig.Host();
				applyOn.kind = RE::Lifecycle::SettingsApplied;
				applyOn.appliedSections = &onSec;
				rig.ext.OnLifecycle(applyOn);
			}
			rig.Frame(3);
			CameraLink::CameraLinkCore* rebuiltCore = rig.ext.CoreOf(rig.Host());
			Assert::IsNotNull(rebuiltCore, L"re-enabled camera_link=report must build a fresh CameraLinkCore");
			CameraLink::CameraLinkSettings detCfg;
			detCfg.p7Wanted = true;
			detCfg.deterministic = true;
			rebuiltCore->OnSettings(detCfg);
			rebuiltCore->SetFieldSources(p7Rig.FieldSource(), VpSkeleton::LaneLeaseSource());
			rebuiltCore->AttachGraph(p7Rig.table.get(), p7Rig.bytes.get(), p7Rig.indicator.get());
			Assert::IsNotNull(rebuiltCore->Producer(), L"rebuilt CameraLinkCore with attached P7 graph must own a CameraFitProducer");

			const uint64_t baseResetGen = rebuiltCore->Producer()->ResetGen();
			const uint64_t baseTimingGen = rebuiltCore->Producer()->TimingGen();

			// Negative control (Rule 3): sealing Frame(4) without Indicator advances leaves ResetGen/TimingGen unchanged.
			rig.Frame(4);
			Assert::AreEqual(baseResetGen, rebuiltCore->Producer()->ResetGen(),
				L"negative control: Frame(4) without kFull advance must not bump ResetGen");
			Assert::AreEqual(baseTimingGen, rebuiltCore->Producer()->TimingGen(),
				L"negative control: Frame(4) without kTiming advance must not bump TimingGen");

			// Positive delivery proof (LOW-1): advancing kFull + kTiming on Frame(5) in the same Indicator era
			// MUST deliver OnIndicatorReset and OnIndicatorRelatchTiming to the newly rebuilt CameraLinkCore!
			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 5);
			ind->Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 5);
			rig.Frame(5);
			Assert::AreEqual(baseResetGen + 1u, rebuiltCore->Producer()->ResetGen(),
				L"rebuilt CameraLinkCore must receive kFull OnIndicatorReset hook in same Indicator era");
			Assert::AreEqual(baseTimingGen + 1u, rebuiltCore->Producer()->TimingGen(),
				L"rebuilt CameraLinkCore must receive kTiming OnIndicatorRelatchTiming hook in same Indicator era");
			rebuiltCore->DetachGraph();
		}
	};
}
