// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V tests split out of Bill's LibplaceboPluginProxyTests.cpp by tools/m2/move_tests.py.
#include "pch.h"
#include "CppUnitTest.h"

#include "../VideoProcessor-Lib/vprenderer/LibplaceboPluginVideoRenderer.h"
#include "../VideoProcessor-Lib/AspectRatioOsd.h"
#include "../VideoProcessor-Lib/vprenderer/OptionalRendererLayout.h"

#include <type_traits>
#include <ColorSpace.h>
#include <ConfigFile.h>
#include <DisplayMode.h>
#include <EOTF.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrameEncoding.h>
#include <VideoState.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <VP-V/abi/VpvPluginApi.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/abi/VpBuildIdentity.h>
#include <VP-V/modules/control/renderer/VpvRenderer.h>
#include <VP-V/modules/control/diagnostics/RendererDiagnosticCodes.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <atomic>
#include <fstream>
#include <mutex>
#include <thread>
#include <chrono>

namespace
{
    std::mutex snapshotTestLogMutex;
    std::ofstream snapshotTestLog;
    std::atomic<unsigned> snapshotTestReads{0};
    std::atomic<unsigned> nativeP210Initializations{0};
    void __cdecl SnapshotTestLog(const char* message)
    {
        if (strstr(message, "native P210 (no CPU repack) upload")) ++nativeP210Initializations;
        if (strstr(message, "Configuration disk read:")) ++snapshotTestReads;
        std::lock_guard<std::mutex> guard(snapshotTestLogMutex);
        if (snapshotTestLog) snapshotTestLog << message << std::endl;
    }

    std::mutex g_factoryCaptureMutex;
    std::vector<std::string> g_factoryCaptureLines;

    void __cdecl FactoryCaptureLogSink(const char* message)
    {
        std::lock_guard<std::mutex> guard(g_factoryCaptureMutex);
        g_factoryCaptureLines.emplace_back(message ? message : "");
    }

    void ClearFactoryCaptureLines()
    {
        std::lock_guard<std::mutex> guard(g_factoryCaptureMutex);
        g_factoryCaptureLines.clear();
    }

    std::vector<std::string> SnapshotFactoryCaptureLines()
    {
        std::lock_guard<std::mutex> guard(g_factoryCaptureMutex);
        return g_factoryCaptureLines;
    }

    bool CaptureLinesContain(const std::vector<std::string>& lines, const char* needle)
    {
        for (const std::string& line : lines)
            if (line.find(needle) != std::string::npos)
                return true;
        return false;
    }
}



using namespace Microsoft::VisualStudio::CppUnitTestFramework;


namespace VideoProcessorTest
{
	TEST_CLASS(LibplaceboPluginProxyTestsVpv)
	{
	public:

		// Hunt 2 (2026-10-17, MEDIUM-1): the pairing rule the loader applies.
		TEST_METHOD(BuildIdentityPairingRefusesAnyMismatch)
		{
			const char* a = "0123456789abcdef0123456789abcdef";
			const char* b = "0123456789abcdef0123456789abcdee";
			std::string message = "stale";
			Assert::IsTrue(VpBuildIdentity::CheckPair(a, a, message));
			Assert::IsTrue(message.empty());
			Assert::IsFalse(VpBuildIdentity::CheckPair(a, b, message));
			// The refusal names both IDs and the fix.
			Assert::IsTrue(message.find(a) != std::string::npos);
			Assert::IsTrue(message.find(b) != std::string::npos);
			Assert::IsTrue(message.find("same build") != std::string::npos);
			Assert::IsTrue(message.find("VideoProcessorVPRenderer.dll") != std::string::npos);
			// An older DLL without the export, and malformed IDs, never pair; two equal
			// malformed IDs (e.g. a placeholder) do not either.
			Assert::IsFalse(VpBuildIdentity::CheckPair(a, nullptr, message));
			Assert::IsTrue(message.find("missing") != std::string::npos);
			Assert::IsFalse(VpBuildIdentity::CheckPair(nullptr, a, message));
			Assert::IsFalse(VpBuildIdentity::CheckPair("", "", message));
			Assert::IsFalse(VpBuildIdentity::CheckPair("unknown", "unknown", message));
			const char* upper = "0123456789ABCDEF0123456789ABCDEF";
			Assert::IsFalse(VpBuildIdentity::CheckPair(upper, upper, message));
			const char* longer = "0123456789abcdef0123456789abcdef0";
			Assert::IsFalse(VpBuildIdentity::CheckPair(longer, longer, message));
			const char* shorter = "0123456789abcdef0123456789abcde";
			Assert::IsFalse(VpBuildIdentity::CheckPair(shorter, shorter, message));
		}

		TEST_METHOD(HostBuildIdIsWellFormedAndEmbeddedAsOneMarker)
		{
			Assert::IsTrue(VpBuildIdentity::IsWellFormed(VpBuildIdentity::Id()));
			// The packaging scan relies on "VP-BUILD-ID:" immediately preceding the ID.
			const char* id = VpBuildIdentity::Id();
			const size_t prefix = strlen(VpBuildIdentity::kMarkerPrefix);
			Assert::AreEqual(0, memcmp(id - prefix, VpBuildIdentity::kMarkerPrefix, prefix));
			Assert::IsNotNull(VpBuildIdentity::Commit());
		}

		// The built renderer DLL exports the same build ID as this binary (both link
		// the VideoProcessor-Lib of one build). Loading the DLL needs no GPU.
		TEST_METHOD(RendererDllExportsTheHostBuildId)
		{
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			for (const bool beta : { false, true })
			{
				const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
					std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
				HMODULE plugin = LoadLibraryExW(pluginPath.c_str(), nullptr,
					LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ plugin };
				Assert::IsNotNull(plugin, L"Build the Release renderer DLLs before this test");
				const auto getBuildId = reinterpret_cast<VideoProcessorLibplaceboGetBuildIdFn>(
					GetProcAddress(plugin, VP_LIBPLACEBO_BUILD_ID_EXPORT));
				const auto version = reinterpret_cast<VideoProcessorLibplaceboGetApiVersionFn>(
					GetProcAddress(plugin, VP_LIBPLACEBO_VERSION_EXPORT));
				const std::string pluginId = getBuildId && getBuildId() ? getBuildId() : "";
				const uint32_t apiVersion = version ? version() : 0;
				dllGuard.m = nullptr;
				FreeLibrary(plugin);
				Assert::IsTrue(getBuildId != nullptr, L"renderer DLL lacks the build-ID export");
				Assert::AreEqual(VP_LIBPLACEBO_PLUGIN_API_VERSION, apiVersion);
				std::string message;
				Assert::IsTrue(VpBuildIdentity::CheckPair(VpBuildIdentity::Id(), pluginId.c_str(), message),
					std::wstring(message.begin(), message.end()).c_str());
			}
		}

		// P8A-03 (06-#12 / 06-#13): Real runtime QueryExtension & plugin ABI check against the built
		// VideoProcessorVPRenderer.dll (AttachGate, CreateRenderer, C-export QueryExtension, BindProxy/UnbindProxy, DestroyRenderer) with negative controls.
		TEST_METHOD(ProxyForwardsQueryExtensionAndNothingElseOfVpv)
		{
			static_assert(std::is_same_v<
				Vpv::VpvQueryExtensionFn,
				void* (__cdecl*)(const IVideoRenderer*, const char*)>,
				"VpvQueryExtensionFn must match VideoProcessorLibplaceboVpvQueryExtension C export signature");
			static_assert(std::is_same_v<
				decltype(&Vpv::IVpvStatus::WriteDiagnosticHistory),
				bool (Vpv::IVpvStatus::*)(VpDiagnosticHistorySink, void*, int64_t) const>,
				"IVpvStatus::WriteDiagnosticHistory signature mismatch");

			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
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

			using GetAbiFn = uint32_t(__cdecl*)();
			using AttachFn = bool(__cdecl*)(uint32_t);
			const auto getAbi = reinterpret_cast<GetAbiFn>(GetProcAddress(plugin, Vpv::kVpvAbiExport));
			const auto attach = reinterpret_cast<AttachFn>(GetProcAddress(plugin, Vpv::kVpvAttachExport));
			const auto queryExport = reinterpret_cast<Vpv::VpvQueryExtensionFn>(
				GetProcAddress(plugin, Vpv::kVpvQueryExtensionExport));
			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			Assert::IsNotNull(getAbi, L"plugin must export VpvAbi");
			Assert::IsNotNull(attach, L"plugin must export VpvAttach");
			Assert::IsNotNull(queryExport, L"plugin must export VpvQueryExtension");
			Assert::IsNotNull(createFn, L"plugin must export CreateRenderer");
			Assert::IsNotNull(destroyFn, L"plugin must export DestroyRenderer");
			Assert::AreEqual(Vpv::kVpvExtensionAbi, getAbi());

			// Negative control: wrong ABI version must be refused by AttachGate.
			Assert::IsFalse(attach(Vpv::kVpvExtensionAbi + 999u), L"negative control: mismatched ABI must be refused");
			Assert::IsTrue(attach(Vpv::kVpvExtensionAbi), L"matching ABI must attach cleanly");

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
			Assert::IsNotNull(renderer, L"real VideoProcessorVPRenderer instance must construct after attach");

			// Positive controls: all 7 VP-V extension interfaces resolve cleanly through direct-DLL Vpv::Query.
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(renderer), L"IVpvStatus must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvModules>(renderer), L"IVpvModules must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvLed>(renderer), L"IVpvLed must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvIntent>(renderer), L"IVpvIntent must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvCalibration>(renderer), L"IVpvCalibration must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvTimedFileFrames>(renderer), L"IVpvTimedFileFrames must resolve on real plugin renderer");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvPresentationCtl>(renderer), L"IVpvPresentationCtl must resolve on real plugin renderer");

			// Proxy binding positive + negative controls (mirrors LibplaceboPluginVideoRenderer ctor/dtor).
			struct DummyProxy final : IVideoRenderer
			{
				size_t GetConvertedQueueSize() override { return 0; }
				bool OnVideoState(VideoStateComPtr&) override { return true; }
				void OnVideoFrame(VideoFrame&) override {}
				HRESULT OnWindowsEvent(LONG_PTR, LONG_PTR) override { return S_OK; }
				void Build() override {}
				void Start() override {}
				void Stop() override {}
				void Reset() override {}
				void OnSize() override {}
				void OnPaint() override {}
				void SetFrameQueueMaxSize(size_t) override {}
				void SetSceneAwareTimingCorrection(bool) override {}
				size_t GetFrameQueueSize() override { return 0; }
				double EntryLatencyMs() const override { return 0; }
				double ExitLatencyMs() const override { return 0; }
				uint64_t DroppedFrameCount() const override { return 0; }
			} proxy;
			Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(&proxy), L"negative control: unbound proxy returns nullptr");
			struct ScopedProxyRegistration
			{
				const IVideoRenderer* p = nullptr;
				~ScopedProxyRegistration() noexcept
				{
					if (p)
						Vpv::PluginGuard::UnbindProxy(p);
				}
			} proxyReg{ &proxy };
			Vpv::PluginGuard::BindProxy(&proxy, renderer, plugin);
			Assert::IsTrue(Vpv::Query<Vpv::IVpvStatus>(&proxy) == Vpv::Query<Vpv::IVpvStatus>(renderer),
				L"bound proxy forwards IVpvStatus to the real DLL renderer");
			Assert::IsTrue(Vpv::Query<Vpv::IVpvModules>(&proxy) == Vpv::Query<Vpv::IVpvModules>(renderer),
				L"bound proxy forwards IVpvModules to the real DLL renderer");
			Vpv::PluginGuard::UnbindProxy(&proxy);
			proxyReg.p = nullptr;
			Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(&proxy), L"negative control: unbound proxy after UnbindProxy returns nullptr");

			// Negative controls: unknown IID and null IID must return nullptr safely.
			Assert::IsNull(Vpv::QueryExtension(renderer, "vpv.nonexistent.v0"), L"negative control: unknown IID returns nullptr");
			Assert::IsNull(Vpv::QueryExtension(renderer, nullptr), L"negative control: null IID returns nullptr");
			Assert::IsNull(queryExport(renderer, "vpv.nonexistent.v0"), L"negative control: C export unknown IID returns nullptr");
			Assert::IsNull(queryExport(renderer, nullptr), L"negative control: C export null IID returns nullptr");
		}

		// P8A-03 (06-#12): Real production Vpv::RendererAbiBridgeT forwarding over a host IVideoRenderer
		// through Vpv::Query and VpvCalls (zero toy ForwardingProxy tautology).
		TEST_METHOD(QueryExtensionRuntimeForwardingOverFakeInnerRenderer)
		{
			struct RealBridgeHost final : public IVideoRenderer
			{
				size_t GetConvertedQueueSize() override { return 0; }
				bool OnVideoState(VideoStateComPtr&) override { return true; }
				void OnVideoFrame(VideoFrame&) override {}
				HRESULT OnWindowsEvent(LONG_PTR, LONG_PTR) override { return S_OK; }
				void Build() override {}
				void Start() override {}
				void Stop() override {}
				void Reset() override {}
				void OnSize() override {}
				void OnPaint() override {}
				void SetFrameQueueMaxSize(size_t) override {}
				void SetSceneAwareTimingCorrection(bool) override {}
				size_t GetFrameQueueSize() override { return 0; }
				double EntryLatencyMs() const override { return 0; }
				double ExitLatencyMs() const override { return 0; }
				uint64_t DroppedFrameCount() const override { return 0; }

				// Host methods bound by production Vpv::RendererAbiBridgeT<RealBridgeHost>:
				bool GetModuleStatus(const char* mod, CString& out) const
				{
					++moduleStatusCalls;
					if (!mod) return false;
					out = CString(mod) + TEXT(":ok");
					return true;
				}
				bool InvokeModuleCommand(const char* mod, const char* cmd, CString& reply)
				{
					++moduleCmdCalls;
					if (!mod || !cmd) return false;
					reply = CString(mod) + TEXT("/") + CString(cmd);
					return true;
				}
				bool GetDejudderStatus(CString& out) const { out = TEXT("dejudder-ok"); return true; }
				bool GetSourceResolutionStatus(CString&) const { return false; }
				bool GetFallbacksStatus(CString& out) const { out = TEXT("none"); return true; }
				bool GetLedDriveStatus(CString& out) const { out = TEXT("led-ok"); return true; }
				bool WriteDiagnosticHistory(VpDiagnosticHistorySink sink, void* ctx, int64_t refQpc) const
				{
					++diagCalls;
					lastQpc = refQpc;
					if (!sink) return false;
					const char row[] = "{\"src\":\"renderer\",\"ok\":true}\n";
					sink(ctx, row, sizeof(row) - 1);
					return true;
				}
				bool SuspendLedDriveForTest(CString& why) { ++ledSuspendCalls; why = TEXT("suspended"); return true; }
				void ResumeLedDriveAfterTest() { ++ledResumeCalls; }
				bool StopLedDriveForShutdown() { return true; }
				bool GetIntentStatus(IntentStatus&) const { return false; }
				bool GetContentIntentStatus(ContentIntentStatus&) const { return false; }
				void SetAmbientLux(double lux, bool valid, double nowSec) { lastLux = lux; lastLuxValid = valid; lastLuxNow = nowSec; }
				bool GetCalibrationOutput(Calibration::PatternOutputInfo&) const { return false; }
				bool SetCalibrationPattern(const Calibration::PatternRequest&, CString&) { return false; }
				bool SupportsTimedFileFrames() const { return true; }
				void OnTimedVideoFrame(VideoFrame&, const FileFrameTiming&) {}
				bool WaitForFileFrameSlot(uint32_t) { return true; }
				void CancelFileFrameWait() {}
				void SetQueueDelayBudget(int ms) { lastBudgetMs = ms; }
				void SetActivePictureLookaheadAutomatic(bool a) { lastLookaheadAuto = a; }
				bool ToggleDvCompareCapture(CString& st) { st = TEXT("dv-toggle"); return true; }

				std::unique_ptr<Vpv::RendererAbiBridge> bridge;
				int queries = 0;
				mutable int moduleStatusCalls = 0;
				int moduleCmdCalls = 0;
				mutable int diagCalls = 0;
				mutable int64_t lastQpc = 0;
				int ledSuspendCalls = 0;
				int ledResumeCalls = 0;
				double lastLux = -1.0;
				bool lastLuxValid = false;
				double lastLuxNow = 0.0;
				int lastBudgetMs = -1;
				bool lastLookaheadAuto = false;
				Vpv::ScopedExtensionProvider extensionProvider{ this, [this](const char* iid) -> void* {
					++queries;
					return bridge ? bridge->Query(iid) : nullptr;
				} };
			};

			RealBridgeHost host;
			host.bridge = std::make_unique<Vpv::RendererAbiBridgeT<RealBridgeHost>>(host);

			Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(&host), L"production bridge resolves IVpvStatus");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvModules>(&host), L"production bridge resolves IVpvModules");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvLed>(&host), L"production bridge resolves IVpvLed");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvIntent>(&host), L"production bridge resolves IVpvIntent");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvCalibration>(&host), L"production bridge resolves IVpvCalibration");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvTimedFileFrames>(&host), L"production bridge resolves IVpvTimedFileFrames");
			Assert::IsNotNull(Vpv::Query<Vpv::IVpvPresentationCtl>(&host), L"production bridge resolves IVpvPresentationCtl");
			Assert::AreEqual(7, host.queries, L"every query reached the host");

			CString dejudder;
			Assert::IsTrue(VpvCalls::GetDejudderStatus(&host, dejudder));
			Assert::AreEqual(std::wstring(L"dejudder-ok"), std::wstring(dejudder.GetString()));

			CString modStatus;
			Assert::IsTrue(VpvCalls::GetModuleStatus(&host, "skeleton", modStatus));
			Assert::AreEqual(std::wstring(L"skeleton:ok"), std::wstring(modStatus.GetString()));
			Assert::AreEqual(1, host.moduleStatusCalls);

			CString cmdReply;
			Assert::IsTrue(VpvCalls::InvokeModuleCommand(&host, "skeleton", "ping", cmdReply));
			Assert::AreEqual(std::wstring(L"skeleton/ping"), std::wstring(cmdReply.GetString()));
			Assert::AreEqual(1, host.moduleCmdCalls);

			VpvCalls::SetAmbientLux(&host, 42.5, true, 12.0);
			Assert::AreEqual(42.5, host.lastLux, 1e-12);
			Assert::IsTrue(host.lastLuxValid);

			std::string captured;
			auto sink = [](void* ctx, const char* data, size_t len) { static_cast<std::string*>(ctx)->append(data, len); };
			Assert::IsTrue(VpvCalls::WriteDiagnosticHistory(&host, sink, &captured, 123456));
			Assert::AreEqual(1, host.diagCalls);
			Assert::AreEqual(int64_t(123456), host.lastQpc);
			Assert::AreEqual(std::string("{\"src\":\"renderer\",\"ok\":true}\n"), captured);

			// Negative controls: unknown IID, null IID, null sink, null bridge, null renderer.
			Assert::IsNull(Vpv::QueryExtension(&host, "vpv.unknown.v99"), L"negative control: unknown IID returns nullptr");
			Assert::IsNull(Vpv::QueryExtension(&host, nullptr), L"negative control: null IID returns nullptr");
			Assert::IsFalse(VpvCalls::WriteDiagnosticHistory(&host, nullptr, &captured, 0), L"negative control: null sink guarded");
			Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(static_cast<IVideoRenderer*>(nullptr)), L"negative control: null renderer returns nullptr");
			host.bridge.reset();
			Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(&host), L"negative control: unbound bridge returns nullptr safely");
			Assert::IsFalse(VpvCalls::WriteDiagnosticHistory(&host, sink, &captured, 0));
		}

		// What LibplaceboVideoRenderer::WriteDiagnosticHistory sends across the plugin
		// boundary: JSONL rows tagged "renderer", in whole lines, through a C sink.
		TEST_METHOD(RendererDiagnosticHistoryReachesCSinkAsTaggedRows)
		{
			struct Collected
			{
				std::string text;
				size_t chunks = 0;
				bool wholeLines = true;
			};
			struct Sink
			{
				static void __cdecl Append(void* context, const char* data, size_t length)
				{
					auto* collected = static_cast<Collected*>(context);
					++collected->chunks;
					if (length == 0 || data[length - 1] != '\n')
						collected->wholeLines = false;
					collected->text.append(data, length);
				}
			};
			auto recorder = std::make_unique<DiagnosticHistory::Recorder>();
			const int64_t reference = DiagnosticHistory::NowQpc();
			// A full frame ring (more than one 64 KB chunk), a hold and a decision.
			for (uint64_t i = 0; i < DiagnosticHistory::kFrameCapacity; ++i)
			{
				DiagnosticHistory::FrameRecord frame;
				frame.stage = DiagnosticHistory::StagePresented;
				frame.counter = i;
				frame.renderMs = 1.5f;
				recorder->RecordFrame(frame);
			}
			DiagnosticHistory::FrameRecord hold;
			hold.stage = DiagnosticHistory::StageRepeated;
			hold.holdReason = RendererDiagnostics::HoldRenderAheadGate;
			recorder->RecordFrame(hold);
			recorder->RecordDecision("ra-gate", "late frame", 0, 3, 4.0, 5.0);
			recorder->RecordLed("LPW1", "sent", 412, 1, 412.0);

			Collected collected;
			Assert::IsFalse(DiagnosticHistory::WriteJsonlToSink(*recorder, "renderer", reference,
				nullptr, &collected));
			Assert::IsTrue(DiagnosticHistory::WriteJsonlToSink(*recorder, "renderer", reference,
				&Sink::Append, &collected));
			Assert::IsTrue(collected.chunks > 1, L"a full frame ring spans several chunks");
			Assert::IsTrue(collected.wholeLines, L"every chunk ends on a line boundary");
			std::istringstream lines(collected.text);
			std::string line;
			size_t rows = 0, frames = 0;
			bool decision = false, led = false, holdRow = false;
			while (std::getline(lines, line))
			{
				++rows;
				Assert::AreEqual(size_t(0), line.find("{\"src\":\"renderer\",\"ring\":"));
				Assert::IsTrue(line.back() == '}');
				if (line.find("\"ring\":\"frame\"") != std::string::npos) ++frames;
				if (line.find("\"ring\":\"decision\"") != std::string::npos &&
					line.find("\"name\":\"ra-gate\"") != std::string::npos) decision = true;
				if (line.find("\"ring\":\"led\"") != std::string::npos &&
					line.find("\"a\":412") != std::string::npos) led = true;
				if (line.find("\"stage\":\"repeated\"") != std::string::npos &&
					line.find("\"hold\":31") != std::string::npos) holdRow = true;
			}
			Assert::AreEqual(size_t(DiagnosticHistory::kFrameCapacity), frames);
			Assert::IsTrue(decision && led && holdRow);
			Assert::AreEqual(frames + 2 + 5, rows);   // + decision, LED, 5 ring_meta rows
		}

		// The hold codes written into frame rows (RendererDiagnosticCodes.h).
		TEST_METHOD(DejudderHoldTextsMapToStableCodes)
		{
			using namespace RendererDiagnostics;
			Assert::AreEqual(uint32_t(HoldNoMotionEstimate), ClassifyDejudderHold("no motion estimate for this frame"));
			Assert::AreEqual(uint32_t(HoldVectorsInvalid), ClassifyDejudderHold("frame gap"));
			Assert::AreEqual(uint32_t(HoldCadenceRepeat), ClassifyDejudderHold("cadence repeat"));
			Assert::AreEqual(uint32_t(HoldComposedWithoutPicture), ClassifyDejudderHold("composed source without the cached picture"));
			Assert::AreEqual(uint32_t(HoldComposedSubtitle), ClassifyDejudderHold("composed source (subtitle moving)"));
			Assert::AreEqual(uint32_t(HoldTimingUnknown), ClassifyDejudderHold("timing not known: display rate"));
			Assert::AreEqual(uint32_t(HoldNoSwapchain), ClassifyDejudderHold("no present id"));
			Assert::AreEqual(uint32_t(HoldRenderAheadGate), ClassifyDejudderHold("render-ahead gate: hold (extras dropped)"));
			Assert::AreEqual(uint32_t(HoldRenderAheadDropped), ClassifyDejudderHold("render-ahead: extras dropped (gate or late)"));
			Assert::AreEqual(uint32_t(HoldRenderAheadPhase), ClassifyDejudderHold("render-ahead: every refresh after the frame's own is a hold (phase)"));
			Assert::AreEqual(uint32_t(HoldExtraFailed), ClassifyDejudderHold("no swapchain frame"));
			Assert::AreEqual(uint32_t(HoldExtraFailed), ClassifyDejudderHold("rendered warp failed"));
			Assert::AreEqual(uint32_t(HoldPlannerStop), ClassifyDejudderHold("past the next frame"));
			Assert::AreEqual(uint32_t(HoldNextFrameLate), ClassifyDejudderHold("the frame after extras showed a refresh late"));
			Assert::AreEqual(uint32_t(HoldOther), ClassifyDejudderHold("something new"));
			Assert::AreEqual(uint32_t(HoldOther), ClassifyDejudderHold(nullptr));
		}

		TEST_METHOD(PostStallTelemetrySuppressionHasExplicitProxyOverride)
		{
			// Hunt 2 LOW-1 / P8A-03: verify BOTH the explicit proxy override signature on
			// LibplaceboPluginVideoRenderer AND runtime execution on a real VideoProcessorVPRenderer instance.
			using ExpectedMethod = void (LibplaceboPluginVideoRenderer::*)(uint64_t);
			static_assert(std::is_same_v<
				decltype(&LibplaceboPluginVideoRenderer::SetPostStallResetTelemetrySuppressedUntil),
				ExpectedMethod>, "LibplaceboPluginVideoRenderer must override SetPostStallResetTelemetrySuppressedUntil");

			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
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
			IVideoRenderer* renderer = createFn(&cb, 2u, nullptr, nullptr, false, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, nullptr, nullptr);
			struct RendGuard {
				IVideoRenderer* r;
				VideoProcessorLibplaceboDestroyRendererFn fn;
				~RendGuard() { if (r && fn) fn(r); }
			} rendGuard{ renderer, destroyFn };
			Assert::IsNotNull(renderer);
			// Must dispatch cleanly across the virtual table on the real plugin renderer without throwing.
			renderer->SetPostStallResetTelemetrySuppressedUntil(123456ull);
			renderer->SetPostStallResetTelemetrySuppressedUntil(0ull);
			CString fallbacks;
			// Before Build(), m_impl is null so GetFallbacksStatus returns false cleanly (negative control).
			Assert::IsFalse(VpvCalls::GetFallbacksStatus(renderer, fallbacks),
				L"unbuilt plugin renderer reports false for GetFallbacksStatus cleanly");
		}

		// M2 P2: every former virtual is an interface method of the plugin's bridge with the same signature apart from
		// text (IVpvTextSink instead of CString&) and the iid map (src/VP-V/abi/README.md). The host reaches them only
		// through Vpv::Query (VpvHostCalls.h); a missing forwarder can no longer fall back to a default silently,
		// because there is nothing to forward but QueryExtension.
		TEST_METHOD(ExtensionInterfacesCarryTheFormerVirtualsSignatures)
		{
			// vpv.timed_file_frames.v1 (was ABI 37).
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvTimedFileFrames::Supports), bool (Vpv::IVpvTimedFileFrames::*)() const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvTimedFileFrames::OnTimedVideoFrame),
				void (Vpv::IVpvTimedFileFrames::*)(VideoFrame&, const FileFrameTiming&)>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvTimedFileFrames::WaitSlot), bool (Vpv::IVpvTimedFileFrames::*)(uint32_t)>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvTimedFileFrames::Cancel), void (Vpv::IVpvTimedFileFrames::*)()>));
			// vpv.intent.v1 (was ABI 38) and vpv.calibration.v1 (was ABI 39).
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvIntent::GetIntentStatus), bool (Vpv::IVpvIntent::*)(IntentStatus&) const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvIntent::GetContentIntentStatus), bool (Vpv::IVpvIntent::*)(ContentIntentStatus&) const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvIntent::SetAmbientLux), void (Vpv::IVpvIntent::*)(double, bool, double)>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvCalibration::GetOutput),
				bool (Vpv::IVpvCalibration::*)(Calibration::PatternOutputInfo&) const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvCalibration::SetPattern),
				bool (Vpv::IVpvCalibration::*)(const Calibration::PatternRequest&, Vpv::IVpvTextSink&)>));
			// vpv.presentation_ctl.v1 (was ABI 40, 42, 43).
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvPresentationCtl::SetActivePictureLookaheadAutomatic),
				void (Vpv::IVpvPresentationCtl::*)(bool)>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvPresentationCtl::SetQueueDelayBudget), void (Vpv::IVpvPresentationCtl::*)(int)>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvPresentationCtl::ToggleDvCompareCapture),
				bool (Vpv::IVpvPresentationCtl::*)(Vpv::IVpvTextSink&)>));
			// vpv.status.v1 (was ABI 25, 31, 41, 36) and vpv.modules.v1 (was ABI 44).
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvStatus::GetFallbacksStatus), bool (Vpv::IVpvStatus::*)(Vpv::IVpvTextSink&) const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvModules::Status), bool (Vpv::IVpvModules::*)(const char*, Vpv::IVpvTextSink&) const>));
			Assert::IsTrue((std::is_same_v<decltype(&Vpv::IVpvModules::Command),
				bool (Vpv::IVpvModules::*)(const char*, const char*, Vpv::IVpvTextSink&)>));
			// The ABI numbers: Bill's, and VP-V's own.
			Assert::AreEqual(static_cast<uint32_t>(34), VP_LIBPLACEBO_PLUGIN_API_VERSION);
			Assert::AreEqual(static_cast<uint32_t>(2), Vpv::kVpvExtensionAbi);
		}

		// Opus 5.5 seal-audit item M-1 regression:
		// 1. Factory failure (both callback == nullptr and real LibplaceboVideoRenderer constructor
		//    throw via IRendererCallback::OnRendererDetailString) returns nullptr AND delivers
		//    "libplacebo plugin factory failed:" to the host logSink BEFORE CreateSinkGuard
		//    clears the external sink (proving operator new -> ctor throw -> operator delete
		//    keeps the sink alive through catch).
		// 2. Startup identity log preserves Bill's exact commit=/branch=/dirty=/build= fields
		//    and appends VP-V's build identity.
		// 3. Negative controls: null logSink does not invoke any stale prior sink; valid
		//    multi-instance create/destroy keeps sink active for live r2 after r1 is destroyed
		//    and clears the sink cleanly once the last live renderer exits.
		TEST_METHOD(OpusM1PluginFactoryLogsFailureAndPreservesBillIdentityFormat)
		{
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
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

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			Assert::IsNotNull(createFn, L"plugin must export CreateRenderer");
			Assert::IsNotNull(destroyFn, L"plugin must export DestroyRenderer");

			auto verifyBillIdentityLine = [](const std::vector<std::string>& lines) {
				std::string identityLine;
				for (const std::string& line : lines)
				{
					if (line.find("VP build identity: module=renderer ") != std::string::npos)
					{
						identityLine = line;
						break;
					}
				}
				Assert::IsFalse(identityLine.empty(),
					L"M-1: factory must emit VP build identity: module=renderer log line to host sink");
				Assert::IsTrue(identityLine.find("commit=") != std::string::npos,
					L"M-1: startup identity log must preserve Bill's commit= field");
				Assert::IsTrue(identityLine.find("branch=") != std::string::npos,
					L"M-1: startup identity log must preserve Bill's branch= field");
				Assert::IsTrue(identityLine.find("dirty=") != std::string::npos,
					L"M-1: startup identity log must preserve Bill's dirty= field");
				Assert::IsTrue(identityLine.find("build=") != std::string::npos,
					L"M-1: startup identity log must preserve Bill's build= field");
			};
			auto verifyVpvIdentityLine = [](const std::vector<std::string>& lines) {
				std::string vpvLine;
				for (const std::string& line : lines)
				{
					if (line.find("VP-V renderer identity: ") != std::string::npos)
					{
						vpvLine = line;
						break;
					}
				}
				Assert::IsFalse(vpvLine.empty(),
					L"M-1: Vpv::CreateRenderer must emit VP-V renderer identity log line to host sink");
				Assert::IsTrue(vpvLine.find("vpv_commit=") != std::string::npos,
					L"M-1: VP-V identity log must include vpv_commit=");
				Assert::IsTrue(vpvLine.find(std::string("vpv_build_id=") + VpBuildIdentity::Id()) != std::string::npos,
					L"M-1: VP-V identity log must preserve VP-V build_id");
			};

			// 1a. Failing create (null callback): Bill's LibplaceboPluginExports.cpp rejects null callback
			//     before calling Vpv::CreateRenderer(*callback, ...), logging Bill's identity and rejection.
			ClearFactoryCaptureLines();
			IVideoRenderer* nullCbRenderer = createFn(
				nullptr, 1u, nullptr, nullptr, true, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", &FactoryCaptureLogSink);
			Assert::IsNull(nullCbRenderer, L"M-1: CreateRenderer with null callback must return nullptr");
			const std::vector<std::string> failLines = SnapshotFactoryCaptureLines();
			Assert::IsTrue(CaptureLinesContain(failLines, "libplacebo plugin factory rejected a null renderer callback"),
				L"M-1: host logSink must receive Bill's null-callback rejection line");
			verifyBillIdentityLine(failLines);

			// 1b. Real constructor-throw path: LibplaceboVideoRenderer ctor invokes OnRendererDetailString
			//     (LibplaceboVideoRenderer.cpp:22210), triggering Renderer::operator new -> ctor throw ->
			//     Renderer::operator delete -> CreateSinkGuard must keep sink alive through catch!
			struct ThrowingCallback final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override
				{
					throw std::runtime_error("injected-ctor-failure");
				}
			} throwingCb;
			ClearFactoryCaptureLines();
			IVideoRenderer* thrownRenderer = createFn(
				&throwingCb, 11u, nullptr, nullptr, false, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", &FactoryCaptureLogSink);
			Assert::IsNull(thrownRenderer,
				L"M-1: CreateRenderer must catch constructor throw and return nullptr");
			const std::vector<std::string> ctorThrowLines = SnapshotFactoryCaptureLines();
			Assert::IsTrue(CaptureLinesContain(ctorThrowLines,
				"libplacebo plugin factory failed: injected-ctor-failure"),
				L"M-1: CreateSinkGuard must keep host logSink alive across operator delete on ctor throw");
			verifyBillIdentityLine(ctorThrowLines);
			verifyVpvIdentityLine(ctorThrowLines);

			// 2. Negative control: calling with nullptr logSink after ctor-throw must not invoke stale sink.
			ClearFactoryCaptureLines();
			IVideoRenderer* noSinkRenderer = createFn(
				nullptr, 2u, nullptr, nullptr, true, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr);
			Assert::IsNull(noSinkRenderer, L"M-1 negative control: null callback with null sink returns nullptr");
			Assert::IsTrue(SnapshotFactoryCaptureLines().empty(),
				L"M-1 negative control: clearing external sink must prevent stale sink callbacks");

			// 3. Positive control + multi-instance sink-lifetime check (overlapping renderer lifetimes).
			struct NoopCallback final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override {}
			} cb;
			ClearFactoryCaptureLines();
			{
				struct RendGuard
				{
					IVideoRenderer* r;
					VideoProcessorLibplaceboDestroyRendererFn fn;
					~RendGuard() { if (r && fn) fn(r); }
				};
				IVideoRenderer* r1 = createFn(
					&cb, 3u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, nullptr, &FactoryCaptureLogSink);
				RendGuard guard1{ r1, destroyFn };
				IVideoRenderer* r2 = createFn(
					&cb, 4u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, nullptr, &FactoryCaptureLogSink);
				RendGuard guard2{ r2, destroyFn };
				Assert::IsNotNull(r1, L"M-1 positive control: valid callback constructs first renderer");
				Assert::IsNotNull(r2, L"M-1 positive control: valid callback constructs second renderer");
				const std::vector<std::string> okLines = SnapshotFactoryCaptureLines();
				Assert::IsFalse(CaptureLinesContain(okLines, "libplacebo plugin factory failed:"),
					L"M-1 positive control: successful create must not log factory failure");
				verifyBillIdentityLine(okLines);
				verifyVpvIdentityLine(okLines);
				// Destroy r1 while r2 is STILL alive, then trigger a CPU-safe log on r2 and assert
				// FactoryCaptureLogSink still receives it before r2 is destroyed.
				destroyFn(guard1.r);
				guard1.r = nullptr;
				ClearFactoryCaptureLines();
				r2->SetQueueFramePolicy(2u, 3u, true);
				const std::vector<std::string> liveR2Lines = SnapshotFactoryCaptureLines();
				Assert::IsTrue(CaptureLinesContain(liveR2Lines, "Alpha queue policy: target_frames=3"),
					L"M-1: host logSink must stay active for live r2 after r1 is destroyed");
			}

			// After all renderers have torn down, verify sink was cleanly cleared (null sink delivers nothing)
			// and subsequent failing creates (both null-callback and ctor-throw) still log cleanly to a fresh sink.
			ClearFactoryCaptureLines();
			Assert::IsNull(createFn(
				nullptr, 5u, nullptr, nullptr, true, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr));
			Assert::IsTrue(SnapshotFactoryCaptureLines().empty(),
				L"M-1: external logSink must be cleared after final live renderer teardown");

			ClearFactoryCaptureLines();
			Assert::IsNull(createFn(
				nullptr, 6u, nullptr, nullptr, true, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", &FactoryCaptureLogSink));
			Assert::IsTrue(CaptureLinesContain(SnapshotFactoryCaptureLines(),
				"libplacebo plugin factory rejected a null renderer callback"),
				L"M-1: null-callback rejection logging stays intact after live renderer teardown");

			ClearFactoryCaptureLines();
			Assert::IsNull(createFn(
				&throwingCb, 7u, nullptr, nullptr, false, 4u,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", &FactoryCaptureLogSink));
			const std::vector<std::string> postTeardownThrowLines = SnapshotFactoryCaptureLines();
			Assert::IsTrue(CaptureLinesContain(postTeardownThrowLines,
				"libplacebo plugin factory failed: injected-ctor-failure"),
				L"M-1: factory exception logging stays intact after live renderer teardown");
			verifyBillIdentityLine(postTeardownThrowLines);
			verifyVpvIdentityLine(postTeardownThrowLines);
		}

		// Opus 5.5 seal-audit item M-2 regression:
		// Verifies compile-time that Vpv::Renderer explicitly overrides
		// SetPostStallResetTelemetrySuppressedUntil(uint64_t) (distinct from base
		// LibplaceboVideoRenderer::SetPostStallResetTelemetrySuppressedUntil), and verifies
		// REAL observable runtime state (postStallResetTelemetrySuppressUntilTick after OnVideoState+Build)
		// across all 4 modes:
		//   (1) Unattached direct-DLL (!attachVpv) -> stays 0
		//   (2) Attached Original ([vpv] pipeline_original_pathway: on) -> stays 0
		//   (3) Attached Corrupt vpv.cfg (M-3 fail-closed + M-2) -> stays 0
		//   (4) Attached VP-V ([vpv] pipeline_original_pathway: off, positive/contrast control) ->
		//       updates to 222222 and advances monotonically to 333333.
		TEST_METHOD(OpusM2VpvRendererOverridesAndGatesPostStallTelemetrySuppression)
		{
			// Compile-time override proof (strict C++14, unevaluated decltype operand):
			// If Vpv::Renderer merely inherited LibplaceboVideoRenderer's method without overriding it,
			// decltype(&Vpv::Renderer::SetPostStallResetTelemetrySuppressedUntil) would have type
			// void (LibplaceboVideoRenderer::*)(uint64_t) and fail this static_assert.
			using ExpectedVpvMethod = void (Vpv::Renderer::*)(uint64_t);
			using ExpectedBaseMethod = void (LibplaceboVideoRenderer::*)(uint64_t);
			static_assert(std::is_same<
				decltype(&Vpv::Renderer::SetPostStallResetTelemetrySuppressedUntil),
				ExpectedVpvMethod>::value,
				"M-2: Vpv::Renderer must explicitly override SetPostStallResetTelemetrySuppressedUntil");
			static_assert(std::is_same<
				decltype(&LibplaceboVideoRenderer::SetPostStallResetTelemetrySuppressedUntil),
				ExpectedBaseMethod>::value,
				"M-2: LibplaceboVideoRenderer virtual signature must remain void(uint64_t)");
			static_assert(!std::is_same<ExpectedVpvMethod, ExpectedBaseMethod>::value,
				"M-2 negative control: derived override member-pointer type must differ from base");

			// Isolate a fresh copy of VideoProcessorVPRenderer.dll so we exercise BOTH the unattached
			// Original-locked branch and the attached Original / corrupt / VP-V branches hermetically on CPU.
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(false)) + L"\\" + OptionalRendererLayout::PluginFileName(false));
			const std::wstring pluginDir = pluginPath.substr(0, pluginPath.find_last_of(L"\\/"));
			wchar_t tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathW(MAX_PATH, tempDir) != 0, L"GetTempPathW failed");
			static std::atomic<uint64_t> sM2ProbeSeq{ 0 };
			const std::wstring probePath = std::wstring(tempDir) + L"vp-m2-poststall-probe-" +
				std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sM2ProbeSeq) + L".dll";

			struct ProbeGuard
			{
				HMODULE plugin = nullptr;
				DLL_DIRECTORY_COOKIE dirCookie = nullptr;
				std::wstring tempFile;
				~ProbeGuard()
				{
					if (plugin) FreeLibrary(plugin);
					if (dirCookie) RemoveDllDirectory(dirCookie);
					if (!tempFile.empty()) DeleteFileW(tempFile.c_str());
				}
			} guard;
			guard.tempFile = probePath;
			Assert::IsTrue(CopyFileW(pluginPath.c_str(), probePath.c_str(), FALSE) != FALSE,
				L"Build VideoProcessorVPRenderer.dll before this test (CopyFileW failed)");
			guard.dirCookie = AddDllDirectory(pluginDir.c_str());
			Assert::IsNotNull(guard.dirCookie, L"AddDllDirectory failed for renderer plugin directory");
			Assert::IsNull(GetModuleHandleW(probePath.c_str()),
				L"fresh M-2 probe DLL copy must not already be loaded");
			guard.plugin = LoadLibraryExW(probePath.c_str(), nullptr,
				LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(guard.plugin, L"LoadLibraryExW failed for M-2 probe DLL");

			using GetSuppressedUntilFn = uint64_t(__cdecl*)(const IVideoRenderer*);
			const auto attach = reinterpret_cast<Vpv::VpvAttachFn>(
				GetProcAddress(guard.plugin, Vpv::kVpvAttachExport));
			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(guard.plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(guard.plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			const auto getSuppressedUntil = reinterpret_cast<GetSuppressedUntilFn>(
				GetProcAddress(guard.plugin, "VideoProcessorLibplaceboGetPostStallTelemetrySuppressedUntilForTest"));
			Assert::IsNotNull(attach);
			Assert::IsNotNull(createFn);
			Assert::IsNotNull(destroyFn);
			Assert::IsTrue(getSuppressedUntil != nullptr,
				L"M-2: probe DLL must export VideoProcessorLibplaceboGetPostStallTelemetrySuppressedUntilForTest");
			Assert::AreEqual(0ull, getSuppressedUntil(nullptr),
				L"M-2: readback helper returns 0 for null renderer");

			struct NoopCallback final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override {}
			} cb;
			struct RendGuard
			{
				IVideoRenderer* r;
				VideoProcessorLibplaceboDestroyRendererFn fn;
				~RendGuard() { if (r && fn) fn(r); }
			};

			auto buildCpuState = [](IVideoRenderer* renderer) {
				VideoStateComPtr state = new VideoState();
				state->valid = true;
				state->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 60000, 1001);
				state->videoFrameEncoding = VideoFrameEncoding::V210;
				state->colorspace = ColorSpace::REC_709;
				state->eotf = EOTF::SDR;
				Assert::IsTrue(renderer->OnVideoState(state), L"M-2: CPU OnVideoState must accept valid SDR V210 state");
				// Build() allocates m_impl and executes VpvHostAccess::AfterBuild without starting D3D11/RenderLoop.
				renderer->Build();
			};

			const std::string billHost = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";

			// (1) Unattached direct-DLL renderer (!attachVpv): even with active vpv.cfg, stays Original-locked
			//     and blocks SetPostStallResetTelemetrySuppressedUntil (readback MUST remain 0).
			ClearFactoryCaptureLines();
			{
				SettingsTestSupport::ScopedSplitConfigDir unattachedCfg(
					"vp-m2-unattached", billHost, "[vpv]\npipeline_original_pathway: off\n");
				IVideoRenderer* unattached = createFn(
					&cb, 1u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, unattachedCfg.hostPath.c_str(), &FactoryCaptureLogSink);
				RendGuard rg{ unattached, destroyFn };
				Assert::IsNotNull(unattached, L"M-2: unattached renderer constructs on Original pathway");
				Assert::IsTrue(CaptureLinesContain(SnapshotFactoryCaptureLines(), "without VP-V extension attach"),
					L"M-2: unattached renderer must enter Original-locked mode");
				Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(unattached),
					L"M-2: unattached renderer must block VP-V extensions");
				buildCpuState(unattached);
				Assert::AreEqual(0ull, getSuppressedUntil(unattached),
					L"M-2 case 1: unattached readback starts at 0 after Build");
				unattached->SetPostStallResetTelemetrySuppressedUntil(987654ull);
				Assert::AreEqual(0ull, getSuppressedUntil(unattached),
					L"M-2 case 1: unattached direct-DLL renderer must suppress post-stall telemetry forwarding");
			}

			// Attach ABI for cases (2), (3), and (4).
			Assert::IsTrue(attach(Vpv::kVpvExtensionAbi), L"M-2: matching ABI attaches cleanly");

			// (2) Attached Original ([vpv] pipeline_original_pathway: on): readback MUST stay 0.
			{
				SettingsTestSupport::ScopedSplitConfigDir origCfg(
					"vp-m2-orig", billHost, "[vpv]\npipeline_original_pathway: on\n");
				ClearFactoryCaptureLines();
				IVideoRenderer* origRenderer = createFn(
					&cb, 2u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, origCfg.hostPath.c_str(), &FactoryCaptureLogSink);
				RendGuard rg{ origRenderer, destroyFn };
				Assert::IsNotNull(origRenderer, L"M-2: attached Original-pathway renderer constructs");
				Assert::IsFalse(CaptureLinesContain(SnapshotFactoryCaptureLines(), "without VP-V extension attach"),
					L"M-2: attached renderer must not log unattached lock");
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(origRenderer),
					L"M-2: attached renderer exposes VP-V extension interface");
				buildCpuState(origRenderer);
				Assert::AreEqual(0ull, getSuppressedUntil(origRenderer),
					L"M-2 case 2: attached Original readback starts at 0 after Build");
				origRenderer->SetPostStallResetTelemetrySuppressedUntil(111111ull);
				Assert::AreEqual(0ull, getSuppressedUntil(origRenderer),
					L"M-2 case 2: attached Original pathway must keep postStallResetTelemetrySuppressUntilTick == 0");
			}

			// (3) Attached Corrupt vpv.cfg (M1/F6, AUDIT-3-8-A §5 granted): damaged vpv.cfg stays on VP-V
			//     with defaults (readback advances to 333333); the Original case above stays 0.
			{
				SettingsTestSupport::ScopedSplitConfigDir corruptCfg(
					"vp-m2-corrupt", billHost,
					"[vpv]\npipeline_original_pathway: off\nstray_broken_line_without_separator\n");
				ClearFactoryCaptureLines();
				IVideoRenderer* corruptRenderer = createFn(
					&cb, 3u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, corruptCfg.hostPath.c_str(), &FactoryCaptureLogSink);
				RendGuard rg{ corruptRenderer, destroyFn };
				Assert::IsNotNull(corruptRenderer, L"M-2 case 3: attached renderer with corrupt vpv.cfg constructs");
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(corruptRenderer));
				buildCpuState(corruptRenderer);
				Assert::AreEqual(0ull, getSuppressedUntil(corruptRenderer),
					L"M-2 case 3: corrupt vpv.cfg readback starts at 0 after Build");
				corruptRenderer->SetPostStallResetTelemetrySuppressedUntil(333333ull);
				Assert::AreEqual(333333ull, getSuppressedUntil(corruptRenderer),
					L"M-2 case 3: corrupt vpv.cfg stays on VP-V with defaults and forwards readback 333333");
			}

			// (4) Attached VP-V ([vpv] pipeline_original_pathway: off — positive/contrast control):
			//     readback MUST update to 222222 and advance monotonically to 333333.
			{
				SettingsTestSupport::ScopedSplitConfigDir vpvCfg(
					"vp-m2-vpv", billHost, "[vpv]\npipeline_original_pathway: off\n");
				ClearFactoryCaptureLines();
				IVideoRenderer* vpvRenderer = createFn(
					&cb, 4u, nullptr, nullptr, false, 4u,
					VideoConversionOverride::VIDEOCONVERSION_NONE, vpvCfg.hostPath.c_str(), &FactoryCaptureLogSink);
				RendGuard rg{ vpvRenderer, destroyFn };
				Assert::IsNotNull(vpvRenderer, L"M-2 case 4 positive/contrast control: attached VP-V renderer constructs");
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(vpvRenderer));
				buildCpuState(vpvRenderer);
				Assert::AreEqual(0ull, getSuppressedUntil(vpvRenderer),
					L"M-2 case 4: attached VP-V readback starts at 0 after Build");
				vpvRenderer->SetPostStallResetTelemetrySuppressedUntil(222222ull);
				Assert::AreEqual(222222ull, getSuppressedUntil(vpvRenderer),
					L"M-2 case 4: attached VP-V renderer must forward SetPostStallResetTelemetrySuppressedUntil(222222)");
				vpvRenderer->SetPostStallResetTelemetrySuppressedUntil(333333ull);
				Assert::AreEqual(333333ull, getSuppressedUntil(vpvRenderer),
					L"M-2 case 4: attached VP-V renderer must advance suppression tick monotonically to 333333");
				vpvRenderer->SetPostStallResetTelemetrySuppressedUntil(100000ull);
				Assert::AreEqual(333333ull, getSuppressedUntil(vpvRenderer),
					L"M-2 case 4: monotonic-max must retain 333333 when given an earlier tick");
			}
		}

		TEST_METHOD(CheckAndAttachModuleLatchesFlavorRefusalUnloadsNonPluginAndClearsOnValidPlugin)
		{
			struct DllGuard
			{
				HMODULE m = nullptr;
				~DllGuard() { if (m) FreeLibrary(m); }
			};

			// 1. 3-argument CheckAndAttachModule on an extra kernel32.dll LoadLibraryW refcount:
			//    refuses missing build-ID export and latches IsRefused(beta) + LastRefusalReason(beta).
			for (const bool beta : { false, true })
			{
				DllGuard k32{ LoadLibraryW(L"kernel32.dll") };
				Assert::IsNotNull(k32.m);
				std::string reason;
				Assert::IsFalse(Vpv::PluginGuard::CheckAndAttachModule(k32.m, beta, reason));
				Assert::IsFalse(reason.empty());
				Assert::IsTrue(Vpv::PluginGuard::IsRefused(beta));
				Assert::AreEqual(reason, Vpv::PluginGuard::LastRefusalReason(beta));
			}

			// 2. 2-argument loader overload CheckAndAttachModule(HMODULE, pluginPath):
			//    unloads rejected DLL handle via FreeLibrary (verified via unmapped leaf system DLL refcount -> nullptr).
			const wchar_t* const leafCandidates[] = { L"lz32.dll", L"ksuser.dll", L"msimg32.dll", L"cabinet.dll" };
			const wchar_t* unmappedLeaf = nullptr;
			for (const wchar_t* cand : leafCandidates)
			{
				if (GetModuleHandleW(cand) == nullptr)
				{
					unmappedLeaf = cand;
					break;
				}
			}
			Assert::IsNotNull(unmappedLeaf, L"Expected at least one unmapped leaf system DLL for FreeLibrary unload verification");

			for (const bool beta : { false, true })
			{
				Assert::IsNull(GetModuleHandleW(unmappedLeaf));
				HMODULE leafHandle = LoadLibraryW(unmappedLeaf);
				Assert::IsNotNull(leafHandle);
				Assert::IsTrue(GetModuleHandleW(unmappedLeaf) == leafHandle);

				const wchar_t* const fakePluginPath = beta
					? L"C:\\vp-nonplugin\\vprenderer-beta\\VideoProcessorVPRenderer.dll"
					: L"C:\\vp-nonplugin\\vprenderer\\VideoProcessorVPRenderer.dll";
				const bool attached = Vpv::PluginGuard::CheckAndAttachModule(leafHandle, fakePluginPath);
				// If CheckAndAttachModule failed to call FreeLibrary on refusal, ensure no leak before asserting.
				const bool unloadedByGuard = (GetModuleHandleW(unmappedLeaf) == nullptr);
				if (!unloadedByGuard)
					FreeLibrary(leafHandle);

				Assert::IsFalse(attached, L"Non-plugin DLL must be refused by CheckAndAttachModule");
				Assert::IsTrue(unloadedByGuard, L"CheckAndAttachModule(module, path) must unload refused DLL via FreeLibrary");
				Assert::IsTrue(Vpv::PluginGuard::IsRefused(beta));
				Assert::IsFalse(Vpv::PluginGuard::LastRefusalReason(beta).empty());
			}

			// 3. Opposing positive control: real VideoProcessorVPRenderer.dll (stable and beta) attaches cleanly
			//    and clears IsRefused(beta) -> false and LastRefusalReason(beta) -> empty.
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SnapshotTestLog), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));

			for (const bool beta : { false, true })
			{
				const std::wstring realPluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
					std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
				DllGuard realPlugin{ LoadLibraryExW(realPluginPath.c_str(), nullptr,
					LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) };
				Assert::IsNotNull(realPlugin.m, L"Expected built renderer plugin DLL");
				Assert::IsTrue(Vpv::PluginGuard::CheckAndAttachModule(realPlugin.m, realPluginPath.c_str()));
				Assert::IsFalse(Vpv::PluginGuard::IsRefused(beta));
				Assert::IsTrue(Vpv::PluginGuard::LastRefusalReason(beta).empty());
			}
		}
	};
}
