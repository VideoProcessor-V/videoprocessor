// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "LogRollover.h"
#include <DebugLog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Diagnostics
	{
		namespace
		{
			std::string Basename(const std::string& path)
			{
				const size_t slash = path.find_last_of("\\/");
				return slash == std::string::npos ? path : path.substr(slash + 1);
			}
		}

		std::string LogRolloverPartPath(const std::string& activePath, size_t part)
		{
			return activePath + ".r" + std::to_string(part);
		}

		bool RollOverLog(
			const std::string& activePath,
			size_t keepCount,
			std::vector<std::string>& diagnostics)
		{
			if (keepCount < 1)
				keepCount = 1;
			const std::string oldest = LogRolloverPartPath(activePath, keepCount);
			if (GetFileAttributesA(oldest.c_str()) != INVALID_FILE_ATTRIBUTES &&
				!DeleteFileA(oldest.c_str()))
			{
				diagnostics.push_back("Debug log rollover: could not delete '" + oldest +
					"' (Windows error " + std::to_string(GetLastError()) + ")");
				return false;
			}
			for (size_t part = keepCount - 1; part >= 1; --part)
			{
				const std::string source = LogRolloverPartPath(activePath, part);
				if (GetFileAttributesA(source.c_str()) == INVALID_FILE_ATTRIBUTES)
					continue;
				const std::string destination = LogRolloverPartPath(activePath, part + 1);
				if (!MoveFileExA(source.c_str(), destination.c_str(),
					MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
				{
					diagnostics.push_back("Debug log rollover: could not shift '" + source +
						"' (Windows error " + std::to_string(GetLastError()) + ")");
					return false;
				}
			}
			const std::string first = LogRolloverPartPath(activePath, 1);
			if (!MoveFileExA(activePath.c_str(), first.c_str(),
				MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				diagnostics.push_back("Debug log rollover: could not rename '" + activePath +
					"' (Windows error " + std::to_string(GetLastError()) + ")");
				return false;
			}
			diagnostics.push_back("Debug log rollover: previous part saved as " +
				Basename(first) + ", keeping " + std::to_string(keepCount) + " part(s)");
			return true;
		}
	}
}

void DebugLogRollover::Open(const std::string& logPath)
{
	path = logPath;
	bytesWritten = 0;
	reopenPending = false;
	nextReopenTick = 0;
	reopenWaitMs = 250;
	droppedWhileClosed = 0;
	WIN32_FILE_ATTRIBUTE_DATA data = {};
	if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data))
		bytesWritten = (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

bool DebugLogRollover::BeforeWrite(std::ofstream& file, size_t count)
{
	if (reopenPending && GetTickCount64() >= nextReopenTick)
	{
		file.clear();
		file.open(path, std::ios::app);
		if (file.is_open())
		{
			// Bug hunt 2 (2026-10-17, L3): log the gap once the file reopens.
			char gap[128];
			const int length = std::snprintf(gap, sizeof(gap),
				"Log reopened after a failed rollover reopen; %llu message(s) were not written",
				droppedWhileClosed);
			const std::time_t now = std::time(nullptr);
			struct tm local{};
			localtime_s(&local, &now);
			char stamp[32]{};
			std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
			file << stamp << " | " << (length > 0 ? gap : "") << '\n';
			bytesWritten += std::strlen(stamp) + 3 + (length > 0 ? static_cast<size_t>(length) : 0) + 1;
			reopenPending = false;
			reopenWaitMs = 250;
			droppedWhileClosed = 0;
		}
		else
		{
			nextReopenTick = GetTickCount64() + reopenWaitMs;
			reopenWaitMs = (std::min)(reopenWaitMs * 2, 30000ULL);
		}
	}
	if (!file.is_open())
	{
		if (reopenPending) droppedWhileClosed += count;
		return false;
	}
	return true;
}

void DebugLogRollover::AfterWrite(std::ofstream& file, size_t used, bool enhancedLogging)
{
	bytesWritten += used;
	if (bytesWritten < Vpv::Diagnostics::kLogRolloverBytes || enhancedLogging)
		return;
	file.flush();
	file.close();
	std::vector<std::string> diagnostics;
	Vpv::Diagnostics::RollOverLog(path, Vpv::Diagnostics::kLogRolloverKeep, diagnostics);
	file.clear();
	file.open(path, std::ios::app);
	bytesWritten = 0;
	if (!file.is_open())
	{
		reopenPending = true;
		nextReopenTick = GetTickCount64() + reopenWaitMs;
		return;
	}
	for (const std::string& diagnostic : diagnostics)
	{
		file << diagnostic << '\n';
		bytesWritten += diagnostic.size() + 1;
	}
	file.flush();
}
