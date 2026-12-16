// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// M2 P2 (D-P2b): the extension-ABI pairing guard (VpvPluginGuard.h). A plugin without the export (a Bill DLL, a
// VP-V DLL of the old 45-number line) or with another number is refused with a visible reason; the built
// renderer DLLs (both flavours) pass. The DLL check needs the Release renderer DLLs next to the test DLL, like
// LibplaceboPluginProxyTestsVpv::RendererDllExportsTheHostBuildId.

#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvActivityToastInterface.h>
#include <VP-V/abi/VpvHdr10PlusInterface.h>
#include <VP-V/abi/VpvHdrVetoSceneInterface.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>
#include <VP-V/abi/VpvAttachGate.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/abi/VpvRendererAccess.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <vprenderer/OptionalRendererLayout.h>
#include <ConfigFile.h>
#include <UnifiedProfileRuntime.h>
#include <VideoState.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <regex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace PluginGuardTestsNs
{
	namespace
	{
		uint32_t __cdecl Matching() { return Vpv::kVpvExtensionAbi; }
		uint32_t __cdecl Older() { return Vpv::kVpvExtensionAbi - 1; }
		uint32_t __cdecl Newer() { return Vpv::kVpvExtensionAbi + 1; }

		bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

		bool __cdecl AcceptsMatching(uint32_t abi) { return abi == Vpv::kVpvExtensionAbi; }
		bool __cdecl RefusesEverything(uint32_t) { return false; }

		std::string g_factoryLog;
		void __cdecl CollectFactoryLog(const char* message) { if (message) g_factoryLog += std::string(message) + "\n"; }

		// P-BILL A3: Bill's factory strings, kept verbatim (tools/vplog/parse.py and the identity matrix parse them).
		constexpr const char* kBillNullCallbackLine = "libplacebo plugin factory rejected a null renderer callback";
		constexpr const char* kVpvIdentityPrefix = "VP-V renderer identity: vpv_commit=";

		std::vector<std::string> LinesOf(const std::string& log)
		{
			std::vector<std::string> lines;
			size_t start = 0;
			for (size_t end = log.find('\n'); end != std::string::npos; end = log.find('\n', start))
			{
				lines.push_back(log.substr(start, end - start));
				start = end + 1;
			}
			if (start < log.size())
				lines.push_back(log.substr(start));
			return lines;
		}

		size_t CountLines(const std::string& log, const char* exact)
		{
			const std::vector<std::string> lines = LinesOf(log);
			return static_cast<size_t>(std::count(lines.begin(), lines.end(), std::string(exact)));
		}

		// One Bill identity line in Bill's exact format (no VP-V fields appended) plus one separate VP-V identity line.
		void AssertIdentityLines(const std::string& log, const wchar_t* context)
		{
			static const std::regex billIdentity(
				R"(^VP build identity: module=renderer commit=\S+ branch=\S+ dirty=[01] build=\S+$)");
			size_t bill = 0;
			size_t vpv = 0;
			for (const std::string& line : LinesOf(log))
			{
				if (line.rfind("VP build identity:", 0) == 0)
				{
					++bill;
					Assert::IsTrue(std::regex_match(line, billIdentity), (std::wstring(context) + L": Bill's identity format").c_str());
					Assert::IsTrue(line.find("vpv_") == std::string::npos, (std::wstring(context) + L": no vpv_ fields").c_str());
				}
				if (line.rfind(kVpvIdentityPrefix, 0) == 0)
				{
					++vpv;
					Assert::IsTrue(line.find(" vpv_build_id=") != std::string::npos, (std::wstring(context) + L": vpv_build_id").c_str());
				}
			}
			Assert::AreEqual(size_t(1), bill, (std::wstring(context) + L": exactly one Bill identity line").c_str());
			Assert::AreEqual(size_t(1), vpv, (std::wstring(context) + L": exactly one VP-V identity line").c_str());
		}

		struct NoopRendererCallback final : IRendererCallback
		{
			void OnRendererState(RendererState, uint32_t) override {}
			void OnRendererDetailString(const CString&, uint32_t) override {}
		};
	}

	TEST_CLASS(PluginGuardTests)
	{
	public:
		TEST_METHOD(AMatchingExportIsAccepted)
		{
			std::string reason = "stale";
			Assert::IsTrue(Vpv::PluginGuard::CheckAbiFunction(&Matching, reason));
			Assert::IsTrue(reason.empty());
		}

		TEST_METHOD(AMissingExportIsRefusedWithAVisibleReason)
		{
			std::string reason;
			Assert::IsFalse(Vpv::PluginGuard::CheckAbiFunction(nullptr, reason));
			Assert::IsTrue(Contains(reason, "VP Renderer DLL refused"));
			Assert::IsTrue(Contains(reason, Vpv::kVpvAbiExport), L"the reason names the missing export");
			Assert::IsTrue(Contains(reason, "Redeploy"), L"the reason says what to do");
		}

		TEST_METHOD(AMismatchedNumberIsRefusedWithBothNumbers)
		{
			std::string reason;
			Assert::IsFalse(Vpv::PluginGuard::CheckAbiFunction(&Newer, reason));
			Assert::IsTrue(Contains(reason, ("extension ABI " + std::to_string(Vpv::kVpvExtensionAbi + 1)).c_str()));
			Assert::IsTrue(Contains(reason, ("expects " + std::to_string(Vpv::kVpvExtensionAbi)).c_str()));
			reason.clear();
			Assert::IsFalse(Vpv::PluginGuard::CheckAbiFunction(&Older, reason));
			Assert::IsTrue(Contains(reason, ("extension ABI " + std::to_string(Vpv::kVpvExtensionAbi - 1)).c_str()));
		}

		TEST_METHOD(ANullModuleIsRefused)
		{
			std::string reason;
			Assert::IsFalse(Vpv::PluginGuard::Check(nullptr, reason));
			Assert::IsTrue(Contains(reason, "VP Renderer DLL refused"));
		}

		// A module that has no such export at all (the test host itself).
		TEST_METHOD(AModuleWithoutTheExportIsRefused)
		{
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &self) != FALSE);
			std::string reason;
			Assert::IsFalse(Vpv::PluginGuard::Check(self, reason));
			Assert::IsTrue(Contains(reason, Vpv::kVpvAbiExport));
		}

		// ---- the attach handshake (F1 of the P2 opus gate) --------------------------------------------------
		TEST_METHOD(TheGateIsClosedUntilAttachedWithTheMatchingNumber)
		{
			Vpv::AttachGate gate;
			Assert::IsFalse(gate.IsAttached(), L"a fresh DLL is unattached");
			Assert::IsFalse(gate.Attach(0));
			Assert::IsFalse(gate.Attach(Vpv::kVpvExtensionAbi - 1));
			Assert::IsFalse(gate.Attach(Vpv::kVpvExtensionAbi + 1));
			Assert::IsFalse(gate.IsAttached(), L"a wrong number never opens the gate");
			Assert::IsTrue(gate.Attach(Vpv::kVpvExtensionAbi));
			Assert::IsTrue(gate.IsAttached());
			Assert::IsFalse(gate.Attach(Vpv::kVpvExtensionAbi + 1));
			Assert::IsTrue(gate.IsAttached(), L"a later wrong number does not close it");
		}

		TEST_METHOD(AttachFunctionRefusesAMissingOrRefusingExportWithAReason)
		{
			std::string reason;
			Assert::IsTrue(Vpv::PluginGuard::AttachFunction(&AcceptsMatching, reason));
			Assert::IsTrue(reason.empty());
			Assert::IsFalse(Vpv::PluginGuard::AttachFunction(nullptr, reason));
			Assert::IsTrue(Contains(reason, "VP Renderer DLL refused"));
			Assert::IsTrue(Contains(reason, Vpv::kVpvAttachExport), L"the reason names the missing export");
			Assert::IsTrue(Contains(reason, "Redeploy"));
			reason.clear();
			Assert::IsFalse(Vpv::PluginGuard::AttachFunction(&RefusesEverything, reason));
			Assert::IsTrue(Contains(reason, ("extension ABI " + std::to_string(Vpv::kVpvExtensionAbi)).c_str()));
			Assert::IsTrue(Contains(reason, "Redeploy"));
		}

		TEST_METHOD(AttachToANullOrForeignModuleIsRefused)
		{
			std::string reason;
			Assert::IsFalse(Vpv::PluginGuard::Attach(nullptr, reason));
			Assert::IsTrue(Contains(reason, Vpv::kVpvAttachExport));
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &self) != FALSE);
			Assert::IsFalse(Vpv::PluginGuard::Attach(self, reason), L"a Bill DLL has no attach export");
		}

		// S4A A5: the loaders' single call refuses exactly where Check or Attach would, with the same reason.
		TEST_METHOD(CheckAndAttachRefusesANullOrForeignModuleWithTheSingleStepReason)
		{
			// Unconditional: the combined call must equal the two steps it replaces, name a reason, and refuse.
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &self) != FALSE);
			for (const HMODULE module : { static_cast<HMODULE>(nullptr), self })
			{
				std::string combined, steps;
				const bool stepsAccepted = Vpv::PluginGuard::Check(module, steps) && Vpv::PluginGuard::Attach(module, steps);
				Assert::IsFalse(Vpv::PluginGuard::CheckAndAttach(module, combined));
				Assert::IsFalse(stepsAccepted);
				Assert::IsFalse(combined.empty(), L"a refusal names its reason");
				Assert::AreEqual(steps, combined);
			}
		}

		// Owner ruling (#791): Bill's VideoState / DolbyVisionLuminanceStatus are untouched, so an unattached direct-DLL
		// caller (including Bill's untouched LibplaceboPluginProxyTests & DolbyVisionTunnelFormatterTests) succeeds in
		// CreateRenderer strictly locked on Bill's Original pathway with all VP-V extensions blocked (QueryExtension ==
		// nullptr). Negative control: after VideoProcessorLibplaceboVpvAttach(kVpvExtensionAbi), QueryExtension succeeds.
		// CC-06: isolate each probe via a uniquely named temp copy + AddDllDirectory(pluginDir).
		TEST_METHOD(AnUnattachedHostGetsOriginalPathwayOnlyAndNoVpvExtensions)
		{
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			wchar_t tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathW(MAX_PATH, tempDir) != 0, L"GetTempPathW failed");
			static std::atomic<uint64_t> s_probeSeq{ 0 };
			for (const bool beta : { false, true })
			{
				const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
					std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
				const std::wstring pluginDir = pluginPath.substr(0, pluginPath.find_last_of(L"\\/"));
				const std::wstring probePath = std::wstring(tempDir) + L"vp-pluginguard-probe-" +
					std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++s_probeSeq) +
					(beta ? L"-beta.dll" : L"-stable.dll");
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
					L"Build the Release renderer DLLs before this test (CopyFileW failed)");
				guard.dirCookie = AddDllDirectory(pluginDir.c_str());
				Assert::IsNotNull(guard.dirCookie, L"AddDllDirectory failed for renderer plugin folder");
				Assert::IsNull(GetModuleHandleW(probePath.c_str()),
					L"fresh probe DLL copy must not already be loaded before probing the unattached branch");
				guard.plugin = LoadLibraryExW(probePath.c_str(), nullptr,
					LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				Assert::IsNotNull(guard.plugin, L"Build the Release renderer DLLs before this test");
				const auto create = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
					GetProcAddress(guard.plugin, VP_LIBPLACEBO_CREATE_EXPORT));
				const auto attach = reinterpret_cast<Vpv::VpvAttachFn>(GetProcAddress(guard.plugin, Vpv::kVpvAttachExport));
				Assert::IsTrue(create != nullptr && attach != nullptr, L"the DLL exports the factory and the attach");
				// Wrong ABI numbers are always refused.
				Assert::IsFalse(attach(Vpv::kVpvExtensionAbi + 1));
				Assert::IsFalse(attach(0));
				// P-BILL A1/A3: Bill's factory lines run first, so a null callback is rejected with Bill's exact line before
				// any VP-V code runs (no attach log, no VP-V identity line).
				g_factoryLog.clear();
				Assert::IsNull(create(nullptr, 1, nullptr, nullptr, true, 4, VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog));
				Assert::AreEqual(size_t(1), CountLines(g_factoryLog, kBillNullCallbackLine), L"Bill's exact null-callback line, once");
				Assert::IsFalse(Contains(g_factoryLog, "factory failed: rejected"), L"Bill's null-callback string is not rewritten");
				Assert::IsFalse(Contains(g_factoryLog, "without VP-V extension attach"), L"a null callback returns before VP-V code");
				Assert::IsFalse(Contains(g_factoryLog, kVpvIdentityPrefix), L"a null callback returns before VP-V's identity line");
				// Unattached valid callback succeeds strictly on Original pathway with VP-V extensions blocked.
				NoopRendererCallback callback;
				g_factoryLog.clear();
				std::unique_ptr<IVideoRenderer> unattachedRenderer(create(&callback, 1, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog));
				Assert::IsNotNull(unattachedRenderer.get(), L"unattached caller must succeed on Bill's Original pathway");
				Assert::IsTrue(Contains(g_factoryLog, "without VP-V extension attach"), L"unattached DLL must log unattached Original lock");
				Assert::IsTrue(Contains(g_factoryLog, "Original pathway"), L"unattached DLL must report Original pathway lock");
				AssertIdentityLines(g_factoryLog, L"unattached valid callback");
				Assert::IsNull(Vpv::QueryExtension(unattachedRenderer.get(), Vpv::IVpvStatus::Iid()),
					L"unattached renderer must block IVpvStatus extension");
				Assert::IsNull(Vpv::Query<Vpv::IVpvStatus>(unattachedRenderer.get()),
					L"unattached renderer must block Vpv::Query<IVpvStatus>");
				Assert::IsNull(Vpv::QueryExtension(unattachedRenderer.get(), Vpv::IVpvModules::Iid()),
					L"unattached renderer must block IVpvModules extension");
				Assert::IsNull(Vpv::QueryExtension(unattachedRenderer.get(), Vpv::IVpvActivityToast::Iid()),
					L"unattached renderer must block IVpvActivityToast extension");
				VideoStateComPtr validState = new VideoState();
				validState->valid = true;
				validState->displayMode = std::make_shared<DisplayMode>(320, 180, false, 60000, 1001);
				validState->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				validState->eotf = EOTF::SDR;
				validState->colorspace = ColorSpace::REC_709;
				Assert::IsTrue(unattachedRenderer->OnVideoState(validState),
					L"unattached renderer must handle OnVideoState cleanly on Bill's Original pathway");
				// Negative/Positive control: attaching with kVpvExtensionAbi unlocks VP-V extensions on subsequent
				// renderers while the pre-existing unattached renderer remains locked on Bill's Original pathway.
				Assert::IsTrue(attach(Vpv::kVpvExtensionAbi), L"positive control: matching ABI attaches");
				Assert::IsNull(Vpv::QueryExtension(unattachedRenderer.get(), Vpv::IVpvStatus::Iid()),
					L"existing unattached renderer must remain locked even after later VpvAttach");
				Assert::IsTrue(unattachedRenderer->OnVideoState(validState),
					L"existing unattached renderer must remain consistent across OnVideoState after later VpvAttach");
				VideoStateComPtr missingState = new VideoState();
				missingState->valid = false;
				Assert::IsFalse(unattachedRenderer->OnVideoState(missingState),
					L"transitioning from valid to invalid VideoState must still request rebuild per Bill's Original contract");
				unattachedRenderer.reset();
				g_factoryLog.clear();
				std::unique_ptr<IVideoRenderer> attachedRenderer(create(&callback, 2, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog));
				Assert::IsNotNull(attachedRenderer.get(), L"attached caller constructs renderer");
				Assert::IsFalse(Contains(g_factoryLog, "without VP-V extension attach"), L"attached DLL must not log unattached lock");
				AssertIdentityLines(g_factoryLog, L"attached valid callback");
				Assert::IsNotNull(Vpv::QueryExtension(attachedRenderer.get(), Vpv::IVpvStatus::Iid()),
					L"attached renderer must expose IVpvStatus extension");
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvStatus>(attachedRenderer.get()),
					L"attached renderer must expose Vpv::Query<IVpvStatus>");
				Assert::IsNotNull(Vpv::QueryExtension(attachedRenderer.get(), Vpv::IVpvModules::Iid()),
					L"attached renderer must expose IVpvModules extension");
				Assert::IsNotNull(Vpv::QueryExtension(attachedRenderer.get(), Vpv::IVpvActivityToast::Iid()),
					L"attached renderer must expose IVpvActivityToast extension");
				attachedRenderer.reset();
				create(nullptr, 1, nullptr, nullptr, true, 4, VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr);   // drop the test's log sink
			}
			// Structural cross-thread invariant: m_renderThread OnSettingsLoaded & PrepareGpuDevice keep lock sticky.
			const std::string hostAccess = SettingsTestSupport::ReadFile(
				SettingsTestSupport::RepoRoot() + "src\\VP-V\\host\\LvrHostSettingsAndPathway.cpp");
			Assert::IsFalse(hostAccess.empty(), L"LvrHostSettingsAndPathway.cpp readable");
			Assert::IsTrue(hostAccess.find("!Vpv::IsAttached()") != std::string::npos,
				L"OnSettingsLoaded/PrepareGpuDevice must enforce silent !Vpv::IsAttached() across m_renderThread");
			Assert::IsTrue(hostAccess.find("s.unattachedOriginalLock.load(std::memory_order_acquire) ||") != std::string::npos,
				L"PrepareGpuDevice must keep s.unattachedOriginalLock sticky instead of overwriting from TLS");
		}

		TEST_METHOD(TheExportNameIsTheDocumentedOne)
		{
			Assert::AreEqual(std::string("VideoProcessorLibplaceboVpvAbi"), std::string(Vpv::kVpvAbiExport));
			Assert::AreEqual(std::string("VideoProcessorLibplaceboVpvAttach"), std::string(Vpv::kVpvAttachExport));
			Assert::AreEqual(std::string("VideoProcessorLibplaceboVpvQueryExtension"), std::string(Vpv::kVpvQueryExtensionExport));
			Assert::AreEqual(uint32_t(2), Vpv::kVpvExtensionAbi);
		}

		TEST_METHOD(TheBuiltRendererDllsPassTheGuard)
		{
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &testModule) != FALSE);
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
				Assert::IsNotNull(plugin, L"Build the Release renderer DLLs before this test");
				std::string reason;
				bool ok = Vpv::PluginGuard::Check(plugin, reason);
				if (ok) ok = Vpv::PluginGuard::Attach(plugin, reason);
				const auto getAbi = reinterpret_cast<Vpv::VpvAbiFn>(GetProcAddress(plugin, Vpv::kVpvAbiExport));
				const auto getApi = reinterpret_cast<VideoProcessorLibplaceboGetApiVersionFn>(
					GetProcAddress(plugin, VP_LIBPLACEBO_VERSION_EXPORT));
				const uint32_t abi = getAbi ? getAbi() : 0;
				const uint32_t api = getApi ? getApi() : 0;
				FreeLibrary(plugin);
				Assert::IsTrue(ok, std::wstring(reason.begin(), reason.end()).c_str());
				Assert::AreEqual(Vpv::kVpvExtensionAbi, abi);
				Assert::AreEqual(VP_LIBPLACEBO_PLUGIN_API_VERSION, api, L"the DLL reports Bill's number");
			}
		}

		// Audit #861 m2 / Stage C §7: pair sibling vpv.cfg ([vpv] pipeline_original_pathway: on)
		// with an attached renderer and verify Vpv::QueryExtension remains live while Original-pathway
		// settings & queue behavior match Bill's untouched defaults (with VP-V pathway negative control).
		TEST_METHOD(AttachedRendererWithOriginalPathwaySidecarEnforcesOriginalPathway)
		{
			struct LatchReset
			{
				LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			} latchReset;

			const std::string billHost =
				"[general]\n"
				"persist_profile_selection: false\n"
				"[vprenderer.Default]\n"
				"quality: high\n"
				"chroma_upscaler: bicubic\n"
				"dithering: blue_noise\n"
				"[queue.Normal]\n"
				"target_frames: 3\n";
			const std::string sharedVpvSettings =
				"[vprenderer.Default]\n"
				"chroma_upscaler: catmull_rom\n"
				"dithering: error_diffusion_floyd_steinberg\n"
				"deband_vp: on\n"
				"source_geometry_detect: conventional\n"
				"[queue.Normal]\n"
				"low_latency_path: on\n"
				"target_latency_ms: 250\n";

			SettingsTestSupport::ScopedSplitConfigDir origCfg(
				"vp-pluginguard-orig", billHost,
				"[vpv]\npipeline_original_pathway: on\n" + sharedVpvSettings);
			SettingsTestSupport::ScopedSplitConfigDir vpvCfg(
				"vp-pluginguard-vpv", billHost,
				"[vpv]\npipeline_original_pathway: off\n" + sharedVpvSettings);

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE plugin = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ plugin };
			Assert::IsNotNull(plugin, L"Build VideoProcessorVPRenderer.dll before this test");

			std::string reason;
			Assert::IsTrue(Vpv::PluginGuard::Check(plugin, reason), std::wstring(reason.begin(), reason.end()).c_str());
			Assert::IsTrue(Vpv::PluginGuard::Attach(plugin, reason), std::wstring(reason.begin(), reason.end()).c_str());

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(plugin, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr && dumpFn != nullptr,
				L"renderer DLL must export Create, Destroy, and SettingsDumpForTest");

			auto loadSnapshot = [](const std::string& hostPath) -> std::shared_ptr<const UnifiedProfileRuntime::Snapshot> {
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh), L"pure-Bill host cfg loads");
				UnifiedProfileRuntime::Runtime runtime;
				std::string err;
				Assert::IsTrue(runtime.Initialize(cfg, {}, err), std::wstring(err.begin(), err.end()).c_str());
				const auto snap = runtime.GetSnapshot();
				Assert::IsTrue(static_cast<bool>(snap), L"snapshot created");
				return snap;
			};

			auto dumpSettings = [&](const std::string& hostPath) -> std::string {
				std::vector<char> buf(1 << 20);
				const int n = dumpFn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"SettingsDumpForTest succeeded");
				std::string out(buf.data());
				out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
				return out;
			};

			VideoStateComPtr validState = new VideoState();
			validState->valid = true;
			validState->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
			validState->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
			validState->eotf = EOTF::SDR;
			validState->colorspace = ColorSpace::REC_709;
			NoopRendererCallback callback;

			struct RendGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RendGuard() { if (r && destroy) destroy(r); }
			};

			// 1. Attached renderer + sibling vpv.cfg [vpv] pipeline_original_pathway: on.
			{
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				RendGuard origRend{ createFn(&callback, 10, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, origCfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(origRend.r, L"attached Original-pathway renderer constructed");
				// Attached renderer keeps extension bridge queryable (unlike unattached direct-DLL callers).
				Assert::IsNotNull(Vpv::QueryExtension(origRend.r, Vpv::IVpvStatus::Iid()),
					L"attached Original-pathway renderer exposes IVpvStatus via Vpv::QueryExtension");
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvModules>(origRend.r),
					L"attached Original-pathway renderer exposes IVpvModules");
				auto* ledExt = Vpv::Query<Vpv::IVpvLed>(origRend.r);
				Assert::IsNotNull(ledExt, L"attached Original-pathway renderer exposes IVpvLed");
				Assert::IsTrue(origRend.r->OnVideoState(validState));
				const auto origSnap = loadSnapshot(origCfg.hostPath);
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(origRend.r->ApplyApplicationState(*origSnap, activeState, restart, live));
				Vpv::StringSink ledStatus;
				Assert::IsTrue(ledExt->Status(ledStatus));
				Assert::AreEqual(std::string("off"), ledStatus.text,
					L"Original pathway must keep Dynamic Drive off");

				const auto origAdvice = Vpv::ProfileQueueAdvice::ForSnapshot(*origSnap);
				Assert::IsTrue(origAdvice.originalPathway, L"ForSnapshot sees Original pathway from sibling vpv.cfg");
				Assert::IsFalse(origAdvice.queue.lowLatencyPath, L"Original pathway neutralises low_latency_path");
				Assert::AreEqual(0, origAdvice.queue.targetLatencyMs, L"Original pathway neutralises target_latency_ms");

				const std::string origDump = dumpSettings(origCfg.hostPath);
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(origDump, "pipelineOriginalPathway"),
					L"Original pathway latched from sibling vpv.cfg");
				Assert::AreEqual(std::string("bicubic"), SettingsTestSupport::DescribeValue(origDump, "chromaUpscaler"),
					L"Original pathway preserves Bill's chroma_upscaler");
				Assert::AreEqual(std::string("blue_noise"), SettingsTestSupport::DescribeValue(origDump, "dithering"),
					L"Original pathway preserves Bill's dithering");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(origDump, "debandVp"),
					L"Original pathway forces deband_vp off");
				Assert::AreEqual(std::string("all"), SettingsTestSupport::DescribeValue(origDump, "sourceGeometryDetect"),
					L"Original pathway forces source_geometry_detect to default");
			}

			// 2. Negative control: identical host VideoProcessor.cfg with sibling vpv.cfg pipeline_original_pathway: off.
			{
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				RendGuard vpvRend{ createFn(&callback, 11, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, vpvCfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(vpvRend.r, L"attached VP-V renderer constructed");
				Assert::IsNotNull(Vpv::QueryExtension(vpvRend.r, Vpv::IVpvStatus::Iid()),
					L"attached VP-V renderer exposes IVpvStatus via Vpv::QueryExtension");
				Assert::IsTrue(vpvRend.r->OnVideoState(validState));
				const auto vpvSnap = loadSnapshot(vpvCfg.hostPath);
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(vpvRend.r->ApplyApplicationState(*vpvSnap, activeState, restart, live));

				const auto vpvAdvice = Vpv::ProfileQueueAdvice::ForSnapshot(*vpvSnap);
				Assert::IsFalse(vpvAdvice.originalPathway, L"VP-V pathway negative control: originalPathway must be false");
				Assert::IsTrue(vpvAdvice.queue.lowLatencyPath, L"VP-V pathway keeps low_latency_path from sibling vpv.cfg");
				Assert::AreEqual(250, vpvAdvice.queue.targetLatencyMs, L"VP-V pathway keeps target_latency_ms from sibling vpv.cfg");

				const std::string vpvDump = dumpSettings(vpvCfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(vpvDump, "pipelineOriginalPathway"),
					L"VP-V pathway negative control: pipelineOriginalPathway must be 0");
				Assert::AreEqual(std::string("catmull_rom"), SettingsTestSupport::DescribeValue(vpvDump, "chromaUpscaler"),
					L"VP-V pathway applies chroma_upscaler from sibling vpv.cfg");
				Assert::AreEqual(std::string("error_diffusion_floyd_steinberg"), SettingsTestSupport::DescribeValue(vpvDump, "dithering"),
					L"VP-V pathway applies dithering from sibling vpv.cfg");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(vpvDump, "debandVp"),
					L"VP-V pathway applies deband_vp from sibling vpv.cfg");
				Assert::AreEqual(std::string("conventional"), SettingsTestSupport::DescribeValue(vpvDump, "sourceGeometryDetect"),
					L"VP-V pathway applies source_geometry_detect from sibling vpv.cfg");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OuterAbiBridgeExposesExtendedIidsAndMonotonicHostInstanceIdWhenAttached)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OuterAbiBridgeExposesExtendedIidsAndMonotonicHostInstanceIdWhenAttached)
		{
			HMODULE testModule = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Matching), &testModule) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(testModule, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			wchar_t tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathW(MAX_PATH, tempDir) != 0, L"GetTempPathW failed");

			static std::atomic<uint64_t> s_gap09Seq{ 0 };
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(false)) + L"\\" + OptionalRendererLayout::PluginFileName(false));
			const std::wstring pluginDir = pluginPath.substr(0, pluginPath.find_last_of(L"\\/"));
			const std::wstring probePath = std::wstring(tempDir) + L"vp-gap09-probe-" +
				std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++s_gap09Seq) + L".dll";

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
				L"Build Release renderer DLL before this test");
			guard.dirCookie = AddDllDirectory(pluginDir.c_str());
			Assert::IsNotNull(guard.dirCookie);
			guard.plugin = LoadLibraryExW(probePath.c_str(), nullptr,
				LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(guard.plugin);

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(guard.plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(guard.plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			const auto attachFn = reinterpret_cast<Vpv::VpvAttachFn>(
				GetProcAddress(guard.plugin, Vpv::kVpvAttachExport));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr && attachFn != nullptr);

			struct RendGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RendGuard() { if (r && destroy) destroy(r); }
			};

			NoopRendererCallback callback;

			// Negative control: unattached renderer blocks all 3 extended outer LibplaceboAbiBridge IIDs.
			{
				RendGuard unattached{ createFn(&callback, 1, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr), destroyFn };
				Assert::IsNotNull(unattached.r);
				Assert::IsNull(Vpv::QueryExtension(unattached.r, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid),
					L"unattached renderer must not expose kHostInstanceIdIid");
				Assert::IsNull(Vpv::QueryExtension(unattached.r, Vpv::IVpvHdrVetoScene::Iid()),
					L"unattached renderer must not expose IVpvHdrVetoScene");
				Assert::IsNull(Vpv::QueryExtension(unattached.r, Vpv::IVpvHdr10PlusSideData::Iid()),
					L"unattached renderer must not expose IVpvHdr10PlusSideData");
			}

			// Positive case: after attach, two concurrently live attached renderers expose all 3 IIDs
			// and report strictly monotonic hostInstanceId (0 < id1 < id2).
			Assert::IsTrue(attachFn(Vpv::kVpvExtensionAbi));
			RendGuard r1{ createFn(&callback, 2, nullptr, nullptr, true, 4,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr), destroyFn };
			RendGuard r2{ createFn(&callback, 3, nullptr, nullptr, true, 4,
				VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr), destroyFn };
			Assert::IsNotNull(r1.r);
			Assert::IsNotNull(r2.r);

			auto* idExt1 = static_cast<Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId*>(
				Vpv::QueryExtension(r1.r, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid));
			auto* idExt2 = static_cast<Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId*>(
				Vpv::QueryExtension(r2.r, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid));
			Assert::IsNotNull(idExt1, L"attached r1 must expose kHostInstanceIdIid");
			Assert::IsNotNull(idExt2, L"attached r2 must expose kHostInstanceIdIid");
			Assert::IsNotNull(Vpv::QueryExtension(r1.r, Vpv::IVpvHdrVetoScene::Iid()), L"attached r1 must expose IVpvHdrVetoScene");
			Assert::IsNotNull(Vpv::QueryExtension(r2.r, Vpv::IVpvHdrVetoScene::Iid()), L"attached r2 must expose IVpvHdrVetoScene");
			Assert::IsNotNull(Vpv::QueryExtension(r1.r, Vpv::IVpvHdr10PlusSideData::Iid()), L"attached r1 must expose IVpvHdr10PlusSideData");
			Assert::IsNotNull(Vpv::QueryExtension(r2.r, Vpv::IVpvHdr10PlusSideData::Iid()), L"attached r2 must expose IVpvHdr10PlusSideData");

			const uint64_t id1 = idExt1->GetHostInstanceId();
			const uint64_t id2 = idExt2->GetHostInstanceId();
			Assert::IsTrue(id1 > 0 && id2 > id1, L"GAP-09: hostInstanceId must be strictly monotonic (0 < id1 < id2)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InInstancePathwayRoundTripRestoresBillStateOnOriginalAndReengagesVpv)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InInstancePathwayRoundTripRestoresBillStateOnOriginalAndReengagesVpv)
		{
			struct PathwayLatchGuard
			{
				PathwayLatchGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				~PathwayLatchGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			} pathwayGuard;

			const std::string billHost =
				"[general]\n"
				"persist_profile_selection: false\n"
				"[vprenderer.Default]\n"
				"quality: high\n"
				"chroma_upscaler: bicubic\n"
				"dithering: blue_noise\n"
				"deband: on\n"
				"deband_strength: light\n"
				"[queue.Normal]\n"
				"target_frames: 3\n";
			const std::string sharedVpvSettings =
				"[vprenderer.Default]\n"
				"chroma_upscaler: catmull_rom\n"
				"dithering: error_diffusion_floyd_steinberg\n"
				"deband_vp: on\n"
				"deband_grain: off\n"
				"source_geometry_detect: conventional\n"
				"[queue.Normal]\n"
				"low_latency_path: on\n"
				"target_latency_ms: 250\n";

			const std::string vpvSidecarOff = "[vpv]\npipeline_original_pathway: off\n" + sharedVpvSettings;
			const std::string vpvSidecarOn = "[vpv]\npipeline_original_pathway: on\n" + sharedVpvSettings;

			SettingsTestSupport::ScopedSplitConfigDir roundTripCfg("vp-gap04-roundtrip", billHost, vpvSidecarOff);

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE plugin = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ plugin };
			Assert::IsNotNull(plugin, L"Build VideoProcessorVPRenderer.dll before this test");

			std::string reason;
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(plugin, reason),
				std::wstring(reason.begin(), reason.end()).c_str());

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(plugin, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr && dumpFn != nullptr);

			auto loadSnapshot = [](const std::string& hostPath) -> std::shared_ptr<const UnifiedProfileRuntime::Snapshot> {
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh));
				UnifiedProfileRuntime::Runtime runtime;
				std::string err;
				Assert::IsTrue(runtime.Initialize(cfg, {}, err), std::wstring(err.begin(), err.end()).c_str());
				const auto snap = runtime.GetSnapshot();
				Assert::IsTrue(static_cast<bool>(snap));
				return snap;
			};

			auto dumpSettings = [&](const std::string& hostPath) -> std::string {
				std::vector<char> buf(1 << 20);
				const int n = dumpFn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"SettingsDumpForTest must succeed");
				std::string out(buf.data());
				out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
				return out;
			};

			VideoStateComPtr validState = new VideoState();
			validState->valid = true;
			validState->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
			validState->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
			validState->eotf = EOTF::SDR;
			validState->colorspace = ColorSpace::REC_709;
			NoopRendererCallback callback;

			struct RendGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RendGuard() { if (r && destroy) destroy(r); }
			};

			// Single live IVideoRenderer* across VP-V -> Original -> VP-V round-trip without destroying it.
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			RendGuard singleRend{ createFn(&callback, 20, nullptr, nullptr, true, 4,
				VideoConversionOverride::VIDEOCONVERSION_NONE, roundTripCfg.hostPath.c_str(), nullptr), destroyFn };
			Assert::IsNotNull(singleRend.r);
			Assert::IsTrue(singleRend.r->OnVideoState(validState));
			singleRend.r->Build();

			auto* ledExt = Vpv::Query<Vpv::IVpvLed>(singleRend.r);
			auto* statusExt = Vpv::Query<Vpv::IVpvStatus>(singleRend.r);
			Assert::IsNotNull(ledExt);
			Assert::IsNotNull(statusExt);

			// Phase 1: VP-V pathway active with VP-V overrides applied.
			{
				const auto vpvSnap1 = loadSnapshot(roundTripCfg.hostPath);
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(singleRend.r->ApplyApplicationState(*vpvSnap1, activeState, restart, live));
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*vpvSnap1);
				Assert::IsFalse(adv.originalPathway);
				Assert::IsTrue(adv.queue.lowLatencyPath);
				Assert::AreEqual(250, adv.queue.targetLatencyMs);

				const std::string dump1 = dumpSettings(roundTripCfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump1, "pipelineOriginalPathway"));
				Assert::AreEqual(std::string("catmull_rom"), SettingsTestSupport::DescribeValue(dump1, "chromaUpscaler"),
					L"GAP-04 Phase 1: VP-V chroma_upscaler override active");
				Assert::AreEqual(std::string("error_diffusion_floyd_steinberg"), SettingsTestSupport::DescribeValue(dump1, "dithering"),
					L"GAP-04 Phase 1: VP-V dithering override active");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(dump1, "debandVp"));
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump1, "debandGrain"));
				Assert::AreEqual(std::string("conventional"), SettingsTestSupport::DescribeValue(dump1, "sourceGeometryDetect"));
			}

			// Phase 2: Switch SAME instance in-place to Original pathway -> verifies Bill parameter restoration.
			{
				SettingsTestSupport::WriteExplicitSplitConfigFiles(roundTripCfg.hostPath, billHost, vpvSidecarOn);
				const auto origSnap = loadSnapshot(roundTripCfg.hostPath);
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(singleRend.r->ApplyApplicationState(*origSnap, activeState, restart, live));

				Vpv::StringSink ledStatus;
				Assert::IsTrue(ledExt->Status(ledStatus));
				Assert::AreEqual(std::string("off"), ledStatus.text,
					L"GAP-04 Phase 2: in-instance switch to Original must force IVpvLed::Status to off");

				Vpv::StringSink fallbacksStatus;
				Assert::IsTrue(statusExt->GetFallbacksStatus(fallbacksStatus));
				Assert::AreEqual(std::string("Fallbacks engaged: none"), fallbacksStatus.text,
					L"GAP-04 Phase 2: Original switch must keep GeometrySafeFit and NativeReadback fallbacks cleared");

				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*origSnap);
				Assert::IsTrue(adv.originalPathway);
				Assert::IsFalse(adv.queue.lowLatencyPath);
				Assert::AreEqual(0, adv.queue.targetLatencyMs);

				const std::string dump2 = dumpSettings(roundTripCfg.hostPath);
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(dump2, "pipelineOriginalPathway"),
					L"GAP-04 Phase 2: pipelineOriginalPathway latched on");
				Assert::AreEqual(std::string("bicubic"), SettingsTestSupport::DescribeValue(dump2, "chromaUpscaler"),
					L"GAP-04 Phase 2: preOverrideBillChromaUpscaler ('bicubic') restored on Original");
				Assert::AreEqual(std::string("blue_noise"), SettingsTestSupport::DescribeValue(dump2, "dithering"),
					L"GAP-04 Phase 2: Bill dithering ('blue_noise') restored on Original");
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(dump2, "deband"), // AutoToggle::ON == 1 in SettingsDumpForTest
					L"GAP-04 Phase 2: Bill deband setting preserved on Original");
				Assert::AreEqual(std::string("light"), SettingsTestSupport::DescribeValue(dump2, "debandStrength"),
					L"GAP-04 Phase 2: Bill deband_strength preserved on Original");
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(dump2, "debandGrain"),
					L"GAP-04 Phase 2: Bill deband grain restored on Original");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(dump2, "debandVp"),
					L"GAP-04 Phase 2: VP-V deband forced off on Original");
				Assert::AreEqual(std::string("all"), SettingsTestSupport::DescribeValue(dump2, "sourceGeometryDetect"),
					L"GAP-04 Phase 2: source_geometry_detect reset to Bill default on Original");
			}

			// Phase 3: Switch SAME instance back to VP-V pathway -> verifies VP-V overrides and queue advice re-engage.
			{
				SettingsTestSupport::WriteExplicitSplitConfigFiles(roundTripCfg.hostPath, billHost, vpvSidecarOff);
				const auto vpvSnap3 = loadSnapshot(roundTripCfg.hostPath);
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(singleRend.r->ApplyApplicationState(*vpvSnap3, activeState, restart, live));
				Assert::IsNotNull(Vpv::QueryExtension(singleRend.r, Vpv::IVpvStatus::Iid()));
				Assert::IsNotNull(Vpv::Query<Vpv::IVpvModules>(singleRend.r));

				const auto adv3 = Vpv::ProfileQueueAdvice::ForSnapshot(*vpvSnap3);
				Assert::IsFalse(adv3.originalPathway);
				Assert::IsTrue(adv3.queue.lowLatencyPath);
				Assert::AreEqual(250, adv3.queue.targetLatencyMs);

				const std::string dump3 = dumpSettings(roundTripCfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump3, "pipelineOriginalPathway"),
					L"GAP-04 Phase 3: VP-V pathway re-engaged");
				Assert::AreEqual(std::string("catmull_rom"), SettingsTestSupport::DescribeValue(dump3, "chromaUpscaler"),
					L"GAP-04 Phase 3: VP-V chroma_upscaler re-engaged");
				Assert::AreEqual(std::string("error_diffusion_floyd_steinberg"), SettingsTestSupport::DescribeValue(dump3, "dithering"),
					L"GAP-04 Phase 3: VP-V dithering re-engaged");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(dump3, "debandVp"));
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump3, "debandGrain"));
				Assert::AreEqual(std::string("conventional"), SettingsTestSupport::DescribeValue(dump3, "sourceGeometryDetect"));
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RendererDllRejectsOutOfBoundsRepeatInjectionAndSyncsIdleAndQueueChoiceNotices)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RendererDllRejectsOutOfBoundsRepeatInjectionAndSyncsIdleAndQueueChoiceNotices)
		{
			const char* billHost =
				"[general]\npersist_profile_selection: false\n"
				"[queue.normal]\nqueue_size: 32\ntarget_frames: 4\n"
				"[vprenderer.default]\nquality: high\n";
			const char* vpvBadQueueAndRenderer =
				"[vpv]\npipeline_original_pathway: off\n"
				"[queue.normal]\ntarget_latency_ms: 9999\nactive_picture_lookahead_frames: 42\n"
				"[vprenderer.default]\nsource_resolution: bogus_res\ndither_vectors: own\n";
			const char* vpvClean =
				"[vpv]\npipeline_original_pathway: off\n"
				"[queue.normal]\ntarget_latency_ms: 200\nactive_picture_lookahead_frames: 3\n"
				"[vprenderer.default]\nsource_resolution: auto\ndither_vectors: auto\n";

			SettingsTestSupport::ScopedSplitConfigDir cfgPair("vpv_track1a_notices", billHost, vpvBadQueueAndRenderer);

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE plugin = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct FreeGuard { HMODULE m; ~FreeGuard() { if (m) FreeLibrary(m); } } guard{ plugin };
			Assert::IsNotNull(plugin, L"Build VideoProcessorVPRenderer.dll before this test");

			std::string attachReason;
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(plugin, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr);

			auto loadSnapshot = [](const std::string& hostPath) {
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh));
				UnifiedProfileRuntime::Runtime runtime;
				std::string err;
				Assert::IsTrue(runtime.Initialize(cfg, {}, err), std::wstring(err.begin(), err.end()).c_str());
				return runtime.GetSnapshot();
			};

			NoopRendererCallback callback;
			struct RendGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RendGuard() { if (r && destroy) destroy(r); }
			} rend{ createFn(&callback, 31, nullptr, nullptr, true, 4,
				VideoConversionOverride::VIDEOCONVERSION_NONE, cfgPair.hostPath.c_str(), nullptr), destroyFn };
			Assert::IsNotNull(rend.r);

			// 1. repeat_reuse_test bound check: 64 succeeds (negative control), 65 and 0 fail visibly with status=invalid.
			CString cmdReply;
			Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "repeat_reuse_test", "inject_cadence_repeats 64", cmdReply),
				L"negative control: inject_cadence_repeats 64 (exact ceiling) must succeed");
			Assert::AreEqual(std::wstring(L"status=ok"), std::wstring(cmdReply.GetString()));
			Assert::IsFalse(VpvCalls::InvokeModuleCommand(rend.r, "repeat_reuse_test", "inject_cadence_repeats 65", cmdReply),
				L"Rule 4: inject_cadence_repeats 65 (> 64 ceiling) must be rejected visibly, never silently clamped");
			Assert::AreEqual(std::wstring(L"status=invalid"), std::wstring(cmdReply.GetString()));

			// 2. Idle ApplyApplicationState (no VideoState yet) records invalid + retired notices, and fixing vpv.cfg while idle clears them!
			CString activeState;
			bool restart = false, live = false;
			Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnapshot(cfgPair.hostPath), activeState, restart, live));
			Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "choice_notices", "read", cmdReply));
			std::wstring noticesW(cmdReply.GetString());
			Assert::IsTrue(noticesW.find(L"source_resolution") != std::wstring::npos &&
				noticesW.find(L"target_latency_ms") != std::wstring::npos &&
				noticesW.find(L"active_picture_lookahead_frames") != std::wstring::npos &&
				noticesW.find(L"dither_vectors") != std::wstring::npos,
				L"idle ApplyApplicationState must record renderer, queue, and retired choice notices");

			SettingsTestSupport::WriteExplicitSplitConfigFiles(cfgPair.hostPath, billHost, vpvClean);
			Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnapshot(cfgPair.hostPath), activeState, restart, live));
			Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "choice_notices", "read", cmdReply));
			Assert::AreEqual(std::wstring(L"invalid=\nretired="), std::wstring(cmdReply.GetString()),
				L"fixing invalid/retired keys while idle must immediately clear renderer DLL InvalidChoice & RetiredChoice");

			// 3. With VideoState active, OnVideoState -> OnSettingsLoaded must preserve [queue.*] InvalidChoice notices!
			SettingsTestSupport::WriteExplicitSplitConfigFiles(cfgPair.hostPath, billHost, vpvBadQueueAndRenderer);
			Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnapshot(cfgPair.hostPath), activeState, restart, live));
			VideoStateComPtr validState = new VideoState();
			validState->valid = true;
			validState->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
			validState->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
			validState->eotf = EOTF::SDR;
			validState->colorspace = ColorSpace::REC_709;
			Assert::IsTrue(rend.r->OnVideoState(validState));
			Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "choice_notices", "read", cmdReply));
			noticesW = cmdReply.GetString();
			Assert::IsTrue(noticesW.find(L"target_latency_ms") != std::wstring::npos &&
				noticesW.find(L"active_picture_lookahead_frames") != std::wstring::npos,
				L"OnVideoState -> OnSettingsLoaded must NOT wipe out [queue.*] InvalidChoice notices");
		}
	};
}
