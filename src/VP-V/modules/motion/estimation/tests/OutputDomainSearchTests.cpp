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
// Current state (N-11, LS-MO-TESTS): F-22 removed the whole-file pin above, so no test here claims the whole expanded
// file is byte-identical any more. What is pinned: the moved SEARCH BLOCK against a frozen b5ae6eda5 reference plus the
// recorded hunks (ExpandedSearchBlockIsTheB5ae6eda5PassesPlusTheRecordedHunks), include resolution / hook order / LF-CRLF
// parity, and the shader-file structure.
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

		// N-11: the frozen reference text of the moved search block (the W2-C8 move identity), kept as its size and
		// FNV-1a 64. Source: `git show b5ae6eda5:"shaders/Temporal sigma-delta.glsl"`, LF, lines 387-789 (the LUMAQ,
		// LUMAC and MV passes the module text was cut from), joined without the final line end: 15900 bytes,
		// 0xbde3b55d5cb98334. Rule 28: never edit these to pass; a deliberate change to the search re-pins them with a
		// recorded hunk below and a measured, owner-visible reason.
		constexpr size_t kB5aeSearchBlockBytes = 15900;
		constexpr uint64_t kB5aeSearchBlockFnv1a = 0xbde3b55d5cb98334ull;

		// The recorded edits to the block since the move (POD2-M3 432818710 + W23-C2-S3-L1 bff541a87 + 62e87d77c
		// INSTANCE_STAMP / IEEE-754 finiteness / unconditional !prev_valid MVPREV init). `now` is the text in the
		// module today, `atB5ae` the exact matching text at b5ae6eda5.
		struct RecordedHunk
		{
			const char* now;
			const char* atB5ae;
		};
		const RecordedHunk kRecordedHunks[] = {
			{ "    bool have_prev = !ods_nonfinite4(mp) && abs(mp.a - INSTANCE_STAMP) < 0.25;",
				"    bool have_prev = abs(mp.a - VALID_TAG) < 1e-3 && !any(isnan(mp.xy));" },
			{ "#define VALID_TAG (0.25 + 0.0078125 * mod(floor(instance_tag), 64.0))\n"
				"// Exact 24-bit instance stamp stored in rgba32f LQPREV(1,0).a, MVPREV.a, and PREV/PREV_NEXT.a,\n"
				"// strictly outside [0, 1] so recycled FBO alpha and >64 hook wraparound never collide (D4 #1).\n"
				"#define INSTANCE_STAMP (1024.0 + mod(floor(instance_tag), 16776192.0))\n"
				"// IEEE-754 bit-pattern non-finite check (immune to D3D11/FXC fast-math eliding isnan()/isinf()).\n"
				"bool ods_nonfinite(float v) { return (floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u; }\n"
				"bool ods_nonfinite3(vec3 v) { return ods_nonfinite(v.x) || ods_nonfinite(v.y) || ods_nonfinite(v.z); }\n"
				"bool ods_nonfinite4(vec4 v) { return ods_nonfinite3(v.xyz) || ods_nonfinite(v.w); }",
				"#define VALID_TAG (0.25 + 0.0078125 * mod(floor(instance_tag), 64.0))" },
			{ "    float v = imageLoad(LQPREV, p).r;\n"
				"    return ods_nonfinite(v) ? 0.0 : v;",
				"    return imageLoad(LQPREV, p).r;" },
			{ "    ivec2 psize = last_in_a_ ? imageSize(PREV) : imageSize(PREV_NEXT);\n"
				"    p = clamp(p, ivec2(0), max(ivec2(0), min(full_size, psize) - ivec2(1)));",
				"    p = clamp(p, ivec2(0), min(full_size, imageSize(PREV_NEXT)) - ivec2(1));" },
			{ "    vec4 ps = last_in_a_ ? imageLoad(PREV, p) : imageLoad(PREV_NEXT, p);\n"
				"    if (ods_nonfinite4(ps) || !(abs(ps.a - INSTANCE_STAMP) < 0.25))\n"
				"        return 0.0;\n"
				"    return dot(ps.rgb, vec3(0.2126, 0.7152, 0.0722)) * to8;",
				"    return dot((last_in_a_ ? imageLoad(PREV, p) : imageLoad(PREV_NEXT, p)).rgb, vec3(0.2126, 0.7152, 0.0722)) * to8;" },
			{ "    float v = imageLoad(LQPREV, p).b;\n"
				"    return ods_nonfinite(v) ? 0.0 : v;",
				"    return imageLoad(LQPREV, p).b;" },
			{ "    prev_valid = !ods_nonfinite4(tag) && abs(tag.g - VALID_TAG) < 1e-3;\n"
				"    if (prev_valid && lq_size.x > 1 && imageSize(LQPREV).x > 1) {\n"
				"        float lq1_inst = imageLoad(LQPREV, ivec2(1, 0)).a;\n"
				"        prev_valid = !ods_nonfinite(lq1_inst) && abs(lq1_inst - INSTANCE_STAMP) < 0.25;\n"
				"    }\n"
				"    last_in_a_ = prev_valid && tag.a > 0.5;\n"
				"    // D4 #1: initialize MVPREV whenever !prev_valid regardless of motion_compensation/vector_source/static_refresh\n"
				"    // so recycled/uninitialized VRAM never leaks into a later fallback search.\n"
				"    if (lead && inside && !prev_valid)\n"
				"        imageStore(MVPREV, block, vec4(0.0, 0.0, 0.0, INSTANCE_STAMP));\n"
				"    bool run_search = inside && searching && prev_valid;\n"
				"    if (lead && inside && !run_search) {\n"
				"        if (motion_compensation < 0.5) {\n"
				"            imageStore(out_image, block, vec4(0.0));\n"
				"        } else if (vector_source > 0.5) {\n"
				"            vec4 e = texelFetch(VPVEC, min(block, textureSize(VPVEC, 0) - ivec2(1)), 0);\n"
				"            bool usable = !ods_nonfinite3(e.xyz);\n"
				"            imageStore(out_image, block, usable ? vec4(round(e.xy), e.z > 0.5 ? 1.0 : 0.0, 0.0) : vec4(0.0));\n"
				"        } else {\n"
				"            imageStore(out_image, block, vec4(0.0));\n"
				"        }\n"
				"    }",
				"    prev_valid = abs(tag.g - VALID_TAG) < 1e-3 && !isnan(tag.r);\n"
				"    last_in_a_ = tag.a > 0.5;\n"
				"    bool run_search = inside && searching && prev_valid;\n"
				"    if (lead && inside && !run_search) {\n"
				"        if (motion_compensation < 0.5) {\n"
				"            imageStore(out_image, block, vec4(0.0));\n"
				"        } else if (vector_source > 0.5) {\n"
				"            vec4 e = texelFetch(VPVEC, min(block, textureSize(VPVEC, 0) - ivec2(1)), 0);\n"
				"            bool usable = !any(isnan(e.xyz));\n"
				"            imageStore(out_image, block, usable ? vec4(round(e.xy), e.z > 0.5 ? 1.0 : 0.0, 0.0) : vec4(0.0));\n"
				"        } else if (static_refresh > 0.5) {\n"
				"            imageStore(out_image, block, vec4(0.0));\n"
				"        } else {\n"
				"            imageStore(out_image, block, vec4(0.0));\n"
				"            imageStore(MVPREV, block, vec4(0.0, 0.0, 0.0, VALID_TAG));\n"
				"        }\n"
				"    }" },
			{ "    ivec2 rsize = last_in_a_ ? imageSize(RESID) : imageSize(RESID_NEXT);\n"
				"    ivec2 psize = last_in_a_ ? imageSize(PREV) : imageSize(PREV_NEXT);\n"
				"    ivec2 tagpos = clamp(corner, ivec2(0), max(ivec2(0), min(rsize, psize) - ivec2(1)));\n"
				"    vec4 rtag = last_in_a_ ? imageLoad(RESID, tagpos) : imageLoad(RESID_NEXT, tagpos);\n"
				"    vec4 ptag = last_in_a_ ? imageLoad(PREV, tagpos) : imageLoad(PREV_NEXT, tagpos);\n"
				"    bool refine = run_search && !ods_nonfinite4(rtag) && !ods_nonfinite4(ptag) &&\n"
				"        abs(rtag.a - VALID_TAG) < 1e-3 && abs(ptag.a - INSTANCE_STAMP) < 0.25;",
				"    ivec2 tagpos = clamp(corner, ivec2(0), imageSize(RESID_NEXT) - ivec2(1));\n"
				"    bool refine = run_search && abs((last_in_a_ ? imageLoad(RESID, tagpos) : imageLoad(RESID_NEXT, tagpos)).a - VALID_TAG) < 1e-3;" },
			{ "            imageStore(MVPREV, block, vec4(vec2(best), confidence, INSTANCE_STAMP));",
				"            imageStore(MVPREV, block, vec4(vec2(best), confidence, VALID_TAG));" },
		};

		uint64_t Fnv1a64(const std::string& text)
		{
			uint64_t hash = 0xcbf29ce484222325ull;
			for (const char c : text)
			{
				hash ^= static_cast<uint8_t>(c);
				hash *= 0x100000001b3ull;
			}
			return hash;
		}

		// The search block of an expanded, LF sigma-delta text: from the //!HOOK OUTPUT that opens the LUMAQ pass to the
		// end of the MV pass (the blank line before the next //!HOOK). Empty when a marker is missing.
		std::string SearchBlockOf(const std::string& expandedLf)
		{
			const size_t lumaq = expandedLf.find("//!SAVE LUMAQ");
			if (lumaq == std::string::npos)
				return {};
			const size_t begin = expandedLf.rfind("//!HOOK OUTPUT", lumaq);
			const size_t mv = expandedLf.find("//!SAVE MV", lumaq);
			if (begin == std::string::npos || mv == std::string::npos)
				return {};
			const size_t end = expandedLf.find("\n\n//!HOOK", mv);
			if (end == std::string::npos)
				return {};
			return expandedLf.substr(begin, end - begin);
		}

		// True when `block` is the b5ae6eda5 text plus exactly the recorded hunks: every `now` line occurs once (as a
		// whole line), and undoing them gives the frozen size and hash. `why` names the first mismatch.
		bool SearchBlockIsB5aePlusRecordedHunks(const std::string& block, std::wstring& why)
		{
			std::string undone = "\n" + block + "\n";
			for (const RecordedHunk& hunk : kRecordedHunks)
			{
				const std::string now = std::string("\n") + hunk.now + "\n";
				const size_t at = undone.find(now);
				if (at == std::string::npos || undone.find(now, at + 1) != std::string::npos)
				{
					why = L"a recorded hunk line is not in the block exactly once";
					return false;
				}
				undone.replace(at, now.size(), std::string("\n") + hunk.atB5ae + "\n");
			}
			undone = undone.substr(1, undone.size() - 2);
			if (undone.size() != kB5aeSearchBlockBytes)
			{
				why = L"size differs from the b5ae6eda5 search block: " + std::to_wstring(undone.size()) + L" bytes";
				return false;
			}
			if (Fnv1a64(undone) != kB5aeSearchBlockFnv1a)
			{
				why = L"text differs from the b5ae6eda5 search block (FNV-1a 64)";
				return false;
			}
			return true;
		}
	}

	TEST_CLASS(OutputDomainSearchTests)
	{
	public:
		// F-22: Replace raw byte-length/FNV-1a text hash pin with structural expansion & LF/CRLF parity invariants
		// (shader parse verification lives in OutputDomainSearchWarpTests below).
		// N-11: renamed from ExpandedSigmaDeltaIsTheOriginalFileByteForByte; it checks include resolution, hook order and
		// LF / CRLF parity only. The move identity is ExpandedSearchBlockIsTheB5ae6eda5PassesPlusTheRecordedHunks.
		TEST_METHOD(ExpandedSigmaDeltaResolvesTheSearchInHookOrderForLfAndCrlf)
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

		// N-11: the W2-C8 move identity against a frozen reference. The search block cut out of the REAL expanded
		// sigma-delta file is the b5ae6eda5 text (frozen size + FNV-1a 64) plus exactly the recorded hunks, and is the
		// module text. Mutation controls on copies of the real expanded file: one changed constant in the block, and one
		// recorded hunk reverted, each fail the same check. Seeded production mutation that the include / presence checks
		// pass and this fails: OutputDomainSearchGlsl.h `const int WIN1 = 6;` -> `const int WIN1 = 5;`.
		TEST_METHOD(ExpandedSearchBlockIsTheB5ae6eda5PassesPlusTheRecordedHunks)
		{
			std::string expanded = ToLf(ReadRepoShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(expanded.empty(), L"shaders/Temporal sigma-delta.glsl not found");
			std::string reason;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(expanded, reason) && reason.empty(), L"expansion failed");
			const std::string block = SearchBlockOf(expanded);
			Assert::IsFalse(block.empty(), L"the search block (LUMAQ .. MV) was not found in the expanded shader");
			Assert::AreEqual(VpMotion::OutputDomainSearch::Glsl(), block, L"the expanded block is the module text");
			std::wstring why;
			Assert::IsTrue(SearchBlockIsB5aePlusRecordedHunks(block, why), why.c_str());

			// Mutation control 1: one constant of the MV pass changed in a copy of the real expanded file.
			std::string mutated = expanded;
			const char* const kWin1 = "const int WIN1 = 6;";
			const size_t win1 = mutated.find(kWin1);
			Assert::AreNotEqual(std::string::npos, win1, L"premise: the MV pass declares WIN1 = 6");
			mutated.replace(win1, std::strlen(kWin1), "const int WIN1 = 5;");
			why.clear();
			Assert::IsFalse(SearchBlockIsB5aePlusRecordedHunks(SearchBlockOf(mutated), why),
				L"mutation control: a changed constant in the search block must fail the frozen reference");
			Assert::IsFalse(why.empty());

			// Mutation control 2: one recorded hunk reverted to its b5ae6eda5 line in a copy of the real expanded file
			// (an unrecorded change of a recorded line, in either direction, is caught).
			std::string reverted = expanded;
			const std::string hunkNow = kRecordedHunks[0].now;
			const size_t hunk = reverted.find(hunkNow);
			Assert::AreNotEqual(std::string::npos, hunk, L"premise: the first recorded hunk is in the expanded file");
			reverted.replace(hunk, hunkNow.size(), kRecordedHunks[0].atB5ae);
			why.clear();
			Assert::IsFalse(SearchBlockIsB5aePlusRecordedHunks(SearchBlockOf(reverted), why),
				L"mutation control: a reverted recorded hunk must fail the frozen reference");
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
	// N-11: renamed from ExpandedSigmaDeltaParsesCleanlyInLibplacebo. pl_mpv_user_shader_parse reads the mpv-user-shader
	// directive structure (//!HOOK, //!BIND, //!PARAM, //!TEXTURE ...); it does not compile the GLSL bodies (that happens
	// when a pass first runs). The GLSL / output proof is RendererCaptureHarnessTests' dither_vectors capture hashes; the
	// text identity of the search is ExpandedSearchBlockIsTheB5ae6eda5PassesPlusTheRecordedHunks.
	TEST_CLASS(OutputDomainSearchWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ExpandedSigmaDeltaDirectivesParseInLibplacebo)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExpandedSigmaDeltaDirectivesParseInLibplacebo)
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
