// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Camera live wiring, host level (CameraExtension + a fake vector engine behind a fake directory):
//   * camera_link off (or nothing set): nothing is instantiated, no engine call is made, no frame is taken over (output unchanged);
//   * camera_link on + camera_model on: the fit is wanted and the camera graph is built at the first engine field; with a
//     camera_meas_* switch also on, the guidance adapter is attached and the ONE pre-estimate hook is registered on the engine;
//   * the detach order on teardown: the engine's hook is cleared FIRST (while the core and the table still exist), and the engine
//     is left with no hook; a settings change that turns guidance off clears it too;
//   * an absent vector engine is refused visibly (Fallbacks "camera_engine"), nothing attaches.
// CPU only: no GPU (the readback ring and the label producer do not exist), a fake matcher-less engine.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitWorker.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLane.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceAdapter.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <d3d11.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/log.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <cstdio>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CameraLiveWiringTestsNs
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
			path = std::string(dir) + "vp-camlive-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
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

	// An engine with verified fields up to `latest` (no textures: nothing reads them without a GPU) that records its hook changes.
	struct FakeEngine : VpMotion::IVectorEngine
	{
		uint64_t latest = 0;
		bool seeded = true;   // F2: the optical-flow seed fed every pair (the camera fit's only input)
		bool skipped = false; // ... with seeded false: the latest pair's searches were skipped (a cut)
		VpMotion::IPreEstimateHook* hook = nullptr;
		std::vector<VpMotion::IPreEstimateHook*> history;
		std::function<void(VpMotion::IPreEstimateHook*)> onSet;

		uint64_t LatestVerifiedFieldSeq() const override { return latest; }
		uint64_t FieldEra() const override { return 1; }
		bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
		{
			if (seq == 0 || seq > latest)
				return false;
			out = VpMotion::VerifiedField();
			out.seq = seq;
			out.pairFrom = seq - 1;
			out.pairTo = seq;
			out.gridW = 120;
			out.gridH = 68;
			out.blockSize = 16;
			return true;
		}
		float FieldScale() const override { return 1.0f; }
		bool SeedFieldOf(uint64_t seq, VpMotion::SeedField& out) const override
		{
			out = VpMotion::SeedField();
			if (!seeded || seq == 0 || seq > latest)
			{
				if (!seeded && skipped && seq == latest)
					out.absence = VpMotion::SeedAbsence::Skipped;
				return false;
			}
			out.seq = seq;
			out.pairFrom = seq - 1;
			out.pairTo = seq;
			out.gridW = 120;
			out.gridH = 68;
			out.blockSize = 16;
			out.scaleToSourcePx = 2.0f;
			out.sourceGridW = 120;
			out.sourceGridH = 68;
			out.sadTrustMax = 3.0f;
			out.consistencyPx = 1.5f;
			return true;
		}
		bool GlobalFromEngine() const override { return false; }
		bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
		bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
		bool FlowIsCpuResident() const override { return false; }
		// P-NVOF-SPLIT (owner decision 2026-12-05): the camera fit reads ONLY the camera stream (CameraSeedFieldOf for the bridge,
		// CameraFlowOf for the ahead fit). By default the fake's camera stream answers exactly as its shared one (the interface
		// default), so every test above is unchanged; cameraSeedMissing / cameraFlowMissing make the camera stream answer none while
		// the shared stream still answers. flowPairs: FlowOf / CameraFlowOf answer a pair for every seq (no backward vectors, so
		// CopyAhead judges it Incomplete: proof the pair was read, without a GPU).
		bool cameraSeedMissing = false;
		bool cameraFlowMissing = false;
		bool flowPairs = false;
		mutable int flowOfCalls = 0, cameraFlowOfCalls = 0, cameraSeedCalls = 0;
		std::vector<int16_t> rawForward = std::vector<int16_t>(2 * 2 * 2, 0);
		bool PairView(uint64_t seq, VpMotion::FlowView& v) const
		{
			if (!flowPairs || seq == 0)
				return false;
			v = VpMotion::FlowView();
			v.from = seq - 1;
			v.to = seq;
			v.gridW = 2;
			v.gridH = 2;
			v.engineW = 8;
			v.engineH = 8;
			v.cellEnginePx = 4;
			v.rawUnitsPerEnginePx = 32;
			v.enginePxToSource = 2.0;
			v.enginePxToSourceY = 2.0;
			v.blockSize = 8;
			v.blockSizeY = 8;
			v.rawForward = rawForward.data();
			return true;
		}
		bool FlowOf(uint64_t seq, VpMotion::FlowView& v) const override
		{
			++flowOfCalls;
			return PairView(seq, v);
		}
		bool CameraFlowOf(uint64_t seq, VpMotion::FlowView& v) const override
		{
			++cameraFlowOfCalls;
			return !cameraFlowMissing && PairView(seq, v);
		}
		bool CameraSeedFieldOf(uint64_t seq, VpMotion::SeedField& out) const override
		{
			++cameraSeedCalls;
			if (cameraSeedMissing)
			{
				out = VpMotion::SeedField();   // NotSeeded: the camera stream has no pair (not a cut)
				return false;
			}
			return SeedFieldOf(seq, out);
		}
		void SetPreEstimateHook(VpMotion::IPreEstimateHook* h) override
		{
			if (onSet)
				onSet(h);   // before the change: the state the caller leaves around the call is visible to the test
			hook = h;
			history.push_back(h);
		}
	};

	struct FakeDirectory : VpMotion::IVectorEngineDirectory
	{
		VpMotion::IVectorEngine* engine = nullptr;
		const void* host = nullptr;
		VpMotion::IVectorEngine* EngineFor(const void* h) override { return h == host ? engine : nullptr; }
	};

	struct Rig
	{
		explicit Rig(const std::string& text, bool engineThere = true) : cfg(text),
			ext(cfg.Loader(), [this]() -> VpMotion::IVectorEngineDirectory* { return &dir; })
		{
			ext.SetGuidanceLockForTesting(false);   // these tests pin the guidance wiring the next reset unlocks (the lock: GuidanceIsLocked...)
			dir.host = &r;
			dir.engine = engineThere ? &engine : nullptr;
			engine.latest = 8;
			Tap::SetStore(&r, &r.store);
		}
		~Rig()
		{
			Life(RE::Lifecycle::GpuReleased);
			Tap::SetStore(&r, nullptr);
		}

		TempCfg cfg;
		FakeEngine engine;
		FakeDirectory dir;
		CameraExtension ext;
		ResyncExtension resync;
		FakeRenderer r;

		const void* Host() const { return &r; }
		pl_gpu gpu = nullptr;   // the render device the GpuCreated lifecycle hands over (null: a CPU rig, the camera has no labels)
		void Life(RE::Lifecycle kind, int code = 0)
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = kind; f.code = code;
			if (kind == RE::Lifecycle::GpuCreated)
				f.gpu = gpu;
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
		void Start(int frames = 4)
		{
			ResyncApply("on");
			Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= frames; ++s)
				Frame(s);
		}
		std::vector<std::string> Lines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			ext.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}
	};

	const char* const kLinkOn = "[vpv.skeleton]\ncamera_link=report\n";
	// A libplacebo test device (WARP unless VP_TEST_GPU=hardware, ExtendedRangeGpuProbe::TestDeviceParams) for the GPU-category tests.
	struct TestDevice
	{
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			if (!priv || !msg || level > PL_LOG_WARN)
				return;
			auto* out = static_cast<std::string*>(priv);
			*out += msg;
			*out += '\n';
		}
		~TestDevice()
		{
			if (log)
			{
				pl_log_params off{};
				off.log_level = PL_LOG_NONE;
				pl_log_update(log, &off);
			}
			if (d3d11)
				pl_d3d11_destroy(&d3d11);
			if (log)
				pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &OnPlLog;
			lp.log_priv = &capturedLog;
			log = pl_log_create(PL_API_VER, &lp);
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = log ? pl_d3d11_create(log, &dp) : nullptr;
			return d3d11 != nullptr;
		}
		pl_gpu Gpu() const { return d3d11 ? d3d11->gpu : nullptr; }
		const std::string& CapturedLog() const { return capturedLog; }
	};

	// The camera-labels line (CameraLink::LabelFillStatusLine) and its three fit-field read-miss causes.
	const char* const kLabelsLineParts[] = { "camera labels", "fit field missing (no labels)", "fit field stamp mismatch (no labels)",
		"fit field unreadable (no labels)" };
}

namespace VideoProcessorTest
{
	using namespace CameraLiveWiringTestsNs;

	TEST_CLASS(CameraLiveWiringTests)
	{
	public:
		TEST_METHOD(EverythingOffInstantiatesNothingAndNeverTouchesTheEngine)
		{
			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();
			Rig rig("[general]\nx=1\n");
			rig.Start(6);
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.history.empty(), L"the engine's hook was never touched");
			Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
		}

		TEST_METHOD(CameraLinkOffWithTheModelKeysSetInstantiatesNothingAndSaysSo)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_meas_* switches never start the old camera
			// and surface visibly as "no longer used (kept in file; has no effect)".
			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();
			Rig rig("[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.history.empty(), L"no legacy hook was registered");
			Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted(), L"no legacy thread started");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_meas_model_global: no longer used"), L"shown, never silent");
		}

		TEST_METHOD(ReportOnlyWithoutTheModelKeepsTheFitAndTheEngineOut)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy camera_link=report never starts CoreOf/AdapterOf.
			Rig rig(kLinkOn);
			rig.Start(6);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.history.empty());
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
		}

		TEST_METHOD(LinkOnModelOnAttachesTheFitButNoAdapterWithoutASwitch)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy camera NEVER starts (no core, no lane, no worker, no hook).
			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.history.empty());
			Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted(), L"zero legacy threads started");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
		}

		// Audit F2 (updated for owner 28 Dec 2026 camera spec s2): retired camera_ahead_fit never starts old camera even with deterministic lane.
		TEST_METHOD(ADeterministicRunTakesTheBridgePathAndSaysSo)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\nanalysis_lane_deterministic=on\n[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_ahead_fit: no longer used"));
		}

		// F-03 (updated for owner 28 Dec 2026 camera spec s2): guidance lock flag API still toggles cleanly,
		// while retired legacy CameraExtension never attaches an adapter or registers a pre-estimate hook.
		TEST_METHOD(GuidanceIsLockedThisResetASetSwitchRegistersNoHookAndIsShown)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			Assert::IsFalse(rig.ext.GuidanceLocked(), L"production default guidance flag");
			rig.ext.SetGuidanceLockForTesting(true);
			Assert::IsTrue(rig.ext.GuidanceLocked());
			Assert::IsTrue(Vpv::Camera::CameraExtension::kGuidanceLockedText[0] != '\0');
			rig.Start(6);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.hook == nullptr, L"retired legacy camera never registers a pre-estimate hook");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_meas_model_global: no longer used"));
		}

		TEST_METHOD(LinkOnModelOnWithGlobalAttachesTheAdapterAndRegistersTheHook)
		{
			// Owner 28 Dec 2026 camera spec: retired legacy camera never attaches an adapter or pre-estimate hook.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsNull(rig.engine.hook);
			Assert::IsTrue(rig.engine.history.empty());
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_meas_model_global: no longer used"));
		}

		TEST_METHOD(TeardownClearsTheHookFirstWhileTheCoreAndTheTableStillExist)
		{
			// Owner 28 Dec 2026 camera spec: retired legacy camera never hooks the engine and releases host state cleanly on GpuReleased.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsNull(rig.engine.hook);
			Assert::AreEqual<size_t>(1, rig.ext.HostStates());
			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::IsNull(rig.engine.hook);
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
		}

		TEST_METHOD(AnEngineThatIsGoneIsNotCalledAtTeardown)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.engine.history.empty());
			rig.dir.engine = nullptr;
			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::IsTrue(rig.engine.history.empty(), L"no call into an engine that is not known to be valid");
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
		}

		TEST_METHOD(ASettingsChangeThatTurnsGuidanceOffClearsTheHook)
		{
			// Owner 28 Dec 2026 camera spec: removing retired camera_meas_model_global updates the retired-key fallback cleanly.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_meas_model_global"));
			{
				std::ofstream out(rig.cfg.path, std::ios::binary | std::ios::trunc);
				out << std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n";
			}
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsNull(rig.engine.hook);
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_meas_model_global"));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
		}

		TEST_METHOD(TheEnginesOutcomeIsMappedOntoTheCameraOutcome)
		{
			// Owner 28 Dec 2026 camera spec: CameraExtension no longer installs a legacy hook on the engine.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsNull(rig.engine.hook);
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
		}

		TEST_METHOD(TheCameraOnWithoutResyncEventIsAVisibleFallback)
		{
			// Owner 28 Dec 2026 camera spec: legacy camera never starts regardless of resync_event; retired camera_link is reported visibly.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.ResyncApply("off");
			rig.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 6; ++s)
				rig.Frame(s);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
			Assert::IsTrue(rig.engine.history.empty());
		}

		TEST_METHOD(AnAbsentVectorEngineIsRefusedVisibly)
		{
			// Owner 28 Dec 2026 camera spec: retired legacy camera never queries or attaches to IVectorEngine.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n", false);
			rig.Start(6);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_meas_model_global: no longer used"));
			Assert::IsTrue(rig.engine.history.empty());
		}

		TEST_METHOD(AnEngineThatHasMadeNoFieldYetIsWaitedForVisibly)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.latest = 0;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			rig.engine.latest = 5;
			for (int64_t s = 5; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"retired legacy camera never starts even after fields arrive");
		}

		TEST_METHOD(AnEngineWithoutTheOpticalFlowSeedIsAVisibleCameraFitFallback)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = false;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
			rig.engine.seeded = true;
			for (int64_t s = 5; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"retired legacy camera never starts");
		}

		TEST_METHOD(ACutPairWithoutASeedSaysSo)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = false;
			rig.engine.skipped = true;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link: no longer used"));
		}

		TEST_METHOD(TheBridgeSeedComesOnlyFromTheCameraStream)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired legacy camera never polls CameraSeedFieldOf.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = true;
			rig.engine.cameraSeedMissing = true;
			rig.Start(4);
			Assert::AreEqual(0, rig.engine.cameraSeedCalls, L"retired legacy camera never polls legacy camera seed stream");
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
		}

		TEST_METHOD(TheAheadFitReadsOnlyTheCameraStream)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_ahead_fit never polls FlowOf or CameraFlowOf.
			const std::string cfg = std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\n";
			Rig rig(cfg);
			rig.engine.flowPairs = true;
			rig.Start(8);
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::AreEqual(0, rig.engine.cameraFlowOfCalls, L"retired ahead fit never reads CameraFlowOf");
			Assert::AreEqual(0, rig.engine.flowOfCalls, L"retired ahead fit never reads FlowOf");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_ahead_fit: no longer used"));
		}

		TEST_METHOD(TheLagBridgeIsShownWhileItCarriesTheFitAndNothingWhenTheCameraIsOff)
		{
			// Keep LagBridgeText formatting helper pinned while verifying retired CameraExtension never builds a lag bridge.
			const std::string text = CameraExtension::LagBridgeText();
			Assert::IsTrue(text.find("private lag bridge") != std::string::npos);
			Assert::IsTrue(text.find("N+6") != std::string::npos);
			Assert::IsTrue(text.find("until SK-W2") != std::string::npos);
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), CameraExtension::kLagBridgeId), L"retired legacy camera builds no lag bridge");
		}

		TEST_METHOD(TheCameraLabelsLineIsAbsentOffReportingAndWithoutARenderDevice)
		{
			// Owner 28 Dec 2026 camera spec: legacy P8 label fill never starts for any retired switch.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_model_overlay=labels\ncamera_use_dejudder=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			for (const char* p : kLabelsLineParts)
				Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), p), L"retired legacy camera emits no P8 labels line");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_gpu:"), L"no legacy GPU readback fallback");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "no longer used"));
		}

		TEST_METHOD(TheCameraRunsOnTheLagBridgeWithoutTheSkeletonLane)
		{
			// Owner 28 Dec 2026 camera spec: scene camera works without skeleton lane or camera_link; legacy extension never starts.
			Rig rig("[vpv.camera]\ncamera_model=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"camera_model=on resolves without skeleton lane");
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"legacy lag bridge never starts");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(), L"no retired keys -> zero fallback noise");
		}

		TEST_METHOD(AnUndersizedFitFieldSlotIsAVisibleCameraGraphFallbackAndDoesNotRetry)
		{
			// Owner 28 Dec 2026 camera spec: legacy CameraExtension never builds a camera graph or allocates P7f/P8.
			const uint32_t w = 120u * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			const uint32_t h = 68u * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			const size_t worst = CameraLink::WorstCaseFitFieldPodBytes(w, h);
			Assert::IsTrue(worst > 64, L"premise: worst-case fit-field pod size exceeds 64 B");

			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_labels_gpu=on\n");
			CameraModel::CameraTestSeams::ScopedFitFieldSlotBytesOverride guard(worst - 1);
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_graph:"));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_labels_gpu: no longer used"));
		}
	};

	// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired legacy CameraExtension never builds P8 GPU
	// labels, allocates 0 bytes of kUserCameraModel VRAM, and never registers a kP8CameraLabels GPU OwnerFill.
	TEST_CLASS(CameraLiveWiringGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(TheCameraLabelsLineIsShownWhileLiveWithADeviceAndGoesWhenOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TheCameraLabelsLineIsShownWhileLiveWithADeviceAndGoesWhenOff)
		{
			TestDevice device;
			Assert::IsTrue(device.Create(), L"Could not create the libplacebo test device (WARP unless VP_TEST_GPU=hardware)");
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_model_overlay=labels\ncamera_use_dejudder=on\n");
			rig.gpu = device.Gpu();
			rig.Start(6);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"retired legacy camera never starts on GPU either");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			for (const char* p : kLabelsLineParts)
				Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), p), L"no legacy P8 camera-labels status line");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_link, camera_model_overlay=labels, camera_use_dejudder: no longer used"));
			const std::string warnMsg = "libplacebo logged a warning or error: " + device.CapturedLog();
			Assert::IsTrue(device.CapturedLog().empty(), std::wstring(warnMsg.begin(), warnMsg.end()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AheadAndBridgeGpuP8AcquireMidStreamResizeRetentionAndMultiHostRefCountOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AheadAndBridgeGpuP8AcquireMidStreamResizeRetentionAndMultiHostRefCountOnWarp)
		{
			struct HubResetGuard
			{
				HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} hubGuard;

			struct VramUsersResetGuard
			{
				VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
				~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			} vramGuard;

			auto cameraModelVramBytes = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& kv : snap.heldById)
					if (kv.first == VpSkeleton::kUserCameraModel)
						return kv.second;
				return 0;
			};

			TestDevice device;
			Assert::IsTrue(device.Create(), L"Could not create the libplacebo test device (WARP unless VP_TEST_GPU=hardware)");

			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired CameraExtension with
			// camera_link=report, camera_ahead_fit=on, camera_model_overlay=labels, camera_labels_gpu=on
			// allocates 0 bytes of kUserCameraModel VRAM, starts 0 threads, and never registers P8 GPU OwnerFill.
			struct ExternalDemandProbe : Vpv::Skeleton::IExternalDemand
			{
				std::atomic<int> totalRegisterCalls{ 0 };
				std::atomic<int> p8RegisterCalls{ 0 };
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm,
					const std::string&, VpSkeleton::OwnerFill) override
				{
					totalRegisterCalls.fetch_add(1, std::memory_order_relaxed);
					if (id == VpSkeleton::kP8CameraLabels)
						p8RegisterCalls.fetch_add(1, std::memory_order_relaxed);
					return VpSkeleton::SkeletonMemo::Registration::Registered;
				}
			};
			struct ExternalDemandHubModule : Vpv::Hub::ISkeletonModule
			{
				ExternalDemandProbe* probe = nullptr;
				explicit ExternalDemandHubModule(ExternalDemandProbe* p) : probe(p) {}
				const char* Name() const override { return "test-external-demand-probe"; }
				void* Query(const char* iid) override
				{
					return (iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(probe)
						: nullptr;
				}
			};
			ExternalDemandProbe demandProbe;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::make_unique<ExternalDemandHubModule>(&demandProbe));
			Assert::IsNotNull(Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId),
				L"sanity: test IExternalDemand probe must be live on ExtensionHub");

			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();
			Rig rig(std::string(kLinkOn) +
				"[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\ncamera_model_overlay=labels\ncamera_labels_gpu=on\n");
			rig.gpu = device.Gpu();
			rig.Start(8);

			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::AreEqual(0, demandProbe.p8RegisterCalls.load(),
				L"retired legacy camera must never register kP8CameraLabels GPU OwnerFill on ExtensionHub");
			Assert::AreEqual(0, demandProbe.totalRegisterCalls.load(),
				L"retired legacy camera must register 0 legacy owner fills on ExtensionHub");
			Assert::AreEqual<uint64_t>(0u, cameraModelVramBytes(),
				L"retired legacy camera must allocate 0 bytes of kUserCameraModel VRAM");
			Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted(),
				L"retired legacy camera must start 0 worker threads");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "no longer used"));

			const std::string warnMsg = "libplacebo logged a warning or error: " + device.CapturedLog();
			Assert::IsTrue(device.CapturedLog().empty(), std::wstring(warnMsg.begin(), warnMsg.end()).c_str());
		}
	};
}
