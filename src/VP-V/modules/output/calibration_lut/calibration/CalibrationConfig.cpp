// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line schema rules, validation, and reader for [calibration] (see CalibrationConfig.h).
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>

#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <DisplayRuleExpression.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace Calibration
{
	namespace
	{
		static const char* const CALIBRATION_SECTION = "calibration";

		bool ReadNumber(const std::string& raw, double& out)
		{
			double parsed = 0.0;
			if (!DisplayRuleExpression::ParseNumber(ConfigFile::Trim(raw), parsed)) return false;
			out = parsed;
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
					return port.size() > 3 && port.compare(0, 3, "com") == 0 &&
						port.find_first_not_of("0123456789", 3) == std::string::npos &&
						std::atoi(port.c_str() + 3) >= 1 && std::atoi(port.c_str() + 3) <= 256;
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

	CalibrationSettings ReadSettings(const ConfigFile& config)
	{
		CalibrationSettings s;
		const char* section = CALIBRATION_SECTION;
		std::string raw;
		if (config.TryGetString(section, "argyll_path", raw)) s.argyllPath = ConfigFile::Trim(raw);
		if (config.TryGetString(section, "meter_model", raw)) s.meterModel = ConfigFile::NormalizeName(raw);
		if (config.TryGetString(section, "meter_port", raw)) s.meterPort = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "display_type", raw)) s.displayType = ConfigFile::Trim(raw);
		if (config.TryGetString(section, "spectral_correction", raw))
		{
			s.spectralCorrection = ConfigFile::Trim(raw);
			if (ConfigFile::NormalizeName(s.spectralCorrection) == "none") s.spectralCorrection.clear();
		}
		if (config.TryGetString(section, "refresh_mode", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			s.refreshMode = n == "refresh" ? RefreshMode::Refresh : n == "non_refresh" ? RefreshMode::NonRefresh :
				RefreshMode::Auto;
		}
		if (config.TryGetString(section, "display_kind", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			s.displayKind = n == "lcd" ? DisplayKind::Lcd : n == "oled" ? DisplayKind::Oled :
				n == "other" ? DisplayKind::Other : DisplayKind::Projector;
		}
		if (config.TryGetString(section, "display_name", raw)) s.displayName = ConfigFile::Trim(raw);
		if (config.TryGetString(section, "plan", raw))
		{
			const std::string n = ConfigFile::NormalizeName(raw);
			s.plan = n == "quick" ? PlanChoice::Quick : n == "cube5" ? PlanChoice::Cube5 :
				n == "cube13" ? PlanChoice::Cube13 : n == "thorough" ? PlanChoice::Thorough : PlanChoice::Standard;
		}
		if (config.TryGetString(section, "patch_window_percent", raw)) ReadNumber(raw, s.patchWindowPercent);
		if (config.TryGetString(section, "background_percent", raw)) ReadNumber(raw, s.backgroundPercent);
		if (config.TryGetString(section, "settle_ms", raw)) s.settleMs = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "near_black_max_reads", raw))
			s.nearBlackMaxReads = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "repeat_tolerance_percent", raw))
			ReadNumber(raw, s.repeatTolerancePercent);
		if (config.TryGetString(section, "read_timeout_s", raw))
			s.readTimeoutSeconds = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "warmup_minutes", raw))
			s.warmupMinutes = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "drift_interval", raw))
			s.driftInterval = std::atoi(ConfigFile::Trim(raw).c_str());
		if (config.TryGetString(section, "target_transfer", raw))
			s.targetTransfer = ConfigFile::NormalizeName(raw) == "gamma" ? TargetTransferChoice::Gamma :
				TargetTransferChoice::Bt1886;
		if (config.TryGetString(section, "target_gamma", raw)) ReadNumber(raw, s.targetGamma);
		if (config.TryGetString(section, "target_white_percent", raw)) ReadNumber(raw, s.targetWhitePercent);
		if (config.TryGetString(section, "lut_size", raw))
		{
			const int n = std::atoi(ConfigFile::Trim(raw).c_str());
			if (n == 17 || n == 33 || n == 65) s.lutSize = n;
		}
		if (config.TryGetString(section, "verify_after", raw)) ParseBool(raw, s.verifyAfter);
		if (config.TryGetString(section, "record_transcripts", raw)) ParseBool(raw, s.recordTranscripts);
		if (config.TryGetString(section, "transcript_folder", raw)) s.transcriptFolder = ConfigFile::Trim(raw);
		auto readInt = [&](const char* key, int lo, int hi, int& out)
		{
			if (!config.TryGetString(section, key, raw)) return;
			const int v = std::atoi(ConfigFile::Trim(raw).c_str());
			if (v >= lo && v <= hi) out = v;
		};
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
		{
			double v = 0.0;
			if (ReadNumber(raw, v) && v >= 100.0 && v <= 10000.0) s.hdrVerifySourcePeak = v;
		}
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
