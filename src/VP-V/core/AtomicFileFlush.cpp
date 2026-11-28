// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <Windows.h>

#include <string>

void FlushAtomicTempFile(const std::string& path)
{
	const HANDLE flushHandle = CreateFileA(path.c_str(),
		GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (flushHandle != INVALID_HANDLE_VALUE)
	{
		FlushFileBuffers(flushHandle);
		CloseHandle(flushHandle);
	}
}
