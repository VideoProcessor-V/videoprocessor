// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <UnifiedProfileRuntime.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>

#include <map>
#include <set>
#include <string>
#include <vector>

namespace UnifiedProfileRuntime
{
	std::vector<std::string> Runtime::SessionOverrideGroups() const
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		return std::vector<std::string>(m_sessionOverrideGroups.begin(), m_sessionOverrideGroups.end());
	}

	std::map<std::string, std::string> Runtime::AutomaticByGroup(
		const DisplayRuleExpression::ValueLookup& sourceValues, bool& resolved) const
	{
		const DisplayRuleExpression::ValueLookup values = sourceValues ?
			sourceValues :
			[](const std::string&, std::string&) { return false; };
		std::vector<RendererProfileConfig::AutomaticSelection> automatic;
		std::string ignored;
		std::map<std::string, std::string> byGroup;
		resolved = RendererProfileConfig::SelectAutomatic(m_model, values, automatic, ignored);
		if (!resolved)
			return byGroup;
		for (const RendererProfileConfig::AutomaticSelection& selection : automatic)
		{
			std::string text;
			for (const std::string& profile : selection.profiles)
				text += profile + ",";
			text += selection.configuredDefault ? "d" : "r";
			byGroup[selection.group] = text;
		}
		return byGroup;
	}
}

void ReleaseStaleProfileSessionOverrides(
	bool resolved,
	bool persistSelection,
	const std::map<std::string, std::string>& automatic,
	std::map<std::string, std::string>& lastAutomaticByGroup,
	RendererProfileConfig::Selections& manual,
	std::set<std::string>& sessionOverrides)
{
	if (resolved && !persistSelection && !lastAutomaticByGroup.empty())
	{
		size_t released = 0;
		for (auto group = sessionOverrides.begin(); group != sessionOverrides.end();)
		{
			const auto now = automatic.find(*group);
			const auto before = lastAutomaticByGroup.find(*group);
			const std::string nowText = now == automatic.end() ? std::string() : now->second;
			const std::string beforeText = before == lastAutomaticByGroup.end() ? std::string() : before->second;
			if (nowText != beforeText)
			{
				manual.erase(*group);
				group = sessionOverrides.erase(group);
				++released;
			}
			else
				++group;
		}
		if (released)
			DebugLog::Log("unified profile: rules changed for the source; %zu key override(s) released", released);
	}
	if (resolved)
		lastAutomaticByGroup = automatic;
}

std::string LookupNormalizedProfileSetting(
	const RendererProfileConfig::Model& model,
	const RendererProfileConfig::Selections& effective,
	const char* key,
	const std::string& fallback)
{
	std::string value = fallback;
	for (const char* group : { "display", "input" })
	{
		const auto selected = effective.find(group);
		if (selected == effective.end() || selected->second.empty()) continue;
		const auto profile = model.profiles.find(std::string(group) + "." + selected->second.front());
		if (profile == model.profiles.end()) continue;
		const auto found = profile->second.settings.find(key);
		if (found != profile->second.settings.end()) value = found->second;
	}
	return ConfigFile::NormalizeName(value);
}

double ParseSourceCadenceHz(const DisplayRuleExpression::ValueLookup& values)
{
	double sourceHz = 0.0;
	std::string cadence;
	if (values("cadence", cadence) && !cadence.empty())
		DisplayRuleExpression::ParseNumber(cadence, sourceHz);
	return sourceHz;
}
