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

#include <algorithm>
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

		// Bill 246353416 LibplaceboPluginExports.cpp:47-55, verbatim (Bill's 9 lines: the constructor call and the
		// try block's closing brace). The repository stores LF; the checkout's CRs are folded out before comparing.
		constexpr const char* kBillFactoryLines =
			"\t\treturn new LibplaceboVideoRenderer(\n"
			"\t\t\t*callback,\n"
			"\t\t\trendererGeneration,\n"
			"\t\t\tvideoHwnd,\n"
			"\t\t\ttimingClock,\n"
			"\t\t\tuseFrameQueue,\n"
			"\t\t\tframeQueueMaxSize,\n"
			"\t\t\tvideoConversionOverride);\n"
			"\t}\n";
		// Bill 246353416:56, the line after Bill's block, and Bill's try opening (:45-46).
		constexpr const char* kBillCatchLine = "\tcatch (const std::exception& e)\n";
		constexpr const char* kBillTryOpen = "\n\ttry\n\t{\n";
		constexpr const char* kBillNullCallbackLine = "DebugLog::Log(\"libplacebo plugin factory rejected a null renderer callback\");";

		std::string WithoutCarriageReturns(std::string text)
		{
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			return text;
		}

		// HOOK-P3-GATES-EXPORTS form of the factory's try block: Bill's try opening, then VP-V's one unconditional
		// `return Vpv::CreateRenderer(...)` statement, then Bill's 9 lines verbatim (unreachable), then Bill's catch.
		// No preprocessor switch remains. Returns an empty string when the text has that form, else the first problem.
		std::wstring FactoryFormProblem(const std::string& rawExports)
		{
			const std::string text = WithoutCarriageReturns(rawExports);
			if (Has(text, "VPV_RENDERER_FACTORY"))
				return L"the dead VPV_RENDERER_FACTORY switch is gone from Bill's file";
			const size_t bill = text.find(kBillFactoryLines);
			if (bill == std::string::npos)
				return L"Bill's 9 factory lines are byte-identical to 246353416:47-55";
			if (text.find(kBillFactoryLines, bill + 1) != std::string::npos)
				return L"Bill's factory lines appear once";
			const size_t afterBill = bill + std::strlen(kBillFactoryLines);
			if (text.compare(afterBill, std::strlen(kBillCatchLine), kBillCatchLine) != 0)
				return L"Bill's catch follows Bill's lines directly";
			const size_t tryOpen = text.rfind(kBillTryOpen, bill);
			if (tryOpen == std::string::npos)
				return L"Bill's try block opens before Bill's lines";
			const size_t nullCheck = text.find(kBillNullCallbackLine);
			if (nullCheck == std::string::npos || nullCheck > tryOpen)
				return L"Bill's null-callback line runs before the try block";
			const size_t bodyStart = tryOpen + std::strlen(kBillTryOpen);
			const std::string vpv = text.substr(bodyStart, bill - bodyStart);
			if (vpv.compare(0, std::strlen("\t\treturn Vpv::CreateRenderer("), "\t\treturn Vpv::CreateRenderer(") != 0)
				return L"VP-V's `return Vpv::CreateRenderer(` is the first statement of the try block";
			if (std::count(vpv.begin(), vpv.end(), ';') != 1)
				return L"VP-V's return is the only statement before Bill's lines";
			if (vpv.find_first_of("#{}?") != std::string::npos || Has(vpv, "if (") || Has(vpv, "if("))
				return L"VP-V's return is unconditional (no preprocessor, block, if or ?: before Bill's lines)";
			if (!Has(vpv, "*callback") || !Has(vpv, "videoConversionOverride)"))
				return L"VP-V's return forwards the factory's arguments";
			return L"";
		}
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
					const int got = fill(state.p, &bytes, &rowBytes);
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
						Assert::AreEqual(1, fill(state.p, &bytes, &rowBytes), (L"true for " + EncodingName(e)).c_str());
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
				"src\\VP-V\\host\\LvrHostInternal.h", "src\\VP-V\\host\\LvrHostTeardown.h",
				"src\\VP-V\\host\\VpvHostStore.cpp", "src\\VP-V\\host\\LvrHostTeardown.cpp",
				"src\\VP-V\\host\\LvrHostSubsystemBridges.cpp", "src\\VP-V\\host\\LvrHostSettingsAndPathway.cpp",
				"src\\VP-V\\host\\LvrHostIngressAndQueue.cpp", "src\\VP-V\\host\\LvrHostRenderEntrance.cpp",
				"src\\VP-V\\host\\LvrHostStatusAndDiagnostics.cpp",
			};
			for (const char* file : files)
			{
				const std::string text = ReadRepoFile(file);
				const std::string where = std::string(" in ") + file;
				Assert::IsFalse(Has(text, "WaitForDequeueBillFallback"), std::wstring(where.begin(), where.end()).c_str());
				Assert::IsFalse(Has(text, "AnalyzeSceneBillFallback"), std::wstring(where.begin(), where.end()).c_str());
			}
		}

		// S6 / A3, as amended by HOOK-P3-GATES-EXPORTS: VP-V's factory return comes first and unconditionally in Bill's
		// try block, Bill's 9 factory lines follow byte-identical to 246353416 (compiled, unreachable), the dead
		// VPV_RENDERER_FACTORY switch is gone, and VP-V's factory no longer rewrites Bill's two log strings.
		TEST_METHOD(TheFactoryKeepsBillsLinesAndStrings)
		{
			const std::string exports = ReadRepoFile("src\\VideoProcessor-VPRenderer\\LibplaceboPluginExports.cpp");
			const std::wstring problem = FactoryFormProblem(exports);
			Assert::IsTrue(problem.empty(), (L"factory form: " + problem).c_str());
			Assert::IsTrue(Has(exports, "DebugLog::Log(\"libplacebo plugin factory rejected a null renderer callback\");"));
			Assert::IsTrue(Has(exports, "DebugLog::Log(\"VP build identity: module=renderer commit=%ls branch=%ls dirty=%d build=%ls\","));
			const std::string factoryHeader = ReadRepoFile("src\\VP-V\\modules\\control\\renderer\\VpvRendererFactory.h");
			Assert::IsFalse(Has(factoryHeader, "VPV_RENDERER_FACTORY"), L"VP-V's header no longer defines (or describes) the dead switch");
			Assert::IsTrue(Has(factoryHeader, "IVideoRenderer* CreateRenderer("), L"VP-V's header still declares the factory");
			const std::string vpv = ReadRepoFile("src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
			Assert::IsFalse(Has(vpv, "VP build identity:"), L"VP-V does not emit (or extend) Bill's identity line");
			Assert::IsFalse(Has(vpv, "factory failed: rejected"), L"VP-V does not rewrite Bill's null-callback line");
			Assert::IsTrue(Has(vpv, "\"VP-V renderer identity: vpv_commit=%s vpv_build_id=%s\""), L"VP-V's own identity line");
		}

		// Negative controls for the factory-form pin above: the agreed form passes (LF and CRLF); a reintroduced
		// #ifdef, a mutated or missing Bill line, Bill's lines placed first, a conditional VP-V return and a
		// duplicated Bill block each fail.
		TEST_METHOD(TheFactoryFormPinRejectsMutations)
		{
			const std::string head = "#include <VP-V/modules/control/renderer/VpvRendererFactory.h> // VPV-HOOK\n{\n"
				"\tif (!callback)\n\t{\n\t\t" + std::string(kBillNullCallbackLine) + "\n\t\treturn nullptr;\n\t}\n";
			const std::string vpvReturn = "\t\treturn Vpv::CreateRenderer(*callback, rendererGeneration, videoHwnd, timingClock, // VPV-HOOK\n"
				"\t\t\tuseFrameQueue, frameQueueMaxSize, videoConversionOverride); // VPV-HOOK\n";
			const std::string bill = kBillFactoryLines;
			const std::string tail = std::string(kBillCatchLine) + "\t{\n\t}\n\treturn nullptr;\n}\n";
			const std::string good = head + "\ttry\n\t{\n" + vpvReturn + bill + tail;
			Assert::IsTrue(FactoryFormProblem(good).empty(), (L"good form: " + FactoryFormProblem(good)).c_str());
			std::string crlf;
			for (const char c : good) { if (c == '\n') crlf += '\r'; crlf += c; }
			Assert::IsTrue(FactoryFormProblem(crlf).empty(), L"good form with CRLF line ends");

			auto replaced = [&](const char* from, const char* to)
			{
				std::string text = good;
				const size_t at = text.find(from);
				Assert::IsTrue(at != std::string::npos, L"the mutation applies");
				return text.replace(at, std::strlen(from), to);
			};
			const std::string mutants[] = {
				// The old #ifdef form, reintroduced.
				head + "\ttry\n\t{\n#ifdef VPV_RENDERER_FACTORY // VPV-HOOK\n" + vpvReturn + "#else // VPV-HOOK\n" +
					bill.substr(0, bill.size() - 3) + "#endif // VPV-HOOK\n\t}\n" + tail,
				// A switch under another name.
				head + "\ttry\n\t{\n#if 1\n" + vpvReturn + "#endif\n" + bill + tail,
				// Mutated Bill lines.
				replaced("\t\t\tvideoHwnd,\n", "\t\t\tvideoHwnd ,\n"),
				replaced("\t\t\ttimingClock,\n", "\t\t\tnullptr,\n"),
				replaced("\t\treturn new LibplaceboVideoRenderer(\n", "\t\treturn new LibplaceboVideoRenderer(\n\t\t\t// VPV-HOOK\n"),
				replaced("\t\t\tvideoConversionOverride);\n\t}\n\tcatch", "\t\t\tvideoConversionOverride);\n\t}\n\n\tcatch"),
				// Bill's lines removed.
				head + "\ttry\n\t{\n" + vpvReturn + "\t}\n" + tail,
				// Bill's lines first, VP-V's return after them.
				head + "\ttry\n\t{\n" + bill.substr(0, bill.size() - 3) + vpvReturn + "\t}\n" + tail,
				// VP-V's return made conditional.
				head + "\ttry\n\t{\n\t\tif (useFrameQueue)\n" + vpvReturn + bill + tail,
				head + "\ttry\n\t{\n\t\t{\n" + vpvReturn + "\t\t}\n" + bill + tail,
				// A switch or a second statement inside VP-V's region, after its return line.
				replaced("// VPV-HOOK\n\t\t\tuseFrameQueue", "// VPV-HOOK\n#if 1\n\t\t\tuseFrameQueue"),
				replaced("videoConversionOverride); // VPV-HOOK\n", "videoConversionOverride); // VPV-HOOK\n\t\tLog();\n"),
				// Another statement before VP-V's return, or no VP-V return at all.
				head + "\ttry\n\t{\n\t\tLog();\n" + vpvReturn + bill + tail,
				head + "\ttry\n\t{\n" + bill + tail,
				// Bill's block duplicated.
				good + "\ttry\n\t{\n" + bill + tail,
			};
			int index = 0;
			for (const std::string& mutant : mutants)
			{
				Assert::IsFalse(FactoryFormProblem(mutant).empty(), (L"mutant " + std::to_wstring(index) + L" is rejected").c_str());
				++index;
			}
		}
	};
}
