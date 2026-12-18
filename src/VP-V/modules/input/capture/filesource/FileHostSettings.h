// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

// VP Renderer DirectShow filter (2026-10-17): the [general] keys only the
// filter reads. Out-of-range or malformed values keep the default and are
// reported (Config refuses them; a hand edit is not fatal to playback).
namespace FileSource
{
	struct FileHostSettings
	{
		// Picture offset against the audio, ms (positive = the picture later).
		int avOffsetMs = MainConfigSchema::FileAvOffsetDefaultMs;
		// How long the filter process keeps the LED drive between graphs (0 = stop at once).
		uint32_t ledHoldoverMs = static_cast<uint32_t>(MainConfigSchema::FileLedHoldoverDefaultMs);
		// Plugin flavor: matches VP-V's promoted "VP Renderer" (beta libplacebo) by default;
		// honours [general] use_beta_libplacebo or [general] renderer = VP Renderer (Legacy).
		bool useBetaLibplacebo = true;
		// Effective pathway from [vpv] pathway (true = Original; fail-closed on corrupt vpv.cfg).
		bool originalPathway = false;
		// Effective [ambient] preset from vpv.cfg (or host config fallback) for ambient=<preset> rule clauses.
		std::string ambient;
	};

	inline bool ParseOptionalBool(const std::string& text, bool& value)
	{
		std::string lower = ConfigFile::Trim(text);
		std::transform(lower.begin(), lower.end(), lower.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (lower == "true" || lower == "1" || lower == "on" || lower == "yes")
		{
			value = true;
			return true;
		}
		if (lower == "false" || lower == "0" || lower == "off" || lower == "no")
		{
			value = false;
			return true;
		}
		return false;
	}

	inline bool ParseBoundedInteger(const std::string& text, int minimum, int maximum, int& value)
	{
		const std::string trimmed = ConfigFile::Trim(text);
		if (trimmed.empty())
			return false;
		try
		{
			size_t consumed = 0;
			const long long parsed = std::stoll(trimmed, &consumed);
			if (consumed != trimmed.size() || parsed < minimum || parsed > maximum)
				return false;
			value = static_cast<int>(parsed);
			return true;
		}
		catch (const std::exception&)
		{
			return false;
		}
	}

	inline void ApplyPluginFlavorSettings(const ConfigFile& config, FileHostSettings& settings,
		std::vector<std::string>* problems = nullptr)
	{
		std::string text;
		if (config.TryGetString("general", "renderer", text))
		{
			std::string lower = ConfigFile::Trim(text);
			std::transform(lower.begin(), lower.end(), lower.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (lower == "vp renderer (legacy)")
				settings.useBetaLibplacebo = false;
			else if (lower == "vp renderer" || lower == "vp renderer (beta)")
				settings.useBetaLibplacebo = true;
		}
		if (config.TryGetString("general", "use_beta_libplacebo", text))
		{
			bool parsed = true;
			if (ParseOptionalBool(text, parsed))
				settings.useBetaLibplacebo = parsed;
			else if (problems)
				problems->push_back("[general] use_beta_libplacebo '" + text +
					"' is not a Boolean; using " + std::string(settings.useBetaLibplacebo ? "true" : "false"));
		}
	}

	inline FileHostSettings ReadFileHostSettings(const ConfigFile& config,
		std::vector<std::string>* problems = nullptr,
		const ConfigFile* baseConfig = nullptr)
	{
		FileHostSettings settings;
		std::string text;
		int value = 0;
		if (config.TryGetString("general", "file_av_offset_ms", text))
		{
			if (ParseBoundedInteger(text, MainConfigSchema::FileAvOffsetMinMs,
				MainConfigSchema::FileAvOffsetMaxMs, value))
				settings.avOffsetMs = value;
			else if (problems)
				problems->push_back("[general] file_av_offset_ms '" + text + "' is not an integer from " +
					std::to_string(MainConfigSchema::FileAvOffsetMinMs) + " to " +
					std::to_string(MainConfigSchema::FileAvOffsetMaxMs) + "; using " +
					std::to_string(settings.avOffsetMs));
		}
		if (config.TryGetString("general", "file_led_holdover_ms", text))
		{
			if (ParseBoundedInteger(text, MainConfigSchema::FileLedHoldoverMinMs,
				MainConfigSchema::FileLedHoldoverMaxMs, value))
				settings.ledHoldoverMs = static_cast<uint32_t>(value);
			else if (problems)
				problems->push_back("[general] file_led_holdover_ms '" + text + "' is not an integer from " +
					std::to_string(MainConfigSchema::FileLedHoldoverMinMs) + " to " +
					std::to_string(MainConfigSchema::FileLedHoldoverMaxMs) + "; using " +
					std::to_string(settings.ledHoldoverMs));
		}
		if (baseConfig != nullptr)
			ApplyPluginFlavorSettings(*baseConfig, settings);
		ApplyPluginFlavorSettings(config, settings, problems);
		settings.originalPathway = OriginalPathwayForConfig(
			[&config](const char* section, const char* key, std::string& out)
			{
				return config.TryGetString(section, key, out);
			});
		std::string rawAmbMode, rawAmbRoom;
		const bool hasMode = config.TryGetString("ambient", "mode", rawAmbMode)
			|| (baseConfig != nullptr && baseConfig->TryGetString("ambient", "mode", rawAmbMode));
		const bool hasRoom = config.TryGetString("ambient", "room", rawAmbRoom)
			|| (baseConfig != nullptr && baseConfig->TryGetString("ambient", "room", rawAmbRoom));
		const std::string normMode = hasMode ? ConfigFile::NormalizeName(ConfigFile::Trim(rawAmbMode)) : std::string();
		const std::string normRoom = hasRoom ? ConfigFile::NormalizeName(ConfigFile::Trim(rawAmbRoom)) : std::string("dark");
		if (normMode == "manual" && (normRoom == "dark" || normRoom == "lit"))
			settings.ambient = normRoom;
		return settings;
	}
}
