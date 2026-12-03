// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace
{
	std::mutex g_vpvTargetShaderSelectionMutex;
	std::map<std::string, std::vector<std::string>> g_vpvTargetShaderSelections;

	struct TargetGroup
	{
		std::string name;
		std::string resetWhen;
		struct Member
		{
			std::string fullName;
			std::string when;
		};
		std::vector<Member> members;
	};

	std::string CombineRuleWhen(const ConfigFile& config, const std::string& section)
	{
		std::string when;
		std::string shortcut;
		config.TryGetString(section, "when", when);
		config.TryGetString(section, "shortcut", shortcut);
		if (!shortcut.empty())
		{
			const std::string keyExpr = "${key} == \"" + shortcut + "\"";
			if (when.empty())
				return keyExpr;
			return "(" + when + ") && (" + keyExpr + ")";
		}
		return when;
	}

	bool MatchesWithKey(
		const std::string& rawWhen,
		const std::string& key,
		const std::function<bool(const std::string&, std::string&)>& source,
		bool& matched,
		std::string& reason)
	{
		matched = false;
		DisplayRuleExpression::Expression expression;
		if (!expression.Compile(rawWhen, reason, true))
			return false;
		std::string canonicalKey;
		const bool haveKey = !key.empty() &&
			RendererProfileConfig::CanonicalizeKeyChord(key, canonicalKey);
		auto lookup = [&](const std::string& name, std::string& value) -> bool {
			if (name == "key")
			{
				if (!haveKey)
					return false;
				value = canonicalKey;
				return true;
			}
			return source ? source(name, value) : false;
		};
		int specificity = 0;
		matched = expression.Matches(lookup, specificity, reason);
		return true;
	}

	std::vector<TargetGroup> ParseTargetGroups(const ConfigFile& config)
	{
		std::map<std::string, TargetGroup> groups;
		std::vector<std::string> groupOrder;
		for (const std::string& section : config.GetSectionNames())
		{
			constexpr const char* kPrefix = "shader.";
			if (section.compare(0, 7, kPrefix) != 0)
				continue;
			const std::string rest = section.substr(7);
			if (rest.empty())
				continue;
			const size_t dot = rest.find('.');
			if (dot == std::string::npos)
			{
				if (groups.find(rest) == groups.end())
					groupOrder.push_back(rest);
				TargetGroup& group = groups[rest];
				group.name = rest;
				group.resetWhen = CombineRuleWhen(config, section);
			}
			else
			{
				const std::string groupName = rest.substr(0, dot);
				if (groups.find(groupName) == groups.end())
					groupOrder.push_back(groupName);
				TargetGroup& group = groups[groupName];
				group.name = groupName;
				TargetGroup::Member member;
				member.fullName = rest;
				member.when = CombineRuleWhen(config, section);
				group.members.push_back(std::move(member));
			}
		}
		std::vector<TargetGroup> result;
		result.reserve(groupOrder.size());
		for (const std::string& name : groupOrder)
			result.push_back(std::move(groups[name]));
		return result;
	}
}

bool TargetShaderWhenDeclaresKeyPolicy(
	const std::string& rawWhen,
	const std::string& key,
	bool& declares,
	std::string& reason)
{
	declares = false;
	DisplayRuleExpression::Expression expression;
	if (!expression.Compile(rawWhen, reason, true))
		return false;
	std::string canonicalKey;
	const bool keyCanonical =
		RendererProfileConfig::CanonicalizeKeyChord(key, canonicalKey);
	for (const std::string& chord : expression.KeyChords())
	{
		std::string canonicalChord;
		const bool chordCanonical = keyCanonical &&
			RendererProfileConfig::CanonicalizeKeyChord(chord, canonicalChord);
		if (chordCanonical ? canonicalChord == canonicalKey : chord == key)
		{
			declares = true;
			break;
		}
	}
	return true;
}

bool ReadTargetShaderCinemaOnlyPolicy(
	const ConfigFile& config,
	const std::string& section,
	bool& cinemaOnly)
{
	std::string value;
	if (config.TryGetString(section, "cinema_only", value) &&
		!config.TryGetBool(section, "cinema_only", cinemaOnly))
	{
		DebugLog::Log("Shaders: [%s] cinema_only must be true or false", section.c_str());
		return false;
	}
	return true;
}

namespace Vpv
{
	namespace TargetShaderPolicy
	{
		void ResetTargetShaderSelections()
		{
			std::lock_guard<std::mutex> guard(g_vpvTargetShaderSelectionMutex);
			g_vpvTargetShaderSelections.clear();
		}

		bool ResolveTargetShaderKeyWithSource(
			const ConfigFile& config,
			const std::string& key,
			const std::function<bool(const std::string&, std::string&)>& source,
			std::vector<std::string>& names,
			std::string& reason)
		{
			names.clear();
			reason.clear();
			const std::vector<TargetGroup> groups = ParseTargetGroups(config);
			std::lock_guard<std::mutex> guard(g_vpvTargetShaderSelectionMutex);
			if (key.empty())
			{
				for (const TargetGroup& group : groups)
				{
					const auto it = g_vpvTargetShaderSelections.find(group.name);
					if (it != g_vpvTargetShaderSelections.end())
						names.insert(names.end(), it->second.begin(), it->second.end());
				}
				return true;
			}

			bool consumed = false;
			std::map<std::string, std::vector<std::string>> pending = g_vpvTargetShaderSelections;
			for (const TargetGroup& group : groups)
			{
				if (!group.resetWhen.empty())
				{
					bool declares = false;
					if (!TargetShaderWhenDeclaresKeyPolicy(group.resetWhen, key, declares, reason))
						return false;
					if (declares)
					{
						bool matched = false;
						if (!MatchesWithKey(group.resetWhen, key, source, matched, reason))
							return false;
						if (matched)
						{
							pending.erase(group.name);
							consumed = true;
							continue;
						}
					}
				}

				std::vector<std::string> matchedMembers;
				for (const TargetGroup::Member& member : group.members)
				{
					if (member.when.empty())
						continue;
					bool declares = false;
					if (!TargetShaderWhenDeclaresKeyPolicy(member.when, key, declares, reason))
						return false;
					if (!declares)
						continue;
					bool matched = false;
					if (!MatchesWithKey(member.when, key, source, matched, reason))
						return false;
					if (matched)
						matchedMembers.push_back(member.fullName);
				}

				if (matchedMembers.size() > 1)
				{
					reason = "shader group '" + group.name + "' matched multiple members for key '" + key + "'";
					return false;
				}
				if (matchedMembers.size() == 1)
				{
					pending[group.name] = matchedMembers;
					consumed = true;
				}
			}

			if (!consumed)
			{
				reason = "no target shader rule declares key '" + key + "'";
				return false;
			}
			g_vpvTargetShaderSelections = std::move(pending);
			for (const TargetGroup& group : groups)
			{
				const auto it = g_vpvTargetShaderSelections.find(group.name);
				if (it != g_vpvTargetShaderSelections.end())
					names.insert(names.end(), it->second.begin(), it->second.end());
			}
			return true;
		}
	}
}
