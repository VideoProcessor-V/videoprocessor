// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/core/FallbackStatus.h>

#include <algorithm>
#include <string>
#include <vector>

namespace FallbackStatus
{
	std::string Format(const std::vector<Entry>& entries)
	{
		std::string text = kHeading;
		if (entries.empty())
			return text + kNone;
		for (size_t i = 0; i < entries.size(); ++i)
		{
			if (i) text += kSeparator;
			text += entries[i].id;
			if (!entries[i].reason.empty())
				text += " (" + entries[i].reason + ")";
		}
		return text;
	}

	std::vector<std::string> Ids(const std::string& heading)
	{
		std::vector<std::string> ids;
		const std::string prefix = kHeading;
		if (heading.compare(0, prefix.size(), prefix) != 0)
			return ids;
		const std::string body = heading.substr(prefix.size());
		if (body.empty() || body == kNone)
			return ids;
		int depth = 0;
		std::string current;
		bool inReason = false;
		auto flush = [&]()
		{
			size_t end = current.find_last_not_of(' ');
			std::string id = end == std::string::npos ? std::string() : current.substr(0, end + 1);
			if (!id.empty())
				ids.push_back(id);
			current.clear();
			inReason = false;
		};
		for (size_t i = 0; i < body.size(); ++i)
		{
			const char c = body[i];
			if (c == '(')
			{
				if (depth++ == 0)
					inReason = true;
				continue;
			}
			if (c == ')')
			{
				depth = (std::max)(0, depth - 1);
				continue;
			}
			if (depth == 0 && c == ';' && i + 1 < body.size() && body[i + 1] == ' ')
			{
				flush();
				++i;
				continue;
			}
			if (depth == 0 && !inReason)
				current += c;
		}
		flush();
		return ids;
	}

	std::string AppendEntry(const std::string& heading, const Entry& entry)
	{
		if (heading.empty() || Ids(heading).empty())
			return Format({ entry });
		return heading + kSeparator + entry.id + (entry.reason.empty() ? std::string() : " (" + entry.reason + ")");
	}
}
