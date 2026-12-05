// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// P-BILL A4: the soak screenshots preflight (VirtualHdmiSoakPreflight.h) on the CPU. The GPU soaks call it in their
// environment setup; these cases prove it can fail, so a soak under Program Files vstest stops with a reason instead
// of running without captures.

#include <VP-V/tests/harness/VirtualHdmiSoakPreflight.h>

#include <atomic>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SoakPreflightTestsNs
{
	namespace
	{
		std::string ScratchPath(const char* leaf)
		{
			static std::atomic<unsigned> s_seq{ 0 };
			char temp[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, temp) != 0, L"GetTempPathA");
			return std::string(temp) + "vp-soak-preflight-test-" + std::to_string(GetCurrentProcessId()) + "-" +
				std::to_string(++s_seq) + "-" + leaf;
		}

		size_t EntriesIn(const std::string& folder)
		{
			WIN32_FIND_DATAA found{};
			const HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
			if (search == INVALID_HANDLE_VALUE)
				return 0;
			size_t count = 0;
			do
			{
				const std::string name = found.cFileName;
				if (name != "." && name != "..")
					++count;
			} while (FindNextFileA(search, &found));
			FindClose(search);
			return count;
		}

		struct ScratchFile
		{
			std::string path;
			~ScratchFile() { DeleteFileA(path.c_str()); }
		};

		struct ScratchFolder
		{
			std::string path;
			~ScratchFolder() { RemoveDirectoryA(path.c_str()); }
		};

		void WriteFileText(const std::string& path)
		{
			const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			Assert::IsTrue(file != INVALID_HANDLE_VALUE, L"scratch file created");
			CloseHandle(file);
		}
	}

	TEST_CLASS(SoakPreflightTests)
	{
	public:
		// Fails when the preflight reports a problem for a writable folder or leaves its probe file behind.
		TEST_METHOD(AWritableFolderPassesAndKeepsNoProbe)
		{
			ScratchFolder folder{ ScratchPath("screenshots") };
			Assert::AreEqual(std::string(), SoakPreflight::ScreenshotsFolderProblem(folder.path), L"a creatable, writable folder");
			Assert::AreEqual(DWORD(FILE_ATTRIBUTE_DIRECTORY),
				GetFileAttributesA(folder.path.c_str()) & FILE_ATTRIBUTE_DIRECTORY, L"the folder is created");
			Assert::AreEqual(size_t(0), EntriesIn(folder.path), L"the probe file is deleted");
			Assert::AreEqual(std::string(), SoakPreflight::ScreenshotsFolderProblem(folder.path), L"an existing writable folder");
		}

		// Fails when a folder that cannot be created is accepted (the create result ignored).
		TEST_METHOD(AFolderThatCannotBeCreatedFails)
		{
			ScratchFile blocker{ ScratchPath("not-a-folder") };
			WriteFileText(blocker.path);
			const std::string problem = SoakPreflight::ScreenshotsFolderProblem(blocker.path + "\\screenshots");
			Assert::IsTrue(problem.find("cannot create") != std::string::npos, L"a parent that is a file cannot hold the folder");
		}

		// Fails when ERROR_ALREADY_EXISTS alone is taken as writable: here the name exists as a file, not a folder.
		TEST_METHOD(AnExistingNameThatCannotBeWrittenFails)
		{
			ScratchFile blocker{ ScratchPath("screenshots") };
			WriteFileText(blocker.path);
			const std::string problem = SoakPreflight::ScreenshotsFolderProblem(blocker.path);
			Assert::IsTrue(problem.find("cannot write") != std::string::npos, L"the write probe must run");
		}

		TEST_METHOD(AnEmptyFolderNameFails)
		{
			Assert::IsFalse(SoakPreflight::ScreenshotsFolderProblem(std::string()).empty());
		}

		// The folder checked is the renderer's: <test host exe dir>\screenshots (Bill's ScreenshotDirectory).
		TEST_METHOD(TheFolderIsBesideTheTestHost)
		{
			char exe[MAX_PATH] = {};
			const DWORD length = GetModuleFileNameA(nullptr, exe, MAX_PATH);
			Assert::IsTrue(length > 0 && length < MAX_PATH);
			const std::string host(exe, length);
			const std::string expect = host.substr(0, host.find_last_of("\\/")) + "\\screenshots";
			Assert::AreEqual(expect, SoakPreflight::TesthostScreenshotsFolder());
		}
	};
}
