// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>

#include <string>

namespace
{
	constexpr const char* CONFIG_SECTION = "shaders";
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
