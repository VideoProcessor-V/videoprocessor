// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// M2 P2 (D-P2b): the extension-ABI pairing guard (VpvPluginGuard.h). A plugin without the export (a Bill DLL, a
// VP-V DLL of the old 45-number line) or with another number is refused with a visible reason; the built
// renderer DLLs (both flavours) pass. The DLL check needs the Release renderer DLLs next to the test DLL, like
// LibplaceboPluginProxyTestsVpv::RendererDllExportsTheHostBuildId.

#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvAttachGate.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <vprenderer/OptionalRendererLayout.h>

#include <atomic>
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

		// A host that never attaches (Bill's executable) must get nullptr from the factory, never a renderer of this
		// DLL's extended layouts. The factory logs which refusal it made, which tells it from the null-callback path
		// without ever building a renderer. CC-06: isolate the unattached-load probe using a uniquely named temp copy
		// + AddDllDirectory(pluginDir) so Windows always maps a fresh, unattached DLL image regardless of test execution
		// order or whether an earlier test already pinned VideoProcessorVPRenderer.dll in-process.
		TEST_METHOD(ANonVpHostThatNeverAttachesGetsNoRenderer)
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
				const std::wstring pluginPath = OptionalRendererLayout::PluginPath(root, beta);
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
				// Negative controls: wrong ABI numbers are refused and unattached create() always returns nullptr.
				Assert::IsFalse(attach(Vpv::kVpvExtensionAbi + 1));
				Assert::IsFalse(attach(0));
				// Probe: a null callback never builds anything; the log tells which gate answered.
				g_factoryLog.clear();
				Assert::IsNull(create(nullptr, 1, nullptr, nullptr, true, 4, VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog));
				Assert::IsTrue(Contains(g_factoryLog, "did not attach"), L"a freshly loaded unattached DLL must report did not attach");
				// The host passes a (dummy) callback: still no renderer, the factory never touches it.
				char dummy = 0;
				g_factoryLog.clear();
				Assert::IsNull(create(reinterpret_cast<IRendererCallback*>(&dummy), 1, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog),
					L"an unattached DLL builds no renderer");
				Assert::IsTrue(Contains(g_factoryLog, "did not attach"));
				// Positive control: attaching with kVpvExtensionAbi opens the gate (null-callback refusal replaces "did not attach").
				Assert::IsTrue(attach(Vpv::kVpvExtensionAbi), L"positive control: matching ABI attaches");
				g_factoryLog.clear();
				Assert::IsNull(create(nullptr, 1, nullptr, nullptr, true, 4, VideoConversionOverride::VIDEOCONVERSION_NONE, "", &CollectFactoryLog));
				Assert::IsFalse(Contains(g_factoryLog, "did not attach"), L"attached DLL must pass the attach gate");
				Assert::IsTrue(Contains(g_factoryLog, "rejected a null renderer callback"), L"attached DLL reaches null-callback check");
				create(nullptr, 1, nullptr, nullptr, true, 4, VideoConversionOverride::VIDEOCONVERSION_NONE, "", nullptr);   // drop the test's log sink
			}
		}

		TEST_METHOD(TheExportNameIsTheDocumentedOne)
		{
			Assert::AreEqual(std::string("VideoProcessorLibplaceboVpvAbi"), std::string(Vpv::kVpvAbiExport));
			Assert::AreEqual(std::string("VideoProcessorLibplaceboVpvAttach"), std::string(Vpv::kVpvAttachExport));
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
				const std::wstring pluginPath = OptionalRendererLayout::PluginPath(root, beta);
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
	};
}
