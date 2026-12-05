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
#include <VP-V/modules/input/signal/DolbyVisionTunnelGate.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/gui/VpShortcuts.h>
#include <VP-V/gui/VpStatusAdapter.h>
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
	};
}
