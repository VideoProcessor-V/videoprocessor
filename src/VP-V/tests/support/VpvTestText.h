// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W6 fix B2 (coordinator 11-29, item 15 rule t): the ONE VP-V copy of two small Bill test helpers that several VP-V test files had
// each copied (pure move, bodies unchanged, names unchanged; each file now says `using VpvTestSupport::<name>;`):
//   Wide      <- src/VideoProcessor-Test/LibplaceboRenderParametersTests.cpp:22 (Bill's tests still use the original)
//   WriteFile <- src/VideoProcessor-Test/DebugLogRetentionTests.cpp:55 (likewise)
// Declared in tools/private_copies_declared.json (owner 11-29 ~11:00: no edits to existing lines of Bill's files).
#pragma once

#include <fstream>
#include <string>

namespace VpvTestSupport
{
	inline std::wstring Wide(const std::string& text) { return std::wstring(text.begin(), text.end()); }

	inline void WriteFile(const std::string& path, const std::string& text)
	{
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		file << text;
	}
}
