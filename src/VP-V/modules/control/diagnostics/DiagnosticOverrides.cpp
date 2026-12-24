// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "DiagnosticOverrides.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <locale>
#include <sstream>

namespace VpDiagnostics
{
	bool ParseStrictNumber(const std::string& text, double& out)
	{
		size_t begin = 0, end = text.size();
		while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
		while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
		if (begin == end)
			return false;
		const std::string body = text.substr(begin, end - begin);
		// No hex floats, "inf", "nan" or "infinity": digits, sign, point and exponent only.
		for (const char c : body)
			if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E'))
				return false;
		std::istringstream iss(body);
		iss.imbue(std::locale::classic());
		double v = 0.0;
		if (!(iss >> v) || !iss.eof() || !std::isfinite(v))
			return false;
		out = v;
		return true;
	}

	double StrictNumber(const std::string& text, double fallback, double lo, double hi)
	{
		double v = 0.0;
		if (!ParseStrictNumber(text, v))
			return fallback;
		return (std::min)(hi, (std::max)(lo, v));
	}

	std::string UpperAscii(std::string s)
	{
		for (char& c : s)
			c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		return s;
	}

	bool IsDiagnosticOverrideName(const std::string& nameIn)
	{
		const std::string name = UpperAscii(nameIn);
		if (name.find("_TRACE") != std::string::npos)
			return false;   // logging only
		static const char* const kPrefixes[] = { "VP_TEST_", "VP_DEBUG_", "VP_RAW_CAPTURE_", "VP_DV_COMPARE_",
			"VP_SUBTITLE_CAPTURE_" };
		for (const char* prefix : kPrefixes)
			if (name.compare(0, std::char_traits<char>::length(prefix), prefix) == 0)
				return true;
		static const char* const kNames[] = { "VP_DISABLE_AVX2", "VP_D3D11_DEBUG", "VP_SPARSE_BOUNDARY_CROP",
			"VP_REMEMBERED_EDGE_RETURN", "VP_SOURCE_ID_CONSENSUS", "VP_SOURCE_ID_EVIDENCE",
			"VP_NVOF_TEMPORAL_HINTS", "VP_R6_ASYNC_EXTRAS", "VP_CAMERA_DUMP", "VP_MOTION_BENCH",
			"VP_SID_DUMP_V4_DIR", "VP_SID_R4_DUMP_PATH" };
		for (const char* exact : kNames)
			if (name == exact)
				return true;
		return false;
	}

	std::vector<std::string> ScanEnvironmentBlock(const wchar_t* block)
	{
		std::vector<std::string> names;
		if (!block)
			return names;
		for (const wchar_t* p = block; *p; )
		{
			const std::wstring entry(p);
			p += entry.size() + 1;
			const size_t eq = entry.find(L'=', 1);
			if (eq == std::wstring::npos || eq == 0 || eq + 1 >= entry.size())
				continue;
			std::string name;
			bool ascii = true;
			for (size_t i = 0; i < eq; ++i)
			{
				if (entry[i] > 0x7f) { ascii = false; break; }
				name += static_cast<char>(entry[i]);
			}
			if (ascii && IsDiagnosticOverrideName(name))
				names.push_back(UpperAscii(name));
		}
		std::sort(names.begin(), names.end());
		names.erase(std::unique(names.begin(), names.end()), names.end());
		return names;
	}

	std::vector<std::string> ActiveOverrides()
	{
		wchar_t* block = GetEnvironmentStringsW();
		const std::vector<std::string> names = ScanEnvironmentBlock(block);
		if (block)
			FreeEnvironmentStringsW(block);
		return names;
	}
}
