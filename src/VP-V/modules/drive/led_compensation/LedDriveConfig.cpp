// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line parser, schema, and validator bodies for LedDrive (see LedDriveConfig.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <DebugLog.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace LedDrive
{
	namespace Detail
	{
		bool ParseNumber(const std::string& text, double& value)
		{
			return DisplayRuleExpression::ParseNumber(ConfigFile::Trim(text), value) &&
				std::isfinite(value);
		}

		bool ParseInt(const std::string& text, int minimum, int maximum, int& value)
		{
			double parsed = 0.0;
			if (!ParseNumber(text, parsed) || parsed != std::floor(parsed) ||
				parsed < minimum || parsed > maximum)
				return false;
			value = static_cast<int>(parsed);
			return true;
		}

		std::vector<std::string> SplitList(const std::string& text)
		{
			std::vector<std::string> items;
			size_t start = 0;
			while (start <= text.size())
			{
				const size_t comma = text.find(',', start);
				const std::string item = ConfigFile::Trim(text.substr(start,
					comma == std::string::npos ? std::string::npos : comma - start));
				if (!item.empty()) items.push_back(item);
				if (comma == std::string::npos) break;
				start = comma + 1;
			}
			return items;
		}

		bool ParsePairs(const std::string& text,
			std::vector<std::pair<double, double>>& pairs)
		{
			pairs.clear();
			for (const std::string& item : SplitList(text))
			{
				const size_t colon = item.find(':');
				double first = 0.0, second = 0.0;
				if (colon == std::string::npos ||
					!ParseNumber(item.substr(0, colon), first) ||
					!ParseNumber(item.substr(colon + 1), second))
					return false;
				pairs.emplace_back(first, second);
			}
			return !pairs.empty();
		}
	}

	std::string LedDriveSectionAlias(const std::string& section)
	{
		const std::string normalized = ConfigFile::NormalizeName(section);
		if (normalized == "led_drive" || normalized.rfind("led_drive.", 0) == 0)
			return "dynamic_drive" + normalized.substr(9);
		if (normalized == "dynamic_drive" || normalized.rfind("dynamic_drive.", 0) == 0)
			return "led_drive" + normalized.substr(13);
		return {};
	}

	std::string ResolveLedDriveSection(const ConfigFile& config, const std::string& section)
	{
		const std::string normalized = ConfigFile::NormalizeName(section);
		const std::string alias = LedDriveSectionAlias(normalized);
		if (alias.empty()) return normalized;
		const bool dynamicName = normalized.rfind("dynamic_drive", 0) == 0;
		const std::string legacy = dynamicName ? alias : normalized;
		const std::string dynamic = dynamicName ? normalized : alias;
		if (config.HasSection(legacy)) return legacy;
		if (config.HasSection(dynamic)) return dynamic;
		if (legacy == LED_DRIVE_SECTION)
		{
			if (config.HasSection("led_drive")) return "led_drive";
			if (config.HasSection("dynamic_drive")) return "dynamic_drive";
		}
		return legacy;
	}

	std::string ResolveProjectorSection(const ConfigFile& config, const std::string& section)
	{
		const std::string normalized = ConfigFile::NormalizeName(section);
		if (config.HasSection(normalized)) return normalized;
		if (normalized == PROJECTOR_SECTION && config.HasSection("projector")) return "projector";
		return normalized;
	}

	std::string LedDriveAliasConflict(const ConfigFile& config)
	{
		for (const std::string& section : config.GetSectionNames())
		{
			const std::string normalized = ConfigFile::NormalizeName(section);
			if (normalized.rfind("dynamic_drive", 0) != 0 || !IsLedDriveSection(normalized)) continue;
			const std::string legacy = LedDriveSectionAlias(normalized);
			if (config.HasSection(legacy))
				return "[" + normalized + "] ignored: [" + legacy +
					"] is also present and takes precedence (keep one of the two)";
		}
		return {};
	}

	bool ParseStepTable(const std::string& text, StepTable& table)
	{
		std::vector<std::pair<double, double>> pairs;
		if (!Detail::ParsePairs(text, pairs)) return false;
		StepTable parsed;
		for (const auto& pair : pairs)
		{
			if (pair.first != std::floor(pair.first) || pair.second != std::floor(pair.second) ||
				pair.first < 0 || pair.first > 255 || pair.second < 1 || pair.second > 255)
				return false;
			if (!parsed.rows.empty() && pair.first >= parsed.rows.back().first) return false;
			parsed.rows.emplace_back(static_cast<int>(pair.first), static_cast<int>(pair.second));
		}
		if (parsed.rows.back().first != 0) return false;
		table = parsed;
		return true;
	}

	bool ParseCurve(const std::string& text, std::vector<CurvePoint>& curve)
	{
		std::vector<std::pair<double, double>> pairs;
		if (!Detail::ParsePairs(text, pairs) || pairs.size() < 2) return false;
		std::vector<CurvePoint> parsed;
		for (const auto& pair : pairs)
		{
			if (pair.first < 0 || pair.first > 255 || pair.second < 0 || pair.second > 255)
				return false;
			if (!parsed.empty() && pair.first <= parsed.back().apl) return false;
			parsed.push_back({ pair.first, pair.second });
		}
		curve = parsed;
		return true;
	}

	bool ParseFluxTable(const std::string& text, std::vector<std::pair<double, double>>& table)
	{
		std::vector<std::pair<double, double>> pairs;
		if (!Detail::ParsePairs(text, pairs)) return false;
		for (size_t i = 0; i < pairs.size(); ++i)
		{
			if (pairs[i].first < 0 || pairs[i].first > 255 || pairs[i].second <= 0.0 || pairs[i].second > 10.0)
				return false;
			if (i > 0 && (pairs[i].first <= pairs[i - 1].first || pairs[i].second <= pairs[i - 1].second))
				return false;
		}
		table = pairs;
		return true;
	}

	bool ParseWeights(const std::string& text, double weights[3])
	{
		const auto items = Detail::SplitList(text);
		double parsed[3] = {};
		if (items.size() != 3) return false;
		double sum = 0.0;
		for (int i = 0; i < 3; ++i)
		{
			if (!Detail::ParseNumber(items[i], parsed[i]) || parsed[i] < 0.0) return false;
			sum += parsed[i];
		}
		if (std::abs(sum - 1.0) > 0.01) return false;
		std::copy(parsed, parsed + 3, weights);
		return true;
	}

	ConfigSchema::KeyRule Custom(const char* key, ConfigSchema::Validator validator,
		const char* expected)
	{
		return { key, std::move(validator), expected };
	}

	bool ParseDmdClipCntr(const std::string& text, int& value)
	{
		int parsed = 0;
		if (!Detail::ParseInt(text, -1, 100, parsed) || (parsed != -1 && parsed < 50)) return false;
		value = parsed;
		return true;
	}

	std::vector<ConfigSchema::KeyRule> ProjectorRules()
	{
		using namespace ConfigSchema;
		auto autoOrLevel = [](const std::string& value)
		{
			int level = 0;
			return ConfigFile::NormalizeName(value) == "auto" ||
				Detail::ParseInt(value, 0, 255, level);
		};
		return {
			Choice("protocol", { "barco_ascii", "none" }),
			Custom("port", [](const std::string& value)
				{
					const std::string port = ConfigFile::NormalizeName(value);
					int number = 0;
					return port.size() > 3 && port.compare(0, 3, "com") == 0 &&
						Detail::ParseInt(port.substr(3), 1, 256, number);
				}, "COM1 through COM256"),
			Integer("baud", 1200, 921600),
			Custom("light_min", autoOrLevel, "auto or a level from 0 to 255"),
			Custom("light_max", autoOrLevel, "auto or a level from 0 to 255"),
			Integer("ack_timeout_ms", 20, 5000),
			Integer("min_command_gap_ms", 0, 5000),
			Integer("max_levels_per_command", 0, 255),
			Integer("burst_commands", 0, 1000),
			Integer("burst_pause_ms", 0, 60000),
			Boolean("read_back"),
			Boolean("echo"),
			Choice("terminator", { "auto", "cr", "literal_cr", "script" }),
			Integer("led_latency_ms", 0, 2000),
			Integer("led_settle_ms", 0, 5000),
			Integer("cntr_latency_ms", 0, 2000),
			Integer("cntr_settle_ms", 0, 5000),
			Integer("cntr_max_usable", 50, 100),
			Custom("dmd_clip_cntr", [](const std::string& value) { int v = 0; return ParseDmdClipCntr(value, v); },
				"-1 (= cntr_max_usable) or a contrast from 50 to 100"),
			Custom("flux_table", [](const std::string& value)
				{ std::vector<std::pair<double, double>> t; return ParseFluxTable(value, t); },
				"lpw:relative_flux pairs with both lpw and flux rising (flux above 0, at most 10), "
				"e.g. 60:0.55, 80:0.78, 100:1.00"),
		};
	}

	void ApplyRatePreset(LedDriveConfig& config, bool compensated)
	{
		const LedDriveConfig script;
		config.recoveryRateGain = script.recoveryRateGain;
		config.recoveryRateMin = script.recoveryRateMin;
		config.recoveryRateMax = script.recoveryRateMax;
		config.rateGainUp = compensated ? 4.0 : script.rateGainUp;
		config.rateGainDown = compensated ? 1.2 : script.rateGainDown;
		config.rateMinUp = compensated ? 20.0 : script.rateMinUp;
		config.rateMinDown = compensated ? 10.0 : script.rateMinDown;
		config.rateMaxUp = compensated ? 400.0 : script.rateMaxUp;
		config.rateMaxDown = compensated ? 120.0 : script.rateMaxDown; // GENERAL-REF: LED ramp rate ceiling in levels/sec (not a refresh rate)
	}

	std::vector<ConfigSchema::KeyRule> LedDriveRules()
	{
		using namespace ConfigSchema;
		auto table = [](const std::string& value) { StepTable t; return ParseStepTable(value, t); };
		return {
			Boolean("enabled"),
			Choice("mode", { "compensate", "script", "log_only", "picture_only", "listen" }),
			// Retired with the Python source (2026-10-15): accepted, ignored.
			Custom("listen_port", [](const std::string&) { return true; }, "retired (ignored)"),
			Custom("listen_log", [](const std::string&) { return true; }, "retired (ignored)"),
			Custom("python_drives_port", [](const std::string&) { return true; }, "retired (ignored)"),
			Custom("python_feed", [](const std::string&) { return true; }, "retired (ignored)"),
			Custom("listen_script", [](const std::string&) { return true; }, "retired (ignored)"),
			Custom("python", [](const std::string&) { return true; }, "retired (ignored)"),
			Choice("command_source", { "python", "internal_script", "compensate", "none" }),
			Boolean("adaptive_gamma"),
			Boolean("lookahead"),
			Boolean("script_lookahead"),   // owner 2026-10-17
			Custom("profile_file", [](const std::string& value) { return !ConfigFile::Trim(value).empty(); },
				"the path of an LED profile file (relative to this configuration file, or absolute)"),
			Integer("tick_ms", 50, 5000),
			Choice("ftb_custom_dim", { "off", "together", "turns" }),
			Integer("ftb_step_ms", 50, 1000),
			Integer("ftb_custom_start", 1, 40),
			Integer("ftb_custom_floor", 0, 39),
			Integer("ftb_turn_step", 1, 50),
			Integer("ftb_black_ms", 100, 10000),
			Number("rate_up", 1.0, 10000.0),
			Number("rate_down", 1.0, 10000.0),
			Number("rate_gain_up", 0.0, 100.0),
			Number("rate_gain_down", 0.0, 100.0),
			Number("rate_min_up", 0.0, 10000.0),
			Number("rate_min_down", 0.0, 10000.0),
			Number("rate_max_up", 0.0, 10000.0),
			Number("rate_max_down", 0.0, 10000.0),
			Boolean("cntr_assist"),
			Boolean("led_highlight_grain_suppress"),
			Boolean("correction_weight_by_time"),
			Integer("led_idle_restore_s", 0, 600),   // audit 2026-10-16
			Integer("cntr_assist_max", 50, 100),
			Boolean("cut_cntr_dump"),
			Boolean("shaped_recovery"),
			Number("max_cut_dip", 0.0, 1.0),
			Number("recovery_bias_pct", 0.0, 20.0),
			Integer("cut_cntr_level", 50, 100),
			Integer("black_prelift_max", 0, 255),
			Boolean("preposition_black_only"),   // review 2026-10-17
			Boolean("led_landing_ms"),           // review 2026-10-17
			Choice("cut_lead", { "off", "window" }),   // review 2026-10-17, experimental
			Integer("led_lookahead_ms", 0, 2000),     // review 2026-10-17
			Boolean("led_wtw_passthrough"),           // restore switch 2026-10-17
			Boolean("led_btb_passthrough"),           // restore switch 2026-10-17 (bug hunt 2)
			Boolean("led_peak_full_coverage"),        // restore switch, hunt 2 2026-10-17
			Boolean("led_picture_only"),              // restore switch, hunt 2 2026-10-17
			Boolean("script_resend_failed_writes"),   // restore switch 2026-10-17
			Boolean("cntr_pair_predict"),             // post-merge audit 2026-10-17
			Number("recovery_rate_gain", 0.0, 100.0),
			Number("recovery_rate_min", 0.0, 10000.0),
			Number("recovery_rate_max", 1.0, 10000.0),
			Choice("rate_preset", { "script", "compensated" }),
			Boolean("software_first"),
			Integer("deadband", 0, 50),
			Boolean("early_ramp"),
			Boolean("cut_jump"),
			Boolean("bright_cut_dump"),
			Boolean("script_smoothing"),
			Integer("led_floor_reactive", 0, 255),
			Integer("led_floor", 0, 255),
			Integer("led_floor_black", 0, 255),
			Integer("led_ceiling", 1, 255),
			Custom("curve", [](const std::string& value)
				{ std::vector<CurvePoint> c; return ParseCurve(value, c); },
				"ascending APL:level pairs (0-255), e.g. 0:100, 40:200, 100:255"),
			Custom("steps_up_dark", table, "descending distance:step pairs ending at 0, each step 1 or more"),
			Custom("steps_up_bright", table, "descending distance:step pairs ending at 0, each step 1 or more"),
			Integer("steps_up_split_apl", 0, 255),
			Custom("steps_down", table, "descending distance:step pairs ending at 0, each step 1 or more"),
			Custom("apl_weights", [](const std::string& value)
				{ double w[3]; return ParseWeights(value, w); },
				"three non-negative R, G, B weights summing to 1"),
			Number("highlight_percentile", 50.0, 100.0),
			Integer("highlight_persist_ms", 0, 10000),
			Integer("apl_persist_ms", 0, 10000),
			Number("highlight_tolerance_stops", 0.0, 4.0),
			Number("knee", 0.0, 0.5),
			Integer("anti_pump_band", 0, 50),
			Integer("script_highlight_code", 16, 255),
			Choice("script_pacing", { "tick", "script" }),
			Integer("script_measure_ms", 0, 2000),
			Integer("script_echo_ms", 0, 1000),
			Number("compensation_eotf", 1.0, 3.0),
			Number("gamma_boost_knee", 0.0, 0.5),
			Number("gamma_boost_knee_width", 0.0, 0.5),
			Number("shadow_lift_ansi", 0.0, 1.0),
			Number("shadow_lift_ansi_ramp_lo", 0.0, 1.0),
			Number("shadow_lift_ansi_ramp_hi", 0.0, 1.0),
			Number("shadow_lift_ansi_rate", 0.1, 10.0),
			Custom("gamma_boost", [](const std::string& value)
				{
					double gamma = 0.0;
					return ConfigFile::NormalizeName(value) == "off" ||
						(Detail::ParseNumber(value, gamma) && gamma >= 1.0 && gamma <= 3.0);
				}, "off or a display gamma from 1.0 to 3.0, e.g. 2.4"),
			Number("highlight_area_small", 0.0, 1.0),
			Number("highlight_area_large", 0.0, 1.0),
			Integer("highlight_release_ms", 0, 60000),
			// B8 M-1 (OD 11-21 09:24): fade detection moved to the shared U7 scene judge (CutFadeJudge over P4).
			// Retired keys load cleanly and do nothing.
			Custom("fade_ms", [](const std::string&) { return true; }, "retired (ignored: U7 scene judge owns fade detection)"),
			Custom("fade_min_slope", [](const std::string&) { return true; }, "retired (ignored: U7 scene judge owns fade detection)"),
			Custom("fade_frames", [](const std::string&) { return true; }, "retired (ignored: U7 scene judge owns fade detection)"),
			Custom("fade_min_step", [](const std::string&) { return true; }, "retired (ignored: U7 scene judge owns fade detection)"),
			Number("cut_threshold", 1.0, 255.0),
		};
	}

	std::string RateOrderError(const LedDriveConfig& config)
	{
		const double effMaxUp = config.rateMaxUp > 0.0 ? config.rateMaxUp : config.rateUp;
		const double effMaxDown = config.rateMaxDown > 0.0 ? config.rateMaxDown : config.rateDown;
		if (config.rateMinUp > effMaxUp) return "needs rate_min_up <= rate_max_up";
		if (config.rateMinDown > effMaxDown) return "needs rate_min_down <= rate_max_down";
		return {};
	}

	static bool ValidateImpl(const ConfigFile& config, std::vector<std::string>* warnings, std::string& error)
	{
		error.clear();
		const auto projectorRules = ProjectorRules();
		const auto ledRules = LedDriveRules();
		for (const std::string& section : config.GetSectionNames())
		{
			const bool projector = IsProjectorSection(section);
			const bool led = IsLedDriveSection(section);   // [dynamic_drive*] is an alias
			if (!projector && !led) continue;
			std::string moved;
			if (led && config.TryGetString(section, "led_response_ms", moved))
			{
				const std::string msg = "[" + section + "] led_response_ms has moved: use led_latency_ms in [projector.Default]";
				if (warnings)
					warnings->push_back(msg + " (ignored)");
				else
				{
					error = msg;
					return false;
				}
			}
			if (led && config.TryGetString(section, "lead_ms", moved))
			{
				const std::string msg = "[" + section + "] lead_ms was removed: the lead is derived from the lookahead and led_latency_ms";
				if (warnings)
					warnings->push_back(msg + " (ignored)");
				else
				{
					error = msg;
					return false;
				}
			}
			const auto& rules = projector ? projectorRules : ledRules;
			if (warnings)
			{
				if (const auto* values = config.GetSectionValues(section))
				{
					for (const auto& kv : *values)
					{
						if (led && (kv.first == "led_response_ms" || kv.first == "lead_ms"))
							continue;
						const auto rule = std::find_if(rules.begin(), rules.end(),
							[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
						if (rule == rules.end())
						{
							warnings->push_back("[" + section + "] unknown key '" + kv.first + "' (ignored)");
							continue;
						}
						if (rule->validator && !rule->validator(kv.second))
						{
							error = "[" + section + "] key '" + kv.first +
								"' must be " + rule->expected + "; got '" + kv.second + "'";
							return false;
						}
					}
				}
			}
			else if (!ConfigSchema::ValidateSection(config, section, rules, error))
				return false;
			if (led)
			{
				int ceiling = 255, floor = 100, floorBlack = 60, floorReactive = 100;
				std::string value;
				if (config.TryGetString(section, "led_ceiling", value)) Detail::ParseInt(value, 1, 255, ceiling);
				if (config.TryGetString(section, "led_floor", value)) Detail::ParseInt(value, 0, 255, floor);
				if (config.TryGetString(section, "led_floor_black", value)) Detail::ParseInt(value, 0, 255, floorBlack);
				if (floor > ceiling || floorBlack > floor)
				{
					error = "[" + section + "] needs led_floor_black <= led_floor <= led_ceiling";
					return false;
				}
				if (config.TryGetString(section, "led_floor_reactive", value))
				{
					Detail::ParseInt(value, 0, 255, floorReactive);
					if (floorReactive > ceiling)
					{
						error = "[" + section + "] needs led_floor_reactive <= led_ceiling";
						return false;
					}
				}
				double recMin = 20.0, recMax = 400.0;
				const bool hasRecMin = config.TryGetString(section, "recovery_rate_min", value) && Detail::ParseNumber(value, recMin);
				const bool hasRecMax = config.TryGetString(section, "recovery_rate_max", value) && Detail::ParseNumber(value, recMax);
				if ((hasRecMin || hasRecMax) && recMin > recMax)
				{
					error = "[" + section + "] needs recovery_rate_min <= recovery_rate_max";
					return false;
				}
				double ansiLo = 0.01, ansiHi = 0.10;
				const bool hasAnsiLo = config.TryGetString(section, "shadow_lift_ansi_ramp_lo", value) && Detail::ParseNumber(value, ansiLo);
				const bool hasAnsiHi = config.TryGetString(section, "shadow_lift_ansi_ramp_hi", value) && Detail::ParseNumber(value, ansiHi);
				if ((hasAnsiLo || hasAnsiHi) && ansiLo >= ansiHi)
				{
					error = "[" + section + "] needs shadow_lift_ansi_ramp_lo < shadow_lift_ansi_ramp_hi";
					return false;
				}
				double areaSmall = 0.005, areaLarge = 0.05;
				if (config.TryGetString(section, "highlight_area_small", value)) Detail::ParseNumber(value, areaSmall);
				if (config.TryGetString(section, "highlight_area_large", value)) Detail::ParseNumber(value, areaLarge);
				if (areaSmall >= areaLarge)
				{
					error = "[" + section + "] needs highlight_area_small < highlight_area_large";
					return false;
				}
				int customStart = 40, customFloor = 0;
				if (config.TryGetString(section, "ftb_custom_start", value)) Detail::ParseInt(value, 1, 40, customStart);
				if (config.TryGetString(section, "ftb_custom_floor", value)) Detail::ParseInt(value, 0, 39, customFloor);
				if (customFloor >= customStart)
				{
					error = "[" + section + "] needs ftb_custom_floor < ftb_custom_start";
					return false;
				}
				// audit 2026-10-16: this section's speeds over the defaults (and
				// its rate_preset), checked when it names one.
				bool namesRates = false;
				for (const char* key : { "rate_preset", "rate_min_up", "rate_max_up", "rate_min_down", "rate_max_down" })
					namesRates = namesRates || config.TryGetString(section, key, value);
				if (namesRates)
				{
					LedDriveConfig speeds;
					ApplyLedDriveSection(config, section, speeds);
					const std::string rateError = RateOrderError(speeds);
					if (!rateError.empty())
					{
						error = "[" + section + "] " + rateError;
						return false;
					}
				}
			}
		}
		return true;
	}

	bool Validate(const ConfigFile& config, std::string& error)
	{
		return ValidateImpl(config, nullptr, error);
	}

	bool ValidateForRuntime(const ConfigFile& config, std::vector<std::string>& warnings, std::string& error)
	{
		return ValidateImpl(config, &warnings, error);
	}

	bool ValidateLedProfileFile(const std::string& profilePath, std::string& error)
	{
		error.clear();
		ConfigFile profile;
		if (!Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(profilePath, profile))
		{
			error = "[led_drive.Default] profile_file: cannot read " + profilePath;
			return false;
		}
		const std::string section = LedProfileSection(profile);
		if (section.empty())
		{
			error = "LED profile " + profilePath + " has no [led_drive.Default] section";
			return false;
		}
		std::string nested;
		if (profile.TryGetString(section, "profile_file", nested) ||
			profile.TryGetString(section, "enabled", nested))
		{
			error = "LED profile " + profilePath +
				": enabled and profile_file belong in the main configuration";
			return false;
		}
		std::string profileError;
		if (!ConfigSchema::ValidateSection(profile, section, LedDriveRules(), profileError))
		{
			error = "LED profile " + profilePath + ": " + profileError;
			return false;
		}
		return true;
	}

	bool ValidateLedProfile(const ConfigFile& config, std::string& error)
	{
		error.clear();
		const std::string profilePath = LedProfilePath(config);
		if (!profilePath.empty())
		{
			if (!ValidateLedProfileFile(profilePath, error))
				return false;
			// The profile and the main settings together.
			const LedDriveConfig merged = ReadLedDriveConfigWith(config, true);
			if (merged.ledFloor > merged.ledCeiling || merged.ledFloorBlack > merged.ledFloor)
			{
				error = "LED profile " + profilePath +
					" with [led_drive.Default]: needs led_floor_black <= led_floor <= led_ceiling";
				return false;
			}
			{
				ConfigFile profileCfg;
				std::string reactiveRaw;
				const std::string mainSec = LedProfileSection(config);
				const bool hasReactive = (!mainSec.empty() && config.TryGetString(mainSec, "led_floor_reactive", reactiveRaw)) ||
					(Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(profilePath, profileCfg) &&
					 !LedProfileSection(profileCfg).empty() &&
					 profileCfg.TryGetString(LedProfileSection(profileCfg), "led_floor_reactive", reactiveRaw));
				if (hasReactive && merged.ledFloorReactive > merged.ledCeiling)
				{
					error = "LED profile " + profilePath +
						" with [led_drive.Default]: needs led_floor_reactive <= led_ceiling";
					return false;
				}
			}
			if (merged.recoveryRateMin > merged.recoveryRateMax)
			{
				error = "LED profile " + profilePath + ": needs recovery_rate_min <= recovery_rate_max";
				return false;
			}
			if (merged.shadowLiftAnsiRampLo >= merged.shadowLiftAnsiRampHi)
			{
				error = "LED profile " + profilePath + ": needs shadow_lift_ansi_ramp_lo < shadow_lift_ansi_ramp_hi";
				return false;
			}
			if (merged.ftbCustomFloor >= merged.ftbCustomStart)
			{
				error = "LED profile " + profilePath + ": needs ftb_custom_floor < ftb_custom_start";
				return false;
			}
			if (merged.highlightAreaSmall >= merged.highlightAreaLarge)
			{
				error = "LED profile " + profilePath + ": needs highlight_area_small < highlight_area_large";
				return false;
			}
			const std::string rateError = RateOrderError(merged);   // audit 2026-10-16
			if (!rateError.empty())
			{
				error = "LED profile " + profilePath + ": " + rateError;
				return false;
			}
		}
		return true;
	}

	Terminator ParseTerminator(const std::string& value)
	{
		const std::string normalized = ConfigFile::NormalizeName(value);
		if (normalized == "cr") return Terminator::Cr;
		if (normalized == "literal_cr") return Terminator::LiteralCr;
		if (normalized == "script") return Terminator::Script;
		return Terminator::Auto;
	}

	ProjectorConfig ReadProjectorConfig(const ConfigFile& config)
	{
		ProjectorConfig result;
		std::string value;
		const std::string section = ResolveProjectorSection(config);
		if (config.TryGetString(section, "protocol", value)) result.protocol = ConfigFile::NormalizeName(value);
		if (config.TryGetString(section, "port", value)) result.port = ConfigFile::Trim(value);
		if (config.TryGetString(section, "baud", value)) Detail::ParseInt(value, 1200, 921600, result.baud);
		if (config.TryGetString(section, "light_min", value) && ConfigFile::NormalizeName(value) != "auto")
			Detail::ParseInt(value, 0, 255, result.lightMin);
		if (config.TryGetString(section, "light_max", value) && ConfigFile::NormalizeName(value) != "auto")
			Detail::ParseInt(value, 0, 255, result.lightMax);
		if (config.TryGetString(section, "ack_timeout_ms", value)) Detail::ParseInt(value, 20, 5000, result.ackTimeoutMs);
		if (config.TryGetString(section, "min_command_gap_ms", value)) Detail::ParseInt(value, 0, 5000, result.minCommandGapMs);
		if (config.TryGetString(section, "max_levels_per_command", value)) Detail::ParseInt(value, 0, 255, result.maxLevelsPerCommand);
		if (config.TryGetString(section, "burst_commands", value)) Detail::ParseInt(value, 0, 1000, result.burstCommands);
		if (config.TryGetString(section, "burst_pause_ms", value)) Detail::ParseInt(value, 0, 60000, result.burstPauseMs);
		config.TryGetBool(section, "read_back", result.readBack);
		config.TryGetBool(section, "echo", result.echo);
		if (config.TryGetString(section, "terminator", value)) result.terminator = ParseTerminator(value);
		if (config.TryGetString(section, "led_latency_ms", value)) Detail::ParseInt(value, 0, 2000, result.ledLatencyMs);
		if (config.TryGetString(section, "cntr_latency_ms", value)) Detail::ParseInt(value, 0, 2000, result.cntrLatencyMs);
		if (config.TryGetString(section, "led_settle_ms", value)) Detail::ParseInt(value, 0, 5000, result.ledSettleMs);
		if (config.TryGetString(section, "cntr_settle_ms", value)) Detail::ParseInt(value, 0, 5000, result.cntrSettleMs);
		if (config.TryGetString(section, "cntr_max_usable", value)) Detail::ParseInt(value, 50, 100, result.cntrMaxUsable);
		if (config.TryGetString(section, "dmd_clip_cntr", value)) ParseDmdClipCntr(value, result.dmdClipCntr);
		if (config.TryGetString(section, "flux_table", value)) ParseFluxTable(value, result.fluxTable);
		return result;
	}

	std::string LedProfilePath(const ConfigFile& config)
	{
		std::string value;
		if (!config.TryGetString(ResolveLedDriveSection(config), "profile_file", value)) return {};
		std::string path = ConfigFile::Trim(value);
		if (path.size() >= 2 && path.front() == '"' && path.back() == '"') path = path.substr(1, path.size() - 2);
		if (path.empty()) return {};
		const bool absolute = (path.size() > 1 && path[1] == ':') || path[0] == '\\' || path[0] == '/';
		if (absolute) return path;
		const std::string& owner = config.GetLoadedPath();
		const size_t slash = owner.find_last_of("\\/");
		return slash == std::string::npos ? path : owner.substr(0, slash + 1) + path;
	}

	std::string LedProfileSection(const ConfigFile& profile)
	{
		for (const char* wanted : { LED_DRIVE_SECTION, DYNAMIC_DRIVE_SECTION, "led_drive", "dynamic_drive" })
			for (const std::string& section : profile.GetSectionNames())
				if (section == wanted) return section;
		return {};
	}

	void ApplyLedDriveSection(const ConfigFile& config, const std::string& section, LedDriveConfig& result)
	{
		std::string value;
		auto readInt = [&](const char* key, int minimum, int maximum, int& target)
		{
			if (config.TryGetString(section, key, value)) Detail::ParseInt(value, minimum, maximum, target);
		};
		auto readNumber = [&](const char* key, double minimum, double maximum, double& target)
		{
			double parsed = 0.0;
			if (config.TryGetString(section, key, value) &&
				Detail::ParseNumber(value, parsed) && parsed >= minimum && parsed <= maximum)
				target = parsed;
		};
		config.TryGetBool(section, "enabled", result.enabled);
		if (config.TryGetString(section, "mode", value))
		{
			result.modeNamed = true;
			const std::string mode = ConfigFile::NormalizeName(value);
			result.mode = mode == "compensate" ? Mode::Compensate :
				mode == "script" ? Mode::Script : mode == "picture_only" ? Mode::PictureOnly :
				mode == "listen" ? Mode::Script : Mode::LogOnly;
			if (mode == "listen") result.pythonSourceRetired = true;
		}
		readInt("tick_ms", 50, 5000, result.tickMs);
		if (config.TryGetString(section, "command_source", value))
			result.commandSource = ConfigFile::NormalizeName(value);
		{
			bool adaptive = false;
			if (config.TryGetBool(section, "adaptive_gamma", adaptive))
				result.adaptiveGammaSetting = adaptive ? 1 : 0;
		}
		config.TryGetBool(section, "lookahead", result.lookahead);
		config.TryGetBool(section, "script_lookahead", result.scriptLookahead);
		readNumber("rate_up", 1.0, 10000.0, result.rateUp);
		readNumber("rate_down", 1.0, 10000.0, result.rateDown);
		if (config.TryGetString(section, "rate_preset", value))
			ApplyRatePreset(result, ConfigFile::NormalizeName(value) == "compensated");
		readNumber("rate_gain_up", 0.0, 100.0, result.rateGainUp);
		readNumber("rate_gain_down", 0.0, 100.0, result.rateGainDown);
		readNumber("rate_min_up", 0.0, 10000.0, result.rateMinUp);
		readNumber("rate_min_down", 0.0, 10000.0, result.rateMinDown);
		readNumber("rate_max_up", 0.0, 10000.0, result.rateMaxUp);
		readNumber("rate_max_down", 0.0, 10000.0, result.rateMaxDown);
		config.TryGetBool(section, "cntr_assist", result.cntrAssist);
		config.TryGetBool(section, "led_highlight_grain_suppress", result.highlightGrainSuppress);
		config.TryGetBool(section, "correction_weight_by_time", result.correctionWeightByTime);
		readInt("led_idle_restore_s", 0, 600, result.idleRestoreS);   // audit 2026-10-16
		readInt("cntr_assist_max", 50, 100, result.cntrAssistMax);
		config.TryGetBool(section, "cut_cntr_dump", result.cutCntrDump);
		config.TryGetBool(section, "shaped_recovery", result.shapedRecovery);
		readNumber("max_cut_dip", 0.0, 1.0, result.maxCutDip);
		readNumber("recovery_bias_pct", 0.0, 20.0, result.recoveryBiasPct);
		readInt("cut_cntr_level", 50, 100, result.cutCntrLevel);
		readInt("black_prelift_max", 0, 255, result.blackPreliftMax);
		// Review 2026-10-17.
		config.TryGetBool(section, "preposition_black_only", result.prepositionBlackOnly);
		config.TryGetBool(section, "led_landing_ms", result.ledLandingMs);
		if (config.TryGetString(section, "cut_lead", value))
			result.cutLeadWindow = ConfigFile::NormalizeName(value) == "window";
		readInt("led_lookahead_ms", 0, 2000, result.ledLookaheadMs);
		config.TryGetBool(section, "led_wtw_passthrough", result.wtwPassthrough);
		config.TryGetBool(section, "led_btb_passthrough", result.btbPassthrough);
		config.TryGetBool(section, "led_peak_full_coverage", result.peakFullCoverage);
		config.TryGetBool(section, "led_picture_only", result.pictureOnly);
		config.TryGetBool(section, "script_resend_failed_writes", result.scriptResendFailedWrites);
		config.TryGetBool(section, "cntr_pair_predict", result.cntrPairPredict);
		readNumber("recovery_rate_gain", 0.0, 100.0, result.recoveryRateGain);
		readNumber("recovery_rate_min", 0.0, 10000.0, result.recoveryRateMin);
		readNumber("recovery_rate_max", 1.0, 10000.0, result.recoveryRateMax);
		config.TryGetBool(section, "software_first", result.softwareFirst);
		readInt("deadband", 0, 50, result.deadband);
		config.TryGetBool(section, "early_ramp", result.earlyRamp);
		config.TryGetBool(section, "cut_jump", result.cutJump);
		config.TryGetBool(section, "bright_cut_dump", result.brightCutDump);
		config.TryGetBool(section, "script_smoothing", result.scriptSmoothing);
		readInt("led_floor_reactive", 0, 255, result.ledFloorReactive);
		readInt("led_floor", 0, 255, result.ledFloor);
		readInt("led_floor_black", 0, 255, result.ledFloorBlack);
		readInt("led_ceiling", 1, 255, result.ledCeiling);
		if (config.TryGetString(section, "curve", value)) ParseCurve(value, result.curve);
		if (config.TryGetString(section, "steps_up_dark", value)) ParseStepTable(value, result.stepsUpDark);
		if (config.TryGetString(section, "steps_up_bright", value)) ParseStepTable(value, result.stepsUpBright);
		readInt("steps_up_split_apl", 0, 255, result.stepsUpSplitApl);
		if (config.TryGetString(section, "steps_down", value)) ParseStepTable(value, result.stepsDown);
		if (config.TryGetString(section, "apl_weights", value)) ParseWeights(value, result.aplWeights);
		readNumber("highlight_percentile", 50.0, 100.0, result.highlightPercentile);
		readInt("highlight_persist_ms", 0, 10000, result.highlightPersistMs);
		readInt("apl_persist_ms", 0, 10000, result.aplPersistMs);
		readNumber("highlight_tolerance_stops", 0.0, 4.0, result.highlightToleranceStops);
		readNumber("knee", 0.0, 0.5, result.knee);
		readInt("anti_pump_band", 0, 50, result.antiPumpBand);
		readInt("script_highlight_code", 16, 255, result.scriptHighlightCode);
		if (config.TryGetString(section, "script_pacing", value))
			result.scriptPacing = ConfigFile::NormalizeName(value) == "script";
		readInt("script_measure_ms", 0, 2000, result.scriptMeasureMs);
		readInt("script_echo_ms", 0, 1000, result.scriptEchoMs);
		readNumber("compensation_eotf", 1.0, 3.0, result.compensationEotf);
		readNumber("gamma_boost_knee", 0.0, 0.5, result.gammaBoostKnee);
		readNumber("gamma_boost_knee_width", 0.0, 0.5, result.gammaBoostKneeWidth);
		readNumber("shadow_lift_ansi", 0.0, 1.0, result.shadowLiftAnsi);
		readNumber("shadow_lift_ansi_ramp_lo", 0.0, 1.0, result.shadowLiftAnsiRampLo);
		readNumber("shadow_lift_ansi_ramp_hi", 0.0, 1.0, result.shadowLiftAnsiRampHi);
		readNumber("shadow_lift_ansi_rate", 0.1, 10.0, result.shadowLiftAnsiRate);
		if (config.TryGetString(section, "gamma_boost", value))
		{
			double parsedBoost = 0.0;
			if (ConfigFile::NormalizeName(value) == "off")
				result.gammaBoost = 0.0;
			else if (Detail::ParseNumber(value, parsedBoost) && parsedBoost >= 1.0 && parsedBoost <= 3.0)
				result.gammaBoost = parsedBoost;
		}
		readNumber("highlight_area_small", 0.0, 1.0, result.highlightAreaSmall);
		readNumber("highlight_area_large", 0.0, 1.0, result.highlightAreaLarge);
		readInt("highlight_release_ms", 0, 60000, result.highlightReleaseMs);
		// B8 M-1: fade_ms / fade_min_slope / fade_frames / fade_min_step are retired (accepted by schema, ignored here:
		// fade detection uses the shared U7 scene judge).
		readNumber("cut_threshold", 1.0, 255.0, result.cutThreshold);
		if (config.TryGetString(section, "ftb_custom_dim", value))
		{
			const std::string method = ConfigFile::NormalizeName(value);
			result.ftbCustomDim = method == "together" ? FtbCustomDim::Together :
				method == "turns" ? FtbCustomDim::Turns : FtbCustomDim::Off;
		}
		readInt("ftb_step_ms", 50, 1000, result.ftbStepMs);
		readInt("ftb_custom_start", 1, 40, result.ftbCustomStart);
		readInt("ftb_custom_floor", 0, 39, result.ftbCustomFloor);
		readInt("ftb_turn_step", 1, 50, result.ftbTurnStep);
		readInt("ftb_black_ms", 100, 10000, result.ftbBlackMs);
	}

	void ApplyCommandSource(LedDriveConfig& led)
	{
		if (led.commandSource.empty())
		{
			// A file naming neither source nor mode is new: adaptive gamma off
			// unless named (audit 2026-10-14c).
			if (led.adaptiveGammaSetting >= 0) led.adaptiveGamma = led.adaptiveGammaSetting == 1;
			else if (!led.modeNamed) led.adaptiveGamma = false;
			return;
		}
		led.adaptiveGamma = led.adaptiveGammaSetting == 1;
		// python: retired (2026-10-15) - VP's copy of the script.
		if (led.commandSource == "python") led.pythonSourceRetired = true;
		led.mode = led.commandSource == "python" || led.commandSource == "internal_script" ? Mode::Script :
			led.commandSource == "compensate" ? Mode::Compensate :
			led.adaptiveGamma ? Mode::PictureOnly : Mode::LogOnly;
		led.scriptSmoothing = led.adaptiveGamma;
	}

	LedDriveConfig ReadLedDriveConfigWith(const ConfigFile& config, bool useProfile)
	{
		LedDriveConfig result;
		const std::string profilePath = useProfile ? LedProfilePath(config) : std::string();
		if (!profilePath.empty())
		{
			ConfigFile profile;
			if (Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(profilePath, profile))
			{
				const std::string section = LedProfileSection(profile);
				if (!section.empty()) ApplyLedDriveSection(profile, section, result);
			}
		}
		ApplyLedDriveSection(config, ResolveLedDriveSection(config), result);
		ApplyCommandSource(result);
		// B8 M-2: [vpv.camera] camera_use_drive (default OFF) gates P7 pan-energy damping in LED Dynamic Drive
		// only when camera_model is also enabled.
		{
			std::string camModel, camDrive;
			const bool modelOn = config.TryGetString("vpv.camera", "camera_model", camModel) &&
				ConfigFile::NormalizeName(camModel) == "on";
			const bool driveOn = config.TryGetString("vpv.camera", "camera_use_drive", camDrive) &&
				ConfigFile::NormalizeName(camDrive) == "on";
			result.cameraUseDrive = modelOn && driveOn;
		}
		return result;
	}

	LedDriveConfig ReadLedDriveConfig(const ConfigFile& config)
	{
		std::string problem;
		const bool profileOk = ValidateLedProfile(config, problem);
		if (!profileOk && !problem.empty())
			DebugLog::Log("Dynamic Drive: %s", problem.c_str());
		return ReadLedDriveConfigWith(config, profileOk);
	}
}
