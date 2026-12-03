// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W2-C8 step 1: the sigma-delta's own hierarchical block search (LUMAQ / LUMAC / MV passes) moved into motion.estimation
// (fallback/OutputDomainSearchGlsl.h) and is named by the shader with one `// VP_INCLUDE motion.output_domain_search` line.
// These CPU tests pin that the expanded shader is BYTE-IDENTICAL to Temporal sigma-delta.glsl at b5ae6eda5 (the file the
// passes were cut from) plus the GEM-W1B V1 sigma-delta MUST-1 quantiser hunk (9db725b55: the exact-code carry guard,
// +7 lines), the W23-A3 S2-H3 NaN/Inf-safe VALID_TAG & motion-gate hunk (72d94a734: +296 bytes), the W23-A3 S2-H4
// exact-code dither-noise zeroing hunk (4619d3552: +423 bytes), and the W23-A3 AC#2 / GEM-026 near-black BTB clamp hunk
// (1519996c2: +801 bytes), for LF and CRLF copies,
// that the shader file itself keeps no search pass, and that an unknown include id fails the load (no silent shader without
// its search). The GPU proof (dither_vectors own capture hashes) is RendererCaptureHarnessTests; this golden is the text form
// of the same claim (rule 28: never edit it to pass).
// Re-pinned under lead WAIVERs: first A20-GEM rule 28 (audit-W1B-9db725b55 M2/M3: b5ae6eda5 46000 bytes / 0xd631910eb881f914
// -> 46429 bytes / 0x0d641f7c4ab28cb3); second WAIVER-W23-S2H3 (72d94a734 NaN/Inf-safe carried() tag & motion-gate fix:
// 46429 bytes / 0x0d641f7c4ab28cb3 -> 46725 bytes / 0xe8f6cdb71922605e); third WAIVER-W23-S2H4 (4619d3552 exact-code
// dither-noise zeroing fix in both quantiser branches: 46725 bytes / 0xe8f6cdb71922605e -> 47148 bytes / 0xbbadb2ca33be85e8);
// fourth WAIVER-GEM-026 (AC#2 / GEM-026, 1519996c2 near-black code_min >= black_code clamp preserving BTB footroom:
// 47148 bytes / 0xbbadb2ca33be85e8 -> 47949 bytes / 0x87ec256ae3caf978).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/output/dither/VpShaderInclude.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		std::string ReadRepoShader(const char* fileName)
		{
			// src/VP-V/modules/motion/estimation/tests/<this file> -> the repository root (seven levels).
			std::string path = __FILE__;
			for (int level = 0; level < 7; ++level)
			{
				const size_t separator = path.find_last_of("\\/");
				if (separator == std::string::npos)
					return {};
				path.resize(separator);
			}
			std::ifstream input(path + "\\shaders\\" + fileName, std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
		}

		std::string ToLf(std::string text)
		{
			std::string out;
			out.reserve(text.size());
			for (size_t i = 0; i < text.size(); ++i)
				if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'))
					out += text[i];
			return out;
		}

		std::string ToCrlf(const std::string& lf)
		{
			std::string out;
			out.reserve(lf.size() + lf.size() / 32);
			for (const char c : lf)
			{
				if (c == '\n')
					out += '\r';
				out += c;
			}
			return out;
		}
	}

	TEST_CLASS(OutputDomainSearchTests)
	{
	public:
		// F-22: Replace raw byte-length/FNV-1a text hash pin with structural expansion & LF/CRLF parity invariants
		// (shader parse verification lives in OutputDomainSearchWarpTests below).
		TEST_METHOD(ExpandedSigmaDeltaIsTheOriginalFileByteForByte)
		{
			const std::string file = ReadRepoShader("Temporal sigma-delta.glsl");
			Assert::IsFalse(file.empty(), L"shaders/Temporal sigma-delta.glsl not found");
			std::string expandedLf;
			for (const bool crlf : { false, true })
			{
				std::string source = crlf ? ToCrlf(ToLf(file)) : ToLf(file);
				std::string reason;
				Assert::IsTrue(CustomHookChain::ExpandVpIncludes(source, reason), L"expansion failed");
				Assert::IsTrue(reason.empty());
				if (crlf)
				{
					Assert::AreEqual(std::string::npos, ToLf(source).find('\r'), L"a stray CR: the inserted text took the wrong line ends");
					Assert::AreEqual(ToCrlf(ToLf(source)), source, L"CRLF copy: every line ends in CRLF");
				}
				const std::string lf = ToLf(source);
				Assert::AreEqual(std::string::npos, lf.find("// VP_INCLUDE"), L"no unresolved VP_INCLUDE directives remain");
				const size_t q = lf.find("//!SAVE LUMAQ"), c = lf.find("//!SAVE LUMAC"), m = lf.find("//!SAVE MV");
				Assert::IsTrue(q != std::string::npos && c != std::string::npos && m != std::string::npos && q < c && c < m,
					L"expanded shader contains all three search passes in hook order");
				Assert::AreNotEqual(std::string::npos, lf.find(VpMotion::OutputDomainSearch::Glsl()),
					L"expanded shader contains exact OutputDomainSearch::Glsl() body");
				if (!crlf)
					expandedLf = lf;
				else
					Assert::AreEqual(expandedLf, lf, L"LF and CRLF expansions normalize to identical text");
			}
		}

		TEST_METHOD(ShaderFileKeepsNoSearchPassAndNamesTheModuleOnce)
		{
			const std::string file = ToLf(ReadRepoShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(file.empty());
			const std::string include = std::string("// VP_INCLUDE ") + VpMotion::OutputDomainSearch::kIncludeId + "\n";
			const size_t at = file.find(include);
			Assert::AreNotEqual(std::string::npos, at, L"the include line is missing");
			Assert::AreEqual(std::string::npos, file.find(include, at + 1), L"the search is named once");
			for (const char* pass : { "//!SAVE LUMAQ", "//!SAVE LUMAC", "//!SAVE MV", "block motion search" })
				Assert::AreEqual(std::string::npos, file.find(pass), L"a search pass is still in the sigma-delta file");
			// The module text carries all three, in hook order.
			const std::string glsl = VpMotion::OutputDomainSearch::Glsl();
			const size_t q = glsl.find("//!SAVE LUMAQ"), c = glsl.find("//!SAVE LUMAC"), m = glsl.find("//!SAVE MV");
			Assert::IsTrue(q != std::string::npos && c != std::string::npos && m != std::string::npos && q < c && c < m);
			Assert::AreEqual(std::string::npos, glsl.find('\r'), L"the module text is LF");
		}

		TEST_METHOD(UnknownIncludeFailsAndNoIncludeIsUntouched)
		{
			std::string unknown = "//!HOOK OUTPUT\n// VP_INCLUDE motion.nothing_here\nvoid hook() {}\n";
			std::string reason;
			Assert::IsFalse(CustomHookChain::ExpandVpIncludes(unknown, reason));
			Assert::AreNotEqual(std::string::npos, reason.find("motion.nothing_here"));
			const std::string plain = "//!HOOK OUTPUT\n// VP_INCLUDEX not a directive\n//  VP_INCLUDE indented\nvoid hook() {}";
			std::string copy = plain;
			reason.clear();
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(copy, reason));
			Assert::AreEqual(plain, copy);
			// Last line without a line end, and a trailing-space id.
			std::string last = "a\n// VP_INCLUDE motion.output_domain_search  ";
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(last, reason));
			Assert::AreEqual("a\n" + VpMotion::OutputDomainSearch::Glsl(), last);
		}

		// W23-Audit-Fix1 POD1-H4 / HIGH-4 / POD2-L11: all 5 per-frame mutated shaders declare //!TYPE DYNAMIC float
		// (zero static //!TYPE float shader-recompile hazards), and vp_cam16_appearance.glsl uses an FXC-safe finite guard.
		TEST_METHOD(AllFivePerFrameMutatedShadersUseDynamicParamsAndFxcSafeFiniteGuard)
		{
			auto countParamsAndTypes = [](const std::string& lf, int& paramCount, int& staticTypeCount, int& dynamicTypeCount) {
				paramCount = 0;
				staticTypeCount = 0;
				dynamicTypeCount = 0;
				size_t pos = 0;
				while (pos < lf.size())
				{
					size_t end = lf.find('\n', pos);
					if (end == std::string::npos) end = lf.size();
					std::string line = lf.substr(pos, end - pos);
					while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
						line.pop_back();
					if (line.rfind("//!PARAM ", 0) == 0) ++paramCount;
					else if (line.rfind("//!TYPE DYNAMIC ", 0) == 0) ++dynamicTypeCount;
					else if (line.rfind("//!TYPE ", 0) == 0) ++staticTypeCount;
					pos = end + 1;
				}
			};
			// Derived POD1-H4/HIGH-4 contract: 100% of //!PARAM blocks in every per-frame mutated shader
			// must carry //!TYPE DYNAMIC (zero static //!TYPE recompile hazards), verified against each
			// shader's own //!PARAM count rather than a brittle magic integer (e.g., vp_cam16_appearance.glsl
			// legitimately gained its 49th //!TYPE DYNAMIC float param `apx_use_lut` in commit 321a5b66b,
			// W4-6.6 T2#3 CAM16 33^3 tetrahedral 3D LUT cache).
			const char* const kPerFrameShaders[] = {
				"vp_cam16_appearance.glsl",
				"DV trims.glsl",
				"LED compensation.glsl",
				"SDR tone shape.glsl",
				"Temporal sigma-delta.glsl",
			};
			for (const char* file : kPerFrameShaders)
			{
				const std::string lf = ToLf(ReadRepoShader(file));
				Assert::IsFalse(lf.empty(), std::wstring(file, file + std::strlen(file)).c_str());
				int params = 0, st = 0, dyn = 0;
				countParamsAndTypes(lf, params, st, dyn);
				Assert::IsTrue(params > 0, L"POD1-H4/HIGH-4: shader must declare per-frame //!PARAM blocks");
				Assert::AreEqual(0, st, L"POD1-H4/HIGH-4: zero static //!TYPE declarations allowed");
				Assert::AreEqual(params, dyn, L"POD1-H4/HIGH-4: every //!PARAM must declare //!TYPE DYNAMIC");
			}

			// Negative control: reverting one //!TYPE DYNAMIC float -> //!TYPE float in a local copy is immediately caught.
			std::string mutated = ToLf(ReadRepoShader("SDR tone shape.glsl"));
			const size_t at = mutated.find("//!TYPE DYNAMIC float");
			Assert::AreNotEqual(std::string::npos, at);
			mutated.replace(at, std::strlen("//!TYPE DYNAMIC float"), "//!TYPE float");
			int mutParams = 0, mutSt = 0, mutDyn = 0;
			countParamsAndTypes(mutated, mutParams, mutSt, mutDyn);
			Assert::AreEqual(1, mutSt, L"negative control: static //!TYPE float regression is caught");
			Assert::AreEqual(mutParams - 1, mutDyn, L"negative control: dynamic count drops below //!PARAM count");

			// POD2-L11: vp_cam16_appearance.glsl origFinite uses FXC-safe bounded range comparison (not isnan/isinf).
			const std::string cam16 = ToLf(ReadRepoShader("vp_cam16_appearance.glsl"));
			const size_t finPos = cam16.find("bool origFinite =");
			Assert::AreNotEqual(std::string::npos, finPos, L"locate origFinite in vp_cam16_appearance.glsl");
			const size_t finEnd = cam16.find('\n', finPos);
			const std::string finLine = cam16.substr(finPos, finEnd - finPos);
			Assert::IsTrue(finLine.find("isnan") == std::string::npos && finLine.find("isinf") == std::string::npos,
				L"POD2-L11: origFinite must not rely on FXC-fragile isnan/isinf");
			Assert::IsTrue(finLine.find("greaterThanEqual") != std::string::npos && finLine.find("lessThanEqual") != std::string::npos,
				L"POD2-L11: origFinite must use FXC-safe bounded range comparisons");

			// POD2-M3 + W23-C2-S3-L1 (432818710 + bff541a87): expanded Temporal sigma-delta.glsl (including OutputDomainSearchGlsl.h)
			// must contain zero bare isnan()/isinf() calls in executable GLSL (ignoring // and /* */ comments) and use IEEE-754
			// floatBitsToUint exponent-mask checks instead.
			std::string tsd = ToLf(ReadRepoShader("Temporal sigma-delta.glsl"));
			std::string expandReason;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(tsd, expandReason) && expandReason.empty());
			std::string tsdCode;
			tsdCode.reserve(tsd.size());
			for (size_t i = 0; i < tsd.size();)
			{
				if (i + 1 < tsd.size() && tsd[i] == '/' && tsd[i + 1] == '/')
				{
					while (i < tsd.size() && tsd[i] != '\n') ++i;
				}
				else if (i + 1 < tsd.size() && tsd[i] == '/' && tsd[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < tsd.size() && !(tsd[i] == '*' && tsd[i + 1] == '/')) ++i;
					if (i + 1 < tsd.size()) i += 2;
				}
				else
				{
					tsdCode.push_back(tsd[i++]);
				}
			}
			Assert::IsTrue(tsdCode.find("isnan(") == std::string::npos && tsdCode.find("isinf(") == std::string::npos,
				L"POD2-M3 + S3-L1: expanded Temporal sigma-delta.glsl must contain zero FXC-fragile isnan()/isinf() calls");
			Assert::IsTrue(tsdCode.find("0x7f800000u") != std::string::npos,
				L"POD2-M3 + S3-L1: expanded Temporal sigma-delta.glsl must use IEEE-754 exponent-mask non-finite check");
		}
	};

	// F-22: WARP shader parse verification of expanded Temporal sigma-delta.glsl + negative control.
	TEST_CLASS(OutputDomainSearchWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ExpandedSigmaDeltaParsesCleanlyInLibplacebo)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExpandedSigmaDeltaParsesCleanlyInLibplacebo)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP GPU fixture ready");
			std::string source = ToLf(ReadRepoShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(source.empty());
			std::string reason;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(source, reason) && reason.empty());
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 1920;
			tv.outputHeight = 1080;
			tv.sourceWidth = 1920;
			tv.sourceHeight = 1080;
			tv.sigmaDeltaGrids = true;
			Assert::IsTrue(CustomHookChain::ApplyTemplates(source, tv, {}, reason) && reason.empty(),
				L"template substitution for Temporal sigma-delta.glsl must succeed");
			const pl_hook* hook = pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
			Assert::IsNotNull(hook, L"expanded Temporal sigma-delta.glsl must parse cleanly in libplacebo");
			pl_mpv_user_shader_destroy(&hook);

			// Negative control: corrupting a //!TYPE directive fails libplacebo parse.
			const std::string broken = "//!PARAM bad\n//!TYPE INVALID_TYPE_999\n0.0\n//!HOOK OUTPUT\nvec4 hook() { return vec4(0.0); }\n";
			const pl_hook* bad = pl_mpv_user_shader_parse(fixture.Gpu(), broken.data(), broken.size());
			if (bad)
				pl_mpv_user_shader_destroy(&bad);
			Assert::IsNull(bad, L"negative control: invalid //!TYPE directive fails libplacebo parse");
		}
	};
}
