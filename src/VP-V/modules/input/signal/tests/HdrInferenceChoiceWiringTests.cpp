/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// F-8 wiring (2026-10-25; part of docs/design/hdr-inference-choice-callsites.patch): [vpv]
// hdr_inference through the configuration validator and the renderer's settings reader - its
// default, both values, an invalid value (kept, reported), the Original pathway forcing original,
// the settings dump line and the live-apply fingerprint. CPU only (the renderer DLL's test exports).
#include "pch.h"
#include "CppUnitTest.h"

#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <Windows.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace HdrChoiceWiring
	{
		inline std::string Here()
		{
			char here[MAX_PATH] = {};
			HMODULE self = nullptr;
			GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&Here), &self);
			GetModuleFileNameA(self, here, MAX_PATH);
			const std::string binary(here);
			return binary.substr(0, binary.find_last_of("\\/") + 1);
		}
	}

	TEST_CLASS(HdrInferenceChoiceWiringTests)
	{
	public:
		TEST_METHOD(ValidatorAcceptsTheChoiceInVpv)
		{
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("base", "hdr_inference", "vp") == Verdict::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("base", "hdr_inference", "original") == Verdict::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("base", "hdr_inference", "bill") == Verdict::Invalid);
			Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting("hdr_inference", "vp"),
				L"Bill purity negative control: Bill's base validator must not accept VP-V hdr_inference");
		}

		TEST_METHOD(RendererReadsDumpsAndFingerprintsHdrInference)
		{
			using namespace HdrChoiceWiring;
			const std::string folder = Here();
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll");
			struct ScopedLibrary
			{
				HMODULE handle = nullptr;
				~ScopedLibrary() { if (handle) FreeLibrary(handle); }
			};
			ScopedLibrary dll{ LoadLibraryExA(dllPath.c_str(), nullptr,
				LOAD_WITH_ALTERED_SEARCH_PATH) };
			Assert::IsNotNull(dll.handle, L"the renderer DLL next to the tests");
			using Export = int(__cdecl*)(const char*, char*, int);
			const auto describe = reinterpret_cast<Export>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			const auto fingerprintOf = reinterpret_cast<Export>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(describe));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf));
			int callIndex = 0;
			std::vector<std::string> writtenFiles;
			std::vector<std::string> writtenDirs;
			struct ScopedTempCleanup
			{
				std::vector<std::string>& files;
				std::vector<std::string>& dirs;
				~ScopedTempCleanup()
				{
					for (const std::string& path : files)
						DeleteFileA(path.c_str());
					for (const std::string& dir : dirs)
						RemoveDirectoryA(dir.c_str());
				}
			} tempCleanup{ writtenFiles, writtenDirs };
			auto call = [&](Export function, const std::string& keys) {
				const std::string runDir = folder + "vp-hdr-inference-wiring-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(callIndex++) + "\\";
				CreateDirectoryA(runDir.c_str(), nullptr);
				writtenDirs.push_back(runDir);
				const std::string hostPath = runDir + "VideoProcessor.cfg";
				writtenFiles.push_back(hostPath);
				{
					std::ofstream config(hostPath, std::ios::trunc | std::ios::binary);
					config << "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
				}
				if (!keys.empty())
				{
					const std::string vpvPath = runDir + "vpv.cfg";
					writtenFiles.push_back(vpvPath);
					std::ofstream sidecar(vpvPath, std::ios::trunc | std::ios::binary);
					sidecar << keys;
				}
				std::vector<char> buffer(1 << 20);
				const int length = function(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
				Assert::IsTrue(length > 0, L"the export ran");
				return std::string(buffer.data());
			};
			auto line = [](const std::string& dump) {
				const std::string key = "\nhdr_inference=";
				const size_t at = dump.find(key);
				if (at == std::string::npos) return std::string("(missing)");
				const size_t start = at + key.size();
				return dump.substr(start, dump.find('\n', start) - start);
			};
			Assert::AreEqual(std::string("vp"), line(call(describe, "")), L"default vp");
			Assert::AreEqual(std::string("original"), line(call(describe, "[vpv]\nhdr_inference: original\n")));
			Assert::AreEqual(std::string("vp"), line(call(describe, "[vpv]\nhdr_inference: vp\n")));
			Assert::AreEqual(std::string("vp"), line(call(describe, "[vpv]\nhdr_inference: maybe\n")), L"invalid: kept");
			Assert::AreEqual(std::string("original"), line(call(describe, "[vpv]\nhdr_inference: vp\npipeline_original_pathway: on\n")),
				L"the Original pathway selects Bill's heuristic");
			Assert::AreNotEqual(call(fingerprintOf, ""), call(fingerprintOf, "[vpv]\nhdr_inference: original\n"),
				L"the choice changes the fingerprint");
		}
	};
}
