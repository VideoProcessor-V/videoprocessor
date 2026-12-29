// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CameraStatus (link/CameraStatus.h) and its use by CameraExtension: the camera model's visible state (K3). Off shows nothing; a
// switch that cannot act is shown; every fit reason has text; the Original pathway shows nothing; the dump's drops are visible.
// The extension tests drive it next to a real ResyncExtension, like CameraExtensionTests. CPU only.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraDump.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraStatus.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CameraStatusTestsNs
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using namespace Vpv::Camera;
	using Vpv::Camera::CameraExtension;
	using Vpv::Resync::ResyncExtension;

	bool Has(const std::vector<std::string>& lines, const char* part)
	{
		for (const std::string& l : lines)
			if (l.find(part) != std::string::npos)
				return true;
		return false;
	}

	std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// A running camera: link attached, engine feeding the fit, one record fitted.
	StatusInput Running()
	{
		StatusInput in;
		in.cam.model = true;
		in.linkReport = true;
		in.coreAlive = true;
		in.engineAvailable = true;
		in.fit.have = true;
		in.fit.type = CameraModel::ModelType::Similarity;
		in.fit.confidence = 0.92;
		in.fit.fitMs = 0.3;
		in.fit.reason = CameraModel::Reason::Ok;
		in.fit.published = true;
		in.fitted = 120;
		in.published = 118;
		in.late = 2;
		return in;
	}

	struct EnvGuard   // sets an environment variable for one test and restores it
	{
		std::string name, old;
		bool had = false;
		EnvGuard(const char* n, const char* value) : name(n)
		{
			char* v = nullptr;
			size_t sz = 0;
			if (_dupenv_s(&v, &sz, n) == 0 && v)
			{
				had = true;
				old = v;
				free(v);
			}
			_putenv_s(n, value);
		}
		~EnvGuard() { _putenv_s(name.c_str(), had ? old.c_str() : ""); }
	};

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-camera-status-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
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
		explicit Rig(const std::string& text) : cfg(text), ext(cfg.Loader()) { Tap::SetStore(&r, &r.store); }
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
			ext.OnFrame(f);
			f.phase = RE::FramePhase::AfterRender;
			ext.OnFrame(f);
		}
		std::vector<std::string> Lines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			ext.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}
		std::string Command()
		{
			RE::Context c; c.host = &r;
			std::string reply;
			ext.OnCommand(c, "camera", "status", reply);
			return reply;
		}
	};

	TEST_CLASS(CameraStatusTests)
	{
	public:
		TEST_METHOD(OffAndOriginalShowNothing)
		{
			const StatusText off = BuildStatus(StatusInput());
			Assert::IsTrue(off.state == CameraState::Off);
			Assert::IsTrue(off.lines.empty() && off.fallbacks.empty() && off.detail.empty());
			StatusInput original = Running();
			original.cam.model = true;
			original.cam.overlay = OverlayMode::Vectors;
			original.cam.meas.staticGate = true;
			original.cam.use.grain = true;
			original.cam.originalPathway = true;
			original.cam.problems.push_back("camera_model 'x' is not valid (on|off); kept off");
			const StatusText none = BuildStatus(original);
			Assert::IsTrue(none.lines.empty() && none.fallbacks.empty() && none.detail.empty(), L"Original: no line, no fallback");
		}

		TEST_METHOD(ASwitchWhileTheModelIsOffIsShownAsInert)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired legacy switches are shown as
			// "no longer used (kept in file; has no effect)" regardless of camera_model.
			StatusInput in;
			in.cam = CameraSettings::AllOff();
			in.cam.use.grain = true;
			in.cam.meas.staticGate = true;
			const StatusText t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::InertSwitches);
			Assert::IsTrue(Has(t.lines, "camera: camera_meas_static_gate, camera_use_grain: no longer used (kept in file; has no effect)"));
			Assert::IsTrue(Has(t.fallbacks, "camera_settings: camera_meas_static_gate, camera_use_grain: no longer used (kept in file; has no effect)"));
			Assert::IsTrue(t.detail.empty());
		}

		TEST_METHOD(EachStateHasItsText)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): camera_model alone (no legacy switches)
			// emits no legacy camera status/fallback; retired camera_link / legacy keys surface as "no longer used".
			StatusInput in;
			in.cam.model = true;
			StatusText t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::Off);
			Assert::IsTrue(t.lines.empty() && t.fallbacks.empty(), L"camera_model alone produces no legacy camera noise");

			in.linkReport = true;
			t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::InertSwitches);
			Assert::IsTrue(Has(t.lines, "camera: camera_link: no longer used (kept in file; has no effect)"));
			Assert::IsTrue(Has(t.fallbacks, "camera_settings: camera_link: no longer used (kept in file; has no effect)"));

			in.cam.aheadFit = true;
			in.cam.use.dejudder = true;
			t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::InertSwitches);
			Assert::IsTrue(Has(t.lines, "camera_link, camera_use_dejudder, camera_ahead_fit: no longer used (kept in file; has no effect)"));
			Assert::IsTrue(Has(t.fallbacks, "camera_settings: camera_link, camera_use_dejudder, camera_ahead_fit: no longer used (kept in file; has no effect)"));
		}

		TEST_METHOD(EveryFitReasonHasText)
		{
			// Legacy fit reason strings remain non-empty while legacy code stays until acceptance (CAMERA-BUILD-SPEC-2 s2).
			for (int r = 0; r <= static_cast<int>(CameraModel::Reason::Disabled); ++r)
			{
				const char* text = CameraModel::ReasonTextOf(static_cast<CameraModel::Reason>(r), 0);
				Assert::IsNotNull(text);
				Assert::IsTrue(text[0] != '\0');
			}
			Assert::IsTrue(std::string(CameraModel::ReasonTextOf(CameraModel::Reason::Ambiguous, CameraModel::kVerdictDynamicTexture))
				.find("dynamic texture") != std::string::npos);
			Assert::IsTrue(std::string(CameraModel::ReasonTextOf(CameraModel::Reason::Ambiguous, CameraModel::kVerdictStaticCamera))
				.find("static background") != std::string::npos);
			Assert::AreEqual(std::string("similarity"), std::string(ModelTypeText(CameraModel::ModelType::Similarity)));
			Assert::AreEqual(std::string("homography"), std::string(ModelTypeText(CameraModel::ModelType::Homography)));
		}

		TEST_METHOD(TheUsersAreListed)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_use_* keys are listed in
			// file order under "no longer used (kept in file; has no effect)".
			StatusInput in;
			in.cam.use.grain = true;
			in.cam.use.dejudder = true;
			Assert::IsTrue(Has(BuildStatus(in).lines, "camera: camera_use_grain, camera_use_dejudder: no longer used"));
			in.cam.use.deband = true;
			Assert::IsTrue(Has(BuildStatus(in).lines, "camera: camera_use_grain, camera_use_deband, camera_use_dejudder: no longer used"));
		}

		TEST_METHOD(InvalidAndUnknownKeysAreShownEvenWhenNothingElseIsSet)
		{
			StatusInput in;
			in.cam.problems.push_back("camera_model 'maybe' is not valid (on|off); kept on");
			in.cam.unknownKeys.push_back("camera_future");
			const StatusText t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::Off);
			Assert::AreEqual<size_t>(1, t.fallbacks.size());
			Assert::IsTrue(Has(t.fallbacks, "camera_settings: camera_model 'maybe' is not valid"));
			Assert::IsTrue(Has(t.fallbacks, "unknown key 'camera_future' in [vpv.camera] ignored"));
			Assert::IsTrue(t.lines.empty());
		}

		TEST_METHOD(TheDetailSectionHasWeightsDeadlinesAndGuidance)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy camera_use_* and camera_meas_* keys
			// are reported as retired in lines + fallbacks with no legacy guidance/deadline detail lines.
			StatusInput in = Running();
			in.linkReport = false;
			in.cam.use.grain = true;
			in.cam.use.dejudder = true;
			in.cam.meas.guidedCandidate = true;
			const StatusText t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::InertSwitches);
			Assert::IsTrue(Has(t.lines, "camera_meas_guided_candidate, camera_use_grain, camera_use_dejudder: no longer used"));
			Assert::IsTrue(Has(t.fallbacks, "camera_settings: camera_meas_guided_candidate, camera_use_grain, camera_use_dejudder: no longer used"));
			Assert::IsTrue(t.detail.empty(), L"no legacy deadline/guidance detail lines when retired");
		}

		TEST_METHOD(DumpDropsAreVisible)
		{
			StatusInput in;
			in.dumpOn = true;
			in.dumpDirectory = "D:\\dump\\clip";
			in.dump.written = 5;
			StatusText t = BuildStatus(in);
			Assert::IsTrue(Has(t.detail, "camera dump: written 5, dropped 0, failed 0, queued 0 (D:\\dump\\clip)"));
			Assert::IsTrue(t.fallbacks.empty(), L"no drop, no fallback");
			in.dump.dropped = 3;
			in.dump.failed = 1;
			t = BuildStatus(in);
			Assert::IsTrue(Has(t.fallbacks, "camera_dump: 3 item(s) dropped (the writer is behind), 1 failed to write"));
		}

		TEST_METHOD(ADumpWithNoCameraKeyStillShowsItsDrops)
		{
			StatusInput in;   // nothing retired set in [vpv.camera]
			in.dumpOn = true;
			in.dumpDirectory = "D:\\dump\\clip";
			in.dump.written = 2;
			in.dump.dropped = 4;
			const StatusText t = BuildStatus(in);
			Assert::IsTrue(t.state == CameraState::Off);
			Assert::IsTrue(t.lines.empty());
			Assert::IsTrue(Has(t.detail, "camera dump: written 2, dropped 4, failed 0, queued 0"));
			Assert::IsTrue(Has(t.fallbacks, "camera_dump: 4 item(s) dropped (the writer is behind), 0 failed to write"));
			// A retired switch set does not hide the dump drops either.
			in.cam.use.grain = true;
			const StatusText inert = BuildStatus(in);
			Assert::IsTrue(inert.state == CameraState::InertSwitches);
			Assert::IsTrue(Has(inert.fallbacks, "camera_dump: 4 item(s) dropped"));
		}

		TEST_METHOD(TheOffReplyOfTheStatusCommandIsPinned)
		{
			Rig rig("[general]\nx=1\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::AreEqual(std::string("camera: off (camera_link = off and no [vpv.camera] key set, or the Original pathway)"), rig.Command());
		}

		TEST_METHOD(ALinkWithADumpAndNoKeyShowsTheDumpSection)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_link never starts the old core or dump writer.
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string target = std::string(dir) + "vp-camera-status-dump2-" + std::to_string(GetCurrentProcessId());
			EnvGuard set("VP_CAMERA_DUMP", target.c_str());
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"old camera never starts");
			Assert::IsNull(rig.ext.DumpOf(rig.Host()), L"old dump writer never starts");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
		}

		// ---- the extension ----
		TEST_METHOD(AllOffInTheSectionIsInert)
		{
			Rig rig("[vpv.camera]\ncamera_model: off\ncamera_use_grain: off\ncamera_model_overlay: off\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			rig.Life(RE::Lifecycle::SettingsApplied);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).AnySet());
		}

		TEST_METHOD(ModelOnWithTheLinkOffShowsWhyNothingRuns)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): scene camera runs inside MotionWarp without camera_link;
			// legacy camera_use_grain in [vpv.camera] never starts the old core and is shown visibly as "no longer used".
			Rig rig("[vpv.camera]\ncamera_model: on\ncamera_use_grain: on\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"old camera extension never activates");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"no old camera core");
			Assert::IsTrue(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty(), L"no old camera report-mode lines");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_use_grain: no longer used (kept in file; has no effect)"));
			Assert::IsNull(rig.ext.Query("vpv.camera.v1"), L"no legacy consumer is fed");
		}

		TEST_METHOD(ModelOnWithTheLinkReportingWaitsForTheVectorEngine)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): even with camera_link=report + camera_use_dejudder=on,
			// the old camera NEVER starts (CoreOf == nullptr) and both retired keys surface visibly as "no longer used".
			Rig rig("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model: on\ncamera_use_dejudder: on\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::GpuCreated);
			for (int64_t s = 1; s <= 6; ++s)
				rig.Frame(s);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"old camera never starts");
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link, camera_use_dejudder: no longer used"));
			Assert::IsNull(rig.ext.Query("vpv.camera.v1"));
		}

		TEST_METHOD(ASwitchSetWhileTheModelIsOffIsAFallback)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired legacy switches surface as "no longer used"
			// even when camera_model: off (and remain inert).
			Rig rig("[vpv.camera]\ncamera_model: off\ncamera_meas_static_gate: on\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_meas_static_gate: no longer used"));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).Measurement().Any(), L"inert while camera_model is off");
		}

		TEST_METHOD(AnInvalidKeyIsShownWhileEverythingIsOff)
		{
			Rig rig("[vpv.camera]\ncamera_model: maybe\n");
			rig.Life(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsTrue(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"invalid camera_model acts as default on (owner 28 Dec 2026)");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_model 'maybe' is not valid (on|off); kept on"));
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
		}

		TEST_METHOD(TheOriginalPathwayForcesTheModelOff)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model: on\ncamera_model_overlay: vectors\n");
			rig.ResyncApply("on");
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original forces camera_model off");
			Assert::AreEqual<size_t>(0, rig.ext.HostStates());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty());
			rig.Life(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsFalse(rig.ext.Active(rig.Host()), L"old camera never activates on VP-V");
			Assert::IsTrue(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"VP-V pathway resolves camera_model on");
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "no longer used"), L"VP-V shows retired keys");
			rig.Life(RE::Lifecycle::SettingsApplied, 1);
			Assert::IsFalse(rig.ext.Active(rig.Host()));
			Assert::IsFalse(rig.ext.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original forces camera_model off again");
			Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"no legacy core");
			Assert::IsTrue(rig.Lines(RE::StatusKind::Lines).empty());
			Assert::IsTrue(rig.Lines(RE::StatusKind::Fallbacks).empty(), L"Original suppresses retired-key fallbacks");
		}

		TEST_METHOD(TheDumpWriterExistsOnlyWhenTheVariableNamesADirectory)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy CameraExtension never starts the old core
			// or dump writer thread even when VP_CAMERA_DUMP is set.
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string target = std::string(dir) + "vp-camera-status-dump-" + std::to_string(GetCurrentProcessId());
			const std::string text = "[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_model: on\n";
			for (const char* envVal : { "", "1", target.c_str() })
			{
				EnvGuard guard("VP_CAMERA_DUMP", envVal);
				Rig rig(text);
				rig.ResyncApply("on");
				rig.Life(RE::Lifecycle::GpuCreated);
				Assert::IsNull(rig.ext.CoreOf(rig.Host()), L"old camera core never starts");
				Assert::IsNull(rig.ext.DumpOf(rig.Host()), L"old dump writer never starts");
				Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Fallbacks), "camera_settings: camera_link: no longer used"));
			}
		}
	};
}
