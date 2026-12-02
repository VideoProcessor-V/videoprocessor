// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Diagnostic overrides (bug hunt 39 #6/#7, 2026-10-31).
//
// VP reads test and debug switches from the process environment in release builds (VP_TEST_* fault
// injectors and folder redirects, VP_TEST_ADAPTER, VP_DEBUG_*, the raw / DV-compare / subtitle
// captures, VP_DISABLE_AVX2, the experimental crop switches). A stray user or system variable
// therefore changes production behaviour unseen. They stay (the harnesses need them); this header
// makes them visible and parses their numbers strictly:
//   - ActiveOverrides(): the names of the switches set in the process environment (the Win32
//     environment, which a test's SetEnvironmentVariable also changes). Logging-only switches
//     (*_TRACE*, VP_RENDERER_FILTER_LOG) are not overrides.
//   - IsTestHarnessProcess(): the process is a test host (vstest / testhost / TE), where the
//     switches are the point; outside it any active override is shown.
//   - StatusLine() / FallbackCatalog::DiagnosticOverrides(): "diagnostic override active: <names>".
//   - StrictNumber(): a whole-string, finite number in a documented range, else the fallback
//     (strtod accepted "nan", "inf", "12abc" and values whose casts were undefined).
// Strict number parsing and Win32 environment-block scanning compile in DiagnosticOverrides.cpp
// (VideoProcessor-Lib); test-harness detection and status formatting stay inline below.
#include <windows.h>

#include <string>
#include <vector>

namespace VpDiagnostics
{
	// ---- strict numbers (compiled in DiagnosticOverrides.cpp) -----------------------------------
	bool ParseStrictNumber(const std::string& text, double& out);
	double StrictNumber(const std::string& text, double fallback, double lo, double hi);

	// ---- which switches are overrides (compiled in DiagnosticOverrides.cpp) ---------------------
	std::string UpperAscii(std::string s);
	bool IsDiagnosticOverrideName(const std::string& nameIn);
	std::vector<std::string> ScanEnvironmentBlock(const wchar_t* block);
	std::vector<std::string> ActiveOverrides();

	// ---- the test harness -----------------------------------------------------------------------

	// The image file name (no folder) of a test host: vstest.console / vstest.executionengine,
	// testhost(.x86), TE.ProcessHost, QTAgent.
	inline bool IsTestHarnessImage(const std::string& fileNameIn)
	{
		const std::string name = UpperAscii(fileNameIn);
		static const char* const kHosts[] = { "VSTEST", "TESTHOST", "TE.PROCESSHOST", "QTAGENT" };
		for (const char* host : kHosts)
			if (name.compare(0, std::char_traits<char>::length(host), host) == 0)
				return true;
		return false;
	}

	inline bool IsTestHarnessProcess()
	{
		char path[MAX_PATH] = {};
		const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
		if (length == 0 || length >= MAX_PATH)
			return false;
		const std::string full(path, length);
		const size_t slash = full.find_last_of("\\/");
		return IsTestHarnessImage(slash == std::string::npos ? full : full.substr(slash + 1));
	}

	// The overrides to show: none inside a test harness.
	inline std::vector<std::string> OverridesToShow(const std::vector<std::string>& active, bool testHarness)
	{
		return testHarness ? std::vector<std::string>() : active;
	}
	inline std::vector<std::string> OverridesToShow()
	{
		return OverridesToShow(ActiveOverrides(), IsTestHarnessProcess());
	}

	inline std::string JoinNames(const std::vector<std::string>& names)
	{
		std::string text;
		for (size_t i = 0; i < names.size(); ++i)
			text += (i ? ", " : "") + names[i];
		return text;
	}

	// "" when none; else "diagnostic override active: A, B".
	inline std::string StatusLine(const std::vector<std::string>& names)
	{
		return names.empty() ? std::string() : "diagnostic override active: " + JoinNames(names);
	}
}
