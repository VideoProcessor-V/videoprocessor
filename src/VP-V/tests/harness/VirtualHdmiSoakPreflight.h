// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P-BILL A4: the soak environment preflight, shared by VirtualHdmiSoakCommon.h (Phases 7-13) and
// VirtualHdmiSoakTests.cpp (Phases 1-6). Self-contained on purpose: the Phase 1-6 file keeps its own helpers and does
// not include the whole common harness.
//
// The renderer (Bill's ScreenshotDirectory, restored by the 625def2d6 revert) writes rendered-output captures to
// <test host exe dir>\screenshots; VP_TEST_SCREENSHOT_DIR is not read. Under Program Files vstest that folder is not
// writable, so a soak could not capture: it FAILS here (never skips, whatever VP_TEST_REQUIRE_HARDWARE says) and names
// the runner that mirrors the TestPlatform into a writable folder.

#include "CppUnitTest.h"

#include <Windows.h>
#include <string>
#include <vector>

namespace SoakPreflight
{
	inline std::string TesthostScreenshotsFolder()
	{
		std::vector<char> exe(32768);
		const DWORD length = GetModuleFileNameA(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
		if (length == 0 || length >= exe.size())
			return std::string();
		const std::string exePath(exe.data(), length);
		const size_t slash = exePath.find_last_of("\\/");
		return slash == std::string::npos ? std::string() : exePath.substr(0, slash) + "\\screenshots";
	}

	// Empty when <test host dir>\screenshots can be created (or exists) and a file can be written in it; otherwise
	// the reason. A probe file is created and deleted on close; the folder itself is left for the renderer.
	inline std::string ScreenshotsFolderProblem(const std::string& folder)
	{
		if (folder.empty())
			return "cannot resolve the test host folder";
		if (!CreateDirectoryA(folder.c_str(), nullptr))
		{
			const DWORD error = GetLastError();
			if (error != ERROR_ALREADY_EXISTS)
				return "cannot create " + folder + " (Win32 error " + std::to_string(error) + ")";
		}
		const std::string probe = folder + "\\vp-soak-preflight-" + std::to_string(GetCurrentProcessId()) + ".tmp";
		const HANDLE file = CreateFileA(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			const DWORD error = GetLastError();
			return "cannot write in " + folder + " (Win32 error " + std::to_string(error) + ")";
		}
		DWORD written = 0;
		const char byte = 'v';
		const bool wrote = WriteFile(file, &byte, 1, &written, nullptr) != FALSE && written == 1;
		const DWORD error = GetLastError();
		CloseHandle(file);
		return wrote ? std::string() : "cannot write in " + folder + " (Win32 error " + std::to_string(error) + ")";
	}

	// Call in the soak's environment setup, after its hardware gates and before the first renderer run.
	inline std::string RequireWritableTesthostScreenshots(const std::string& testName)
	{
		const std::string folder = TesthostScreenshotsFolder();
		const std::string problem = ScreenshotsFolderProblem(folder);
		if (!problem.empty())
		{
			const std::string message = testName + ": screenshots preflight: " + problem + ". The renderer captures into "
				"<test host dir>\\screenshots; run this soak through tools/soak/run_harness_soak.ps1 (writable TestPlatform "
				"mirror) instead of Program Files vstest.";
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::Fail(std::wstring(message.begin(), message.end()).c_str());
		}
		return folder;
	}
}
