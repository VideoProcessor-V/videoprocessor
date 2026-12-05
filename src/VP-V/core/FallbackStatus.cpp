// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/core/FallbackStatus.h>

#include <algorithm>
#include <string>
#include <vector>

namespace FallbackStatus
{
	namespace
	{
		// CB-A-5: ids are recovered from the heading by parenthesis depth, so a reason carrying an unmatched
		// "(" or ")" (embedded external error text) would swallow or end later entries. Unmatched parentheses
		// become brackets; balanced text is returned unchanged.
		std::string EscapeReason(const std::string& reason)
		{
			std::string out = reason;
			std::vector<size_t> open;
			for (size_t i = 0; i < out.size(); ++i)
			{
				if (out[i] == '(')
					open.push_back(i);
				else if (out[i] == ')')
				{
					if (open.empty())
						out[i] = ']';
					else
						open.pop_back();
				}
			}
			for (size_t i : open)
				out[i] = '[';
			return out;
		}
	}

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
				text += " (" + EscapeReason(entries[i].reason) + ")";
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
		return heading + kSeparator + entry.id + (entry.reason.empty() ? std::string() : " (" + EscapeReason(entry.reason) + ")");
	}
}
