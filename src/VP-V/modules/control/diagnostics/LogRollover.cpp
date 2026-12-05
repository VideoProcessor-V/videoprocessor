// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "LogRollover.h"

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
