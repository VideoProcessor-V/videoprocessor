// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "CppUnitTest.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-C job LUT: the VP calibration-LUT stage had no production caller (W6's TakeLut call at the top of Bill's
// ConfigureDisplayLutForTarget was dropped by REGRAFT-1 d17f10f0d), so calibration_lut_stage vp/auto never took
// effect. The grant-pending hunk (p3-audit\cf-c-spec.md "Job LUT") puts ONE seam call right after Bill's two
// target.lut reset lines, before his libplacebo branch. The Original identity is covered by the matrix at the
// train tip; this guards the call site.
namespace CalibrationLutSeamSourceTests
{
	namespace
	{
		std::string RepoRoot()
		{
			std::string path = __FILE__;
			std::replace(path.begin(), path.end(), '/', '\\');
			path.resize(path.rfind("\\src\\") + 1);
			return path;
		}

		std::string ReadText(const std::string& path)
		{
			std::ifstream file(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		}

		size_t Count(const std::string& text, const std::string& needle)
		{
			size_t n = 0;
			for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size()))
				++n;
			return n;
		}

		constexpr const char* kSignature = "void ConfigureDisplayLutForTarget(struct pl_frame& target)";
		constexpr const char* kResetLut = "target.lut = nullptr;";
		constexpr const char* kResetType = "target.lut_type = PL_LUT_UNKNOWN;";
		constexpr const char* kSeamCall = "if (VpvHostAccess::TakeDisplayLut(*this, target))";
		constexpr const char* kBillGuard = "if (!displayLutParsed || !displayLut)";
		constexpr const char* kLibplaceboBranch = "target.lut = displayLut;";

		// The function body from its signature to its closing brace (one tab in, as Bill indents Impl members).
		std::string FunctionBody(const std::string& lvr)
		{
			const size_t start = lvr.find(kSignature);
			if (start == std::string::npos)
				return std::string();
			size_t end = lvr.find("\n\t}\r\n", start);
			const size_t endLf = lvr.find("\n\t}\n", start);
			if (end == std::string::npos || (endLf != std::string::npos && endLf < end))
				end = endLf;
			return end == std::string::npos ? std::string() : lvr.substr(start, end - start);
		}

		// Empty = the seam is called exactly once, marked VPV-HOOK, returns, and sits between Bill's reset lines and his
		// libplacebo branch; otherwise what is wrong.
		std::wstring SeamPlacementProblem(const std::string& body)
		{
			if (body.empty())
				return L"ConfigureDisplayLutForTarget not found";
			const size_t resetLut = body.find(kResetLut);
			const size_t resetType = body.find(kResetType);
			const size_t seam = body.find(kSeamCall);
			const size_t guard = body.find(kBillGuard);
			const size_t branch = body.find(kLibplaceboBranch);
			if (resetLut == std::string::npos || resetType == std::string::npos || guard == std::string::npos ||
				branch == std::string::npos)
				return L"Bill's lines are not verbatim";
			if (seam == std::string::npos)
				return L"no VpvHostAccess::TakeDisplayLut call";
			if (Count(body, "TakeDisplayLut(") != 1)
				return L"the seam must be called exactly once";
			if (!(resetLut < resetType && resetType < seam && seam < guard && guard < branch))
				return L"the seam must follow Bill's two reset lines and precede his guard and libplacebo branch";
			const size_t seamEol = body.find('\n', seam);
			const std::string seamLine = body.substr(seam, seamEol - seam);
			const size_t nextEol = body.find('\n', seamEol + 1);
			const std::string nextLine = body.substr(seamEol + 1, nextEol - seamEol - 1);
			if (seamLine.find("// VPV-HOOK") == std::string::npos || nextLine.find("// VPV-HOOK") == std::string::npos)
				return L"both seam lines carry // VPV-HOOK";
			if (nextLine.find("return;") == std::string::npos)
				return L"the line after the seam call returns";
			return std::wstring();
		}
		// The body (between its outer braces) of the definition starting with `head`, and the text just before it.
		bool Definition(const std::string& text, const std::string& head, std::string& before, std::string& body)
		{
			const size_t start = text.find(head);
			if (start == std::string::npos)
				return false;
			const size_t open = text.find('{', start);
			if (open == std::string::npos)
				return false;
			int depth = 0;
			for (size_t i = open; i < text.size(); ++i)
			{
				if (text[i] == '{')
					++depth;
				else if (text[i] == '}' && --depth == 0)
				{
					before = text.substr(start < 200 ? 0 : start - 200, start < 200 ? start : 200);
					body = text.substr(open + 1, i - open - 1);
					return true;
				}
			}
			return false;
		}

		std::string Collapse(const std::string& text)
		{
			std::string out;
			for (char c : text)
			{
				const bool space = c == ' ' || c == '\t' || c == '\r' || c == '\n';
				if (space && (out.empty() || out.back() == ' '))
					continue;
				out.push_back(space ? ' ' : c);
			}
			while (!out.empty() && out.back() == ' ')
				out.pop_back();
			return out;
		}

		constexpr const char* kSeamDefinition = "bool VpvHostAccess::TakeDisplayLut(";

		// Empty = the gated template thunk's first statement is the Original-pathway `return false;` (the repo's
		// VPV-GATED shape: the guard's predicate from OriginalPathwayOf, then the early return), before any effect.
		std::wstring ThunkGateProblem(const std::string& thunkFile)
		{
			std::string before;
			std::string body;
			if (!Definition(thunkFile, kSeamDefinition, before, body))
				return L"no TakeDisplayLut thunk definition in host/LvrHostThunk.inl";
			if (before.find("// VPV-GATED") == std::string::npos)
				return L"the thunk carries // VPV-GATED";
			const size_t ret = body.find("return false;");
			if (ret == std::string::npos)
				return L"the thunk has no Original `return false;`";
			static const std::regex gate(
				R"(^(const bool (\w+) = OriginalPathwayOf\(\w+\); if \(\2\)|if \(OriginalPathwayOf\(\w+\)\)) ?\{?$)");
			if (!std::regex_match(Collapse(body.substr(0, ret)), gate))
				return L"the thunk's first statement must be the Original-pathway return false";
			return std::wstring();
		}

		// Empty = the host implementation checks the Original pathway and returns false before TakeLut, any target.lut
		// write and any LUT status write.
		std::wstring ImplGateProblem(const std::string& implFile)
		{
			std::string before;
			std::string body;
			if (!Definition(implFile, kSeamDefinition, before, body))
				return L"no TakeDisplayLut definition in host/LvrHostAccess.inl";
			const size_t original = body.find("Original");
			if (original == std::string::npos)
				return L"the implementation checks the Original pathway";
			const size_t ret = body.find("return false;", original);
			size_t effect = std::string::npos;
			for (const char* touch : { "TakeLut(", "target.lut", "LutStatus" })
				effect = (std::min)(effect, body.find(touch));
			if (ret == std::string::npos || ret > effect)
				return L"the Original return false precedes TakeLut, target.lut and the LUT status";
			return std::wstring();
		}
	}

	TEST_CLASS(CalibrationLutSeamSourceTests)
	{
	public:
		// Fails on base: ConfigureDisplayLutForTarget has no seam call (the VP stage has no production caller).
		TEST_METHOD(ConfigureDisplayLutForTargetCallsTheSeamBeforeItsLibplaceboBranch)
		{
			const std::string root = RepoRoot();
			const std::string lvr = ReadText(root + "src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(lvr.empty(), L"LibplaceboVideoRenderer.cpp readable");

			// Negative control of the checker: Bill's unhooked function (reset lines, guard, libplacebo branch) and the
			// call placed after his libplacebo branch are both rejected.
			const std::string billShape = std::string(kSignature) + "\n\t{\n\t\t" + kResetLut + "\n\t\t" + kResetType +
				"\n\t\t" + kBillGuard + "\n\t\t\treturn;\n\n\t\t" + kLibplaceboBranch + "\n";
			Assert::IsFalse(SeamPlacementProblem(billShape).empty(), L"negative control: unhooked function rejected");
			const std::string late = billShape + "\t\t" + kSeamCall + " // VPV-HOOK\n\t\t\treturn; // VPV-HOOK\n";
			Assert::IsFalse(SeamPlacementProblem(late).empty(), L"negative control: a call after the libplacebo branch rejected");

			const std::wstring problem = SeamPlacementProblem(FunctionBody(lvr));
			Assert::IsTrue(problem.empty(), problem.c_str());

			const std::string seamHeader = ReadText(root + "src\\VP-V\\host\\VpvLvrSeam.h");
			Assert::IsFalse(seamHeader.empty(), L"VpvLvrSeam.h readable");
			Assert::IsTrue(seamHeader.find("TakeDisplayLut(") != std::string::npos,
				L"the seam is declared in host/VpvLvrSeam.h");
		}

		// HOOK-P3-CFC-LUT grant condition: on the Original pathway the seam is a no-op. Fails on base: no thunk and no
		// implementation exist. The adapter-level pin is CalibrationLutDynamicDriveAdapterTests::
		// OriginalPathwayLeavesTheStageAndStatusUntouchedEvenForExplicitVp.
		TEST_METHOD(TakeDisplayLutReturnsFalseFirstOnTheOriginalPathway)
		{
			// Negative controls of the checkers: a thunk that forwards before its gate, a gate that returns true, and an
			// implementation that calls TakeLut before its Original check are rejected.
			const std::string head = std::string("// VPV-GATED\ntemplate<class HostImpl>\n") + kSeamDefinition +
				"HostImpl& h, pl_frame& target)\n{\n";
			const std::string forwardsFirst = head + "\tconst bool taken = TakeDisplayLut(static_cast<void*>(&h), target);\n" +
				"\tif (OriginalPathwayOf(h))\n\t\treturn false;\n\treturn taken;\n}\n";
			Assert::IsFalse(ThunkGateProblem(forwardsFirst).empty(), L"negative control: forwarding before the gate rejected");
			const std::string returnsTrue = head + "\tif (OriginalPathwayOf(h))\n\t\treturn true;\n" +
				"\treturn TakeDisplayLut(static_cast<void*>(&h), target);\n}\n";
			Assert::IsFalse(ThunkGateProblem(returnsTrue).empty(), L"negative control: an Original gate returning true rejected");
			const std::string implLate = std::string(kSeamDefinition) + "void* h, pl_frame& target)\n{\n" +
				"\tconst bool taken = host.TakeLut(lut, facts, path, status);\n\tif (original)\n\t\treturn false;\n" +
				"\treturn taken;\n}\n";
			Assert::IsFalse(ImplGateProblem(implLate).empty(), L"negative control: TakeLut before the Original check rejected");

			const std::string root = RepoRoot();
			const std::string thunk = ReadText(root + "src\\VP-V\\host\\LvrHostThunk.inl");
			Assert::IsFalse(thunk.empty(), L"LvrHostThunk.inl readable");
			const std::wstring thunkProblem = ThunkGateProblem(thunk);
			Assert::IsTrue(thunkProblem.empty(), thunkProblem.c_str());

			const std::string impl = ReadText(root + "src\\VP-V\\host\\LvrHostAccess.inl");
			Assert::IsFalse(impl.empty(), L"LvrHostAccess.inl readable");
			const std::wstring implProblem = ImplGateProblem(impl);
			Assert::IsTrue(implProblem.empty(), implProblem.c_str());
		}
	};
}
