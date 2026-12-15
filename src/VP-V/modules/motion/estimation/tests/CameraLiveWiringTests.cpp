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
			// camera_model and a switch are on, camera_link is not: the keys are shown as inert, nothing exists.
			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();
			Rig rig("[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()), L"no adapter without camera_link");
			Assert::IsTrue(rig.engine.history.empty(), L"no hook was registered");
			Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted(), L"no thread started");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_model: camera_link is off"), L"shown, never silent");
		}

		TEST_METHOD(ReportOnlyWithoutTheModelKeepsTheFitAndTheEngineOut)
		{
			Rig rig(kLinkOn);
			rig.Start(6);
			Assert::IsTrue(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.FitWanted(rig.Host()), L"camera_model is off: no fit");
			Assert::IsFalse(rig.ext.CoreOf(rig.Host())->Allocated());
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsTrue(rig.engine.history.empty());
		}

		TEST_METHOD(LinkOnModelOnAttachesTheFitButNoAdapterWithoutASwitch)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.FitWanted(rig.Host()));
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"the camera graph exists once the engine has a field");
			Assert::IsTrue(rig.ext.LaneOf(rig.Host())->Built());
			Assert::IsTrue(rig.ext.CoreOf(rig.Host())->Allocated(), L"the fit is allocated on that graph (p7Wanted)");
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()), L"all measurement switches off: no adapter");
			Assert::IsTrue(rig.engine.history.empty(), L"... and no hook on the engine");
		}

		// Audit F2: a deterministic lane (analysis_lane_deterministic = on) takes the bridge path: the ahead fit is not wanted, no demand.
		TEST_METHOD(ADeterministicRunTakesTheBridgePathAndSaysSo)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\nanalysis_lane_deterministic=on\n[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.FitWanted(rig.Host()), L"the fit runs");
			CameraLink::CameraLinkCore* core = rig.ext.CoreOf(rig.Host());
			Assert::IsNotNull(core);
			Assert::IsFalse(core->AheadActive(), L"no ahead fit in a deterministic run");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "off in deterministic mode"), L"shown");
		}

		// F-03: Default production guidance is unlocked (negative control); explicit SetGuidanceLockForTesting(true)
		// locks guidance, suppresses adapter/hook registration, and reports CameraExtension::kGuidanceLockedText.
		TEST_METHOD(GuidanceIsLockedThisResetASetSwitchRegistersNoHookAndIsShown)
		{
			// Negative control (production default): guidance is unlocked without SetGuidanceLockForTesting(true).
			{
				Rig unlocked(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
				Assert::IsFalse(unlocked.ext.GuidanceLocked(), L"production default guidance must be unlocked");
				unlocked.Start(6);
				Assert::IsNotNull(unlocked.ext.AdapterOf(unlocked.Host()), L"unlocked default attaches guidance adapter");
				Assert::IsTrue(unlocked.engine.hook != nullptr, L"unlocked default registers pre-estimate hook");
			}
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.ext.SetGuidanceLockForTesting(true);
			Assert::IsTrue(rig.ext.GuidanceLocked());
			rig.Start(6);
			Assert::IsTrue(rig.ext.FitWanted(rig.Host()), L"the fit itself still runs");
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()), L"no guidance adapter");
			Assert::IsTrue(rig.engine.hook == nullptr, L"no pre-estimate hook registered");
			const std::string wantText(Vpv::Camera::CameraExtension::kGuidanceLockedText);
			const std::string wantFallback = "camera_guidance: " + wantText;
			bool line = false, entry = false;
			for (const std::string& l : rig.Lines(RE::StatusKind::Lines))
				line = line || l.find(wantText) != std::string::npos;
			for (const std::string& l : rig.Lines(RE::StatusKind::Fallbacks))
				entry = entry || l.find(wantFallback) != std::string::npos;
			Assert::IsTrue(line && entry, L"shown in Ctrl+I / Config status and Fallbacks with kGuidanceLockedText");
		}

		TEST_METHOD(LinkOnModelOnWithGlobalAttachesTheAdapterAndRegistersTheHook)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()));
			CameraLink::CameraGuidanceAdapter* adapter = rig.ext.AdapterOf(rig.Host());
			Assert::IsNotNull(adapter);
			Assert::IsTrue(adapter->Attached(), L"attached to this renderer's engine (directory EngineFor(host))");
			Assert::IsTrue(adapter->Hooked(), L"a switch is on: the hook is registered");
			Assert::IsTrue(rig.engine.hook == static_cast<VpMotion::IPreEstimateHook*>(&adapter->Hook()), L"the ONE hook, on the engine");
			Assert::AreEqual<size_t>(1, rig.engine.history.size(), L"registered once, not per frame");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "camera"), L"camera status reaches the Ctrl+I / Config lines");
		}

		TEST_METHOD(TeardownClearsTheHookFirstWhileTheCoreAndTheTableStillExist)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsNotNull(rig.engine.hook);
			bool laneAtClear = false, coreAtClear = false, sawClear = false;
			const void* host = rig.Host();
			CameraExtension* ext = &rig.ext;
			rig.engine.onSet = [&](VpMotion::IPreEstimateHook* h) {
				if (h == nullptr)
				{
					sawClear = true;
					laneAtClear = ext->LaneOf(host) && ext->LaneOf(host)->Built();
					coreAtClear = ext->CoreOf(host) != nullptr;
				}
			};
			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::IsTrue(sawClear, L"the hook was cleared on GpuReleased");
			Assert::IsTrue(laneAtClear && coreAtClear, L"cleared FIRST: the table and the core were still there");
			Assert::IsNull(rig.engine.hook, L"the engine is left with no hook");
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
		}

		TEST_METHOD(AnEngineThatIsGoneIsNotCalledAtTeardown)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::AreEqual<size_t>(1, rig.engine.history.size());
			rig.dir.engine = nullptr;   // the renderer was torn down: the directory no longer returns the engine
			rig.Life(RE::Lifecycle::GpuReleased);
			Assert::AreEqual<size_t>(1, rig.engine.history.size(), L"no call into an engine that is not known to be valid");
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
		}

		TEST_METHOD(ASettingsChangeThatTurnsGuidanceOffClearsTheHook)
		{
			// The loader re-reads the file: rewrite it without the switch, apply settings.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			Assert::IsNotNull(rig.engine.hook);
			{
				std::ofstream out(rig.cfg.path, std::ios::binary | std::ios::trunc);
				out << std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n";
			}
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsNull(rig.engine.hook, L"hook cleared when the last switch went off");
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()), L"the adapter is released");
			for (int64_t s = 7; s <= 9; ++s)
				rig.Frame(s);   // rebuilt at the next frame without guidance
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsNull(rig.engine.hook);
		}

		TEST_METHOD(TheEnginesOutcomeIsMappedOntoTheCameraOutcome)
		{
			// M2's plain-data outcome through the registered hook: narrow idle and the rejection text reach the scheduler's counters.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n");
			rig.Start(6);
			CameraLink::CameraGuidanceAdapter* adapter = rig.ext.AdapterOf(rig.Host());
			Assert::IsNotNull(adapter);
			VpMotion::EstimateOutcome outcome;
			outcome.guidanceUsed = true;
			outcome.narrowIdle = true;
			outcome.rejection = "camera guidance: texture upload failed";
			rig.engine.hook->AfterEstimate(9, outcome);
			Assert::AreEqual<uint64_t>(1, adapter->Scheduler().Counters().narrowIdleEngine);
			Assert::AreEqual<uint64_t>(1, adapter->Scheduler().Counters().rejectedByMatcher);
			Assert::AreEqual<uint64_t>(1, adapter->Hook().UsedPairs());
		}

		TEST_METHOD(TheCameraOnWithoutResyncEventIsAVisibleFallback)
		{
			// camera_link + camera_model on (explicit), resync_event off: the seal never drives, so the fit can never run.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.ResyncApply("off");
			rig.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 6; ++s)
				rig.Frame(s);
			Assert::IsTrue(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"nothing attaches without the seal");
			const std::string want = "camera_fit: camera fit waits for resync_event: turn resync_event on";
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), want.c_str()), L"a fallback entry with id camera_fit and the actionable text");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), "waits for resync_event"), L"not a separate status-line form");
			std::string reply;
			RE::Context c;
			c.host = rig.Host();
			Assert::IsTrue(rig.ext.OnCommand(c, "camera", "status", reply));
			Assert::IsTrue(reply.find(want) != std::string::npos, L"also in the Ctrl+Alt+D text");
			Assert::IsTrue(rig.engine.history.empty());
		}

		TEST_METHOD(AnAbsentVectorEngineIsRefusedVisibly)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_meas_model_global=on\n", false);
			rig.Start(6);
			Assert::IsTrue(rig.ext.FitWanted(rig.Host()));
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"nothing attached");
			Assert::IsNull(rig.ext.AdapterOf(rig.Host()));
			Assert::IsFalse(rig.ext.EngineProblemOf(rig.Host()).empty());
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_engine: the vector engine of this renderer is not available"),
				L"refused in the Fallbacks list, not log-only");
			Assert::IsTrue(rig.engine.history.empty());
		}

		TEST_METHOD(AnEngineThatHasMadeNoFieldYetIsWaitedForVisibly)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.latest = 0;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "waiting for the first vector field"));
			rig.engine.latest = 5;
			for (int64_t s = 5; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"built as soon as the engine has a field");
		}

		// F2: an engine with fields but no optical-flow seed (engine off or matcher-only): no fit, a visible camera_fit entry, never
		// the guided live field instead; the seed's return builds the live parts.
		TEST_METHOD(AnEngineWithoutTheOpticalFlowSeedIsAVisibleCameraFitFallback)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = false;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"FieldOf answers, but the fit never reads it");
			const std::string want = "camera_fit: camera fit needs the optical-flow seed (engine off or matcher-only)";
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), want.c_str()), L"a fallback entry with id camera_fit");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), "waiting for the first vector field"), L"named, not a plain wait");
			// M2 condition 2: the Fallbacks kind is what the renderer's GetFallbacksStatus (Config status, Ctrl+I) shows; the camera
			// status command (Ctrl+Alt+D) carries it too.
			{
				std::string reply;
				RE::Context c;
				c.host = rig.Host();
				Assert::IsTrue(rig.ext.OnCommand(c, "camera", "status", reply));
				Assert::IsTrue(reply.find(want) != std::string::npos, L"also in the Ctrl+Alt+D text");
			}
			rig.engine.seeded = true;
			for (int64_t s = 5; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "optical-flow seed"), L"released with the seed");
			rig.engine.seeded = false;
			for (int64_t s = 9; s <= 17; ++s)   // the cached status refreshes at frames <= 8, then every 16th (frame 17)
				rig.Frame(s);
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), want.c_str()), L"also visible once live");
		}

		// F2: a pair whose searches were skipped (a cut) has no seed: its own wording, not "engine off or matcher-only".
		TEST_METHOD(ACutPairWithoutASeedSaysSo)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = false;
			rig.engine.skipped = true;
			rig.Start(4);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()));
			const std::vector<std::string> fb = rig.Lines(RE::StatusKind::Fallbacks);
			Assert::IsTrue(Has(fb, "camera_fit: camera fit skipped this pair (cut: no seed)"));
			Assert::IsFalse(Has(fb, "engine off or matcher-only"), L"a cut is not an engine fault");
			std::string reply;
			RE::Context c;
			c.host = rig.Host();
			Assert::IsTrue(rig.ext.OnCommand(c, "camera", "status", reply));
			Assert::IsTrue(reply.find("camera fit skipped this pair (cut: no seed)") != std::string::npos);
		}

		// P-NVOF-SPLIT (owner decision 2026-12-05): the bridge seed comes ONLY from the camera stream. The shared stream has a seed
		// (SeedFieldOf answers) but the camera stream has none (CameraSeedFieldOf answers none): the camera graph is not built from the
		// shared seed and the visible camera_fit "needs the optical-flow seed" entry says why.
		// Fails on the base: the bridge read SeedFieldOf (the shared, hinted stream's seed), so the graph was built (LiveBuilt true).
		// Negative control: the camera stream's seed returns -> it is used (LiveBuilt) and the entry is released.
		TEST_METHOD(TheBridgeSeedComesOnlyFromTheCameraStream)
		{
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.engine.seeded = true;
			rig.engine.cameraSeedMissing = true;
			rig.Start(4);
			Assert::IsTrue(rig.engine.cameraSeedCalls > 0, L"the bridge asked the camera stream");
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"the shared stream's seed is never the camera's bridge seed");
			const std::string want = std::string("camera_fit: ") + CameraLink::kSeedAbsentText;
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), want.c_str()), L"no camera seed is a visible camera_fit entry");
			rig.engine.cameraSeedMissing = false;
			for (int64_t s = 5; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"negative control: the camera stream's seed is used");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "optical-flow seed"), L"released with the camera seed");
		}

		// P-NVOF-SPLIT (owner decision 2026-12-05): the ahead fit reads ONLY the camera stream's pair (CameraFlowOf). The shared stream
		// answers a pair for every frame (FlowOf), the camera stream answers none: the ahead poll sees NoPair (nothing read, nothing
		// counted: aheadSubmitted / aheadIncomplete / aheadLayout stay 0) and FlowOf is never called by the camera.
		// Fails on the base: TakeAhead read FlowOf (flowOfCalls > 0) and judged the shared pair (aheadIncomplete > 0).
		// Negative control: the camera stream answers the same pair -> it is read and judged (aheadIncomplete > 0), FlowOf still unused.
		TEST_METHOD(TheAheadFitReadsOnlyTheCameraStream)
		{
			const std::string cfg = std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\n";
			const auto judged = [](const CameraLink::CameraLinkCore* core) {
				const CameraLink::FitCounters& c = core->Counters();
				return c.aheadSubmitted.load() + c.aheadIncomplete.load() + c.aheadLayout.load();
			};
			{
				Rig rig(cfg);
				rig.engine.flowPairs = true;
				rig.engine.cameraFlowMissing = true;
				rig.Start(8);
				CameraLink::CameraLinkCore* core = rig.ext.CoreOf(rig.Host());
				Assert::IsNotNull(core);
				Assert::IsTrue(core->AheadActive(), L"the ahead fit is on (camera seed present, not deterministic)");
				Assert::IsTrue(rig.engine.cameraFlowOfCalls > 0, L"the ahead poll asked the camera stream");
				Assert::AreEqual(0, rig.engine.flowOfCalls, L"the camera never reads the shared (hinted) pair");
				Assert::AreEqual<uint64_t>(0, judged(core), L"no camera pair: NoPair, nothing taken from the shared stream");
			}
			{
				Rig rig(cfg);
				rig.engine.flowPairs = true;
				rig.Start(8);
				CameraLink::CameraLinkCore* core = rig.ext.CoreOf(rig.Host());
				Assert::IsNotNull(core);
				Assert::IsTrue(core->AheadActive());
				Assert::IsTrue(judged(core) > 0, L"negative control: the camera stream's pair is read and judged");
				Assert::AreEqual(0, rig.engine.flowOfCalls, L"still never the shared pair");
			}
		}

		// ---- camera-live step 2: the lag bridge on the lease path -------------------------------------------------------------

		// The lag bridge is a standing state, never log-only: Ctrl+I and Fallbacks say so while it carries the fit, nothing with the camera off.
		TEST_METHOD(TheLagBridgeIsShownWhileItCarriesTheFitAndNothingWhenTheCameraIsOff)
		{
			const std::string text = CameraExtension::LagBridgeText();
			Assert::IsTrue(text.find("private lag bridge") != std::string::npos);
			Assert::IsTrue(text.find("N+6") != std::string::npos, L"the seal lag in the text (kSealLag)");
			Assert::IsTrue(text.find("until SK-W2") != std::string::npos);
			const std::string entry = std::string(CameraExtension::kLagBridgeId) + ": " + text;
			{
				Rig off("[general]\nx=1\n");
				off.Start(6);
				Assert::IsFalse(Has(off.Lines(RE::StatusKind::Lines), "lag bridge"));
				Assert::IsFalse(Has(off.Lines(RE::StatusKind::Fallbacks), CameraExtension::kLagBridgeId), L"camera off: nothing");
			}
			{
				Rig report(kLinkOn);
				report.Start(6);
				Assert::IsFalse(Has(report.Lines(RE::StatusKind::Fallbacks), CameraExtension::kLagBridgeId), L"no fit: no bridge, nothing shown");
			}
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), (std::string(CameraExtension::kLineKey) + "=" + text).c_str()), L"the Ctrl+I line (OnStatus renders camera: text as the key=value row camera=text)");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), entry.c_str()), L"the Fallbacks entry: id and text");
			// The fit turned off: the bridge is released and the entry goes.
			{
				std::ofstream out(rig.cfg.path, std::ios::binary | std::ios::trunc);
				out << std::string(kLinkOn);
			}
			rig.Life(RE::Lifecycle::SettingsApplied);
			for (int64_t s = 7; s <= 8; ++s)
				rig.Frame(s);
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), CameraExtension::kLagBridgeId));
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), "lag bridge"));
		}

		// audit5 MUST 1 (7028ff4f2): the camera-labels line, with P8's fit-field read-miss counters, is on the camera status surface while
		// the camera is live, and absent while the camera is off or only reporting (camera-off status unchanged).
		// audit5 MUST 1 (7028ff4f2), CPU half: P8's fill (and so the camera-labels line) exists only with a render device. Camera off,
		// reporting only, and live WITHOUT a GPU: no camera-labels line; the live rig names the missing device instead (camera_gpu).
		// The live line with a device: CameraLiveWiringGpuTests::TheCameraLabelsLineIsShownWhileLiveWithADeviceAndGoesWhenOff.
		TEST_METHOD(TheCameraLabelsLineIsAbsentOffReportingAndWithoutARenderDevice)
		{
			{
				Rig off("[general]\nx=1\n");
				off.Start(6);
				for (const char* p : kLabelsLineParts)
					Assert::IsFalse(Has(off.Lines(RE::StatusKind::Lines), p), L"camera off: no labels line");
				Assert::IsFalse(Has(off.Lines(RE::StatusKind::Fallbacks), "camera_gpu:"), L"camera off: nothing about a device");
			}
			{
				Rig report(kLinkOn);
				report.Start(6);
				Assert::IsFalse(report.ext.LiveBuilt(report.Host()), L"premise: reporting only, nothing live");
				for (const char* p : kLabelsLineParts)
					Assert::IsFalse(Has(report.Lines(RE::StatusKind::Lines), p), L"not live: no labels line");
			}
			// Labels are wanted (camera_model_overlay=labels: CameraExtension labelsWanted), so the only thing missing for P8's fill is the
			// render device; without the overlay the line would be absent for want of a labels consumer, not for the device.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_model_overlay=labels\n");
			rig.Start(6);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"premise: the camera is live");
			for (const char* p : kLabelsLineParts)
				Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), p), L"live without a render device: no P8 fill, so no labels line");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_gpu: no render device"), L"the missing device is named instead");

			// Seg-02 NEW-04 (SLICE7-H-01): camera_use_drive alone must NOT set labelsWanted (CameraLane::HasLabels() == false),
			// whereas negative control camera_use_dejudder DOES set labelsWanted (CameraLane::HasLabels() == true).
			// (Note: camera_gpu fallback fires whenever fitWanted && !gpu for P7 readback, independent of P8 labels.)
			{
				Rig driveRig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_use_drive=on\n");
				driveRig.Start(6);
				Assert::IsTrue(driveRig.ext.LiveBuilt(driveRig.Host()), L"premise: P7 camera fit is live with camera_use_drive=on");
				const CameraLink::CameraLane* driveLane = driveRig.ext.LaneOf(driveRig.Host());
				Assert::IsNotNull(driveLane);
				Assert::IsFalse(driveLane->HasLabels(),
					L"NEW-04: camera_use_drive alone must NOT request P8 GPU labels in CameraLane");
			}
			{
				Rig dejudderRig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_use_dejudder=on\n");
				dejudderRig.Start(6);
				Assert::IsTrue(dejudderRig.ext.LiveBuilt(dejudderRig.Host()));
				const CameraLink::CameraLane* dejudderLane = dejudderRig.ext.LaneOf(dejudderRig.Host());
				Assert::IsNotNull(dejudderLane);
				Assert::IsTrue(dejudderLane->HasLabels(),
					L"negative control: camera_use_dejudder DOES request P8 GPU labels in CameraLane");
			}
		}

		TEST_METHOD(TheCameraRunsOnTheLagBridgeWithoutTheSkeletonLane)
		{
			// No skeleton module and no analysis lane: until SK-W2 the camera declares nothing to the skeleton and does not depend on its lane;
			// the lag bridge carries the fit exactly as before, through the lease path.
			TempCfg cfg(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\n");
			FakeEngine engine;
			engine.latest = 8;
			FakeRenderer r;
			FakeDirectory dir;
			dir.host = &r;
			dir.engine = &engine;
			ResyncExtension resync;
			struct ScopedTapStore
			{
				const void* host;
				ScopedTapStore(const void* h, FrameAnalysis::Store* s) : host(h) { Tap::SetStore(host, s); }
				~ScopedTapStore() { Tap::SetStore(host, nullptr); }
			};
			CameraExtension ext(cfg.Loader(), [&dir]() -> VpMotion::IVectorEngineDirectory* { return &dir; });
			ScopedTapStore tapGuard(&r, &r.store);
			RE::LifecycleFacts lf;
			lf.host = &r; lf.kind = RE::Lifecycle::SettingsApplied; lf.subject = "on"; lf.code = 0; lf.value = 0;
			resync.OnLifecycle(lf);
			lf.kind = RE::Lifecycle::GpuCreated; lf.subject = nullptr;
			ext.OnLifecycle(lf);
			for (int64_t s = 1; s <= 6; ++s)
			{
				RE::IngressContext c;
				c.host = &r; c.seq = s; c.queueGeneration = 1; c.stateKey = 0x1000; c.formatKey = 7;
				c.frameCounter = s; c.timestamp = s * 1000; c.ticksPerSecond = 24000; c.measuredRateHz = 24.0;
				resync.OnIngress(c);
				RE::FrameContext f;
				f.host = &r; f.phase = RE::FramePhase::Begin; f.seq = s;
				resync.OnFrame(f);
				ext.OnFrame(f);
				f.phase = RE::FramePhase::AfterRender;
				ext.OnFrame(f);
			}
			Assert::IsTrue(ext.LiveBuilt(&r), L"the lag bridge carries the fit without the skeleton lane");
			Assert::IsTrue(ext.CoreOf(&r)->Allocated());
			Assert::IsTrue(ext.LaneOf(&r)->Lease(VpSkeleton::kP7CameraFit).Owned(), L"the fit holds an owned lease, not borrowed pointers");
			lf.kind = RE::Lifecycle::GpuReleased;
			ext.OnLifecycle(lf);
		}

		// Seam 2 visibility (verify-gemini-ce-seams-1bde9f30e.md:118 SHOULD 1): an undersized fit-field slot refused by
		// CameraLane::Build surfaces as a visible camera_graph: Fallback, and graphRefused stops a retry on the next frame
		// even after the seam disarms (until SettingsApplied clears graphRefused).
		TEST_METHOD(AnUndersizedFitFieldSlotIsAVisibleCameraGraphFallbackAndDoesNotRetry)
		{
			const uint32_t w = 120u * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			const uint32_t h = 68u * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			const size_t worst = CameraLink::WorstCaseFitFieldPodBytes(w, h);
			Assert::IsTrue(worst > 64, L"premise: worst-case fit-field pod size exceeds 64 B");

			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_labels_gpu=on\n");
			{
				CameraModel::CameraTestSeams::ScopedFitFieldSlotBytesOverride guard(worst - 1);
				rig.Start(4);
				Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"undersized fit-field slot must refuse live build");
				const std::vector<std::string> fb = rig.Lines(RE::StatusKind::Fallbacks);
				Assert::IsTrue(Has(fb, "camera_graph: camera fit field product too small"),
					L"undersized fit-field refusal must surface as a camera_graph fallback");
				Assert::IsTrue(Has(fb, ("slot " + std::to_string(worst - 1) + " B").c_str()),
					L"fallback must name the actual slot bytes");
				Assert::IsTrue(Has(fb, ("worst-case field " + std::to_string(worst) + " B").c_str()),
					L"fallback must name the worst-case field bytes");
				Assert::IsTrue(Has(fb, (std::to_string(w) + "x" + std::to_string(h)).c_str()),
					L"fallback must name the source dimensions");
			}

			// Seam is now disarmed: a fresh lane.Build would succeed, so staying unbuilt proves graphRefused stops retry.
			Assert::AreEqual<size_t>(0, CameraModel::CameraTestSeams::TakeFitFieldSlotBytesOverride(),
				L"RAII guard must disarm slot-size override");
			rig.Frame(5);
			rig.Frame(6);
			Assert::IsFalse(rig.ext.LiveBuilt(rig.Host()), L"graphRefused must stop a retry on the next frame");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_graph: camera fit field product too small"),
				L"camera_graph fallback must remain visible while graphRefused holds");

			// Control: SettingsApplied clears graphRefused and allows the disarmed lane build to succeed cleanly.
			rig.Life(RE::Lifecycle::SettingsApplied);
			rig.Frame(7);
			rig.Frame(8);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"control: SettingsApplied clears graphRefused so disarmed build succeeds");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_graph:"),
				L"control: camera_graph fallback clears once live build succeeds");
		}
	};

	// audit5 MUST 1 (7028ff4f2), GPU half: with a render device (WARP) the live camera has its P8 fill, and the camera-labels line with
	// the three fit-field read-miss causes is on the status surface; switching the camera off takes it away again.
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
			// P8 exists only when labels are wanted (CameraExtension labelsWanted: overlay, a use switch or camera_labels_gpu); the overlay is
			// the consumer that changes nothing else in the camera's wiring. ce-train1 (69c96794a) ran this without it: no P8, no line.
			Rig rig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_model_overlay=labels\n");
			rig.gpu = device.Gpu();
			rig.Start(6);
			Assert::IsTrue(rig.ext.LiveBuilt(rig.Host()), L"premise: the camera is live");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_gpu: no render device"), L"premise: the device reached the camera");
			for (const char* p : kLabelsLineParts)
				Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), p), L"live with a device: the camera-labels line names every fit-field miss cause");
			{
				std::ofstream out(rig.cfg.path, std::ios::binary | std::ios::trunc);
				out << "[general]\nx=1\n";
			}
			rig.Life(RE::Lifecycle::SettingsApplied);
			for (int64_t s = 7; s <= 8; ++s)
				rig.Frame(s);
			for (const char* p : kLabelsLineParts)
				Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), p), L"camera switched off: the labels line goes");

			// Seg-02 NEW-04 (SLICE7-H-01, WARP GPU): camera_use_drive=on alone must NOT instantiate P8 CameraLabelProducer
			// even with a live GPU, while negative control camera_use_dejudder=on DOES instantiate P8 labels.
			{
				Rig driveRig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_use_drive=on\n");
				driveRig.gpu = device.Gpu();
				driveRig.Start(6);
				Assert::IsTrue(driveRig.ext.LiveBuilt(driveRig.Host()), L"premise: camera P7 fit is live with camera_use_drive=on");
				for (const char* p : kLabelsLineParts)
					Assert::IsFalse(Has(driveRig.Lines(RE::StatusKind::Lines), p),
						L"NEW-04: camera_use_drive=on alone must NOT build P8 GPU label producer/fill");
			}
			{
				Rig dejudderRig(std::string(kLinkOn) + "[vpv.camera]\ncamera_model=on\ncamera_use_dejudder=on\n");
				dejudderRig.gpu = device.Gpu();
				dejudderRig.Start(6);
				Assert::IsTrue(dejudderRig.ext.LiveBuilt(dejudderRig.Host()));
				for (const char* p : kLabelsLineParts)
					Assert::IsTrue(Has(dejudderRig.Lines(RE::StatusKind::Lines), p),
						L"negative control: camera_use_dejudder=on DOES build P8 GPU label producer/fill");
			}
			const std::string warnMsg = "libplacebo logged a warning or error: " + device.CapturedLog();
			Assert::IsTrue(device.CapturedLog().empty(), std::wstring(warnMsg.begin(), warnMsg.end()).c_str());
		}

		// GAP-06 (Batch 3, WARP GPU): full CameraExtension + ExtensionHub IExternalDemand + SkeletonMemo wiring
		// with camera_ahead_fit=on + camera_model_overlay=labels:
		//   (a) HasOwnerFill(kP8CameraLabels, Gpu) == true while live; memo->Acquire(kP8CameraLabels, seq, Gpu) succeeds
		//       on BOTH ahead/on-time frames (onTimeLabelProducer) and bridge/gap frames (labelProducer) with distinct
		//       60x34 GPU pl_tex handles, then resizes mid-stream to 80x45 with resolved 80x45 pl_tex and zero VramUsers leak;
		//   (b) "camera ahead retention" (kSealLag = 6) retains [seq, seq + 5] across ReleaseAfter and evicts at seq + 6;
		//   (c) Multi-host kP8CameraLabels GPU OwnerFill ref-counting keeps OwnerFill registered when host B tears down
		//       while host A remains live, and unregisters when host A tears down.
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
			auto cameraModelUnpopulated = []() -> bool {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (uint16_t id : snap.unpopulated)
					if (id == VpSkeleton::kUserCameraModel)
						return true;
				return false;
			};

			TestDevice device;
			Assert::IsTrue(device.Create(), L"Could not create the libplacebo test device (WARP unless VP_TEST_GPU=hardware)");
			pl_gpu gpu = device.Gpu();

			struct AheadPairMemo : VpMotion::IFlowTrustMemo
			{
				int engineW = 0, engineH = 0, gridW = 0, gridH = 0;
				double toSource = 4.0;
				std::vector<int16_t> fwd, bwd;
				std::vector<uint8_t> cost;
				mutable std::map<uint32_t, std::vector<float>> memo;

				void Configure(int srcGridW, int srcGridH, double sxSourcePx)
				{
					gridW = srcGridW;
					gridH = srcGridH;
					engineW = srcGridW * 4;
					engineH = srcGridH * 4;
					toSource = 4.0;
					memo.clear();
					const size_t cells = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
					const int16_t rawDx = static_cast<int16_t>(std::lround(sxSourcePx / toSource * 32.0));
					fwd.assign(cells * 2u, 0);
					bwd.assign(cells * 2u, 0);
					for (size_t i = 0; i < cells; ++i)
					{
						fwd[i * 2u] = rawDx;
						bwd[i * 2u] = static_cast<int16_t>(-rawDx);
					}
					cost.assign(cells, 10u);
				}

				const float* CellTrust(float tol) const override
				{
					uint32_t bits = 0;
					std::memcpy(&bits, &tol, sizeof(bits));
					auto it = memo.find(bits);
					if (it != memo.end())
						return it->second.empty() ? nullptr : it->second.data();
					std::vector<float> blockCost, cellError, trust;
					const int blockPx = MotionAhead::Flow::kBlockPx;
					const int blocksX = (engineW + blockPx - 1) / blockPx;
					const int blocksY = (engineH + blockPx - 1) / blockPx;
					const bool ok =
						OpticalFlowTrust::CostWeights(cost, gridW, gridH, NvOpticalFlow::Engine::Grid, blockPx, blocksX, blocksY, blockCost) &&
						OpticalFlowTrust::FbError(fwd, bwd, gridW, gridH, NvOpticalFlow::Engine::Grid, cellError) &&
						OpticalFlowTrust::CellTrust(blockCost, blocksX, blocksY, cellError, gridW, gridH, NvOpticalFlow::Engine::Grid, blockPx, tol, trust);
					auto& slot = memo[bits];
					if (ok)
						slot = std::move(trust);
					return slot.empty() ? nullptr : slot.data();
				}

				VpMotion::FlowView View(uint64_t seq) const
				{
					VpMotion::FlowView v;
					v.trustMemo = this;
					v.from = seq - 1;
					v.to = seq;
					v.gridW = gridW;
					v.gridH = gridH;
					v.blockSize = 16.0;
					v.blockSizeY = 16.0;
					v.rawForward = fwd.data();
					v.rawBackward = bwd.data();
					v.forwardCost = cost.data();
					v.backwardCost = cost.data();
					v.rawUnitsPerEnginePx = 32.0;
					v.enginePxToSource = toSource;
					v.enginePxToSourceY = toSource;
					v.cellEnginePx = 4;
					v.engineW = engineW;
					v.engineH = engineH;
					return v;
				}
			};

			struct WarpCameraEngine : VpMotion::IVectorEngine
			{
				pl_gpu gpu = nullptr;
				pl_tex seedFwd = nullptr;
				pl_tex seedBwd = nullptr;
				int seedGridW = 0;
				int seedGridH = 0;
				uint64_t latest = 0;
				uint64_t aheadMinSeq = 3;
				uint64_t aheadMaxSeq = 4;
				AheadPairMemo aheadPair;

				explicit WarpCameraEngine(pl_gpu g) : gpu(g) {}
				~WarpCameraEngine() { ReleaseTextures(); }

				void ReleaseTextures()
				{
					if (gpu && seedFwd)
						pl_tex_destroy(gpu, &seedFwd);
					if (gpu && seedBwd)
						pl_tex_destroy(gpu, &seedBwd);
				}

				pl_tex MakePanTex(int w, int h, float vx)
				{
					pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
						static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
					Assert::IsNotNull(fmt, L"WARP supports host-readable rgba32f");
					std::vector<float> texels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
					for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i)
					{
						texels[i * 4u + 0u] = vx;
						texels[i * 4u + 1u] = 0.0f;
						texels[i * 4u + 2u] = 0.5f;
						texels[i * 4u + 3u] = 1.0f;
					}
					pl_tex_params tp{};
					tp.w = w;
					tp.h = h;
					tp.format = fmt;
					tp.sampleable = true;
					tp.host_writable = true;
					tp.host_readable = true;
					pl_tex t = pl_tex_create(gpu, &tp);
					Assert::IsNotNull(t);
					pl_tex_transfer_params up{};
					up.tex = t;
					up.ptr = texels.data();
					Assert::IsTrue(pl_tex_upload(gpu, &up));
					return t;
				}

				void SetResolution(int gw, int gh, float panPx = 4.0f)
				{
					ReleaseTextures();
					seedGridW = gw;
					seedGridH = gh;
					seedFwd = MakePanTex(gw, gh, panPx);
					seedBwd = MakePanTex(gw, gh, -panPx);
					aheadPair.Configure(gw, gh, static_cast<double>(panPx));
				}

				uint64_t LatestVerifiedFieldSeq() const override { return latest; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool SeedFieldOf(uint64_t seq, VpMotion::SeedField& out) const override
				{
					out = VpMotion::SeedField();
					if (seq == 0 || seq > latest || !seedFwd || !seedBwd)
						return false;
					out.seq = seq;
					out.pairFrom = seq - 1;
					out.pairTo = seq;
					out.fwd = seedFwd;
					out.bwd = seedBwd;
					out.gridW = seedGridW;
					out.gridH = seedGridH;
					out.blockSize = 16;
					out.scaleToSourcePx = 1.0f;
					out.sourceGridW = seedGridW;
					out.sourceGridH = seedGridH;
					out.sadTrustMax = 3.0f;
					out.weightPenalty = 6.0f;
					out.consistencyPx = 1.5f;
					return true;
				}
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return false; }
				bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
				bool CameraFlowOf(uint64_t seq, VpMotion::FlowView& v) const override
				{
					if (seq < aheadMinSeq || seq > aheadMaxSeq)
						return false;
					v = aheadPair.View(seq);
					return true;
				}
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
			};

			struct TestSkeletonDemandModule final : Vpv::Hub::ISkeletonModule, Vpv::Skeleton::IExternalDemand
			{
				struct HostLaneState
				{
					uint32_t width = 960;
					uint32_t height = 544;
					uint64_t generation = 0;
					std::vector<VpSkeleton::ConsumerDecl> consumers;
					std::vector<VpSkeleton::ProductId> outside;
					VpSkeleton::Graph graph;
					std::shared_ptr<VpSkeleton::SlotTable> table;
					std::shared_ptr<VpSkeleton::CpuBuffers> p7Bytes;
					std::shared_ptr<VpSkeleton::CpuBuffers> fieldBytes;
					std::shared_ptr<VpIndicator::Indicator> indicator;
					SealObserver sealObs;
					ExternalLiveFill liveFill;
					std::unique_ptr<VpSkeleton::SkeletonMemo> memo{ new VpSkeleton::SkeletonMemo() };
				};

				mutable std::mutex mu;
				std::map<const void*, std::shared_ptr<HostLaneState>> hosts;
				bool hasP8OwnerFill = false;
				VpSkeleton::OwnerFill p8OwnerFill;

				const char* Name() const override { return "test_skeleton_demand"; }
				void* Query(const char* iid) override
				{
					if (iid && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0)
						return static_cast<Vpv::Skeleton::IExternalDemand*>(this);
					return nullptr;
				}

				std::shared_ptr<HostLaneState> EnsureHostLocked(const void* host)
				{
					auto& sp = hosts[host];
					if (!sp)
					{
						sp = std::make_shared<HostLaneState>();
						sp->memo->SetHost(host);
						sp->memo->SetRenderThread(std::this_thread::get_id());
						if (hasP8OwnerFill)
						{
							sp->memo->ReplaceOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu,
								VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP8CameraLabels), p8OwnerFill);
						}
					}
					return sp;
				}

				void SetHostDims(const void* host, uint32_t w, uint32_t h)
				{
					std::lock_guard<std::mutex> lk(mu);
					auto sp = EnsureHostLocked(host);
					sp->width = w;
					sp->height = h;
				}

				VpSkeleton::SkeletonMemo* MemoOf(const void* host)
				{
					std::lock_guard<std::mutex> lk(mu);
					return EnsureHostLocked(host)->memo.get();
				}

				void SetExternalDemand(const void* host, const void*, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
					const std::vector<VpSkeleton::ProductId>& publishedOutside) override
				{
					std::lock_guard<std::mutex> lk(mu);
					auto sp = EnsureHostLocked(host);
					sp->consumers = consumers;
					sp->outside = publishedOutside;
					VpSeal::FrameSeal* seal = ResyncExtension::SealFor(host);
					sp->indicator = seal ? seal->Current() : std::make_shared<VpIndicator::Indicator>(1, 256);

					VpSkeleton::GraphSettings gs;
					gs.dims.width = sp->width;
					gs.dims.height = sp->height;
					gs.renderAhead = CameraLink::CameraLane::kSealLag;
					gs.laneLead = 2;
					gs.queueDepth = 16;
					gs.ofaPresent = false;
					sp->graph = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), consumers, gs);
					Assert::IsTrue(sp->graph.valid, L"on-time skeleton graph with camera ahead retention builds cleanly");
					sp->table = std::make_shared<VpSkeleton::SlotTable>(sp->graph);
					const VpSkeleton::Node* p7 = sp->table->NodeOf(VpSkeleton::kP7CameraFit);
					const VpSkeleton::Node* pf = sp->table->NodeOf(VpSkeleton::kCameraFitField);
					Assert::IsNotNull(p7);
					Assert::IsNotNull(pf);
					sp->p7Bytes = std::make_shared<VpSkeleton::CpuBuffers>(*p7);
					sp->fieldBytes = std::make_shared<VpSkeleton::CpuBuffers>(*pf);
					++sp->generation;
					// Warm-up frame 0 upstream markers so seq=1 lag-1 ancestors exist.
					PublishUpstreamNoLock(*sp, 0, true);
				}

				void ClearExternalDemand(const void* host, const void*) override
				{
					std::lock_guard<std::mutex> lk(mu);
					auto it = hosts.find(host);
					if (it != hosts.end() && it->second)
					{
						it->second->table.reset();
						it->second->p7Bytes.reset();
						it->second->fieldBytes.reset();
						++it->second->generation;
					}
				}

				VpSkeleton::LaneLease LeaseFor(const void* host, VpSkeleton::ProductId product) override
				{
					std::lock_guard<std::mutex> lk(mu);
					auto it = hosts.find(host);
					VpSkeleton::LaneLease l;
					if (it == hosts.end() || !it->second || !it->second->table)
						return l;
					const auto& sp = it->second;
					l.hold = sp->table;
					l.table = sp->table.get();
					l.bytes = product == VpSkeleton::kP7CameraFit ? sp->p7Bytes.get()
						: (product == VpSkeleton::kCameraFitField ? sp->fieldBytes.get() : nullptr);
					l.indicator = sp->indicator.get();
					l.generation = sp->generation;
					return l;
				}

				VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
					const std::string& unit, VpSkeleton::OwnerFill fill) override
				{
					std::lock_guard<std::mutex> lk(mu);
					if (id == VpSkeleton::kP8CameraLabels && form == VpSkeleton::AcquireForm::Gpu)
					{
						hasP8OwnerFill = true;
						p8OwnerFill = fill;
					}
					auto reg = VpSkeleton::SkeletonMemo::Registration::Registered;
					for (auto& kv : hosts)
						if (kv.second && kv.second->memo)
							reg = kv.second->memo->RegisterOwnerFill(id, form, unit, fill);
					return reg;
				}

				VpSkeleton::SkeletonMemo::Registration ReplaceOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
					const std::string& unit, VpSkeleton::OwnerFill fill) override
				{
					std::lock_guard<std::mutex> lk(mu);
					const bool had = hasP8OwnerFill;
					if (id == VpSkeleton::kP8CameraLabels && form == VpSkeleton::AcquireForm::Gpu)
					{
						hasP8OwnerFill = true;
						p8OwnerFill = fill;
					}
					auto reg = had ? VpSkeleton::SkeletonMemo::Registration::Replaced
						: VpSkeleton::SkeletonMemo::Registration::Registered;
					for (auto& kv : hosts)
						if (kv.second && kv.second->memo)
							reg = kv.second->memo->ReplaceOwnerFill(id, form, unit, fill);
					return reg;
				}

				bool UnregisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form, const std::string& unit) override
				{
					std::lock_guard<std::mutex> lk(mu);
					bool had = false;
					if (id == VpSkeleton::kP8CameraLabels && form == VpSkeleton::AcquireForm::Gpu)
					{
						had = hasP8OwnerFill;
						hasP8OwnerFill = false;
						p8OwnerFill = VpSkeleton::OwnerFill();
					}
					for (auto& kv : hosts)
						if (kv.second && kv.second->memo)
							had = kv.second->memo->UnregisterOwnerFill(id, form, unit) || had;
					return had;
				}

				void SetSealObserver(const void* host, SealObserver observer) override
				{
					std::lock_guard<std::mutex> lk(mu);
					EnsureHostLocked(host)->sealObs = std::move(observer);
				}

				void SetExternalLiveFill(const void* host, ExternalLiveFill fill) override
				{
					std::lock_guard<std::mutex> lk(mu);
					EnsureHostLocked(host)->liveFill = std::move(fill);
				}

				static void PublishUpstreamNoLock(HostLaneState& st, uint64_t seq, bool warmUp = false)
				{
					if (!st.table || !st.indicator)
						return;
					for (size_t i = 0; i < st.table->Count(); ++i)
					{
						const VpSkeleton::Node& n = st.table->NodeAt(i);
						if (n.id == VpSkeleton::kP7CameraFit || n.id == VpSkeleton::kCameraFitField ||
							n.id == VpSkeleton::kP8CameraLabels || n.id == VpSkeleton::kP9CameraSmoothed)
							continue;
						VpSkeleton::SlotSet& set = st.table->At(i);
						if (set.StateOf(seq) != VpSkeleton::SlotState::Empty)
							continue;
						VpSkeleton::LaneTicket ticket;
						if (set.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
							continue;
						if (!set.StartWriting(ticket))
						{
							set.Abandon(ticket);
							continue;
						}
						VpAncestry::Header& hdr = set.LaneHeader(ticket);
						VpSkeleton::LaneInputs pins;
						if (!st.table->LaneAncestors(n.id, seq, hdr, pins))
						{
							pins.Unpin();
							set.Abandon(ticket);
							Assert::IsTrue(warmUp, L"upstream marker ancestors must resolve");
							continue;
						}
						hdr.honoured = st.indicator->StampOf(seq);
						set.Publish(ticket);
						pins.Unpin();
					}
				}

				void PublishUpstream(const void* host, uint64_t seq)
				{
					std::lock_guard<std::mutex> lk(mu);
					auto sp = EnsureHostLocked(host);
					PublishUpstreamNoLock(*sp, seq, false);
				}

				void SealOnTime(const void* host, uint64_t seq)
				{
					std::shared_ptr<HostLaneState> sp;
					ExternalLiveFill lf;
					SealObserver obs;
					{
						std::lock_guard<std::mutex> lk(mu);
						sp = EnsureHostLocked(host);
						lf = sp->liveFill;
						obs = sp->sealObs;
					}
					Assert::IsNotNull(sp->table.get());
					const VpIndicator::Stamp stamp = sp->indicator->StampOf(seq);
					const auto& res = sp->table->Resolve(seq, stamp,
						[&lf](const VpSkeleton::Node& n, uint64_t s, int liveIdx, VpAncestry::Header& hdr, uint32_t missing) -> bool {
							return lf ? lf(n, s, liveIdx, hdr, missing) : false;
						});
					if (obs)
						obs(seq, res);
				}
			};

			auto demandOwner = std::unique_ptr<TestSkeletonDemandModule>(new TestSkeletonDemandModule());
			TestSkeletonDemandModule* demand = demandOwner.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(demandOwner));

			struct MultiHostDirectory : VpMotion::IVectorEngineDirectory
			{
				std::map<const void*, VpMotion::IVectorEngine*> map;
				VpMotion::IVectorEngine* EngineFor(const void* h) override
				{
					const auto it = map.find(h);
					return it != map.end() ? it->second : nullptr;
				}
			} dir;

			TempCfg cfg("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model=on\ncamera_ahead_fit=on\ncamera_model_overlay=labels\n");
			CameraExtension ext(cfg.Loader(), [&dir]() -> VpMotion::IVectorEngineDirectory* { return &dir; });
			ResyncExtension resync;

			FakeRenderer hostA;
			FakeRenderer hostB;
			WarpCameraEngine engineA(gpu);
			WarpCameraEngine engineB(gpu);
			Tap::SetStore(&hostA, &hostA.store);
			Tap::SetStore(&hostB, &hostB.store);
			struct TapCleanup
			{
				FakeRenderer* a;
				FakeRenderer* b;
				CameraExtension* e;
				~TapCleanup()
				{
					RE::LifecycleFacts fa; fa.host = a; fa.kind = RE::Lifecycle::GpuReleased; e->OnLifecycle(fa);
					RE::LifecycleFacts fb; fb.host = b; fb.kind = RE::Lifecycle::GpuReleased; e->OnLifecycle(fb);
					Tap::SetStore(a, nullptr);
					Tap::SetStore(b, nullptr);
				}
			} tapCleanup{ &hostA, &hostB, &ext };
			engineA.SetResolution(60, 34, 4.0f);
			engineA.aheadMinSeq = 4;
			engineA.aheadMaxSeq = 4;
			engineA.latest = 1;
			engineB.SetResolution(60, 34, 4.0f);
			engineB.aheadMinSeq = 100;
			engineB.aheadMaxSeq = 100;
			engineB.latest = 1;
			dir.map[&hostA] = &engineA;
			dir.map[&hostB] = &engineB;

			demand->SetHostDims(&hostA, 960, 544);
			demand->SetHostDims(&hostB, 960, 544);
			VpSkeleton::SkeletonMemo* memoA = demand->MemoOf(&hostA);
			VpSkeleton::SkeletonMemo* memoB = demand->MemoOf(&hostB);
			Assert::IsNotNull(memoA);
			Assert::IsNotNull(memoB);

			auto initHost = [&](FakeRenderer& h) {
				RE::LifecycleFacts rs;
				rs.host = &h; rs.kind = RE::Lifecycle::SettingsApplied; rs.subject = "on";
				resync.OnLifecycle(rs);
				RE::LifecycleFacts gc;
				gc.host = &h; gc.kind = RE::Lifecycle::GpuCreated; gc.gpu = gpu;
				ext.OnLifecycle(gc);
			};
			auto beginFrame = [&](FakeRenderer& h, int64_t seq) {
				RE::IngressContext c;
				c.host = &h; c.seq = seq; c.queueGeneration = 1; c.stateKey = 0x1000; c.formatKey = 7;
				c.frameCounter = seq; c.timestamp = seq * 1000; c.ticksPerSecond = 24000; c.measuredRateHz = 24.0;
				resync.OnIngress(c);
				RE::FrameContext f;
				f.host = &h; f.phase = RE::FramePhase::Begin; f.seq = seq;
				resync.OnFrame(f);
				Assert::IsFalse(ext.OnFrame(f));
			};
			auto waitD3d11ImmediateRetire = [gpu]() {
				pl_gpu_finish(gpu);
				if (pl_d3d11 d = pl_d3d11_get(gpu))
				{
					ID3D11DeviceContext* imm = nullptr;
					d->device->GetImmediateContext(&imm);
					if (imm)
					{
						D3D11_QUERY_DESC qd{};
						qd.Query = D3D11_QUERY_EVENT;
						ID3D11Query* q = nullptr;
						if (SUCCEEDED(d->device->CreateQuery(&qd, &q)) && q)
						{
							imm->End(q);
							imm->Flush();
							BOOL done = FALSE;
							for (int i = 0; i < 2000; ++i)
							{
								if (imm->GetData(q, &done, sizeof(done), 0) == S_OK && done)
									break;
								std::this_thread::sleep_for(std::chrono::milliseconds(1));
							}
							q->Release();
						}
						imm->Release();
					}
				}
			};
			auto afterRenderFrame = [&](FakeRenderer& h, int64_t seq) {
				waitD3d11ImmediateRetire();
				RE::FrameContext f;
				f.host = &h; f.phase = RE::FramePhase::AfterRender; f.seq = seq;
				Assert::IsFalse(ext.OnFrame(f));
				if (CameraLink::CameraLinkCore* core = ext.CoreOf(&h))
				{
					if (core->Worker())
						core->Worker()->WaitIdle();
					// Second gap poll after D3D11 fence retirement guarantees any pending seed readback clears
					// m_seedPending and lets PollAhead() submit the next ahead pair before SealOnTime runs.
					core->OnPostSubmitGap();
					if (core->Worker())
						core->Worker()->WaitIdle();
				}
			};

			// 1. Bring host A live at 60x34: EnsureLive declares "camera ahead retention" (kSealLag=6) and registers GPU P8 OwnerFill.
			initHost(hostA);
			beginFrame(hostA, 1);
			afterRenderFrame(hostA, 1);
			Assert::IsTrue(ext.LiveBuilt(&hostA), L"host A live at 60x34");
			Assert::IsTrue(memoA->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu),
				L"HasOwnerFill(kP8CameraLabels, AcquireForm::Gpu) must be true while live");

			// Verify "camera ahead retention" consumer declaration (kSealLag = 6 for kP7CameraFit and kCameraFitField).
			std::shared_ptr<TestSkeletonDemandModule::HostLaneState> laneStateA;
			{
				std::lock_guard<std::mutex> lk(demand->mu);
				laneStateA = demand->hosts[&hostA];
			}
			Assert::IsNotNull(laneStateA.get());
			bool foundRetention = false;
			for (const VpSkeleton::ConsumerDecl& cd : laneStateA->consumers)
			{
				if (cd.name != nullptr && std::strcmp(cd.name, "camera ahead retention") == 0)
				{
					foundRetention = true;
					bool hasP7Lag6 = false, hasFieldLag6 = false;
					for (size_t k = 0; k < cd.count; ++k)
					{
						if (cd.consumes[k].product == VpSkeleton::kP7CameraFit && cd.consumes[k].lag == CameraLink::CameraLane::kSealLag)
							hasP7Lag6 = true;
						if (cd.consumes[k].product == VpSkeleton::kCameraFitField && cd.consumes[k].lag == CameraLink::CameraLane::kSealLag)
							hasFieldLag6 = true;
					}
					Assert::IsTrue(hasP7Lag6 && hasFieldLag6,
						L"camera ahead retention declares lag = kSealLag (6) on both kP7CameraFit and kCameraFitField");
				}
			}
			Assert::IsTrue(foundRetention, L"EnsureLive declared 'camera ahead retention' consumer");

			// 2. Bridge/gap frame seq=2 (CameraFlowOf(2) == false -> SeedField readback -> bridge lane -> GapWork -> labelProducer)
			//    AND ahead-sealed on-time frame seq=4 (CameraFlowOf(4) == true at Frame 3 -> onTimeTable -> onTimeLabelProducer).
			demand->PublishUpstream(&hostA, 1);
			demand->PublishUpstream(&hostA, 2);
			demand->PublishUpstream(&hostA, 3);
			demand->PublishUpstream(&hostA, 4);

			engineA.latest = 2;
			beginFrame(hostA, 2);
			afterRenderFrame(hostA, 2);   // OnPostSubmitGap polls SeedField(2) and fits P7(2)+FitField(2) into bridge lane

			engineA.latest = 3;
			beginFrame(hostA, 3);         // PollAhead takes CameraFlowOf(4) and submits AheadCopy(4)
			if (CameraLink::CameraLinkCore* coreA = ext.CoreOf(&hostA))
				if (coreA->Worker())
					coreA->Worker()->WaitIdle();   // publishes P7(4)+FitField(4) on-time into laneStateA->table!
			afterRenderFrame(hostA, 3);   // GapWork produces P8(2) into bridge labelProducer!

			// Seal on-time frame 4 (live-fills P8(4) via onTimeLabelFill -> onTimeLabelProducer) and drive Begin(4).
			demand->SealOnTime(&hostA, 4);
			engineA.latest = 4;
			beginFrame(hostA, 4);

			const VpSkeleton::AcquireResult acqBridge =
				memoA->Acquire(VpSkeleton::kP8CameraLabels, 2, VpSkeleton::AcquireForm::Gpu);
			Assert::IsTrue(acqBridge.Ok(), L"memo->Acquire(kP8CameraLabels, 2, Gpu) succeeds for bridge-lane frame");
			Assert::IsNotNull(acqBridge.gpu.resource);
			Assert::AreEqual(60u, acqBridge.gpu.width);
			Assert::AreEqual(34u, acqBridge.gpu.height);

			const VpSkeleton::AcquireResult acqOnTime =
				memoA->Acquire(VpSkeleton::kP8CameraLabels, 4, VpSkeleton::AcquireForm::Gpu);
			Assert::IsTrue(acqOnTime.Ok(), L"memo->Acquire(kP8CameraLabels, 4, Gpu) succeeds for ahead-sealed on-time frame");
			Assert::IsNotNull(acqOnTime.gpu.resource);
			Assert::AreEqual(60u, acqOnTime.gpu.width);
			Assert::AreEqual(34u, acqOnTime.gpu.height);
			Assert::AreNotEqual(acqBridge.gpu.resource, acqOnTime.gpu.resource,
				L"onTimeLabelProducer and bridge labelProducer own distinct 60x34 GPU pl_tex textures");

			afterRenderFrame(hostA, 4);

			// 3. Verify "camera ahead retention" (kSealLag = 6) slot retention across ReleaseAfter(4..9) and eviction at ReleaseAfter(10).
			VpSkeleton::SlotSet* p7OnSet = laneStateA->table->Find(VpSkeleton::kP7CameraFit);
			VpSkeleton::SlotSet* pfOnSet = laneStateA->table->Find(VpSkeleton::kCameraFitField);
			Assert::IsNotNull(p7OnSet);
			Assert::IsNotNull(pfOnSet);
			for (uint64_t rSeq = 4; rSeq < 4 + CameraLink::CameraLane::kSealLag; ++rSeq)
			{
				laneStateA->table->ReleaseAfter(rSeq);
				Assert::IsTrue(p7OnSet->Read(4).kind == VpSkeleton::ReadInfo::Ring,
					L"kP7CameraFit(4) stays retained across [4, 4 + kSealLag - 1]");
				Assert::IsTrue(pfOnSet->Read(4).kind == VpSkeleton::ReadInfo::Ring,
					L"kCameraFitField(4) stays retained across [4, 4 + kSealLag - 1]");
			}
			laneStateA->table->ReleaseAfter(4 + CameraLink::CameraLane::kSealLag);
			Assert::IsTrue(p7OnSet->Read(4).kind != VpSkeleton::ReadInfo::Ring,
				L"kP7CameraFit(4) evicts once ReleaseAfter reaches seq + kSealLag (10)");
			Assert::IsTrue(pfOnSet->Read(4).kind != VpSkeleton::ReadInfo::Ring,
				L"kCameraFitField(4) evicts once ReleaseAfter reaches seq + kSealLag (10)");

			const uint64_t vramAt60x34 = cameraModelVramBytes();
			Assert::IsTrue(vramAt60x34 > 0, L"kUserCameraModel VRAM bytes declared while 60x34 producers/ring are live");
			Assert::IsFalse(cameraModelUnpopulated(), L"kUserCameraModel never marked unpopulated");

			// 4. Mid-stream resize 60x34 -> 80x45 (1280x720): EnsureLive releases 60x34 live state and rebuilds at 80x45.
			demand->SetHostDims(&hostA, 1280, 720);
			engineA.SetResolution(80, 45, 4.0f);
			engineA.aheadMinSeq = 7;
			engineA.aheadMaxSeq = 7;
			engineA.latest = 5;
			beginFrame(hostA, 5);   // triggers ReleaseLive + EnsureLive rebuild at 80x45!
			afterRenderFrame(hostA, 5);
			Assert::IsTrue(ext.LiveBuilt(&hostA), L"host A rebuilt live at 80x45");

			for (uint64_t u = 1; u <= 7; ++u)
				demand->PublishUpstream(&hostA, u);
			engineA.latest = 6;
			beginFrame(hostA, 6);   // PollAhead takes CameraFlowOf(7) at 80x45
			if (CameraLink::CameraLinkCore* coreA = ext.CoreOf(&hostA))
				if (coreA->Worker())
					coreA->Worker()->WaitIdle();
			afterRenderFrame(hostA, 6);

			demand->SealOnTime(&hostA, 7);
			engineA.latest = 7;
			beginFrame(hostA, 7);

			const VpSkeleton::AcquireResult acqResized =
				memoA->Acquire(VpSkeleton::kP8CameraLabels, 7, VpSkeleton::AcquireForm::Gpu);
			Assert::IsTrue(acqResized.Ok(), L"memo->Acquire(kP8CameraLabels, 7, Gpu) succeeds after 60x34 -> 80x45 resize");
			Assert::IsNotNull(acqResized.gpu.resource);
			Assert::AreEqual(80u, acqResized.gpu.width, L"resized P8 GPU texture width is 80");
			Assert::AreEqual(45u, acqResized.gpu.height, L"resized P8 GPU texture height is 45");
			afterRenderFrame(hostA, 7);
			Assert::IsFalse(cameraModelUnpopulated(), L"kUserCameraModel stays populated across 60x34 -> 80x45 rebuild");

			// 5. Multi-host kP8CameraLabels GPU OwnerFill ref-counting: host B comes live, tears down -> OwnerFill stays for host A;
			//    host A tears down -> OwnerFill unregisters and VramUsers returns to 0 bytes.
			initHost(hostB);
			beginFrame(hostB, 1);
			afterRenderFrame(hostB, 1);
			Assert::IsTrue(ext.LiveBuilt(&hostB), L"host B live alongside host A");
			Assert::IsTrue(memoA->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu));
			Assert::IsTrue(memoB->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu));

			RE::LifecycleFacts relB;
			relB.host = &hostB; relB.kind = RE::Lifecycle::GpuReleased;
			ext.OnLifecycle(relB);
			Assert::IsFalse(ext.LiveBuilt(&hostB), L"host B released");
			Assert::IsTrue(memoA->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu),
				L"tearing down host B must preserve GPU kP8CameraLabels OwnerFill while host A remains live");
			Assert::IsTrue(memoA->Acquire(VpSkeleton::kP8CameraLabels, 7, VpSkeleton::AcquireForm::Gpu).Ok(),
				L"host A can still Acquire kP8CameraLabels GPU view after host B teardown");

			RE::LifecycleFacts relA;
			relA.host = &hostA; relA.kind = RE::Lifecycle::GpuReleased;
			ext.OnLifecycle(relA);
			Assert::IsFalse(ext.LiveBuilt(&hostA), L"host A released");
			Assert::IsFalse(memoA->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu),
				L"tearing down last live host unregisters GPU kP8CameraLabels OwnerFill");
			Assert::AreEqual<uint64_t>(0u, cameraModelVramBytes(),
				L"zero VramUsers kUserCameraModel bytes leaked after resize rebuild and multi-host teardown");
			Assert::IsFalse(cameraModelUnpopulated(), L"zero dangling active marks on VramUsers after teardown");

			const std::string warnMsg = "libplacebo logged a warning or error: " + device.CapturedLog();
			Assert::IsTrue(device.CapturedLog().empty(), std::wstring(warnMsg.begin(), warnMsg.end()).c_str());
		}
	};
}
