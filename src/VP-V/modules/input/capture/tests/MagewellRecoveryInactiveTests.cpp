// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-LOST A14 (OD-18 a): the VP-V Magewell recovery setters have no production caller. Bill's MagewellCaptureDevice
// never reads them, so calling them only logs a promise that is not kept. Source scan over src\ with a doctored
// negative control.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace MagewellRecoveryInactiveTestsNs
{
	// The repository root with a trailing backslash (the part of this file's path before "\src\").
	std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	std::string ReadFile(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	bool IsSourceFile(const std::string& name)
	{
		const size_t dot = name.rfind('.');
		if (dot == std::string::npos)
			return false;
		std::string ext = name.substr(dot);
		std::transform(ext.begin(), ext.end(), ext.begin(), [](char c) { return static_cast<char>(::tolower(static_cast<unsigned char>(c))); });
		return ext == ".cpp" || ext == ".h" || ext == ".inl" || ext == ".hpp" || ext == ".cc";
	}

	// Every C++ source under dir (recursive), as full paths.
	void CollectSources(const std::string& dir, std::vector<std::string>& out)
	{
		WIN32_FIND_DATAA data{};
		HANDLE find = ::FindFirstFileA((dir + "*").c_str(), &data);
		if (find == INVALID_HANDLE_VALUE)
			return;
		do
		{
			const std::string name = data.cFileName;
			if (name == "." || name == "..")
				continue;
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				CollectSources(dir + name + "\\", out);
			else if (IsSourceFile(name))
				out.push_back(dir + name);
		} while (::FindNextFileA(find, &data));
		::FindClose(find);
	}

	// Test code and the unit that defines the setters may name them; nothing else may.
	bool Exempt(const std::string& path)
	{
		std::string lower = path;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return static_cast<char>(::tolower(static_cast<unsigned char>(c))); });
		if (lower.find("\\tests\\") != std::string::npos || lower.find("\\videoprocessor-test\\") != std::string::npos)
			return true;
		return lower.find("magewellcapturepolicy.") != std::string::npos;
	}

	// Lines (outside // comments) that call a Magewell recovery setter, as "<what>: <line>".
	std::vector<std::string> SetterCalls(const std::string& text, const std::string& what)
	{
		std::vector<std::string> hits;
		size_t begin = 0;
		while (begin < text.size())
		{
			size_t end = text.find('\n', begin);
			if (end == std::string::npos)
				end = text.size();
			std::string line = text.substr(begin, end - begin);
			begin = end + 1;
			const size_t comment = line.find("//");
			const std::string code = comment == std::string::npos ? line : line.substr(0, comment);
			if (code.find("SetRecoverFaults(") != std::string::npos || code.find("SetFaultRecoveryDisabled(") != std::string::npos)
				hits.push_back(what + ": " + line);
		}
		return hits;
	}

	std::wstring Widen(const std::string& text)
	{
		return std::wstring(text.begin(), text.end());
	}

	TEST_CLASS(MagewellRecoveryInactiveTests)
	{
	public:
		// Red contract: no call of MagewellBackend::SetRecoverFaults / SetFaultRecoveryDisabled outside tests and
		// MagewellCapturePolicy.cpp; a doctored copy with the old startup call must be caught.
		TEST_METHOD(MagewellRecoverySettersHaveNoProductionCaller)
		{
			std::vector<std::string> files;
			CollectSources(RepoRoot() + "src\\", files);
			Assert::IsTrue(files.size() > 100, L"the scan found the source tree");
			bool sawPolicy = false;
			bool sawDialogConfig = false;
			std::vector<std::string> hits;
			for (const std::string& path : files)
			{
				sawPolicy = sawPolicy || path.find("MagewellCapturePolicy.cpp") != std::string::npos;
				sawDialogConfig = sawDialogConfig || path.find("VpvDialogConfig.cpp") != std::string::npos;
				if (Exempt(path))
					continue;
				const std::vector<std::string> found = SetterCalls(ReadFile(path), path);
				hits.insert(hits.end(), found.begin(), found.end());
			}
			Assert::IsTrue(sawPolicy && sawDialogConfig, L"the scan covers the policy unit and the former call site");
			std::string report;
			for (const std::string& hit : hits)
				report += hit + "\n";
			Assert::IsTrue(hits.empty(), Widen("Magewell recovery setter called outside tests:\n" + report).c_str());

			// Negative control: the pre-fix startup call in a doctored copy of a production file is reported.
			const std::string doctored =
				"\tconst bool recoverFaults = true;\n"
				"\tMagewellBackend::SetRecoverFaults(originalPathway ? false : recoverFaults);\n"
				"\t// MagewellBackend::SetFaultRecoveryDisabled(false); (a comment is not a call)\n";
			Assert::AreEqual(size_t{ 1 }, SetterCalls(doctored, "doctored").size());
			const std::string apply = "\tMagewellBackend::SetFaultRecoveryDisabled(\n\t\t!originalPathway && !recoverFaults);\n";
			Assert::AreEqual(size_t{ 1 }, SetterCalls(apply, "doctored").size());
			Assert::IsTrue(Exempt(RepoRoot() + "src\\VP-V\\modules\\input\\capture\\MagewellCapturePolicy.cpp"));
			Assert::IsFalse(Exempt(RepoRoot() + "src\\VP-V\\gui\\VpvDialogConfig.cpp"));
		}
	};
}
