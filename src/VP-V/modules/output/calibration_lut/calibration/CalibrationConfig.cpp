// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line schema rules, validation, and reader for [calibration] (see CalibrationConfig.h).
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>

#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <DisplayRuleExpression.h>

#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace Calibration
{
	namespace
	{
		static const char* const CALIBRATION_SECTION = "calibration";

		bool ReadNumber(const std::string& raw, double minimum, double maximum, double& out)
		{
			double parsed = 0.0;
			if (!DisplayRuleExpression::ParseNumber(ConfigFile::Trim(raw), parsed) ||
				!std::isfinite(parsed) || parsed < minimum || parsed > maximum)
				return false;
			out = parsed;
			return true;
		}

		bool ParseStrictInt(const std::string& raw, int minimum, int maximum, int& out)
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			if (trimmed.empty()) return false;
			size_t idx = 0;
			bool neg = false;
			if (trimmed[0] == '+' || trimmed[0] == '-')
			{
				neg = (trimmed[0] == '-');
				idx = 1;
				if (idx == trimmed.size()) return false;
			}
			long long acc = 0;
			for (; idx < trimmed.size(); ++idx)
			{
				const char c = trimmed[idx];
				if (c < '0' || c > '9') return false;
				acc = acc * 10 + (c - '0');
				if (acc > 10000000LL) return false;
			}
			const long long signedVal = neg ? -acc : acc;
			if (signedVal < static_cast<long long>(minimum) || signedVal > static_cast<long long>(maximum))
				return false;
			out = static_cast<int>(signedVal);
			return true;
		}

		bool ParseBool(const std::string& raw, bool& out)
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "1" || n == "true" || n == "yes" || n == "on") {
				out = true;
				return true;
			}
			if (n == "0" || n == "false" || n == "no" || n == "off") {
				out = false;
				return true;
			}
			return false;
		}
	}

	const std::vector<ConfigSchema::KeyRule>& ConfigRules()
	{
		static const std::vector<ConfigSchema::KeyRule> rules = {
			ConfigSchema::Any("argyll_path"),
			ConfigSchema::Choice("meter_model", { "auto", "i1d3", "i1d2", "spyder4", "spyder5", "spyderx",
				"spyderx2", "colormunki_display", "i1pro", "i1pro2", "i1pro3", "colormunki_photo", "jeti",
				"klein_k10", "dtp94", "other", "simulated" }),
			ConfigSchema::Integer("meter_port", 0, 64),
			ConfigSchema::KeyRule{ "display_type", [](const std::string& value)
				{
					const std::string t = ConfigFile::Trim(value);
					if (t.size() > 8) return false;
					for (char c : t)
						if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
							return false;
					return true;
				}, "empty or spotread's -y selector (letters / digits)" },
			ConfigSchema::Any("spectral_correction"),
			ConfigSchema::Choice("refresh_mode", { "auto", "refresh", "non_refresh" }),
			ConfigSchema::Choice("display_kind", { "projector", "lcd", "oled", "other" }),
			ConfigSchema::Any("display_name"),
			ConfigSchema::Choice("plan", { "quick", "cube5", "standard", "cube13", "thorough" }),
			ConfigSchema::Number("patch_window_percent", 0.0, 100.0),
			ConfigSchema::Number("background_percent", 0.0, 100.0),
			ConfigSchema::Integer("settle_ms", 0, 30000),
			ConfigSchema::Integer("near_black_max_reads", 1, 16),
			ConfigSchema::Number("repeat_tolerance_percent", 0.1, 20.0),
			ConfigSchema::Integer("read_timeout_s", 5, 600),
			ConfigSchema::Integer("warmup_minutes", 0, 180),
			ConfigSchema::Integer("drift_interval", 0, 1000),
			ConfigSchema::Choice("target_transfer", { "bt1886", "gamma" }),
			ConfigSchema::Number("target_gamma", 1.6, 3.0),
			ConfigSchema::Number("target_white_percent", 25.0, 100.0),
			ConfigSchema::Choice("lut_size", { "17", "33", "65" }),
			ConfigSchema::Boolean("verify_after"),
			// Phase 2.
			ConfigSchema::Boolean("record_transcripts"),
			ConfigSchema::Any("transcript_folder"),
			ConfigSchema::Integer("led_flux_step", 1, 50),
			ConfigSchema::Integer("led_dwell_ms", 500, 20000),
			ConfigSchema::Integer("led_reads_per_level", 1, 8),
			ConfigSchema::Integer("led_cntr_sweep_max", 50, 100),
			ConfigSchema::Integer("led_cntr_dwell_ms", 200, 20000),
			ConfigSchema::KeyRule{ "led_sensor_port", [](const std::string& value)
				{
					const std::string port = ConfigFile::NormalizeName(value);
					if (port.empty() || port == "none") return true;
					int portNum = 0;
					return port.size() > 3 && port.compare(0, 3, "com") == 0 &&
						port.find_first_not_of("0123456789", 3) == std::string::npos &&
						ParseStrictInt(port.substr(3), 1, 256, portNum);
				}, "empty (none) or COM1 through COM256" },
			ConfigSchema::Integer("led_sensor_baud", 1200, 2000000),
			ConfigSchema::Integer("led_step_repeats", 1, 10),
			ConfigSchema::Number("hdr_verify_source_peak", 100.0, 10000.0),
			ConfigSchema::Choice("hdr_verify_tone_curve", { "vp", "bt2390", "none" }),
		};
		return rules;
	}

	bool OwnsSection(const std::string& section)
	{
		return section == CALIBRATION_SECTION;
	}

	bool ValidateConfig(const ConfigFile& config, std::string& error)
	{
		return ConfigSchema::ValidateSection(config, CALIBRATION_SECTION, ConfigRules(), error);
	}

	bool ValidateConfigForRuntime(const ConfigFile& config, std::vector<std::string>& warnings, std::string& error)
	{
		error.clear();
		const auto& rules = ConfigRules();
		const auto* values = config.GetSectionValues(CALIBRATION_SECTION);
		if (!values)
			return true;
		for (const auto& kv : *values)
		{
			const auto rule = std::find_if(rules.begin(), rules.end(),
				[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
			if (rule == rules.end())
			{
				warnings.push_back(std::string("[") + CALIBRATION_SECTION + "] unknown key '" + kv.first + "' (ignored)");
				continue;
			}
			if (rule->validator && !rule->validator(kv.second))
			{
				error = std::string("[") + CALIBRATION_SECTION + "] key '" + kv.first +
					"' must be " + rule->expected + "; got '" + kv.second + "'";
				return false;
			}
		}
		return true;
	}

	CalibrationSettings ReadSettings(const ConfigFile& config)
	{
		CalibrationSettings s;
		const char* section = CALIBRATION_SECTION;
		std::string raw;
		if (config.TryGetString(section, "argyll_path", raw)) s.argyllPath = ConfigFile::Trim(raw);
		auto readInt = [&](const char* key, int lo, int hi, int& out)
		{
			if (!config.TryGetString(section, key, raw)) return;
			ParseStrictInt(raw, lo, hi, out);
		};
		if (config.TryGetString(section, "meter_model", raw)) s.meterModel = ConfigFile::NormalizeName(raw);
		readInt("meter_port", 0, 64, s.meterPort);
		if (config.TryGetString(section, "display_type", raw)) s.displayType = ConfigFile::Trim(raw);
		if (config.TryGetString(section, "spectral_correction", raw))
		{
			s.spectralCorrection = ConfigFile::Trim(raw);
			if (ConfigFile::NormalizeName(s.spectralCorrection) == "none") s.spectralCorrection.clear();
		}
		if (config.TryGetString(section, "refresh_mode", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "refresh") s.refreshMode = RefreshMode::Refresh;
			else if (n == "non_refresh") s.refreshMode = RefreshMode::NonRefresh;
			else if (n == "auto") s.refreshMode = RefreshMode::Auto;
		}
		if (config.TryGetString(section, "display_kind", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "lcd") s.displayKind = DisplayKind::Lcd;
			else if (n == "oled") s.displayKind = DisplayKind::Oled;
			else if (n == "other") s.displayKind = DisplayKind::Other;
			else if (n == "projector") s.displayKind = DisplayKind::Projector;
		}
		if (config.TryGetString(section, "display_name", raw)) s.displayName = ConfigFile::Trim(raw);
		if (config.TryGetString(section, "plan", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "quick") s.plan = PlanChoice::Quick;
			else if (n == "cube5") s.plan = PlanChoice::Cube5;
			else if (n == "cube13") s.plan = PlanChoice::Cube13;
			else if (n == "thorough") s.plan = PlanChoice::Thorough;
			else if (n == "standard") s.plan = PlanChoice::Standard;
		}
		if (config.TryGetString(section, "patch_window_percent", raw)) ReadNumber(raw, 0.0, 100.0, s.patchWindowPercent);
		if (config.TryGetString(section, "background_percent", raw)) ReadNumber(raw, 0.0, 100.0, s.backgroundPercent);
		readInt("settle_ms", 0, 30000, s.settleMs);
		readInt("near_black_max_reads", 1, 16, s.nearBlackMaxReads);
		if (config.TryGetString(section, "repeat_tolerance_percent", raw))
			ReadNumber(raw, 0.1, 20.0, s.repeatTolerancePercent);
		readInt("read_timeout_s", 5, 600, s.readTimeoutSeconds);
		readInt("warmup_minutes", 0, 180, s.warmupMinutes);
		readInt("drift_interval", 0, 1000, s.driftInterval);
		if (config.TryGetString(section, "target_transfer", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "gamma") s.targetTransfer = TargetTransferChoice::Gamma;
			else if (n == "bt1886") s.targetTransfer = TargetTransferChoice::Bt1886;
		}
		if (config.TryGetString(section, "target_gamma", raw)) ReadNumber(raw, 1.6, 3.0, s.targetGamma);
		if (config.TryGetString(section, "target_white_percent", raw)) ReadNumber(raw, 25.0, 100.0, s.targetWhitePercent);
		if (config.TryGetString(section, "lut_size", raw))
		{
			int n = 0;
			if (ParseStrictInt(raw, 17, 65, n) && (n == 17 || n == 33 || n == 65)) s.lutSize = n;
		}
		if (config.TryGetString(section, "verify_after", raw)) ParseBool(raw, s.verifyAfter);
		if (config.TryGetString(section, "record_transcripts", raw)) ParseBool(raw, s.recordTranscripts);
		if (config.TryGetString(section, "transcript_folder", raw)) s.transcriptFolder = ConfigFile::Trim(raw);
		readInt("led_flux_step", 1, 50, s.ledFluxStep);
		readInt("led_dwell_ms", 500, 20000, s.ledDwellMs);
		readInt("led_reads_per_level", 1, 8, s.ledReadsPerLevel);
		readInt("led_cntr_sweep_max", 50, 100, s.ledCntrSweepMax);
		readInt("led_cntr_dwell_ms", 200, 20000, s.ledCntrDwellMs);
		readInt("led_sensor_baud", 1200, 2000000, s.ledSensorBaud);
		readInt("led_step_repeats", 1, 10, s.ledStepRepeats);
		if (config.TryGetString(section, "led_sensor_port", raw))
		{
			s.ledSensorPort = ConfigFile::Trim(raw);
			if (ConfigFile::NormalizeName(s.ledSensorPort) == "none") s.ledSensorPort.clear();
		}
		if (config.TryGetString(section, "hdr_verify_source_peak", raw))
			ReadNumber(raw, 100.0, 10000.0, s.hdrVerifySourcePeak);
		if (config.TryGetString(section, "hdr_verify_tone_curve", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			if (n == "vp" || n == "bt2390" || n == "none") s.hdrVerifyToneCurve = n;
		}
		// Clamp what the schema allows but the session cannot use.
		if (s.nearBlackMaxReads < 1) s.nearBlackMaxReads = 1;
		if (s.readTimeoutSeconds < 5) s.readTimeoutSeconds = 5;
		if (s.targetGamma < 1.6 || s.targetGamma > 3.0) s.targetGamma = 2.4;
		return s;
	}
}
