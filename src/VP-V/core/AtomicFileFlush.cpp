// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#ifndef VP_CONFIGFILE_STANDALONE
#include <DebugLog.h>
#endif

#include <string>

namespace
{
	std::wstring DecodeAtomicFlushPathToWide(const std::string& path)
	{
		if (path.empty())
			return std::wstring();
		int required = MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), nullptr, 0);
		UINT codePage = CP_UTF8;
		DWORD flags = MB_ERR_INVALID_CHARS;
		if (required <= 0)
		{
			codePage = CP_ACP;
			flags = 0;
			required = MultiByteToWideChar(
				CP_ACP, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
		}
		if (required <= 0)
			return std::wstring(path.begin(), path.end());
		std::wstring wide(static_cast<size_t>(required), L'\0');
		MultiByteToWideChar(
			codePage, flags, path.data(), static_cast<int>(path.size()), &wide[0], required);
		return wide;
	}

	void LogAtomicFlushFailure(const char* step, DWORD win32Err)
	{
#ifndef VP_CONFIGFILE_STANDALONE
		DebugLog::Log("AtomicFileFlush: %s failed (win32_error=%lu)", step, win32Err);
#else
		const std::string msg = std::string("AtomicFileFlush: ") + step +
			" failed (win32_error=" + std::to_string(win32Err) + ")\n";
		OutputDebugStringA(msg.c_str());
#endif
	}
}

bool TryFlushAtomicTempFileW(const std::wstring& path, unsigned long* win32ErrorOut)
{
	if (win32ErrorOut)
		*win32ErrorOut = ERROR_SUCCESS;
	if (path.empty())
	{
		if (win32ErrorOut)
			*win32ErrorOut = ERROR_INVALID_PARAMETER;
		return false;
	}
	const HANDLE flushHandle = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (flushHandle == INVALID_HANDLE_VALUE)
	{
		const DWORD err = GetLastError();
		if (win32ErrorOut)
			*win32ErrorOut = err;
		if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
			LogAtomicFlushFailure("CreateFileW", err);
		return false;
	}
	const BOOL flushed = FlushFileBuffers(flushHandle);
	const DWORD flushErr = flushed ? ERROR_SUCCESS : GetLastError();
	CloseHandle(flushHandle);
	if (!flushed)
	{
		if (win32ErrorOut)
			*win32ErrorOut = flushErr;
		LogAtomicFlushFailure("FlushFileBuffers", flushErr);
		return false;
	}
	return true;
}

void FlushAtomicTempFile(const std::string& path)
{
	(void)TryFlushAtomicTempFileW(DecodeAtomicFlushPathToWide(path), nullptr);
}
