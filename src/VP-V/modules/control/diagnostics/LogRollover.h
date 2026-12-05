// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Diagnostics
	{
		// Bug hunt 2026-10-17: in-session size rollover. Startup rotation alone let
		// one long session (or a log storm) grow vp.log without bound. The active
		// log becomes <name>.r1, older parts shift to .r2 ... .r<keepCount>, and
		// the oldest part is deleted. The "r" keeps these apart from the indexed
		// session archives (<name>.0, .1, ...), which this never touches.
		constexpr unsigned long long kLogRolloverBytes = 100ULL * 1024 * 1024;
		constexpr size_t kLogRolloverKeep = 3;

		std::string LogRolloverPartPath(const std::string& activePath, size_t part);
		bool RollOverLog(
			const std::string& activePath,
			size_t keepCount,
			std::vector<std::string>& diagnostics);
	}
}
