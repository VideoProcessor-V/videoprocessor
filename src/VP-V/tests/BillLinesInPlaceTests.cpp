// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// P-BILL A1 (red contract). Bill's deleted lines go back in place, verbatim, with a VP-V guard in front of them; the
// guard handles only VP-V's own encodings / pathway and otherwise lets Bill's lines run.
//   S1 TryCreateAlphaFormatter: nullptr (fall through to Bill's throw) for every Bill encoding and for Nv12/P016 with
//      a DV tunnel; a two-plane formatter only for non-DV Nv12/P016; never throws.
//   S2 FillNativeAnalysisBytes: false (Bill's two lines run) and both outputs untouched for Bill encodings; true with
//      the Vpv::FileEncoding sizes for Nv12/P016 (Bill's VideoState::BytesPerRow throws for them).
//   S3 AnalyzeScene(HostImpl&, SceneDetectorResult& out, ...): on the Original pathway (a host with no ImplState)
//      returns false, leaves `out` byte-unchanged and never calls the detector (Bill's block then analyses).
// The bodies compile only into the renderer DLLs (VpvHostImpl.cpp), never into this test DLL, so the tests reach
// them through test-only exports of the Release renderer DLLs (both flavours), like
// VideoProcessorLibplaceboGetPostStallTelemetrySuppressedUntilForTest. Return codes: 1 = true / non-null,
// 0 = false / nullptr, -1 = the call threw (or, for AnalyzeScene, outSize != sizeof(SceneDetectorResult)).
// The pixel effect of S3, S4 and S5 is proven by the Original-pathway matrix gate, not here.

#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>
#include <DisplayMode.h>
#include <SceneDetector.h>
#include <VideoFrameEncoding.h>
#include <VideoState.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace BillLinesInPlaceTestsNs
{
	namespace
	{
		constexpr const char* kTryAlphaExport = "VideoProcessorLibplaceboTryCreateAlphaFormatterForTest";
		constexpr const char* kFillBytesExport = "VideoProcessorLibplaceboFillNativeAnalysisBytesForTest";
		constexpr const char* kAnalyzeExport = "VideoProcessorLibplaceboAnalyzeSceneUnregisteredHostForTest";

		using TryAlphaFn = int(__cdecl*)(VideoFrameEncoding encoding, bool dolbyVisionTunnel);
		using FillBytesFn = int(__cdecl*)(const VideoState* state, size_t* nativeBytes, size_t* nativeRowBytes);
		using AnalyzeFn = int(__cdecl*)(void* out, size_t outSize, uint32_t* analyzeCalls, uint32_t* resetCalls);

		constexpr size_t kSentinel = static_cast<size_t>(0x5A5A5A5A5A5A5A5Aull);

		// Bill's VideoFrameEncoding list (VideoFrameEncoding.h at 246353416): UNKNOWN .. P010, the last enumerator.
		std::vector<VideoFrameEncoding> BillEncodings()
		{
			std::vector<VideoFrameEncoding> all;
			for (int e = static_cast<int>(VideoFrameEncoding::UNKNOWN); e <= static_cast<int>(VideoFrameEncoding::P010); ++e)
				all.push_back(static_cast<VideoFrameEncoding>(e));
			return all;
		}

		std::wstring EncodingName(VideoFrameEncoding e)
		{
			return std::to_wstring(static_cast<int>(e));
		}

		VideoStateComPtr StateFor(VideoFrameEncoding encoding, unsigned width, unsigned height)
		{
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(width, height, false, 60000, 1001);
			state->videoFrameEncoding = encoding;
			return state;
		}

		struct RendererDll
		{
			HMODULE module = nullptr;
			~RendererDll() { if (module) FreeLibrary(module); }
		};

		// Loads one built renderer DLL (stable or Beta) beside / above this test DLL. Missing build = failure.
		void LoadRenderer(bool beta, RendererDll& dll)
		{
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&BillEncodings), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
			dll.module = LoadLibraryExW(pluginPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(dll.module, (L"Build the Release renderer DLLs before this test: " + pluginPath).c_str());
		}

		template <class Fn>
		Fn Export(const RendererDll& dll, const char* name)
		{
			const auto fn = reinterpret_cast<Fn>(GetProcAddress(dll.module, name));
			const std::string text = std::string("the renderer DLL exports ") + name;
			Assert::IsNotNull(reinterpret_cast<void*>(fn), std::wstring(text.begin(), text.end()).c_str());
			return fn;
		}

		std::string ReadRepoFile(const char* relative)
		{
			const std::string text = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + relative);
			const std::string what = std::string("readable: ") + relative;
			Assert::IsFalse(text.empty(), std::wstring(what.begin(), what.end()).c_str());
			return text;
		}

		bool Has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
	}

	TEST_CLASS(BillLinesInPlaceTests)
	{
	public:
		// S1. Fails when the guard claims a Bill encoding (Bill's throw / formatter never runs), when a DV tunnel on
		// Nv12/P016 gets the two-plane formatter, when non-DV Nv12/P016 loses it, or when the guard throws itself.
		TEST_METHOD(TryCreateAlphaFormatterClaimsOnlyNonDvTwoPlaneEncodings)
		{
			for (const bool beta : { false, true })
			{
				RendererDll dll;
				LoadRenderer(beta, dll);
				const auto tryAlpha = Export<TryAlphaFn>(dll, kTryAlphaExport);
				for (const VideoFrameEncoding e : BillEncodings())
					for (const bool dv : { false, true })
					{
						const int got = tryAlpha(e, dv);
						Assert::AreNotEqual(-1, got, (L"never throws: Bill encoding " + EncodingName(e)).c_str());
						Assert::AreEqual(0, got, (L"nullptr for Bill encoding " + EncodingName(e) + (dv ? L" (DV)" : L"")).c_str());
					}
				for (const VideoFrameEncoding e : { Vpv::FileEncoding::kNv12, Vpv::FileEncoding::kP016 })
				{
					Assert::AreEqual(0, tryAlpha(e, true), (L"nullptr with a DV tunnel: " + EncodingName(e)).c_str());
					Assert::AreEqual(1, tryAlpha(e, false), (L"a two-plane formatter without DV: " + EncodingName(e)).c_str());
				}
			}
		}

		// S2. Fails when the guard writes the outputs for a Bill encoding (Bill's two lines are skipped or
		// overwritten), when it returns true for one, or when Nv12/P016 get other sizes than Vpv::FileEncoding's.
		TEST_METHOD(FillNativeAnalysisBytesFillsOnlyTwoPlaneEncodings)
		{
			for (const bool beta : { false, true })
			{
				RendererDll dll;
				LoadRenderer(beta, dll);
				const auto fill = Export<FillBytesFn>(dll, kFillBytesExport);
				for (const VideoFrameEncoding e : BillEncodings())
				{
					const VideoStateComPtr state = StateFor(e, 1920, 1080);
					size_t bytes = kSentinel;
					size_t rowBytes = kSentinel;
					const int got = fill(state.get(), &bytes, &rowBytes);
					Assert::AreNotEqual(-1, got, (L"never throws: Bill encoding " + EncodingName(e)).c_str());
					Assert::AreEqual(0, got, (L"false for Bill encoding " + EncodingName(e)).c_str());
					Assert::IsTrue(bytes == kSentinel && rowBytes == kSentinel, (L"outputs untouched: " + EncodingName(e)).c_str());
				}
				for (const VideoFrameEncoding e : { Vpv::FileEncoding::kNv12, Vpv::FileEncoding::kP016 })
					for (const unsigned width : { 1920u, 3840u, 1278u })
					{
						const VideoStateComPtr state = StateFor(e, width, width * 9 / 16);
						const size_t expectBytes = Vpv::FileEncoding::BytesPerFrame(*state);
						const size_t expectRow = Vpv::FileEncoding::BytesPerRow(*state);
						Assert::IsTrue(expectBytes > 0 && expectRow > 0 && expectRow < expectBytes, L"a real two-plane layout");
						size_t bytes = kSentinel;
						size_t rowBytes = kSentinel;
						Assert::AreEqual(1, fill(state.get(), &bytes, &rowBytes), (L"true for " + EncodingName(e)).c_str());
						Assert::AreEqual(expectBytes, bytes, (L"BytesPerFrame for " + EncodingName(e)).c_str());
						Assert::AreEqual(expectRow, rowBytes, (L"BytesPerRow for " + EncodingName(e)).c_str());
					}
			}
		}

		// S3. The export instantiates VpvHostAccess::AnalyzeScene with a host type never registered in the VP-V host
		// store (no ImplState: the Original pathway) whose detector counts Analyze() and Reset(). Fails when the
		// guard analyses on the Original pathway (Bill's block would analyse a second time), writes `out`, claims the
		// site (true), or resets the detector without an armed sentinel.
		TEST_METHOD(AnalyzeSceneLeavesTheOriginalPathwayToBillsLines)
		{
			for (const bool beta : { false, true })
			{
				RendererDll dll;
				LoadRenderer(beta, dll);
				const auto analyze = Export<AnalyzeFn>(dll, kAnalyzeExport);
				std::vector<unsigned char> out(sizeof(SceneDetectorResult));
				for (size_t i = 0; i < out.size(); ++i)
					out[i] = static_cast<unsigned char>(0xA5 ^ i);
				const std::vector<unsigned char> before = out;
				uint32_t analyzeCalls = 0xFFFFFFFFu;
				uint32_t resetCalls = 0xFFFFFFFFu;
				const int got = analyze(out.data(), out.size(), &analyzeCalls, &resetCalls);
				Assert::AreNotEqual(-1, got, L"the export ran (no throw, sizeof(SceneDetectorResult) agrees)");
				Assert::AreEqual(0, got, L"Original pathway: AnalyzeScene returns false so Bill's block runs");
				Assert::IsTrue(std::memcmp(before.data(), out.data(), out.size()) == 0, L"`out` is byte-unchanged");
				Assert::AreEqual(0u, analyzeCalls, L"the guard never calls the detector's Analyze on the Original pathway");
				Assert::AreEqual(0u, resetCalls, L"no sentinel is armed for an unregistered host: no Reset");
				const int wrongSize = analyze(out.data(), out.size() - 1, &analyzeCalls, &resetCalls);
				Assert::AreEqual(-1, wrongSize, L"a size mismatch is refused (the byte check above is not vacuous)");
			}
		}

		// The VP-V copies of Bill's lines are deleted, not left beside the restored originals.
		TEST_METHOD(BillFallbackCopiesAreDeleted)
		{
			const char* const files[] = {
				"src\\VP-V\\host\\VpvHostState.h", "src\\VP-V\\host\\LvrHostThunk.inl", "src\\VP-V\\host\\LvrHostAccess.inl",
			};
			for (const char* file : files)
			{
				const std::string text = ReadRepoFile(file);
				const std::string where = std::string(" in ") + file;
				Assert::IsFalse(Has(text, "WaitForDequeueBillFallback"), std::wstring(where.begin(), where.end()).c_str());
				Assert::IsFalse(Has(text, "AnalyzeSceneBillFallback"), std::wstring(where.begin(), where.end()).c_str());
			}
		}

		// S6 / A3: Bill's factory text is back in Bill's file under a compile-time switch VP-V's header turns on, and
		// VP-V's factory no longer rewrites Bill's two log strings.
		TEST_METHOD(TheFactoryKeepsBillsLinesAndStrings)
		{
			const std::string exports = ReadRepoFile("src\\VideoProcessor-VPRenderer\\LibplaceboPluginExports.cpp");
			Assert::IsTrue(Has(exports, "#ifdef VPV_RENDERER_FACTORY // VPV-HOOK"), L"the factory switch in Bill's file");
			Assert::IsTrue(Has(exports, "DebugLog::Log(\"libplacebo plugin factory rejected a null renderer callback\");"));
			Assert::IsTrue(Has(exports, "DebugLog::Log(\"VP build identity: module=renderer commit=%ls branch=%ls dirty=%d build=%ls\","));
			Assert::IsTrue(Has(exports, "return new LibplaceboVideoRenderer("), L"Bill's constructor call in the #else branch");
			const std::string factoryHeader = ReadRepoFile("src\\VP-V\\modules\\control\\renderer\\VpvRendererFactory.h");
			Assert::IsTrue(Has(factoryHeader, "#define VPV_RENDERER_FACTORY 1"), L"VP-V's header switches the factory on");
			const std::string vpv = ReadRepoFile("src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
			Assert::IsFalse(Has(vpv, "VP build identity:"), L"VP-V does not emit (or extend) Bill's identity line");
			Assert::IsFalse(Has(vpv, "factory failed: rejected"), L"VP-V does not rewrite Bill's null-callback line");
			Assert::IsTrue(Has(vpv, "\"VP-V renderer identity: vpv_commit=%s vpv_build_id=%s\""), L"VP-V's own identity line");
		}
	};
}
