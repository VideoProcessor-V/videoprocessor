// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <ConfigurationApplyPolicy.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>
#include <MainConfigSchema.h>
#include <AmbientConfig.h>
#include <led/LedDriveConfig.h>
#include <calibration/CalibrationConfig.h>
#include <ShortcutDefaults.h>
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/gui/VpExtendedShortcuts.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Schema
	{
		bool ShortcutGlobalActionsValid(const std::string& list, std::string& unknown)
		{
			size_t start = 0;
			while (start <= list.size())
			{
				const size_t end = list.find(',', start);
				const std::string item = ConfigFile::NormalizeName(ConfigFile::Trim(
					list.substr(start, end == std::string::npos ? std::string::npos : end - start)));
				if (!item.empty() && !FindShortcutDefault(item.c_str()) && !VpvShortcuts::FindVpDefault(item.c_str()))
				{
					unknown = item;
					return false;
				}
				if (end == std::string::npos)
					break;
				start = end + 1;
			}
			return true;
		}

		bool IsKnownVpvUiKey(const std::string& key)
		{
			return key == "activity_toast" ||
				key == "activity_toast_corner" ||
				key == "activity_toast_seconds";
		}

		bool ValidateVpvUiKey(const std::string& key, const std::string& value)
		{
			if (key == "activity_toast")
			{
				VpvActivityToast::Mode mode = VpvActivityToast::Mode::Off;
				return VpvActivityToast::ParseMode(value, mode);
			}
			if (key == "activity_toast_corner")
			{
				VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomLeft;
				return VpvActivityToast::ParseCorner(value, corner);
			}
			if (key == "activity_toast_seconds")
			{
				int seconds = 0;
				return VpvActivityToast::ParseSeconds(value, seconds);
			}
			return false;
		}

		bool ValidateExtraSections(const ConfigFile& config, std::string& error)
		{
			if (const auto* vpvValues = config.GetSectionValues("vpv"))
			{
				for (const auto& value : *vpvValues)
				{
					if (IsKnownVpvUiKey(value.first) && !ValidateVpvUiKey(value.first, value.second))
					{
						error = "[vpv] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
				}
			}
			if (const auto* camValues = config.GetSectionValues("vpv.camera"))
			{
				static const char* const kCamBools[] = {
					"camera_model", "camera_labels_gpu",
					"camera_meas_model_global", "camera_meas_guided_candidate", "camera_meas_narrow_window",
					"camera_meas_e1_skip", "camera_meas_static_gate", "camera_meas_cut_skip",
					"camera_meas_fade_normalised", "camera_meas_flash_bridge", "camera_meas_temporal_seed",
					"camera_meas_tiny_mover_roi",
					"camera_use_grain", "camera_use_detail", "camera_use_dither",
					"camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive",
					"camera_ahead_fit"
				};
				for (const auto& value : *camValues)
				{
					const std::string norm = ConfigFile::NormalizeName(value.second);
					if (value.first == "camera_model_overlay")
					{
						if (norm != "off" && norm != "labels" && norm != "residual" && norm != "vectors")
						{
							error = "[vpv.camera] invalid camera_model_overlay '" + value.second + "'";
							return false;
						}
						continue;
					}
					bool isBoolKey = false;
					for (const char* k : kCamBools)
						isBoolKey = isBoolKey || value.first == k;
					if (!isBoolKey)
					{
						error = "[vpv.camera] unknown key '" + value.first + "'";
						return false;
					}
					if (norm != "on" && norm != "off")
					{
						error = "[vpv.camera] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
				}
			}
			if (const auto* skelValues = config.GetSectionValues("vpv.skeleton"))
			{
				auto parseIntRange = [](const std::string& raw, int lo, int hi) -> bool {
					const std::string t = ConfigFile::NormalizeName(raw);
					if (t.empty())
						return false;
					char* end = nullptr;
					const long v = std::strtol(t.c_str(), &end, 10);
					return end != t.c_str() && *end == '\0' && v >= lo && v <= hi;
				};
				for (const auto& value : *skelValues)
				{
					const std::string& k = value.first;
					const std::string norm = ConfigFile::NormalizeName(value.second);
					if (k == "analysis_lane")
					{
						if (norm != "off" && norm != "shadow" && norm != "on")
						{
							error = "[vpv.skeleton] invalid analysis_lane '" + value.second + "'";
							return false;
						}
					}
					else if (k == "analysis_lane_chunk_us" || k == "analysis_lane_test_wait_ms")
					{
						if (!parseIntRange(value.second, 0, 4000000))
						{
							error = "[vpv.skeleton] invalid " + k + " '" + value.second + "'";
							return false;
						}
					}
					else if (k == "analysis_lane_deterministic")
					{
						if (norm != "auto" && norm != "on" && norm != "off")
						{
							error = "[vpv.skeleton] invalid analysis_lane_deterministic '" + value.second + "'";
							return false;
						}
					}
					else if (k == "skeleton_gpu_gap")
					{
						if (norm != "off" && norm != "after_render")
						{
							error = "[vpv.skeleton] invalid skeleton_gpu_gap '" + value.second + "'";
							return false;
						}
					}
					else if (k == "grain_split_storage")
					{
						if (norm != "full" && norm != "compact")
						{
							error = "[vpv.skeleton] invalid grain_split_storage '" + value.second + "'";
							return false;
						}
					}
					else if (k == "lane_tap_source")
					{
						if (norm != "auto" && norm != "cpu")
						{
							error = "[vpv.skeleton] invalid lane_tap_source '" + value.second + "'";
							return false;
						}
					}
					else if (k == "camera_link")
					{
						if (norm != "off" && norm != "report")
						{
							error = "[vpv.skeleton] invalid camera_link '" + value.second + "'";
							return false;
						}
					}
					else if (k == "source_stats_walk")
					{
						if (norm != "original" && norm != "lane")
						{
							error = "[vpv.skeleton] invalid source_stats_walk '" + value.second + "'";
							return false;
						}
					}
					else
					{
						error = "[vpv.skeleton] unknown key '" + k + "'";
						return false;
					}
				}
			}
			return true;
		}

		bool ValidateStartupSections(const ConfigFile& config, std::string& error, bool validateVpv)
		{
			if (!ConfigSchema::ValidateSection(config, "ambient", Ambient::SchemaRules(), error) ||
				Ambient::PortClashesWithProjector(config, error))
				return false;
			std::string globalHotkeys;
			if (config.TryGetString("shortcuts", "global_hotkeys", globalHotkeys) &&
				!ConfigSchema::Boolean("shortcuts.global_hotkeys").validator(globalHotkeys))
			{
				error = "[shortcuts] key 'global_hotkeys' must be a Boolean";
				return false;
			}
			std::string globalActions;
			if (config.TryGetString("shortcuts", "global_actions", globalActions))
			{
				std::string unknown;
				if (!ShortcutGlobalActionsValid(globalActions, unknown))
				{
					error = "[shortcuts] global_actions: '" + unknown +
						"' is not a shortcut action (use keys such as config_editor, toggle_noui)";
					return false;
				}
			}
			if (!LedDrive::Validate(config, error))
				return false;
			if (!Calibration::ValidateConfig(config, error))
				return false;
			if (validateVpv && !RendererProfileConfig::ProfileSchemaHooks::ValidateSections(config, error))
				return false;
			return true;
		}
	}

	namespace ApplyPolicy
	{
		namespace
		{
			bool IsVpvLiveSection(const std::string& normalized)
			{
				return normalized == "vpv" || normalized == "vpv.camera" || normalized == "vpv.skeleton" ||
					normalized == "ambient" ||
					normalized == "led_drive" || ConfigurationApplyPolicy::HasPrefix(normalized, "led_drive") ||
					normalized == "dynamic_drive" || ConfigurationApplyPolicy::HasPrefix(normalized, "dynamic_drive") ||
					normalized == "projector" || ConfigurationApplyPolicy::HasPrefix(normalized, "projector");
			}

			bool IsVpvRestartKey(const std::string& section, const std::string& key)
			{
				if (section != "vpv")
					return false;
				return key == "pipeline_original_pathway" || key == "pipeline_order" ||
					key == "pipeline_entrance_once" || key == "output_segments_merged" ||
					key == "frame_analysis_store" || key == "resync_event" ||
					key == "entrance_gpu_drain";
			}

			ConfigurationApplyPolicy::Action ClassifyOne(const ConfigurationApplyPolicy::Change& change,
				bool directShowActive)
			{
				const std::string section = ConfigurationApplyPolicy::NormalizeSection(change.section);
				const std::string key = ConfigurationApplyPolicy::NormalizeSection(change.key);
				if (IsVpvRestartKey(section, key))
					return ConfigurationApplyPolicy::Action::RestartRenderer;
				if (section == "vpv" && Vpv::Schema::IsKnownVpvUiKey(key))
					return ConfigurationApplyPolicy::Action::ApplyInterface;
				if (IsVpvLiveSection(section))
					return ConfigurationApplyPolicy::Action::ApplyProfiles;
				return ConfigurationApplyPolicy::ClassifyChange(change, directShowActive);
			}
		}

		ConfigurationApplyPolicy::Action ClassifyChanges(
			const std::vector<ConfigurationApplyPolicy::Change>& changes, bool directShowActive)
		{
			ConfigurationApplyPolicy::Action action = ConfigurationApplyPolicy::Action::SaveOnly;
			for (const ConfigurationApplyPolicy::Change& change : changes)
				action = (std::max)(action, ClassifyOne(change, directShowActive));
			return action;
		}

		const char* EffectCategory(const std::string& normalized)
		{
			if (normalized == "vpv" || ConfigurationApplyPolicy::HasPrefix(normalized, "vpv"))
				return "VP-V";
			if (normalized == "led_drive" || ConfigurationApplyPolicy::HasPrefix(normalized, "led_drive") ||
				normalized == "dynamic_drive" || ConfigurationApplyPolicy::HasPrefix(normalized, "dynamic_drive") ||
				normalized == "projector" || ConfigurationApplyPolicy::HasPrefix(normalized, "projector"))
				return "Dynamic Drive";
			if (normalized == "ambient")
				return "Ambient";
			return nullptr;
		}
	}
}

namespace DisplayRuleExpression
{
	// audit 2026-10-16: the one spelling of ${source_rate}, shared by every
	// lookup (StateVariables, the madVR target-shader lookup and the VP
	// renderer's legacy lookup).  It is the nominal whole-number rate rounded
	// to the nearest integer: 59.94 -> 60, 29.97 -> 30, 23.976 -> 24, 50 -> 50.
	// A missing, non-finite or non-positive rate reads as "0".
	std::string NominalSourceRateText(double rateHz)
	{
		if (!std::isfinite(rateHz) || rateHz <= 0.0) return "0";
		return std::to_string(static_cast<long long>(std::floor(rateHz + 0.5)));
	}
}

namespace RendererProfileConfig
{
	// Hunt 2 (02-dv L6): the content classifier's own inputs. A profile whose when:
	// rule reads `content` and sets one of them would change the class that selected it
	// and loop with the hold time; the renderer ignores them there (cadence_class_fixes)
	// and the configuration check warns.
	bool IsContentClassifierInput(const std::string& key)
	{
		return key == "intent_content" || key == "source_class" || key == "dejudder_pulldown" ||
			key == "cadence_class_fixes";
	}

	bool IsContentGated(const Profile& profile)
	{
		return !profile.when.empty() && profile.whenExpression.Variables().count("content") != 0;
	}

	// r6 fix 6 (queue item 24, owner approved): a [vprenderer.Default] section that the renderer did
	// not apply is a silent surprise (minimal files without [general] or [vprenderer] are not read
	// as a unified configuration, so every profile section is ignored).
	std::string DefaultSectionNotAppliedWarning(const ConfigFile& config,
		const std::set<std::string>& appliedSections, const std::string& activeProfiles)
	{
		const std::string section = ConfigFile::NormalizeName("vprenderer.Default");
		if (!config.HasSection(section) || appliedSections.count(section) != 0)
			return {};
		(void)activeProfiles;
		if (IsUnified(config))
			return {};
		const std::string why = "this file is not read as a unified configuration (no [vprenderer] or [general] section), "
			"so profile sections are ignored; add [general] (or the [vprenderer] baseline) to use it";
		return "WARNING: [vprenderer.Default] exists but is not applied: " + why;
	}

	// Hunt 2 (02-dv L6): warns for every content-gated profile that sets one of the
	// classifier's own inputs (the renderer ignores them there).
	void AppendContentGateWarnings(Model& model)
	{
		for (const auto& entry : model.profiles)
			if (IsContentGated(entry.second))
				for (const auto& setting : entry.second.settings)
					if (IsContentClassifierInput(setting.first))
						model.warnings.push_back("[profile " + entry.first + "] " + setting.first +
							" is ignored: the profile's when= reads content, which this key changes");
	}
}
