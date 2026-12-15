// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line schema rules, projector clash check, and reader for [ambient] (see AmbientConfig.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/colour/appearance/AmbientConfig.h>

#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <DisplayRuleExpression.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <DebugLog.h>

#include <cmath>
#include <string>
#include <utility>
#include <vector>
#if defined(_HAS_CXX17) && _HAS_CXX17
#include <charconv>
#endif

namespace Ambient
{
	namespace
	{
		static const char* const AMBIENT_SECTION = "ambient";

		bool ParseStrictIntInRange(const char* first, const char* last, int lo, int hi, int& out)
		{
			if (!first || !last || first >= last)
				return false;
			for (const char* p = first; p != last; ++p)
				if (*p < '0' || *p > '9')
					return false;
#if defined(_HAS_CXX17) && _HAS_CXX17
			int parsed = 0;
			const auto res = std::from_chars(first, last, parsed, 10);
			if (res.ec != std::errc{} || res.ptr != last || parsed < lo || parsed > hi)
				return false;
			out = parsed;
			return true;
#else
			long long acc = 0;
			for (const char* p = first; p != last; ++p)
			{
				acc = acc * 10 + (*p - '0');
				if (acc > static_cast<long long>(hi))
					return false;
			}
			if (acc < static_cast<long long>(lo))
				return false;
			out = static_cast<int>(acc);
			return true;
#endif
		}
	}

	const std::vector<ConfigSchema::KeyRule>& SchemaRules()
	{
		static const std::vector<ConfigSchema::KeyRule> rules = {
			ConfigSchema::Choice("mode", { "off", "manual", "sensor" }),
			ConfigSchema::Choice("room", { "dark", "lit" }),
			ConfigSchema::Number("lux_lit", 0.0, 100000.0),
			ConfigSchema::Number("lux_dark", 0.0, 100000.0),
			ConfigSchema::Number("hold_s", 0.0, 600.0),
			ConfigSchema::KeyRule{ "port", [](const std::string& value)
				{
					const std::string port = ConfigFile::NormalizeName(value);
					int portNum = 0;
					return port.size() > 3 && port.compare(0, 3, "com") == 0 &&
						ParseStrictIntInRange(port.data() + 3, port.data() + port.size(), 1, 256, portNum);
				}, "COM1 through COM256" },
			ConfigSchema::Integer("baud", 1200, 921600)
		};
		return rules;
	}

	bool PortClashesWithProjector(const ConfigFile& config, std::string& error)
	{
		std::string mode, ambientPort, projectorPort;
		if (!config.TryGetString(AMBIENT_SECTION, "mode", mode) || ConfigFile::NormalizeName(mode) != "sensor" ||
			!config.TryGetString(AMBIENT_SECTION, "port", ambientPort) ||
			!config.TryGetString(LedDrive::ResolveProjectorSection(config), "port", projectorPort))
			return false;
		if (ConfigFile::NormalizeName(ambientPort) != ConfigFile::NormalizeName(projectorPort))
			return false;
		error = "ambient.port " + ConfigFile::Trim(ambientPort) +
			" is the projector's RS-232 port; the light sensor needs its own (its USB port)";
		return true;
	}

	bool Read(const ConfigFile& config, Settings& settings, std::string& error)
	{
		settings = Settings();
		error.clear();
		bool ok = true;
		auto appendErr = [&](const std::string& msg) {
			if (!error.empty()) error += "; ";
			error += msg;
			ok = false;
		};
		std::string raw;
		if (config.TryGetString(AMBIENT_SECTION, "mode", raw) && !ParseMode(ConfigFile::NormalizeName(raw), settings.mode))
			appendErr("unsupported value for ambient.mode: " + raw);
		if (config.TryGetString(AMBIENT_SECTION, "room", raw) && !ParseRoom(ConfigFile::NormalizeName(raw), settings.room))
			appendErr("unsupported value for ambient.room: " + raw);
		if (config.TryGetString(AMBIENT_SECTION, "port", raw))
		{
			const std::string normPort = ConfigFile::NormalizeName(raw);
			int portNum = 0;
			if (normPort.size() > 3 && normPort.compare(0, 3, "com") == 0 &&
				ParseStrictIntInRange(normPort.data() + 3, normPort.data() + normPort.size(), 1, 256, portNum))
				settings.port = ConfigFile::Trim(raw);
			else
				appendErr("unsupported value for ambient.port: " + raw);
		}
		if (config.TryGetString(AMBIENT_SECTION, "baud", raw))
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			int baud = 0;
			if (ParseStrictIntInRange(trimmed.data(), trimmed.data() + trimmed.size(), 1200, 921600, baud))
				settings.baud = baud;
			else
				appendErr("unsupported value for ambient.baud: " + raw);
		}
		struct NumericField { const char* key; double* target; double hi; };
		const NumericField numericFields[] = {
			{ "lux_lit", &settings.luxLit, 100000.0 },
			{ "lux_dark", &settings.luxDark, 100000.0 },
			{ "hold_s", &settings.holdSeconds, 600.0 }
		};
		for (const auto& number : numericFields)
		{
			if (!config.TryGetString(AMBIENT_SECTION, number.key, raw))
				continue;
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(ConfigFile::Trim(raw), parsed) &&
				std::isfinite(parsed) && parsed >= 0.0 && parsed <= number.hi)
				*number.target = parsed;
			else
				appendErr(std::string("unsupported value for ambient.") + number.key + ": " + raw);
		}
		// The hysteresis needs dark below lit.
		if (settings.luxDark > settings.luxLit)
		{
			// VPV-FALLBACK config.invalid_choice (reported visibly via InvalidChoice::Report immediately below)
			DebugLog::Log("ambient: lux_dark (%g) exceeds lux_lit (%g); using %g",
				settings.luxDark, settings.luxLit, settings.luxLit);
			InvalidChoice::Report("ambient", "lux_dark",
				std::to_string(settings.luxDark), std::to_string(settings.luxLit));
			settings.luxDark = settings.luxLit;
		}
		return ok;
	}
}
