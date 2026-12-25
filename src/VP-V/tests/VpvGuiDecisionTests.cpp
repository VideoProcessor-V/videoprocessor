// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P8A-15 (06-#27 / B9 L-3 / MEDIUM #14): Pure-CPU runtime unit tests covering the VP-V GUI
// decision/formatting seams (VpvHdrInference, VpvQueuePolicyBridge, VpStatusAdapter, VpShortcuts,
// VpvAmbientIntent, VpvKeyOverrides, VpvCaptureTelemetry, VpvStateReport) and runtime verification
// of StatusMethods.inl through the real built VideoProcessorVPRenderer.dll (zero source-text greps).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/appearance/AmbientState.h>
#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelGate.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/gui/VpShortcuts.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/gui/VpvShutdownAndRetry.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsReportRun.h>
#include <VP-V/modules/control/diagnostics/RawCaptureRecorder.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/input/queue_timing/IngressPolicy.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <vprenderer/OptionalRendererLayout.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvGuiDecisionTestsNs
{
	struct CtrlIRow
	{
		CString label;
		CString value;
	};

	struct AlignedRecorderDeleter
	{
		void operator()(DiagnosticHistory::Recorder* r) const
		{
			if (r)
			{
				r->~Recorder();
				_aligned_free(r);
			}
		}
	};

	std::unique_ptr<DiagnosticHistory::Recorder, AlignedRecorderDeleter> MakeLocalRecorder()
	{
		void* mem = _aligned_malloc(sizeof(DiagnosticHistory::Recorder), 64);
		if (!mem)
			throw std::bad_alloc();
		return std::unique_ptr<DiagnosticHistory::Recorder, AlignedRecorderDeleter>(
			new (mem) DiagnosticHistory::Recorder());
	}

	void ModuleAnchor() {}

	struct RunningPathwayScope
	{
		int prev;
		RunningPathwayScope()
			: prev(Vpv::RunningPathway::Value().load(std::memory_order_acquire))
		{
		}
		~RunningPathwayScope()
		{
			Vpv::RunningPathway::SetForTesting(prev);
		}
		RunningPathwayScope(const RunningPathwayScope&) = delete;
		RunningPathwayScope& operator=(const RunningPathwayScope&) = delete;
	};

	struct PathwaySinkScope
	{
		PathwaySinkScope() = default;
		~PathwaySinkScope() { Vpv::RunningPathway::SetHostPathwaySink(nullptr); }
		PathwaySinkScope(const PathwaySinkScope&) = delete;
		PathwaySinkScope& operator=(const PathwaySinkScope&) = delete;
	};

	std::string ReadRepoNormalized(const char* relPath)
	{
		std::string s = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + relPath);
		s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
		return s;
	}

	std::string SliceFunction(const std::string& src, const char* startMarker, const char* endMarker)
	{
		const size_t a = src.find(startMarker);
		if (a == std::string::npos)
			return std::string();
		const size_t b = endMarker ? src.find(endMarker, a + std::strlen(startMarker)) : std::string::npos;
		return b == std::string::npos ? src.substr(a) : src.substr(a, b - a);
	}

	int g_pathwaySinkCalls = 0;
	const void* g_pathwaySinkHost = nullptr;
	bool g_pathwaySinkOriginal = false;
	void RecordPathwaySink(const void* host, bool original)
	{
		++g_pathwaySinkCalls;
		g_pathwaySinkHost = host;
		g_pathwaySinkOriginal = original;
	}

	TEST_CLASS(VpvGuiDecisionTests)
	{
	public:
		// VpvHdrInference.cpp: HdrInferenceChoice::ModesPermit, Effective, FromConfig, Describe.
		TEST_METHOD(HdrInferenceModesPermitAndConfigResolutionMatchOriginalAndVpRules)
		{
			// HdrInferenceChoice.h: originalHeuristic follows lldvModesSelected (ignoring vpModesPermit);
			// VP mode follows vpModesPermit (ignoring lldvModesSelected).
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(true, true, true));
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(true, true, false),
				L"original heuristic uses lldvModesSelected independently of vpModesPermit");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(true, false, true),
				L"negative control: original heuristic refuses inference when not both LLDV modes");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(true, false, false),
				L"negative control: original heuristic refuses inference when both flags are false");

			Assert::IsTrue(HdrInferenceChoice::ModesPermit(false, false, true));
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(false, true, true));
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(false, true, false),
				L"negative control: contradictory settings block VP inference even if LLDV modes selected");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(false, false, false),
				L"negative control: VP inference refuses when both flags are false");

			// Effective & FromConfig: Original pathway overrides hdr_inference=vp back to Original; invalid values report problem.
			auto loadCfg = [](const char* body) {
				VpvTestSupport::ScopedTempFile f(VpvTestSupport::UniqueTempPath("vpv_gui_hdr_inf", ".cfg"));
				{
					std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open());
					out << body;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(f.path, ConfigFile::ReadPolicy::Fresh));
				return cfg;
			};

			const auto vpRes = HdrInferenceChoice::FromConfig(loadCfg("[vpv]\nhdr_inference: vp\npipeline_original_pathway: off\n"));
			Assert::IsTrue(vpRes.effective == HdrInferenceChoice::Mode::Vp && vpRes.problem.empty());

			const auto origOverride = HdrInferenceChoice::FromConfig(loadCfg("[vpv]\nhdr_inference: vp\npipeline_original_pathway: on\n"));
			Assert::IsTrue(origOverride.originalPathway && origOverride.effective == HdrInferenceChoice::Mode::Original,
				L"Original pathway must force effective HDR inference mode to Original");
			Assert::IsTrue(HdrInferenceChoice::Describe(origOverride).find("Original pathway") != std::string::npos);

			// Negative control: invalid hdr_inference value falls back to default vp and reports problem visibly.
			const auto badRes = HdrInferenceChoice::FromConfig(loadCfg("[vpv]\nhdr_inference: bogus_mode\n"));
			Assert::IsTrue(badRes.effective == HdrInferenceChoice::Mode::Vp);
			Assert::IsFalse(badRes.problem.empty(), L"negative control: invalid hdr_inference must report problem visibly");
		}

		// VpvQueuePolicyBridge.cpp: QueueLatency::ResolveTargetFrames & ClampToCapacity.
		// SW-CONFIGGUI item 6 (S06 N8): exact values from the policy's own rule (QueueLatency.h FramesForLatency:
		// ceil(ms x rate / 1000 - 1e-6), at least 1, at most MaxFramesForLatency; an unknown rate keeps the frame count
		// the profile would use without the time target). The old 2..4 bar admitted both off-by-one errors.
		// Derivation: 100 ms x 24000/1001 Hz = 2.3976 frames -> ceil = 3 frames = 3 x 1001/24 ms = 125.125 ms.
		// Zero rate: the time target cannot be converted -> the inherited target_frames (7 here, distinct from 3).
		// Base: passes (the policy is right; the bar was loose). Negative control: off-by-one mutants of the same formula.
		TEST_METHOD(QueuePolicyBridgeResolvesAndClampsTargetFrames)
		{
			const double rate24 = 24000.0 / 1001.0;
			const size_t baseFrames = 7;
			const auto dec24 = QueueLatency::ResolveTargetFrames(true, 100, false, 0, 0, baseFrames, rate24, true);
			Assert::AreEqual(static_cast<size_t>(3), dec24.frames, L"100 ms at 23.976 Hz is ceil(2.3976) = 3 frames");
			Assert::IsTrue(dec24.fromLatency, L"the 3 frames come from target_latency_ms, not the inherited frame count");
			Assert::AreEqual(125.125, dec24.effectiveMs, 1e-9, L"3 frames at 23.976 Hz are 125.125 ms");

			// Negative control: the same formula one frame high (ceil + 1) or one frame low (floor) gives a different count.
			const double exact = 100.0 * rate24 / 1000.0;
			const size_t mutantHigh = static_cast<size_t>(std::ceil(exact - 1e-6)) + 1u;
			const size_t mutantLow = static_cast<size_t>(std::floor(exact));
			Assert::AreNotEqual(mutantHigh, dec24.frames, L"negative control: an off-by-one-high policy must fail the exact count");
			Assert::AreNotEqual(mutantLow, dec24.frames, L"negative control: an off-by-one-low policy must fail the exact count");

			bool wasClamped = false;
			const auto clamped = QueueLatency::ClampToCapacity(dec24, 1u, &wasClamped);
			Assert::AreEqual(static_cast<size_t>(1), clamped.frames, L"ClampToCapacity: capacity 1 gives exactly 1 frame");
			Assert::IsTrue(wasClamped, L"ClampToCapacity reports the clamp");
			Assert::AreEqual(1001.0 / 24.0, clamped.effectiveMs, 1e-9, L"1 frame at 23.976 Hz is 41.708 ms");

			// Zero source rate: exactly the inherited frame count, not derived from the time target, no time value.
			const auto badRate = QueueLatency::ResolveTargetFrames(true, 100, false, 0, 0, baseFrames, 0.0, true);
			Assert::AreEqual(baseFrames, badRate.frames, L"zero source rate keeps the inherited target_frames exactly");
			Assert::IsFalse(badRate.fromLatency, L"zero source rate: the time target is not applied");
			Assert::AreEqual(0.0, badRate.effectiveMs, L"zero source rate: no effective latency");
		}

		// VpStatusAdapter.h & VpShortcuts.h: Poll, WithHostFallbacks, FillCtrlIRows, DispatchCommand.
		TEST_METHOD(StatusAdapterPollHostFallbacksAndCommandDispatch)
		{
			// Null renderer returns empty/not-present snapshot cleanly (negative control).
			const VpvGui::Snapshot empty = VpvGui::Poll(nullptr);
			Assert::IsFalse(empty.rendererPresent, L"null renderer must report rendererPresent == false");

			const VpvGui::Snapshot untouched = VpvGui::WithHostFallbacks(empty, std::string());
			Assert::IsFalse(untouched.vp.fallbacks.known, L"empty host note must leave snapshot unchanged");

			const VpvGui::Snapshot withNote = VpvGui::WithHostFallbacks(empty, "shortcut observer: off");
			Assert::IsTrue(withNote.vp.fallbacks.known, L"non-empty host note populates Fallbacks line");
			const std::string heading = VpvGui::FallbacksHeading(withNote);
			Assert::IsTrue(heading.find("shortcut observer") != std::string::npos,
				L"FallbacksHeading must surface merged host fallback note");

			std::vector<CtrlIRow> afterRule, afterShaders;
			VpvGui::DialogLines dialog;
			dialog.keyOverrides = TEXT("HDR=forced");
			VpvGui::FillCtrlIRows(afterRule, afterShaders, withNote, dialog, false);
			bool sawKeyOverrides = false;
			for (const CtrlIRow& r : afterRule)
				if (std::wstring(r.value.GetString()).find(L"HDR=forced") != std::wstring::npos)
					sawKeyOverrides = true;
			for (const CtrlIRow& r : afterShaders)
				if (std::wstring(r.value.GetString()).find(L"HDR=forced") != std::wstring::npos)
					sawKeyOverrides = true;
			Assert::IsTrue(sawKeyOverrides, L"dialog key overrides must appear in Ctrl+I rows");

			// DispatchCommand routes VP commands and refuses non-VP commands (negative control).
			int roomCalls = 0;
			int reportCalls = 0;
			VpvGui::CommandHost host;
			host.roomLights = [&roomCalls] { ++roomCalls; };
			host.stateReport = [&reportCalls] { ++reportCalls; };
			Assert::IsTrue(VpvGui::DispatchCommand(ID_COMMAND_ROOM_LIGHTS, host));
			Assert::IsTrue(VpvGui::DispatchCommand(ID_COMMAND_STATE_REPORT, host));
			Assert::AreEqual(1, roomCalls);
			Assert::AreEqual(1, reportCalls);
			Assert::IsFalse(VpvGui::DispatchCommand(ID_COMMAND_VP_FIRST - 1u, host),
				L"negative control: non-VP command ID must not be claimed by DispatchCommand");
			Assert::AreEqual(1, roomCalls);
			Assert::AreEqual(1, reportCalls);
		}

		// VpvAmbientIntent.cpp: Ambient::State (hysteresis, detector loss, NaN/Off negative controls)
		// and QueueLookahead active-picture lookahead decision helpers.
		TEST_METHOD(AmbientIntentStateTransitionsAndLookaheadRules)
		{
			Ambient::Settings cfg;
			cfg.mode = Ambient::Mode::Sensor;
			cfg.room = Ambient::Room::Dark;
			cfg.luxLit = 20.0;
			cfg.luxDark = 8.0;
			cfg.holdSeconds = 5.0;
			cfg.lostSeconds = 10.0;

			Ambient::State state;
			state.Configure(cfg);

			// First reading above luxLit decides Lit immediately (no startup hold).
			Assert::IsTrue(state.AddReading(30.0, 100.0), L"first bright reading switches room to Lit immediately");
			Ambient::Room room = Ambient::Room::Dark;
			Assert::IsTrue(state.Current(101.0, room) && room == Ambient::Room::Lit);

			// Hysteresis negative control: dark reading shorter than holdSeconds does not flip yet.
			Assert::IsFalse(state.AddReading(2.0, 102.0), L"dark reading starts hold timer without immediate flip");
			Assert::IsFalse(state.AddReading(2.0, 106.0), L"4 s elapsed < 5 s hold: room stays Lit");
			Assert::IsTrue(state.Current(106.0, room) && room == Ambient::Room::Lit);
			Assert::IsTrue(state.AddReading(2.0, 107.0), L"5 s elapsed >= 5 s hold: room flips to Dark");
			Assert::IsTrue(state.Current(107.0, room) && room == Ambient::Room::Dark);

			// Detector lost + ResetSensor fallback to saved room, plus NaN reading negative control.
			Assert::IsFalse(state.AddReading(std::numeric_limits<double>::quiet_NaN(), 108.0),
				L"negative control: NaN lux reading must never change room state");
			Assert::IsTrue(state.DetectorLost(120.0), L"12 s without reading > 10 s lostSeconds flags DetectorLost");
			state.ResetSensor();
			Assert::IsFalse(state.Sensed());

			// Off mode negative control: Current() returns false (rules see empty ambient variable).
			cfg.mode = Ambient::Mode::Off;
			state.Configure(cfg);
			Assert::IsFalse(state.Current(121.0, room), L"negative control: Mode::Off must return false from Current()");

			// QueueLookahead helpers used by VpvAmbientIntent startup active-picture lookahead:
			Assert::AreEqual(size_t(3), QueueLookahead::ResolveActivePictureLookahead(true, 3, false, 4, 6),
				L"explicit lookahead value wins");
			Assert::AreEqual(size_t(0), QueueLookahead::ResolveActivePictureLookahead(true, 0, false, 4, 6),
				L"negative control: explicit 0 lookahead stays 0");
			Assert::AreEqual(size_t(0), QueueLookahead::ResolveActivePictureLookahead(false, 0, true, 4, 6),
				L"negative control: low-latency path looks ahead 0");
			Assert::IsTrue(QueueLookahead::ExplicitZeroLookahead(" 0 "));
			Assert::IsFalse(QueueLookahead::ExplicitZeroLookahead(""));
			Assert::IsFalse(QueueLookahead::ExplicitZeroLookahead("2"));
			Assert::AreEqual(size_t(4), QueueLookahead::LockedFilmLookaheadFloor(3, false));
			Assert::AreEqual(size_t(0), QueueLookahead::LockedFilmLookaheadFloor(3, true),
				L"automatic lookahead imposes no locked-film queue floor");
		}

		// VpvKeyOverrides.cpp: DolbyVisionTunnelImpossibleEncoding gate for YCbCr/12-bit vs RGB tunnel containers.
		TEST_METHOD(KeyOverridesDolbyVisionTunnelEncodingGate)
		{
			// YCbCr 4:2:2 and 12-bit RGB can never carry an 8-bit RGB HDMI DV tunnel.
			Assert::IsTrue(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::V210));
			Assert::IsTrue(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::UYVY));
			Assert::IsTrue(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::HDYC));
			Assert::IsTrue(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::R12B));
			Assert::IsTrue(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::R12L));

			// Negative controls: valid tunnel containers (R210, ARGB_8BIT, BGRA_8BIT) are NOT impossible.
			Assert::IsFalse(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::R210),
				L"negative control: R210 is a valid DV tunnel container");
			Assert::IsFalse(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::ARGB_8BIT),
				L"negative control: ARGB_8BIT is a valid DV tunnel container");
			Assert::IsFalse(DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding::BGRA_8BIT),
				L"negative control: BGRA_8BIT is a valid DV tunnel container");
		}

		// VpvCaptureTelemetry.cpp & VpvStateReport.cpp: capture frame/decision telemetry recording,
		// RawCaptureRecorder disabled negative control, and VpDiagnostics::ReportRun busy/auto gates.
		TEST_METHOD(CaptureTelemetryRecordingAndStateReportRunGates)
		{
			// Local 64-byte aligned DiagnosticHistory::Recorder (never mutates process-global ring).
			auto rec = MakeLocalRecorder();
			DiagnosticHistory::FrameRecord ingress;
			ingress.counter = 42;
			ingress.stage = DiagnosticHistory::StageCaptureIngress;
			ingress.rendererGeneration = 3;
			rec->RecordFrame(ingress);

			DiagnosticHistory::FrameRecord rejected;
			rejected.counter = 43;
			rejected.stage = DiagnosticHistory::StageCaptureRejected;
			rejected.repeatCount = 2;
			rec->RecordFrame(rejected);
			rec->RecordDecision("state-report", "hotkey", 1, 2);

			const auto frames = rec->frames.Snapshot();
			Assert::AreEqual(size_t(2), frames.size());
			Assert::AreEqual(uint64_t(42), frames[0].record.counter);
			Assert::AreEqual(uint32_t(DiagnosticHistory::StageCaptureIngress), frames[0].record.stage);
			Assert::AreEqual(uint64_t(43), frames[1].record.counter);
			Assert::AreEqual(uint32_t(DiagnosticHistory::StageCaptureRejected), frames[1].record.stage);
			const auto decisions = rec->decisions.Snapshot();
			Assert::AreEqual(size_t(1), decisions.size());
			Assert::AreEqual(0, std::strcmp(decisions[0].record.name, "state-report"));

			// Negative control: RawCaptureRecorder is disabled by default without opt-in path.
			Assert::IsFalse(RawCaptureRecorder::Instance().Enabled(),
				L"negative control: RawCaptureRecorder must stay disabled by default");

			// VpvStateReport.cpp: ReportRun::TryBegin / AllowAutomatic / End concurrency & opt-in gates.
			VpDiagnostics::ReportRun run;
			Assert::IsFalse(run.AllowAutomatic(false, "unit-test", 10000),
				L"negative control: AllowAutomatic must refuse when autoReport is off");
			Assert::IsTrue(run.TryBegin(10000), L"first TryBegin must acquire report run");
			Assert::IsTrue(run.Busy());
			Assert::IsFalse(run.TryBegin(10500),
				L"negative control: concurrent TryBegin while busy (< 120 s) must be refused");
			Assert::IsFalse(run.AllowAutomatic(true, "unit-test", 10500),
				L"negative control: AllowAutomatic must skip without spending a slot while busy");
			Assert::AreEqual(0, run.AutomaticCount(), L"busy skip must spend zero automatic slots");
			run.End();
			Assert::IsFalse(run.Busy());
			Assert::IsTrue(run.AllowAutomatic(true, "unit-test", 11000),
				L"AllowAutomatic succeeds once idle and autoReport is enabled");

			// 06-NEW-01: GUI fallback notice formatting (used by CVideoProcessorDlg::ShowFallbackNotice)
			// must translate raw technical/dotted/snake_case and host IDs into plain English without leaking raw IDs.
			const std::string fbHeading = FallbackStatus::Format({
				{ "skeleton_gpu_light_pending", "warming up" },
				{ "repair.temporal_detail.unwired", "not in this build" },
				{ "product.band_memo_unavailable", "ring empty" },
				{ "global shortcuts", "register failed" },
			});
			FallbackStatus::Notices notices;
			const std::vector<std::string> fresh = notices.Take(fbHeading);
			Assert::AreEqual(size_t(4), fresh.size(), L"all 4 engaged fallbacks must produce one-time notices");
			for (const std::string& id : fresh)
			{
				const std::string text = FallbackPlainText::FormatHeadingNotice(id, fbHeading);
				Assert::IsFalse(text.empty());
				Assert::IsTrue(text.find("A processing step was switched off:") == std::string::npos,
					L"known GUI/renderer fallback IDs must not hit the generic template");
				if (id.find('_') != std::string::npos || id.find('.') != std::string::npos)
					Assert::IsTrue(text.find(id) == std::string::npos,
						L"formatted GUI fallback notice must never leak raw snake_case or dotted IDs");
			}
			// Negative control: an unmapped sentinel ID falls back visibly to the generic notice template.
			Assert::AreEqual(std::string("A processing step was switched off: __unmapped_gui_sentinel__"),
				FallbackPlainText::FormatHeadingNotice("__unmapped_gui_sentinel__", fbHeading));
		}

		// B9 L-3 / MED-6: Real runtime verification of compiled StatusMethods.inl via VideoProcessorVPRenderer.dll
		// (SuspendLedDriveForTest / ResumeLedDriveAfterTest exercising DynamicDriveContext() const, plus
		// GetLedDriveStatus) AND an honest same-DLL DynamicDriveHost + Vpv::Ingress binding-isolation check
		// (verifying read-only context/status calls never mutate Vpv::Ingress bindings, with an explicit
		// BindImplHost positive control in the same DLL's Hub/Ingress tables).
		TEST_METHOD(StatusMethodsDynamicDriveContextRuntimeAndIngressIsolation)
		{
			// 1. Load real built VideoProcessorVPRenderer.dll and exercise compiled StatusMethods.inl methods
			//    that invoke DynamicDriveContext() const (SuspendLedDriveForTest, ResumeLedDriveAfterTest) and GetLedDriveStatus.
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&ModuleAnchor), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(false)) + L"\\" + OptionalRendererLayout::PluginFileName(false));

			HMODULE plugin = LoadLibraryExW(pluginPath.c_str(), nullptr,
				LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ plugin };
			Assert::IsNotNull(plugin, L"Build VideoProcessorVPRenderer.dll before this test");

			using AttachFn = bool(__cdecl*)(uint32_t);
			const auto attach = reinterpret_cast<AttachFn>(GetProcAddress(plugin, Vpv::kVpvAttachExport));
			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			Assert::IsNotNull(attach);
			Assert::IsNotNull(createFn);
			Assert::IsNotNull(destroyFn);
			Assert::IsTrue(attach(Vpv::kVpvExtensionAbi));

			struct NoopCallback final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override {}
			} cb;

			IVideoRenderer* renderer = createFn(&cb, 1u, nullptr, nullptr, false, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, nullptr, nullptr);
			struct RendGuard {
				IVideoRenderer* r;
				VideoProcessorLibplaceboDestroyRendererFn fn;
				~RendGuard() { if (r && fn) fn(r); }
			} rendGuard{ renderer, destroyFn };
			Assert::IsNotNull(renderer, L"real VideoProcessorVPRenderer instance must construct");

			CString reason;
			Assert::IsTrue(VpvCalls::SuspendLedDriveForTest(renderer, reason),
				L"SuspendLedDriveForTest (calling DynamicDriveContext() const) must succeed cleanly when idle");
			VpvCalls::ResumeLedDriveAfterTest(renderer);

			CString ledStatus;
			Assert::IsTrue(VpvCalls::GetLedDriveStatus(renderer, ledStatus),
				L"GetLedDriveStatus on real plugin renderer must answer cleanly");
			Assert::IsFalse(ledStatus.IsEmpty(), L"GetLedDriveStatus must return a non-empty status string");

			// 2. Honest same-DLL DynamicDriveHost + Vpv::Ingress isolation test (zero cross-DLL static confusion):
			//    Register a renderer host in THIS DLL's Vpv::Ingress table and publish an Original-pathway
			//    SettingsApplied fact for fakeImpl in THIS DLL's ExtensionHub. Constructing HostContext and calling
			//    DynamicDriveHost::SuspendForTest / ResumeAfterTest / StatusText must NOT bind fakeImpl or flip
			//    OriginalPathwayOf(&fakeHost); only an explicit BindImplHost(&fakeHost, &fakeImpl) syncs it.
			int fakeHost = 0;
			int fakeImpl = 0;
			struct HubCleanup {
				const void* impl;
				~HubCleanup() {
					RendererExtension::LifecycleFacts shut;
					shut.host = impl;
					shut.kind = RendererExtension::Lifecycle::Shutdown;
					Vpv::Hub::ExtensionHub::Instance().OnLifecycle(shut);
				}
			} hubCleanup{ &fakeImpl };

			const Vpv::Ingress::DecideFn noopDecide = [](void*, RendererExtension::IngressContext&) -> bool { return false; };
			Vpv::Ingress::HostBinding binding(&fakeHost, noopDecide, nullptr);
			Assert::IsTrue(binding.Registered());
			Vpv::Ingress::NoteOriginalPathway(&fakeHost, false);
			Assert::IsFalse(Vpv::Ingress::OriginalPathwayOf(&fakeHost));

			RendererExtension::LifecycleFacts applied;
			applied.host = &fakeImpl;
			applied.kind = RendererExtension::Lifecycle::SettingsApplied;
			applied.code = 1; // Original pathway active on fakeImpl
			Vpv::Hub::ExtensionHub::Instance().OnLifecycle(applied);
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().OriginalPathway(&fakeImpl),
				L"precondition: same-DLL ExtensionHub records OriginalPathway on fakeImpl");

			// Read-only DynamicDriveHost calls with a fresh HostContext must NOT mutate Vpv::Ingress bindings.
			std::mutex stateMutex;
			LedDrive::DynamicDriveHost driveHost(stateMutex);
			LedDrive::HostContext ctx;
			ctx.implInitialized = true;
			ctx.projectorAllowed = true;
			std::string why;
			Assert::IsTrue(driveHost.SuspendForTest(ctx, why));
			driveHost.ResumeAfterTest(ctx);
			Assert::IsFalse(driveHost.StatusText().empty());
			Assert::IsFalse(Vpv::Ingress::OriginalPathwayOf(&fakeHost),
				L"MED-6: read-only DynamicDriveHost calls must not implicitly bind implHost or flip OriginalPathwayOf");

			// Positive control in the EXACT SAME DLL: explicit BindImplHost syncs OriginalPathwayOf(&fakeHost) -> true.
			Vpv::Ingress::BindImplHost(&fakeHost, &fakeImpl);
			Assert::IsTrue(Vpv::Ingress::OriginalPathwayOf(&fakeHost),
				L"MED-6 positive control: explicit same-DLL BindImplHost syncs OriginalPathwayOf from ExtensionHub");
		}

		// P2a F6 & F71 (Owner 2026-12-24): Damaged vpv.cfg STAYS IN VP-V (never drops to Original),
		// names the exact bad line number & text ([text: ...]), retains last good settings on live reload,
		// and matches PostLoad restart-fingerprint fields (zero restart loop).
		// Note: VpvGuiHost.cpp / LvrHostSettingsAndPathway.cpp are EXE/plugin TUs, so we exercise
		// SidecarConfig::LoadEffective + real VideoProcessorVPRenderer.dll EvaluateExplicit directly
		// and verify the EXE/host wiring sites alongside them.
		TEST_METHOD(P2a_DamagedVpvCfgStaysInVpvWithExactLineAndZeroRestartLoop)
		{
			const VpvTestSupport::ScopedTempDir tempDir("vpv_f6_sidecar");
			const std::string billPath = tempDir.path + "\\VideoProcessor.cfg";
			const std::string vpvPath = tempDir.path + "\\vpv.cfg";
			const std::string billText =
				"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			{
				std::ofstream out(billPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << billText;
			}
			ConfigFile billCfg;
			Assert::IsTrue(billCfg.Load(billPath, ConfigFile::ReadPolicy::Fresh));

			// Missing vpv.cfg: non-destructive legacy fallback.
			{
				DeleteFileA(vpvPath.c_str());
				ConfigFile outCfg;
				bool usedLegacy = false;
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(billCfg, outCfg, &usedLegacy, &err));
				Assert::IsTrue(usedLegacy, L"missing vpv.cfg must report usedLegacy=true");
				Assert::IsTrue(err.empty());
			}

			// Positive control: valid vpv.cfg loads cleanly.
			{
				std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << "[vpv]\npipeline_original_pathway: off\n";
			}
			{
				ConfigFile outCfg;
				bool usedLegacy = true;
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(billCfg, outCfg, &usedLegacy, &err));
				Assert::IsFalse(usedLegacy);
				Assert::IsTrue(err.empty());
			}

			// Negative control / F6 malformed line: must reject, NOT use legacy fallback,
			// and name the exact line number AND [text: ...].
			const std::string badLine = "broken_garbage_line_no_sep";
			const std::string malformedVpv = "[vpv]\n" + badLine + "\n";
			{
				std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << malformedVpv;
			}
			{
				ConfigFile outCfg;
				bool usedLegacy = true;
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::LoadEffective(billCfg, outCfg, &usedLegacy, &err),
					L"malformed vpv.cfg must be rejected");
				Assert::IsFalse(usedLegacy, L"malformed vpv.cfg must never silently fall back to VideoProcessor.cfg");
				Assert::IsTrue(err.find("Line 2:") != std::string::npos, L"error must name Line 2:");
				Assert::IsTrue(err.find("[text: " + badLine + "]") != std::string::npos,
					L"F6: error must include exact bad line text");
			}

			// Duplicate key on line 3: must name Line 3 and the exact duplicate line text.
			const std::string dupVpv =
				"[vpv]\npipeline_original_pathway: off\npipeline_original_pathway: on\n";
			{
				std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << dupVpv;
			}
			{
				ConfigFile outCfg;
				bool usedLegacy = true;
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::LoadEffective(billCfg, outCfg, &usedLegacy, &err),
					L"duplicate-key vpv.cfg must be rejected");
				Assert::IsTrue(err.find("Line 3:") != std::string::npos, L"error must name Line 3:");
				Assert::IsTrue(err.find("[text: pipeline_original_pathway: on]") != std::string::npos,
					L"F6: error must include exact duplicate line text");
			}

			// Real VideoProcessorVPRenderer.dll evaluation: damaged vpv.cfg STAYS IN VP-V,
			// records exact bad line in pipelineSettingsProblems, matches VP-V default
			// pipelineEntranceOnce, and yields an identical fingerprint across repeated reads.
			SettingsTestSupport::Renderer renderer;
			Assert::IsTrue(renderer.Ready(), L"Build VideoProcessorVPRenderer.dll before this test");

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE dllMod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			Assert::IsNotNull(dllMod, L"LoadLibraryExA VideoProcessorVPRenderer.dll");
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dllMod };
			using DumpExportFn = int(__cdecl*)(const char*, char*, int);
			auto dumpFn = reinterpret_cast<DumpExportFn>(GetProcAddress(dllMod, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");
			auto evalDump = [&](const std::string& hostCfgText, const std::string& vpvCfgText) -> std::string {
				SettingsTestSupport::ScopedSplitConfigDir pair("vpv_f6_dump", hostCfgText, vpvCfgText);
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(pair.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"VideoProcessorLibplaceboSettingsDumpForTest must succeed");
				std::string dump(buf.data());
				dump.erase(std::remove(dump.begin(), dump.end(), '\r'), dump.end());
				return dump;
			};

			const std::string cleanDump = evalDump(billText, "[vpv]\npipeline_original_pathway: off\n");
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(cleanDump, "pipelineOriginalPathway"));
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(cleanDump, "pipelineEntranceOnce"));
			Assert::IsTrue(SettingsTestSupport::DescribeValue(cleanDump, "pipelineSettingsProblems").empty());

			// Negative control: explicit Original pathway yields pipelineOriginalPathway=1 and pipelineEntranceOnce=0.
			const std::string explicitOrigDump = evalDump(billText, "[vpv]\npipeline_original_pathway: on\n");
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(explicitOrigDump, "pipelineOriginalPathway"),
				L"negative control: explicit pipeline_original_pathway: on must yield 1");
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(explicitOrigDump, "pipelineEntranceOnce"),
				L"negative control: Original pathway must clear pipelineEntranceOnce=0");

			const std::string damagedDump = evalDump(billText, malformedVpv);
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(damagedDump, "pipelineOriginalPathway"),
				L"F6: damaged vpv.cfg MUST stay in VP-V (never drop to Original)");
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(damagedDump, "pipelineEntranceOnce"),
				L"F6: damaged vpv.cfg must match VP-V default pipelineEntranceOnce=1");
			const std::string problems = SettingsTestSupport::DescribeValue(damagedDump, "pipelineSettingsProblems");
			Assert::IsTrue(problems.find("Line 2:") != std::string::npos, L"F6: problems must report Line 2:");
			Assert::IsTrue(problems.find("[text: " + badLine + "]") != std::string::npos,
				L"F6: problems must include exact bad line text");
			auto fpFn = reinterpret_cast<DumpExportFn>(GetProcAddress(dllMod, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			Assert::IsNotNull(fpFn, L"VideoProcessorLibplaceboSettingsFingerprintForTest export must exist");
			{
				SettingsTestSupport::ScopedSplitConfigDir samePair("vpv_f6_fp", billText, malformedVpv);
				std::vector<char> fp1(1u << 16, '\0'), fp2(1u << 16, '\0');
				const int n1 = fpFn(samePair.hostPath.c_str(), fp1.data(), static_cast<int>(fp1.size()));
				const int n2 = fpFn(samePair.hostPath.c_str(), fp2.data(), static_cast<int>(fp2.size()));
				Assert::IsTrue(n1 > 0 && n2 > 0, L"fingerprint export must succeed on damaged vpv.cfg");
				Assert::AreEqual(std::string(fp1.data()), std::string(fp2.data()),
					L"F6: repeated evaluations of the same damaged vpv.cfg must produce identical fingerprints (zero restart loop)");
			}

			const std::string dupDump = evalDump(billText, dupVpv);
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dupDump, "pipelineOriginalPathway"),
				L"F6: duplicate-key vpv.cfg MUST stay in VP-V");
			Assert::IsTrue(SettingsTestSupport::DescribeValue(dupDump, "pipelineSettingsProblems")
				.find("Line 3:") != std::string::npos);

			// Structural wiring verification for EXE/host F6 & F71 sites (RED on 3891ced8c).
			const std::string hostSrc = ReadRepoNormalized("src/VP-V/host/LvrHostSettingsAndPathway.cpp");
			Assert::IsFalse(hostSrc.empty());
			const std::string onLoaded = SliceFunction(hostSrc, "void VpvHostAccess::OnSettingsLoaded(", "\nvoid VpvHostAccess::");
			const size_t sidecarPos = onLoaded.find("LoadAndValidateSidecar(");
			Assert::IsTrue(sidecarPos != std::string::npos, L"OnSettingsLoaded must call LoadAndValidateSidecar");
			const std::string onLoadedSidecar = onLoaded.substr(sidecarPos);
			Assert::IsTrue(onLoadedSidecar.find("ext.pipelineOriginalPathway = false;") != std::string::npos,
				L"F6: OnSettingsLoaded must stay in VP-V on damaged vpv.cfg");
			Assert::IsTrue(onLoadedSidecar.find("ext.pipelineOriginalPathway = true;") == std::string::npos,
				L"F6: OnSettingsLoaded must never flip to Original on damaged vpv.cfg");
			const std::string afterBuild = SliceFunction(hostSrc, "void VpvHostAccess::AfterBuild(", "\nvoid VpvHostAccess::");
			Assert::IsTrue(afterBuild.find("LoadAndValidateSidecar(") != std::string::npos,
				L"F6/M3: AfterBuild must validate sidecar via LoadAndValidateSidecar (which retains last accepted config internally)");
			const std::string loadAndValidate = SliceFunction(hostSrc, "bool LoadAndValidateSidecar(", "\n}\n\nnamespace VpvLvrHelpers");
			Assert::IsTrue(loadAndValidate.find("LoadLastAcceptedVpvConfigEntry(") != std::string::npos,
				L"F71: LoadAndValidateSidecar must load last accepted vpv.cfg entry when reload is rejected");
			const std::string onApply = SliceFunction(hostSrc, "void VpvHostAccess::OnApplyApplicationState(", "\nvoid VpvHostAccess::");
			Assert::IsTrue(onApply.find("StoreLastAcceptedVpvConfig(") != std::string::npos,
				L"F71: OnApplyApplicationState must snapshot last accepted vpv.cfg");
			Assert::IsTrue(onApply.find("LoadAndValidateSidecar(") != std::string::npos &&
				onApply.find("sourceRetainedOnError") != std::string::npos,
				L"F71: OnApplyApplicationState must reuse last accepted vpv.cfg via LoadAndValidateSidecar when reload is rejected");
			Assert::IsTrue(onApply.find("candidateVpv = s->publishedVpvSettings;") != std::string::npos,
				L"F6/F71: rejected apply must keep last accepted publishedVpvSettings");
			Assert::IsTrue(onApply.find("RendererExtension::SettingsPhase::PostLoad") != std::string::npos,
				L"F6: fail-closed candidate must run PostLoad to match restart fingerprint");
			const size_t applySidecarFailPos = onApply.find("candidateVpv = s->publishedVpvSettings;");
			Assert::IsTrue(onApply.substr(applySidecarFailPos).find("candidateVpv.pipelineOriginalPathway = true;") == std::string::npos,
				L"F6: rejected apply must never drop to Original");

			const std::string guiSrc = ReadRepoNormalized("src/VP-V/gui/VpvGuiHost.cpp");
			Assert::IsFalse(guiSrc.empty());
			const std::string syncDelay = SliceFunction(guiSrc, "static void SyncQueueDelayBudget(", "\n\tstatic ");
			Assert::IsTrue(syncDelay.find("dvTunnelOriginalPathway.store(true") == std::string::npos,
				L"F6: SyncQueueDelayBudget must not flip to Original on corrupt vpv.cfg");
			Assert::IsTrue(syncDelay.find("state.liveReload.Engaged() && state.hasLastAcceptedVpvConfig") != std::string::npos,
				L"F6/F71: SyncQueueDelayBudget must retain last accepted vpv.cfg when live reload is engaged");
			const std::string onInit = SliceFunction(guiSrc, "void VpvGuiHost::OnInitDialog(", "\nVpvGuiHost::CaptureFrameScope ");
			Assert::IsTrue(onInit.find("Vpv::RunningPathway::Store(false);") != std::string::npos,
				L"F6: startup corrupt vpv.cfg must stay in VP-V");
			Assert::IsTrue(onInit.find("hc.originalPathway = false;") != std::string::npos,
				L"F6: startup corrupt vpv.cfg must keep hc.originalPathway=false");
		}

		// P2a F2 & F5: OnOneSecondTimer waits for RENDERSTATE_RENDERING before syncing rule vars /
		// snapshots (no extra startup restart), and arms HandleRendererFailureFullscreen on transition
		// into RENDERSTATE_FAILED while preserving fullscreen intent.
		// Note: VpvGuiHost.cpp is EXE-only (not compiled into VideoProcessor-Test.dll).
		TEST_METHOD(P2a_StartupTimerWaitsForRenderingAndFailureTransitionArmsRetry)
		{
			const std::string guiSrc = ReadRepoNormalized("src/VP-V/gui/VpvGuiHost.cpp");
			Assert::IsFalse(guiSrc.empty());
			const std::string timerBody = SliceFunction(guiSrc, "static void OnOneSecondTimer(", "\n\tstatic void OnWindowDestroy(");
			Assert::IsFalse(timerBody.empty(), L"OnOneSecondTimer must exist in VpvGuiHost.cpp");

			// F2: startup must not sync rule vars or apply snapshot before RENDERSTATE_RENDERING.
			Assert::IsTrue(timerBody.find("dlg.m_rendererState == RendererState::RENDERSTATE_RENDERING") != std::string::npos,
				L"F2: OnOneSecondTimer must check RENDERSTATE_RENDERING");
			Assert::IsTrue(timerBody.find("if (!originalPath && rendererReady)") != std::string::npos,
				L"F2: SyncRuleVariablesToRenderer must be gated on rendererReady");
			Assert::IsTrue(timerBody.find("if (ruleVarsSynced && rendererReady && !dlg.m_wantToTerminate)") != std::string::npos,
				L"F2: ApplySnapshotToRenderer must be gated on rendererReady");

			// F5 + Batch 1b Re-Audit S1: OnOneSecondTimer drives renderer-failure retry and fullscreen
			// intent preservation through VpvGuiRetry::StepRendererFailureRetryTick and syncs state back.
			const size_t stepRetry = timerBody.find("VpvGuiRetry::StepRendererFailureRetryTick(ds, tickIn);");
			const size_t syncIntent = timerBody.find("state->lastFullscreenIntentBeforeFailure = ds.lastFullscreenIntentBeforeFailure;");
			Assert::IsTrue(stepRetry != std::string::npos,
				L"F5/S1: player must call VpvGuiRetry::StepRendererFailureRetryTick(ds, tickIn)");
			Assert::IsTrue(syncIntent != std::string::npos && stepRetry < syncIntent,
				L"F5/S1: player must sync state->lastFullscreenIntentBeforeFailure from ds after StepRendererFailureRetryTick");
		}

		// P3 F62, F78, F79 (Owner 2026-12-24 / Claude Fix Answers 1):
		//  - F62: RoutesCancelThroughClose is true on VP-V, suppressed on Original; crash safety,
		//    session-end, and forced exit stay active on BOTH.
		//  - F78: Absent key in vpv.cfg NEVER overrides Bill's VideoProcessor.cfg value on BOTH pathways.
		//  - F79: On Original, Bill's VideoProcessor.cfg values are used whether or not vpv.cfg exists;
		//    live switching works in BOTH directions (VP-V -> Original restores Bill; Original -> VP-V re-applies VP-V).
		TEST_METHOD(P3_F62_F78_F79_OriginalPathwayAndBidirectionalLiveSwitch)
		{
			// F62 runtime policy check (pure helper) + EXE wiring check.
			Assert::IsTrue(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDCANCEL));
			Assert::IsFalse(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDOK));

			const std::string guiSrc = ReadRepoNormalized("src/VP-V/gui/VpvGuiHost.cpp");
			const std::string dlgCfgSrc = ReadRepoNormalized("src/VP-V/gui/VpvDialogConfig.cpp");
			Assert::IsFalse(guiSrc.empty() || dlgCfgSrc.empty());

			const std::string subclassBody = SliceFunction(guiSrc, "static LRESULT CALLBACK SubclassProc(", "\n};");
			Assert::IsTrue(subclassBody.find("!Vpv::RunningPathway::Original() &&") != std::string::npos &&
				subclassBody.find("ApplicationShutdownPolicy::RoutesCancelThroughClose(cmd)") != std::string::npos,
				L"F62: SubclassProc must route IDCANCEL through close on VP-V only (not Original)");
			Assert::IsTrue(subclassBody.find("case WM_QUERYENDSESSION:") != std::string::npos &&
				subclassBody.find("case WM_ENDSESSION:") != std::string::npos,
				L"F62: session-end handlers must remain active on both pathways");

			// F78 real runtime hazard proof: Bill sets bounded_invalid_capture_recovery: false;
			// a vpv.cfg omitting that key defaults to true via BoundedInvalidCaptureRecoveryEnabled,
			// proving why VpvGuiHost must guard overrides with TryGetString.
			auto loadTempCfg = [](const char* name, const char* body) {
				VpvTestSupport::ScopedTempFile f(VpvTestSupport::UniqueTempPath(name, ".cfg"));
				{
					std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open());
					out << body;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(f.path, ConfigFile::ReadPolicy::Fresh));
				return cfg;
			};
			const ConfigFile billCfg = loadTempCfg("f78_bill", "[general]\nbounded_invalid_capture_recovery: false\n");
			const ConfigFile vpvAbsent = loadTempCfg("f78_vpv_absent", "[vpv]\npipeline_original_pathway: off\n");
			const ConfigFile vpvExplicitFalse = loadTempCfg("f78_vpv_false", "[general]\nbounded_invalid_capture_recovery: false\n");
			Assert::IsFalse(MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(billCfg),
				L"Bill's VideoProcessor.cfg has bounded_invalid_capture_recovery=false");
			Assert::IsTrue(MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(vpvAbsent),
				L"negative control: absent key defaults true and would clobber Bill without TryGetString guard");
			std::string rawKey;
			Assert::IsFalse(vpvAbsent.TryGetString("general", "bounded_invalid_capture_recovery", rawKey));
			Assert::IsTrue(vpvExplicitFalse.TryGetString("general", "bounded_invalid_capture_recovery", rawKey));
			Assert::IsFalse(MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(vpvExplicitFalse));

			// F79 real runtime pathway resolution & bidirectional live switch (VP-V -> Original -> VP-V).
			{
				RunningPathwayScope rpScope;
				PathwaySinkScope sinkScope;
				g_pathwaySinkCalls = 0;
				g_pathwaySinkHost = nullptr;
				g_pathwaySinkOriginal = false;
				Vpv::RunningPathway::SetHostPathwaySink(&RecordPathwaySink);

				const ConfigFile cfgVpv = loadTempCfg("f79_vpv", "[vpv]\npipeline_original_pathway: off\n");
				const ConfigFile cfgOrig = loadTempCfg("f79_orig", "[vpv]\npipeline_original_pathway: on\n");
				Assert::IsFalse(HdrInferenceChoice::FromConfig(cfgVpv).originalPathway);
				Assert::IsTrue(HdrInferenceChoice::FromConfig(cfgOrig).originalPathway);

				int fakeHost = 0;
				bool recognized = false;
				bool isOriginal = false;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
				Assert::IsFalse(Vpv::RunningPathway::Original());

				Assert::IsTrue(Vpv::RunningPathway::HandleSyncModuleCommand(
					"vp", "sync_running_pathway:original", false, &fakeHost, recognized, isOriginal));
				Assert::IsTrue(recognized && isOriginal && Vpv::RunningPathway::Original());
				Assert::AreEqual(1, g_pathwaySinkCalls);
				Assert::IsTrue(g_pathwaySinkHost == &fakeHost && g_pathwaySinkOriginal);

				Assert::IsTrue(Vpv::RunningPathway::HandleSyncModuleCommand(
					"vp", "sync_running_pathway:vpv", false, &fakeHost, recognized, isOriginal));
				Assert::IsTrue(recognized && !isOriginal && !Vpv::RunningPathway::Original());
				Assert::AreEqual(2, g_pathwaySinkCalls);
				Assert::IsTrue(g_pathwaySinkHost == &fakeHost && !g_pathwaySinkOriginal);
			}

			// F78/F79 EXE wiring verification: baseline capture, absent-key guards, Original ignores vpv.cfg,
			// and live bidirectional switching restores Bill (VP-V -> Original) & re-applies VP-V (Original -> VP-V).
			const std::string onInit = SliceFunction(guiSrc, "void VpvGuiHost::OnInitDialog(", "\nVpvGuiHost::CaptureFrameScope ");
			Assert::IsTrue(onInit.find("state->hasBillDialogDefaults = true;") != std::string::npos);
			Assert::IsTrue(onInit.find("state->billBoundedInvalidCaptureRecovery =") != std::string::npos);
			Assert::IsTrue(onInit.find("startupConfig.TryGetString(\"general\", \"bounded_invalid_capture_recovery\", rawBoundedRecovery)") != std::string::npos,
				L"F78: startup must only override Bill's bounded_invalid_capture_recovery when explicitly set in vpv.cfg");
			Assert::IsTrue(onInit.find("if (!hc.originalPathway && dlg.m_statsOverlayRequestedVisible)") != std::string::npos,
				L"F79: Original must not apply VP-V stats_overlay timer at startup");
			Assert::IsTrue(onInit.find("if (!hc.originalPathway)") != std::string::npos &&
				onInit.find("startupConfig.TryGetString(\"general\", \"use_frame_queue\", rawUseQueue)") != std::string::npos &&
				onInit.find("startupConfig.TryGetString(\"general\", \"queue_auto_reset\", rawAutoReset)") != std::string::npos,
				L"F78/F79: queue checkboxes must be gated on VP-V and explicit key presence");
			Assert::IsTrue(guiSrc.find("if (!prevOriginalPath && nextOriginalPath)") != std::string::npos &&
				guiSrc.find("else if (prevOriginalPath && !nextOriginalPath)") != std::string::npos &&
				guiSrc.find("Original pathway restored Bill DeckLink capture preferences") != std::string::npos,
				L"F79: live bidirectional switch must restore Bill's bounded recovery & DeckLink prefs and re-apply VP-V");

			const std::string loadStartup = SliceFunction(dlgCfgSrc, "void LoadStartupDialogSettings(", "\nbool StageDelta6RuntimeSettings(");
			Assert::IsTrue(loadStartup.find("if (!originalPathway)") != std::string::npos &&
				loadStartup.find("profileConfig.TryGetString(\"general\", \"stats_overlay\", rawStats)") != std::string::npos,
				L"F78/F79: LoadStartupDialogSettings must not overwrite Bill's stats_overlay on Original or when absent");

			const std::string publishBody = SliceFunction(dlgCfgSrc, "void PublishDelta6RuntimeSettings(", nullptr);
			Assert::IsTrue(publishBody.find("const bool switchedToOriginal = !prevOriginalPath && originalPath;") != std::string::npos &&
				publishBody.find("const bool switchedToVpv = prevOriginalPath && !originalPath;") != std::string::npos,
				L"F79: PublishDelta6RuntimeSettings must handle live switching in BOTH directions");
			Assert::IsTrue(publishBody.find("s.billStatsOverlayRequested") != std::string::npos &&
				publishBody.find("s.billUseFrameQueue") != std::string::npos &&
				publishBody.find("s.billQueueAutoReset") != std::string::npos,
				L"F79: switching VP-V -> Original must restore Bill's saved dialog baseline");
			Assert::IsTrue(publishBody.find("isKeyExplicit(\"stats_overlay\")") != std::string::npos &&
				publishBody.find("isKeyExplicit(\"use_frame_queue\")") != std::string::npos &&
				publishBody.find("isKeyExplicit(\"queue_auto_reset\")") != std::string::npos,
				L"F78: absent keys in vpv.cfg must never override Bill during live publish");
		}

		// M1 (F6) & S2: damaged vpv.cfg at start MUST stay in VP-V with standard delay budget
		// (never Store(true) / drop to Original), and a retained low-latency ConfigFile MUST
		// preserve lowLatencyPath == true instead of reverting to the standard queue.
		TEST_METHOD(Batch1b_M1_S2_DamagedVpvAtStartStaysVpvWithStandardDelayAndPreservesLowLatency)
		{
			RunningPathwayScope rpScope;

			const std::string billText = "[general]\nfullscreen: false\n";
			const std::string damagedVpv = "[vpv]\nbroken_line_no_separator\n";
			SettingsTestSupport::ScopedSplitConfigDir damagedPair("vpv_m1_damaged", billText, damagedVpv);

			auto hostCfg = std::make_shared<ConfigFile>();
			Assert::IsTrue(hostCfg->Load(damagedPair.hostPath, ConfigFile::ReadPolicy::Fresh));

			// LatchFromConfigurationFile must NOT latch Original on damaged vpv.cfg.
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			Assert::IsFalse(Vpv::RunningPathway::LatchFromConfigurationFile(damagedPair.hostPath),
				L"M1: LatchFromConfigurationFile must not pick Original on damaged vpv.cfg");
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"M1: RunningPathway::Original() must stay false after damaged vpv.cfg latch");

			UnifiedProfileRuntime::Snapshot snap;
			snap.configuration = hostCfg;

			// ForSnapshot with no retained config: stays in VP-V with standard 200-250 ms delay budget.
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			const Vpv::ProfileQueueAdvice::SnapshotAdvice damagedAdvice =
				Vpv::ProfileQueueAdvice::ForSnapshot(snap);
			Assert::IsFalse(damagedAdvice.originalPathway,
				L"M1: ForSnapshot on damaged vpv.cfg must stay in VP-V (originalPathway == false)");
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"M1: ForSnapshot on damaged vpv.cfg must never Store(true) into RunningPathway");
			Assert::IsTrue(damagedAdvice.queue.hasTargetLatencyMs,
				L"M1: damaged vpv.cfg must apply standard VP-V delay budget");
			Assert::IsTrue(damagedAdvice.queue.latencyIsStandardDefault,
				L"M1: damaged vpv.cfg delay budget must be marked as standard default");
			Assert::AreEqual(Vpv::QueueDefaults::kStandardDelayMs, damagedAdvice.queue.targetLatencyMs,
				L"M1: damaged vpv.cfg must restore standard delay budget (DelayBudget default)");
			Assert::IsTrue(damagedAdvice.queue.targetLatencyMs >= 200 && damagedAdvice.queue.targetLatencyMs <= 250,
				L"M1: standard delay budget must be in 200-250 ms range");

			// BillQueueOnOriginal on damaged vpv.cfg must return false and stay in VP-V.
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			RendererProfileConfig::ResolvedQueue q;
			Vpv::ProfileQueueAdvice::QueueExtras extras;
			Assert::IsFalse(Vpv::ProfileQueueAdvice::BillQueueOnOriginal(hostCfg.get(), q, &extras),
				L"M1: BillQueueOnOriginal must return false on damaged vpv.cfg");
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"M1: BillQueueOnOriginal must not Store(true) on damaged vpv.cfg");

			// S2: with a retained low-latency ConfigFile, damaged disk vpv.cfg preserves lowLatencyPath == true.
			VpvTestSupport::ScopedTempFile llFile(VpvTestSupport::UniqueTempPath("vpv_s2_ll", ".cfg"));
			{
				std::ofstream out(llFile.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << "[vpv]\npipeline_original_pathway: off\n[queue]\nlow_latency_path: on\n";
			}
			ConfigFile retainedLowLatency;
			Assert::IsTrue(retainedLowLatency.Load(llFile.path, ConfigFile::ReadPolicy::Fresh));
			const Vpv::ProfileQueueAdvice::SnapshotAdvice s2Advice =
				Vpv::ProfileQueueAdvice::ForSnapshot(snap, nullptr, &retainedLowLatency, false);
			Assert::IsFalse(s2Advice.originalPathway,
				L"S2: retained low-latency VP-V config must stay in VP-V");
			Assert::IsTrue(s2Advice.queue.hasLowLatencyPath && s2Advice.queue.lowLatencyPath,
				L"S2: damaged disk vpv.cfg must preserve retained low_latency_path == true");
			Assert::IsFalse(s2Advice.queue.latencyIsStandardDefault,
				L"S2: retained low-latency profile must not revert to standard delay queue");

			// Negative control: explicit pipeline_original_pathway: on selects Original and drops delay to 0.
			SettingsTestSupport::ScopedSplitConfigDir origPair(
				"vpv_m1_orig_neg", billText, "[vpv]\npipeline_original_pathway: on\n");
			auto origHostCfg = std::make_shared<ConfigFile>();
			Assert::IsTrue(origHostCfg->Load(origPair.hostPath, ConfigFile::ReadPolicy::Fresh));
			UnifiedProfileRuntime::Snapshot origSnap;
			origSnap.configuration = origHostCfg;
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			const Vpv::ProfileQueueAdvice::SnapshotAdvice origAdvice =
				Vpv::ProfileQueueAdvice::ForSnapshot(origSnap);
			Assert::IsTrue(origAdvice.originalPathway && Vpv::RunningPathway::Original(),
				L"negative control: explicit pipeline_original_pathway: on must select Original");
			Assert::AreEqual(0, origAdvice.queue.targetLatencyMs,
				L"negative control: Original pathway must zero targetLatencyMs");
			Assert::IsFalse(origAdvice.queue.lowLatencyPath,
				L"negative control: Original pathway must clear lowLatencyPath");
			Assert::IsTrue(Vpv::ProfileQueueAdvice::BillQueueOnOriginal(origHostCfg.get(), q, &extras),
				L"negative control: BillQueueOnOriginal must return true on explicit Original");
		}

		// M2 (F71) & M3: unknown key passes runtime validation with a warning, bad value is refused
		// before accepting/storing, and last accepted VP-V config survives repeated renderer loads/rebuilds
		// on the same config path inside the real VideoProcessorVPRenderer.dll.
		TEST_METHOD(Batch1b_M2_M3_BadValueRefusedUnknownKeyWarnsAndLastGoodSurvivesRendererRebuild)
		{
			auto loadTempCfg = [](const char* name, const char* body) {
				VpvTestSupport::ScopedTempFile f(VpvTestSupport::UniqueTempPath(name, ".cfg"));
				{
					std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open());
					out << body;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(f.path, ConfigFile::ReadPolicy::Fresh));
				return cfg;
			};

			// Direct runtime validator contract: unknown key passes with warning-only issue; bad value fails with non-warning error issue.
			{
				const ConfigFile unknownKeyCfg = loadTempCfg(
					"m2_unknown", "[vpv]\nfuture_unknown_key_b1b: on\n");
				ConfigFile cleaned;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				Assert::IsTrue(
					Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(unknownKeyCfg, cleaned, issues),
					L"M2: unknown key must pass runtime validation (ignored with warning)");
				Assert::IsFalse(issues.empty(), L"M2: unknown key must emit a warning issue");
				for (size_t i = 0; i < issues.size(); ++i)
					Assert::IsTrue(issues[i].isWarningOnly, L"M2: unknown key must emit warning-only issues");
			}
			{
				const ConfigFile badValueCfg = loadTempCfg(
					"m2_badval", "[vpv]\ndither_need: totally_bad_value\n");
				ConfigFile cleaned;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				Assert::IsFalse(
					Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(badValueCfg, cleaned, issues),
					L"M2: bad value must be refused by runtime validation");
				Assert::IsFalse(issues.empty(), L"M2: bad value must populate runtime issue list");
				bool hasNonWarningError = false;
				for (size_t i = 0; i < issues.size(); ++i)
				{
					if (!issues[i].isWarningOnly)
						hasNonWarningError = true;
				}
				Assert::IsTrue(hasNonWarningError, L"M2: bad value must emit at least one non-warning error issue");
			}

			// Real VideoProcessorVPRenderer.dll test on the SAME config path across repeated calls
			// (each call builds fresh renderer staging state against the process-wide path-keyed store).
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE dllMod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			Assert::IsNotNull(dllMod, L"LoadLibraryExA VideoProcessorVPRenderer.dll");
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dllMod };
			using DumpExportFn = int(__cdecl*)(const char*, char*, int);
			auto dumpFn = reinterpret_cast<DumpExportFn>(GetProcAddress(dllMod, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");

			const std::string billText = "[general]\nfullscreen: false\n";
			const std::string goodVpv =
				"[vpv]\npipeline_original_pathway: off\noutput_segments_merged: on\ndither_need: auto\n";
			const std::string badVpv =
				"[vpv]\npipeline_original_pathway: on\noutput_segments_merged: off\ndither_need: bogus_bad_value\n";
			const std::string validOrigVpv =
				"[vpv]\npipeline_original_pathway: on\noutput_segments_merged: off\ndither_need: off\n";

			SettingsTestSupport::ScopedSplitConfigDir pair("vpv_m2_m3_rebuild", billText, goodVpv);
			auto evalSamePath = [&]() -> std::string {
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(pair.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"VideoProcessorLibplaceboSettingsDumpForTest must succeed");
				std::string dump(buf.data());
				dump.erase(std::remove(dump.begin(), dump.end(), '\r'), dump.end());
				return dump;
			};
			auto writeVpv = [&](const std::string& text) {
				std::ofstream out(pair.vpvPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << text;
			};

			// 1. Accept and store good VP-V config.
			const std::string goodDump = evalSamePath();
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(goodDump, "pipelineOriginalPathway"));
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(goodDump, "outputSegmentsMerged"));
			Assert::AreEqual(std::string("auto"), SettingsTestSupport::DescribeValue(goodDump, "ditherNeed"));
			Assert::IsTrue(SettingsTestSupport::DescribeValue(goodDump, "pipelineSettingsProblems").empty());

			// 2. Overwrite same path with bad value (and flipped pathway/merged): refused, last good retained, problem logged.
			writeVpv(badVpv);
			const std::string badDump1 = evalSamePath();
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(badDump1, "pipelineOriginalPathway"),
				L"M2/M3: bad-value vpv.cfg must stay in VP-V (never flip to Original)");
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(badDump1, "outputSegmentsMerged"),
				L"M2/M3: last accepted output_segments_merged=on must be retained when bad file is refused");
			Assert::AreEqual(std::string("auto"), SettingsTestSupport::DescribeValue(badDump1, "ditherNeed"),
				L"M2/M3: last accepted dither_need=auto must be retained when bad file is refused");
			const std::string problems1 = SettingsTestSupport::DescribeValue(badDump1, "pipelineSettingsProblems");
			Assert::IsFalse(problems1.empty(), L"M2: refused bad-value vpv.cfg must record pipelineSettingsProblems");
			Assert::IsTrue(problems1.find("dither_need") != std::string::npos,
				L"M2: pipelineSettingsProblems must identify offending key dither_need");

			// 3. Second simulated renderer rebuild on same path still retains last accepted VP-V config.
			const std::string badDump2 = evalSamePath();
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(badDump2, "pipelineOriginalPathway"),
				L"M3: last accepted VP-V pathway must survive repeated renderer rebuild");
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(badDump2, "outputSegmentsMerged"),
				L"M3: last accepted output_segments_merged=on must survive repeated renderer rebuild");
			Assert::AreEqual(std::string("auto"), SettingsTestSupport::DescribeValue(badDump2, "ditherNeed"),
				L"M3: last accepted dither_need=auto must survive repeated renderer rebuild");

			// 4. Negative control: replacing with a VALID Original config takes effect (cache is not stuck).
			writeVpv(validOrigVpv);
			const std::string origDump = evalSamePath();
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(origDump, "pipelineOriginalPathway"),
				L"negative control: valid pipeline_original_pathway: on must be accepted");
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(origDump, "outputSegmentsMerged"),
				L"negative control: valid output_segments_merged=off must replace retained setting");
			Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(origDump, "ditherNeed"),
				L"negative control: valid dither_need=off must replace retained setting");
		}

		// M4 (F5), M5 (F5), S1: pure zero-MFC retry decision state machine proofs:
		//  - M4: fullscreen wish saved before failure sets restoreFullscreenCheck strictly on restart.
		//  - M5: Original pathway never arms/fires retry, and switching to Original clears pending retry.
		//  - S1: synchronous FAILED->FAILED resets observed state and steps 2, 5, 10, 30... s up to 10 attempts, then stops.
		TEST_METHOD(Batch1b_M4_M5_S1_RetryRestoresFullscreenGatesOriginalAndStepsBackoff)
		{
			// M4: fullscreen restore on retry.
			{
				VpvGuiRetry::RetryDecisionState st;
				VpvGuiRetry::RetryTickInput in;
				in.originalPathway = false;
				in.currentFullscreenChecked = true;
				in.rendererPresent = true;
				in.rendererRendering = true;
				in.rendererFailed = false;
				in.captureReady = true;
				in.nowTick = 1000;
				const auto warm = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsFalse(warm.failureHandled || warm.poll.triggerRestart);
				Assert::IsTrue(st.lastFullscreenIntentBeforeFailure);

				in.rendererPresent = false;
				in.rendererRendering = false;
				in.rendererFailed = true;
				in.currentFullscreenChecked = false; // cleared when failure occurred
				in.nowTick = 1100;
				const auto failed = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsTrue(failed.failureHandled);
				Assert::IsTrue(failed.failure.action == VpvGuiRetry::FailureEventAction::ScheduleRetry);
				Assert::AreEqual(2000u, failed.failure.delayMs);
				Assert::IsFalse(failed.poll.triggerRestart);

				in.nowTick = 3100;
				const auto restart = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsTrue(restart.poll.triggerRestart, L"M4: retry must fire once backoff expires");
				Assert::IsTrue(restart.poll.restoreFullscreenCheck,
					L"M4: retry must restore saved fullscreen checkbox before restart");
			}

			// M5: Original pathway never retries, and switching to Original clears any pending retry.
			{
				VpvGuiRetry::RetryDecisionState st;
				VpvGuiRetry::RetryTickInput in;
				in.originalPathway = true;
				in.currentFullscreenChecked = true;
				in.rendererPresent = false;
				in.rendererFailed = true;
				in.captureReady = true;
				in.nowTick = 5000;
				const auto origFail = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsTrue(origFail.poll.clearRetryForOriginal);
				Assert::IsFalse(origFail.poll.triggerRestart);
				Assert::AreEqual<uint64_t>(0, st.nextRetryTick);
				Assert::AreEqual<uint32_t>(0, st.attemptsMade);

				// Arm a pending retry on VP-V, then switch to Original past the retry deadline.
				VpvGuiRetry::RetryDecisionState armed;
				VpvGuiRetry::RetryTickInput vpvIn;
				vpvIn.originalPathway = false;
				vpvIn.currentFullscreenChecked = true;
				vpvIn.rendererPresent = true;
				vpvIn.rendererRendering = true;
				vpvIn.rendererFailed = false;
				vpvIn.captureReady = true;
				vpvIn.nowTick = 1000;
				VpvGuiRetry::StepRendererFailureRetryTick(armed, vpvIn);

				vpvIn.rendererPresent = false;
				vpvIn.rendererRendering = false;
				vpvIn.rendererFailed = true;
				vpvIn.nowTick = 1100;
				const auto armRes = VpvGuiRetry::StepRendererFailureRetryTick(armed, vpvIn);
				Assert::IsTrue(armRes.failureHandled && armRes.failure.action == VpvGuiRetry::FailureEventAction::ScheduleRetry);
				Assert::IsTrue(armed.nextRetryTick > 0);

				vpvIn.originalPathway = true;
				vpvIn.nowTick = 99999;
				const auto cleared = VpvGuiRetry::StepRendererFailureRetryTick(armed, vpvIn);
				Assert::IsTrue(cleared.poll.clearRetryForOriginal,
					L"M5: switching to Original must clear pending retry");
				Assert::IsFalse(cleared.poll.triggerRestart,
					L"M5: switching to Original must not fire pending retry");
				Assert::AreEqual<uint64_t>(0, armed.nextRetryTick);
				Assert::AreEqual<uint32_t>(0, armed.attemptsMade);
				Assert::IsFalse(armed.fullscreenSuspendedByFailure);
				Assert::IsFalse(armed.lastFullscreenIntentBeforeFailure);
			}

			// S1: synchronous FAILED -> FAILED steps through full 2, 5, 10, 30... s backoff up to max 10 attempts, then stops.
			{
				const uint32_t expectedDelays[] = {
					2000u, 5000u, 10000u, 30000u, 30000u,
					30000u, 30000u, 30000u, 30000u, 30000u
				};
				Assert::AreEqual<size_t>(RendererFailureRetryMaxAttempts,
					sizeof(expectedDelays) / sizeof(expectedDelays[0]));

				VpvGuiRetry::RetryDecisionState st;
				VpvGuiRetry::RetryTickInput in;
				in.originalPathway = false;
				in.currentFullscreenChecked = true;
				in.rendererPresent = false;
				in.rendererRendering = false;
				in.rendererFailed = true;
				in.captureReady = true;

				uint64_t now = 1000;
				uint32_t restarts = 0;
				for (uint32_t i = 0; i < RendererFailureRetryMaxAttempts; ++i)
				{
					in.nowTick = now;
					const auto sched = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
					Assert::IsTrue(sched.failureHandled,
						L"S1: synchronous FAILED->FAILED must re-arm failure handling on next tick");
					Assert::IsTrue(sched.failure.action == VpvGuiRetry::FailureEventAction::ScheduleRetry);
					Assert::AreEqual(expectedDelays[i], sched.failure.delayMs,
						L"S1: backoff delay must follow 2, 5, 10, 30... s schedule");
					Assert::IsFalse(sched.poll.triggerRestart);

					now += sched.failure.delayMs;
					in.nowTick = now;
					const auto fire = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
					Assert::IsTrue(fire.poll.triggerRestart, L"S1: retry must fire after scheduled delay");
					Assert::IsTrue(fire.poll.resetObservedStateToUnknown,
						L"S1: firing retry must reset observed state for synchronous FAILED->FAILED");
					Assert::IsTrue(st.lastObservedState == VpvGuiRetry::ObservedRendererState::NonFailed);
					Assert::AreEqual(i + 1u, fire.poll.attemptNumber);
					++restarts;
				}
				Assert::AreEqual(RendererFailureRetryMaxAttempts, restarts);

				in.nowTick = now + 1;
				const auto capOnce = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsTrue(capOnce.failureHandled);
				Assert::IsTrue(capOnce.failure.action == VpvGuiRetry::FailureEventAction::RetryCapReachedLogOnce);
				Assert::IsFalse(capOnce.poll.triggerRestart);

				in.nowTick = now + 60000;
				const auto capAfter = VpvGuiRetry::StepRendererFailureRetryTick(st, in);
				Assert::IsFalse(capAfter.poll.triggerRestart);
				Assert::AreEqual<uint64_t>(0, st.nextRetryTick);
			}
		}

		// Batch 2B B9: verify live GUI shutdown chain wiring
		// (VpvGuiHost::Detail::OnWindowPostDestroy -> AppBootstrap::EvaluateDialogModalExit ->
		// VpvGui::WaitForShutdownWorkers -> Vpv::PluginGuard::ShutdownAttachedPlugins) AND
		// exercise CrashStateClean + real DLL PluginGuard::CheckAndAttach / ShutdownAttachedPlugins runtime.
		TEST_METHOD(Batch2b_B9_ShutdownWorkersAndPluginGuardTeardownContract)
		{
			// 1. ShutdownDeadline::CrashStateClean decision matrix used inside EvaluateDialogModalExit.
			Assert::IsTrue(ShutdownDeadline::CrashStateClean(false, false, false, true),
				L"B9: normal dialog exit (no fatal error, non-abort modalResult) must be clean");
			Assert::IsFalse(ShutdownDeadline::CrashStateClean(true, false, false, true),
				L"B9 negative control: fatalErrorRaised=true must keep crash state");
			Assert::IsFalse(ShutdownDeadline::CrashStateClean(false, true, false, true),
				L"B9 negative control: modalResult == -1 / IDABORT must keep crash state");
			Assert::IsFalse(ShutdownDeadline::CrashStateClean(false, false, true, true),
				L"B9 negative control: forced shutdown must keep crash state");
			Assert::IsFalse(ShutdownDeadline::CrashStateClean(false, false, false, false),
				L"B9 negative control: dialogEnded=false must keep crash state");

			// 2. Real built VideoProcessorVPRenderer.dll runtime check of PluginGuard::CheckAndAttach
			//    followed by PluginGuard::ShutdownAttachedPlugins (and idempotent second call).
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE plugin = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard
			{
				HMODULE m;
				~DllGuard() { if (m) FreeLibrary(m); }
			} dllGuard{ plugin };
			Assert::IsNotNull(plugin, L"B9: Build VideoProcessorVPRenderer.dll before this test");

			std::string attachReason;
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(plugin, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());
			Vpv::PluginGuard::ShutdownAttachedPlugins();
			Vpv::PluginGuard::ShutdownAttachedPlugins(); // idempotent second call must not fault

			// Re-attach cleanly so subsequent tests in the same process keep the DLL usable.
			attachReason.clear();
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(plugin, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());

			// 3. Verify the live GUI teardown chain has a real caller in VpvGuiHost.cpp (0 Bill edits).
			const std::string guiHostSrc = ReadRepoNormalized("src\\VP-V\\gui\\VpvGuiHost.cpp");
			const std::string bootstrapSrc = ReadRepoNormalized("src\\VP-V\\gui\\VpvAppBootstrap.cpp");
			const std::string shutdownSrc = ReadRepoNormalized("src\\VP-V\\gui\\VpvShutdownAndRetry.cpp");
			Assert::IsTrue(guiHostSrc.find("OnWindowPostDestroy(*dlg);") != std::string::npos &&
				guiHostSrc.find("AppBootstrap::EvaluateDialogModalExit(") != std::string::npos,
				L"B9: VpvGuiHost.cpp must wire OnWindowPostDestroy -> AppBootstrap::EvaluateDialogModalExit");
			Assert::IsTrue(bootstrapSrc.find("VpvGui::WaitForShutdownWorkers(*state,") != std::string::npos,
				L"B9: EvaluateDialogModalExit must call VpvGui::WaitForShutdownWorkers");
			Assert::IsTrue(shutdownSrc.find("Vpv::PluginGuard::ShutdownAttachedPlugins();") != std::string::npos,
				L"B9: WaitForShutdownWorkers must call Vpv::PluginGuard::ShutdownAttachedPlugins");
		}
	};
}
