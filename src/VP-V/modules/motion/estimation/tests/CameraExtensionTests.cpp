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
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_link never starts the old camera
			// (Active == false, CoreOf == nullptr, zero FrameSeal providers added), and reports "no longer used" visibly.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"retired legacy camera never activates");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"retired legacy camera never builds a core");
			for (int64_t s = 1; s <= 20; ++s)
				rig.Frame(s);
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty(), L"no legacy report-mode lines");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used (kept in file; has no effect)"),
				L"retired camera_link is reported visibly in Fallbacks");
			Assert::AreEqual<size_t>(3, ResyncExtension::SealFor(rig.Host())->ProviderCount(), L"no legacy camera provider added to FrameSeal");
			Assert::IsTrue(ResyncExtension::SealFor(rig.Host())->HasProvider("motion"), L"motion provider stays registered");
			Assert::IsNull(rig.ext.Query("vpv.camera.v1"), L"no legacy consumer is fed");
			RE::Context c; c.host = rig.Host();
			std::string reply;
			Assert::IsTrue(rig.ext.OnCommand(c, "camera", "status", reply));
			Assert::IsTrue(reply.find("camera: off") != std::string::npos);
			Assert::IsFalse(rig.ext.OnCommand(c, "skeleton", "status", reply));
		}

		TEST_METHOD(AMissingStoreIsAVisibleFallback)
		{
			// Owner 28 Dec 2026 camera spec: legacy camera_link never starts even without a store, and still reports retired key visibly.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n", false);
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
		}

		TEST_METHOD(WithoutTheSharedSealItSaysSo)
		{
			// Owner 28 Dec 2026 camera spec: legacy camera never starts regardless of resync_event; retired camera_link is reported visibly.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("off");
			rig.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 3; ++s)
				rig.Frame(s);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));

			Rig wanted("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model=on\n");
			wanted.ResyncApply("off");
			wanted.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 3; ++s)
				wanted.Frame(s);
			Assert::IsFalse(wanted.ext.FitWanted(wanted.Host()), L"old camera fit never starts");
			Assert::IsTrue(wanted.ext.CameraSettingsOf(wanted.Host()).ModelWanted(), L"scene camera setting still resolves on");
			Assert::IsTrue(Has(wanted.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
		}

		TEST_METHOD(OriginalPathwayForcesOff)
		{
			// Owner 28 Dec 2026 camera spec: Original forces camera_model off and suppresses retired-key fallbacks;
			// VP-V resolves camera_model on (default) and surfaces retired camera_link visibly while old camera stays off.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original forces camera_model off");
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
			rig.Life(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"old camera never activates");
			Assert::IsTrue(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"VP-V resolves camera_model on");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original forces camera_model off again");
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
		}

		TEST_METHOD(AnInvalidValueIsShownWhileOff)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=sideways\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link 'sideways'"));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
		}

		TEST_METHOD(AReusedRendererAddressRebuildsTheCore)
		{
			// Owner 28 Dec 2026 camera spec: retired legacy camera never builds a core over any store;
			// address reuse still clears stale state cleanly and keeps retired camera_link fallback visible.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.StoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
			FrameAnalysis::Store other(FrameAnalysis::RingDepth(4, 4));
			Tap::SetStore(rig.Host(), nullptr);
			Tap::SetStore(rig.Host(), &other);
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
			Tap::SetStore(rig.Host(), nullptr);
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
		}

		// W1-C7: a STORE-CONTRACT pin only. The store's identity/scene publication contract stays intact
		// while retired legacy CameraExtension never attaches to the store (owner 28 Dec 2026 camera spec).
		TEST_METHOD(TheCameraAndTheSkeletonShareOneStoreForTheSceneGroup)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"retired legacy camera does not attach a core");
			Assert::IsTrue(Tap::StoreFor(rig.Host()) == &rig.r.store, L"renderer store remains registered on SourceFrameTap");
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
			// Owner 28 Dec 2026 camera spec: retired-key reporting states are tracked and torn down per host without starting any core.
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
			Assert::IsFalse(a.ext.Active(a.Host()) || a.ext.Active(bh));
			Assert::IsNull(a.ext.CoreOf(a.Host()));
			Assert::IsNull(a.ext.CoreOf(bh));
			Assert::AreEqual<size_t>(2, a.ext.HostStates());

			a.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(a.ext.CameraSettingsOf(a.Host()).ModelWanted(), L"released/unknown host explicitly returns off");
			Assert::IsTrue(a.ext.CameraSettingsOf(bh).ModelWanted(), L"surviving host retains its cached settings");
			Assert::AreEqual<size_t>(1, a.ext.HostStates());

			f.kind = RE::Lifecycle::GpuReleased;
			a.ext.OnLifecycle(f);
			Assert::AreEqual<size_t>(0, a.ext.HostStates());
		}

		// GAP-06 (Batch 3): Multi-host teardown keeps surviving host's reporting state and settings intact until the
		// last host releases, and re-creating a torn-down host cleanly restores independent state (owner 28 Dec 2026 camera spec).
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
			Assert::IsFalse(a.ext.FitWanted(a.Host()) || a.ext.FitWanted(bh), L"old camera fit never starts");
			Assert::IsTrue(a.ext.CameraSettingsOf(a.Host()).ModelWanted() && a.ext.CameraSettingsOf(bh).ModelWanted());

			// Release host A: host B keeps its reporting state intact while host A returns AllOff().
			a.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(a.ext.CameraSettingsOf(a.Host()).ModelWanted());
			Assert::IsTrue(a.ext.CameraSettingsOf(bh).ModelWanted());
			Assert::AreEqual<size_t>(1u, a.ext.HostStates());

			// Re-create host A: both hosts hold independent reporting states again.
			a.Life(RE::Lifecycle::GpuCreated);
			Assert::AreEqual<size_t>(2u, a.ext.HostStates());
			Assert::IsTrue(a.ext.CameraSettingsOf(a.Host()).ModelWanted() && a.ext.CameraSettingsOf(bh).ModelWanted());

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

			// 3. CameraExtension + ResyncExtension live toggle: retired camera_link never starts CoreOf or hooks FrameSeal
			//    (owner 28 Dec 2026 camera spec s2), and toggling report -> off -> report cleanly shows/clears the fallback.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));

			rig.Frame(1);
			VpSeal::FrameSeal* seal = ResyncExtension::SealFor(rig.Host());
			Assert::IsNotNull(seal, L"ResyncExtension must own a FrameSeal");
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName), L"retired legacy camera must not hook FrameSeal");
			const std::shared_ptr<VpIndicator::Indicator> ind = seal->Current();
			Assert::IsNotNull(ind.get(), L"FrameSeal must have a live Indicator after frame 1");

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
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(), L"camera_link=off clears retired fallback");

			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
			ind->Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
			rig.Frame(2);

			std::map<std::string, std::string> onSkel;
			onSkel["camera_link"] = "report";
			RE::AppliedVpvSections onSec;
			onSec.skeleton = &onSkel;
			RE::LifecycleFacts applyOn;
			applyOn.host = rig.Host();
			applyOn.kind = RE::Lifecycle::SettingsApplied;
			applyOn.appliedSections = &onSec;
			rig.ext.OnLifecycle(applyOn);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));

			ind->Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 3);
			rig.Frame(3);
			Assert::AreEqual(0u, seal->LateProviders(), L"live report -> off -> report must not add late providers");
			Assert::AreEqual(0u, ind->RejectedReaders(), L"live report -> off -> report must not reject readers");

			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffRenderThreadSettingsAppliedDefersFromInitialOffAndDrainsLiveOriginalSwitch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffRenderThreadSettingsAppliedDefersFromInitialOffAndDrainsLiveOriginalSwitch)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired legacy camera never starts CoreOf or hooks FrameSeal;
			// off-render-thread SettingsApplied still defers state publication until render-thread OnFrame, and live Original
			// switch still marks pending render-thread Original drain and forces CameraSettingsOf(host) off after drain.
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
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::AreEqual<size_t>(0u, rig.ext.HostStates());
			Assert::IsFalse(seal->HasProvider(CameraExtension::kName));

			// 1. Off-render-thread SettingsApplied with retired camera_link=report defers publication until render-thread OnFrame.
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

			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(),
				L"off-render-thread off -> report must defer fallback publication until render-thread OnFrame");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));

			rig.Frame(2);
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"retired legacy camera never activates");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"retired legacy camera never builds a core");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"),
				L"render-thread OnFrame drains deferred retired-key report");
			Assert::AreEqual(0u, seal->LateProviders());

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
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
			Assert::AreEqual(0u, seal->LateProviders());
			Assert::AreEqual(0u, ind->RejectedReaders());

			// 3. Live VP-V -> Original switch (code = 1) off the render thread marks pending render-thread drain.
			std::thread offThreadOriginal([&rig]() {
				RE::LifecycleFacts toOrig;
				toOrig.host = rig.Host();
				toOrig.kind = RE::Lifecycle::SettingsApplied;
				toOrig.code = 1;
				rig.ext.OnLifecycle(toOrig);
			});
			offThreadOriginal.join();

			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().HasPendingOriginalDrain(rig.Host()),
				L"off-render-thread Original pathway switch must mark pending render-thread Original drain");

			rig.ext.OnOriginalPathwayRenderDrain(rig.Host());
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(),
				L"Original render drain must force CameraSettingsOf(host) camera_model off");
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(),
				L"Original render drain must clear retired-key fallbacks");

			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::AreEqual<size_t>(0u, rig.ext.HostStates());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PostRebuildCameraLinkCoreReceivesSameEraIndicatorResetAndTimingHooks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostRebuildCameraLinkCoreReceivesSameEraIndicatorResetAndTimingHooks)
		{
			// Host-state-style forwarding reader registered ONCE before the Indicator's first SealAndObserve
			// (Indicator::AddReader setup contract, CameraLinkCore.h:161-165), forwarding to an active
			// std::shared_ptr<CameraLink::CameraLinkCore> across same-era core teardown & rebuild (negative control + positive delivery),
			// while verifying retired CameraExtension never builds a legacy core (owner 28 Dec 2026 camera spec s2).
			VideoProcessorTest::CameraLinkTest::Rig p7Rig;
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			rig.Frame(1);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"retired CameraExtension never starts a legacy core");

			VpIndicator::Indicator ind(7, 64);
			FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
			std::mutex activeCoreMutex;
			std::shared_ptr<CameraLink::CameraLinkCore> activeCore;

			CameraLink::CameraReaderHooks hooks;
			hooks.reset = [&activeCoreMutex, &activeCore]() {
				std::shared_ptr<CameraLink::CameraLinkCore> cur;
				{
					std::lock_guard<std::mutex> lock(activeCoreMutex);
					cur = activeCore;
				}
				if (cur)
					cur->OnIndicatorReset();
			};
			hooks.relatchTiming = [&activeCoreMutex, &activeCore]() {
				std::shared_ptr<CameraLink::CameraLinkCore> cur;
				{
					std::lock_guard<std::mutex> lock(activeCoreMutex);
					cur = activeCore;
				}
				if (cur)
					cur->OnIndicatorRelatchTiming();
			};
			Assert::IsTrue(CameraLink::RegisterCameraReader(ind, "camera-fit-host-forwarder", std::move(hooks)) >= 0,
				L"host-state forwarding reader must register before first SealAndObserve");

			CameraLink::CameraLinkSettings detCfg;
			detCfg.p7Wanted = true;
			detCfg.deterministic = true;

			// First core in Indicator era 7: receives Frame 1 and an initial kFull/kTiming advance, then is destroyed.
			{
				auto first = std::make_shared<CameraLink::CameraLinkCore>(store);
				first->OnSettings(detCfg);
				first->SetFieldSources(p7Rig.FieldSource(), VpSkeleton::LaneLeaseSource());
				first->AttachGraph(p7Rig.table.get(), p7Rig.bytes.get(), p7Rig.indicator.get());
				Assert::IsNotNull(first->Producer(), L"first CameraLinkCore must own a CameraFitProducer");
				{
					std::lock_guard<std::mutex> lock(activeCoreMutex);
					activeCore = first;
				}

				const uint64_t firstReset0 = first->Producer()->ResetGen();
				const uint64_t firstTiming0 = first->Producer()->TimingGen();
				ind.Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 1);
				ind.Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 1);
				ind.SealAndObserve(1);
				Assert::AreEqual(firstReset0 + 1u, first->Producer()->ResetGen(), L"first core must receive Frame 1 kFull reset");
				Assert::AreEqual(firstTiming0 + 1u, first->Producer()->TimingGen(), L"first core must receive Frame 1 kTiming relatch");

				{
					std::lock_guard<std::mutex> lock(activeCoreMutex);
					activeCore.reset();
				}
				first->DetachGraph();
			}

			// Advance kFull/kTiming on Frame 2 while no core is bound (must be a safe no-op with 0 rejected readers).
			ind.Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 2);
			ind.Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 2);
			ind.SealAndObserve(2);
			Assert::AreEqual(0u, ind.RejectedReaders(), L"no late/rejected readers across core teardown");

			// Rebuild CameraLinkCore in the SAME Indicator era 7 and bind the forwarding pointer to rebuiltCore.
			auto rebuiltCore = std::make_shared<CameraLink::CameraLinkCore>(store);
			rebuiltCore->OnSettings(detCfg);
			rebuiltCore->SetFieldSources(p7Rig.FieldSource(), VpSkeleton::LaneLeaseSource());
			rebuiltCore->AttachGraph(p7Rig.table.get(), p7Rig.bytes.get(), p7Rig.indicator.get());
			Assert::IsNotNull(rebuiltCore->Producer(), L"rebuilt CameraLinkCore with attached P7 graph must own a CameraFitProducer");
			{
				std::lock_guard<std::mutex> lock(activeCoreMutex);
				activeCore = rebuiltCore;
			}

			ind.SealAndObserve(3);
			const uint64_t baseResetGen = rebuiltCore->Producer()->ResetGen();
			const uint64_t baseTimingGen = rebuiltCore->Producer()->TimingGen();

			// Negative control (Rule 3): sealing Frame(4) without Indicator advances leaves ResetGen/TimingGen unchanged.
			ind.SealAndObserve(4);
			Assert::AreEqual(baseResetGen, rebuiltCore->Producer()->ResetGen(),
				L"negative control: Frame(4) without kFull advance must not bump ResetGen");
			Assert::AreEqual(baseTimingGen, rebuiltCore->Producer()->TimingGen(),
				L"negative control: Frame(4) without kTiming advance must not bump TimingGen");

			// Positive delivery proof: advancing kFull + kTiming on Frame(5) in the same Indicator era
			// MUST deliver OnIndicatorReset and OnIndicatorRelatchTiming to the rebuilt CameraLinkCore.
			ind.Advance(VpIndicator::kFull, VpResync::Cause::RendererReset, 5);
			ind.Advance(VpIndicator::kTiming, VpResync::Cause::SourceFormatChanged, 5);
			ind.SealAndObserve(5);
			Assert::AreEqual(baseResetGen + 1u, rebuiltCore->Producer()->ResetGen(),
				L"rebuilt CameraLinkCore must receive kFull OnIndicatorReset hook in same Indicator era");
			Assert::AreEqual(baseTimingGen + 1u, rebuiltCore->Producer()->TimingGen(),
				L"rebuilt CameraLinkCore must receive kTiming OnIndicatorRelatchTiming hook in same Indicator era");
			Assert::AreEqual(0u, ind.RejectedReaders(), L"same-era forwarding reader must never trigger RejectedReaders");

			{
				std::lock_guard<std::mutex> lock(activeCoreMutex);
				activeCore.reset();
			}
			rebuiltCore->DetachGraph();
		}
	};
}
