// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "CppUnitTest.h"

#include <algorithm>
#include <fstream>
#include <iterator>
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
	};
}
