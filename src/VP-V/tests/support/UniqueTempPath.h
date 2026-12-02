// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P8A-11 (06-#21): Process- and call-unique %TEMP% path helper so parallel vstest hosts never
// collide on hardcoded %TEMP%\vp-* filenames or directories. Header-only, C++14.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <string>

namespace VpvTestSupport
{
	inline std::string UniqueTempPath(const char* prefix, const char* suffix = "")
	{
		static std::atomic<unsigned long long> seq{ 0 };
		char tempDir[MAX_PATH] = {};
		const DWORD len = GetTempPathA(MAX_PATH, tempDir);
		std::string base = (len > 0 && len < MAX_PATH) ? std::string(tempDir, len) : std::string(".\\");
		if (!base.empty() && base.back() != '\\' && base.back() != '/')
			base.push_back('\\');
		const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
		const unsigned long long id = seq.fetch_add(1, std::memory_order_relaxed);
		return base + (prefix ? prefix : "vp-test") + "-" + std::to_string(pid) + "-" + std::to_string(id) +
			(suffix ? suffix : "");
	}

	inline std::wstring UniqueTempPathW(const wchar_t* prefix, const wchar_t* suffix = L"")
	{
		static std::atomic<unsigned long long> seq{ 0 };
		wchar_t tempDir[MAX_PATH] = {};
		const DWORD len = GetTempPathW(MAX_PATH, tempDir);
		std::wstring base = (len > 0 && len < MAX_PATH) ? std::wstring(tempDir, len) : std::wstring(L".\\");
		if (!base.empty() && base.back() != L'\\' && base.back() != L'/')
			base.push_back(L'\\');
		const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
		const unsigned long long id = seq.fetch_add(1, std::memory_order_relaxed);
		return base + (prefix ? prefix : L"vp-test") + L"-" + std::to_wstring(pid) + L"-" + std::to_wstring(id) +
			(suffix ? suffix : L"");
	}

	inline std::wstring UniqueTempDirW(const wchar_t* prefix)
	{
		const std::wstring dir = UniqueTempPathW(prefix);
		CreateDirectoryW(dir.c_str(), nullptr);
		return dir;
	}

	struct ScopedTempFile
	{
		std::string path;
		explicit ScopedTempFile(std::string p) : path(std::move(p)) {}
		~ScopedTempFile()
		{
			if (!path.empty())
				DeleteFileA(path.c_str());
		}
		ScopedTempFile(const ScopedTempFile&) = delete;
		ScopedTempFile& operator=(const ScopedTempFile&) = delete;
	};
}
