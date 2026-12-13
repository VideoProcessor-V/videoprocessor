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
#include <libplacebo/d3d11.h>
#include <libplacebo/log.h>

#include <atomic>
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
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		~TestDevice()
		{
			if (d3d11)
				pl_d3d11_destroy(&d3d11);
			if (log)
				pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			log = pl_log_create(PL_API_VER, &lp);
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = log ? pl_d3d11_create(log, &dp) : nullptr;
			return d3d11 != nullptr;
		}
		pl_gpu Gpu() const { return d3d11 ? d3d11->gpu : nullptr; }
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
		}
	};
}
