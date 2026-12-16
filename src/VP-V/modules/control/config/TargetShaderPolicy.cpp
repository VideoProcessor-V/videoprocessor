// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>
#include <microsoft_directshow/MadVRShaderLoader.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <mutex>
#include <locale>
#include <sstream>
#include <stdexcept>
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

	std::string EscapeRuleString(const std::string& raw)
	{
		std::string escaped;
		escaped.reserve(raw.size());
		for (char ch : raw)
		{
			if (ch == '\\' || ch == '"')
				escaped.push_back('\\');
			escaped.push_back(ch);
		}
		return escaped;
	}

	std::string CombineRuleWhen(const ConfigFile& config, const std::string& section)
	{
		std::string when;
		std::string shortcut;
		config.TryGetString(section, "when", when);
		config.TryGetString(section, "shortcut", shortcut);
		if (!shortcut.empty())
		{
			std::string canonicalShortcut;
			const std::string literal = RendererProfileConfig::CanonicalizeKeyChord(shortcut, canonicalShortcut)
				? canonicalShortcut
				: EscapeRuleString(shortcut);
			const std::string keyExpr = "${key} == \"" + literal + "\"";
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
		std::string expressionKey = canonicalKey;
		if (haveKey)
		{
			for (const std::string& chord : expression.KeyChords())
			{
				std::string canonicalChord;
				if (RendererProfileConfig::CanonicalizeKeyChord(chord, canonicalChord) &&
					canonicalChord == canonicalKey)
				{
					expressionKey = chord;
					break;
				}
			}
		}
		auto lookup = [&](const std::string& name, std::string& value) -> bool {
			if (name == "key")
			{
				if (!haveKey)
					return false;
				value = expressionKey;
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
		namespace
		{
			bool IsCustomParamNameValid(const std::string& name)
			{
				if (name.empty())
					return false;
				const unsigned char first = static_cast<unsigned char>(name[0]);
				if (!std::isalpha(first) && name[0] != '_')
					return false;
				for (size_t i = 1; i < name.size(); ++i)
				{
					const unsigned char ch = static_cast<unsigned char>(name[i]);
					if (!std::isalnum(ch) && name[i] != '_')
						return false;
				}
				return true;
			}
		}

		namespace
		{
			bool ParseParamEntries(
				const std::string& section,
				const std::map<std::string, std::string>& settings,
				std::map<std::string, std::string>& parsed,
				std::string& error)
			{
				parsed.clear();
				for (const auto& setting : settings)
				{
					if (setting.first.compare(0, 6, "param_") != 0)
						continue;
					const std::string name = setting.first.substr(6);
					if (!IsCustomParamNameValid(name))
					{
						error = "[" + section + "] invalid shader parameter name '" + name + "'";
						DebugLog::Log("Shaders: %s", error.c_str());
						return false;
					}
					const std::string trimmed = ConfigFile::Trim(setting.second);
					if (name == "quality")
					{
						const std::string quality = ConfigFile::NormalizeName(trimmed);
						if (quality == "low") { parsed[name] = "0"; continue; }
						if (quality == "medium") { parsed[name] = "1"; continue; }
						if (quality == "high") { parsed[name] = "2"; continue; }
						if (quality == "very high" || quality == "very_high" || quality == "veryhigh")
						{
							parsed[name] = "3";
							continue;
						}
					}
					else if (name == "geometry")
					{
						const std::string geometry = ConfigFile::NormalizeName(trimmed);
						if (geometry == "classic") { parsed[name] = "0"; continue; }
						if (geometry == "protected" || geometry == "center protected" ||
							geometry == "center_protected" || geometry == "centerprotected")
						{
							parsed[name] = "1";
							continue;
						}
					}
					try
					{
						if (trimmed.find_first_of("xXpP") != std::string::npos)
							throw std::invalid_argument("hexadecimal float literals are not allowed");
						double numeric = 0.0;
						std::istringstream parseStream(trimmed);
						parseStream.imbue(std::locale::classic());
						char trailing = '\0';
						if (!(parseStream >> numeric) || (parseStream >> trailing) || !std::isfinite(numeric))
							throw std::invalid_argument("not a finite scalar");
						std::ostringstream normalized;
						normalized.imbue(std::locale::classic());
						normalized.precision(17);
						normalized << numeric;
						parsed[name] = normalized.str();
					}
					catch (...)
					{
						error = "[" + section + "] parameter '" + name + "' must be a finite number, got '" + setting.second + "'";
						DebugLog::Log("Shaders: %s", error.c_str());
						return false;
					}
				}
				return true;
			}
		}

		bool ParseCustomShaderParameters(
			const ConfigFile& config,
			const std::string& section,
			std::map<std::string, std::string>& parameters,
			bool& cinemaOnly,
			std::string& error)
		{
			parameters.clear();
			cinemaOnly = false;
			error.clear();

			std::string rawType;
			if (!config.TryGetString(section, "shader_type", rawType) ||
				ConfigFile::NormalizeName(rawType) != "custom")
			{
				return false;
			}

			if (!ReadTargetShaderCinemaOnlyPolicy(config, section, cinemaOnly))
			{
				error = "[" + section + "] cinema_only must be true or false";
				return false;
			}

			const auto* settings = config.GetSectionValues(section);
			if (!settings)
				return true;

			std::map<std::string, std::string> parsed;
			if (!ParseParamEntries(section, *settings, parsed, error))
				return false;

			parameters = std::move(parsed);
			return true;
		}

		void CollectCustomShaderParameters(
			const ConfigFile& config,
			CustomShaderParamTable& table)
		{
			for (const std::string& section : config.GetSectionNames())
			{
				std::map<std::string, std::string> parsed;
				bool cinemaOnly = false;
				std::string error;
				if (!ParseCustomShaderParameters(config, section, parsed, cinemaOnly, error))
					continue;
				if (parsed.empty())
					continue;
				const std::string normSection = ConfigFile::NormalizeName(section);
				std::map<std::string, std::string>& dst = table[normSection];
				for (const auto& kv : parsed)
					dst[kv.first] = kv.second;
			}
		}

		void CollectCustomShaderParametersWithSidecar(
			const ConfigFile& hostConfig,
			const ConfigFile& vpvConfig,
			CustomShaderParamTable& table)
		{
			CollectCustomShaderParameters(hostConfig, table);
			for (const std::string& section : vpvConfig.GetSectionNames())
			{
				const std::string normSection = ConfigFile::NormalizeName(section);
				std::string rawType;
				if (vpvConfig.TryGetString(section, "shader_type", rawType))
				{
					std::map<std::string, std::string> parsed;
					bool cinemaOnly = false;
					std::string error;
					if (!ParseCustomShaderParameters(vpvConfig, section, parsed, cinemaOnly, error) || parsed.empty())
						continue;
					std::map<std::string, std::string>& dst = table[normSection];
					for (const auto& kv : parsed)
						dst[kv.first] = kv.second;
					continue;
				}
				// Sidecar param_* override for a custom shader defined in hostConfig (VideoProcessor.cfg).
				if (normSection != "shader.standard" && normSection.rfind("shader.standard.", 0) != 0)
					continue;
				if (!hostConfig.TryGetString(section, "shader_type", rawType) ||
					ConfigFile::NormalizeName(rawType) != "custom")
				{
					continue;
				}
				const auto* settings = vpvConfig.GetSectionValues(section);
				if (!settings)
					continue;
				std::map<std::string, std::string> parsed;
				std::string error;
				if (!ParseParamEntries(section, *settings, parsed, error) || parsed.empty())
					continue;
				std::map<std::string, std::string>& dst = table[normSection];
				for (const auto& kv : parsed)
					dst[kv.first] = kv.second;
			}
		}

		void ApplyCustomShaderParameters(
			const CustomShaderParamTable& table,
			std::vector<ConfiguredShaderRule>& rules)
		{
			if (table.empty())
				return;
			for (ConfiguredShaderRule& rule : rules)
			{
				if (rule.nls || rule.none || rule.name.empty())
					continue;
				const std::string normName = ConfigFile::NormalizeName(rule.name);
				auto it = table.find(normName);
				if (it == table.end())
					it = table.find("shader." + normName);
				if (it == table.end())
					continue;
				for (const auto& kv : it->second)
					rule.parameters[kv.first] = kv.second;
			}
		}

		void PopulateCustomShaderParameters(
			const ConfigFile& config,
			std::vector<ConfiguredShaderRule>& rules)
		{
			CustomShaderParamTable table;
			CollectCustomShaderParameters(config, table);
			ApplyCustomShaderParameters(table, rules);
		}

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
