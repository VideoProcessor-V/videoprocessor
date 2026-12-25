// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <ConfigurationApplyPolicy.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <MainConfigSchema.h>
#include <ShaderConfigValidation.h>
#include <VP-V/host/MainSchemaHooks.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoices.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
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

		static bool ValidateExtraSectionsImpl(
			const ConfigFile& config,
			std::string& error,
			std::vector<std::string>* unknownKeyWarnings)
		{
			const std::vector<std::string> sections = config.GetSectionNames();
			for (const std::string& rawSection : sections)
			{
				const std::string sec = ConfigFile::NormalizeName(rawSection);
				if (sec == "vpv" || sec == "vpv.camera" || sec == "vpv.skeleton")
					continue;
				if (sec.rfind("vpv.", 0) == 0)
				{
					error = "unknown VP-V section [" + sec + "]";
					return false;
				}
			}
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
					"camera_ahead_fit",
					"camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera"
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
						if (unknownKeyWarnings)
						{
							unknownKeyWarnings->push_back("[vpv.camera] unknown key '" + value.first + "' (ignored)");
							continue;
						}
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
					else if (k == "face_detect")   // brief C: the shared face.mask product (default off)
					{
						if (norm != "off" && norm != "on")
						{
							error = "[vpv.skeleton] invalid face_detect '" + value.second + "'";
							return false;
						}
					}
					else
					{
						if (unknownKeyWarnings)
						{
							unknownKeyWarnings->push_back("[vpv.skeleton] unknown key '" + k + "' (ignored)");
							continue;
						}
						error = "[vpv.skeleton] unknown key '" + k + "'";
						return false;
					}
				}
			}
			return true;
		}

		bool ValidateExtraSections(const ConfigFile& config, std::string& error)
		{
			return ValidateExtraSectionsImpl(config, error, nullptr);
		}

		bool ValidateStartupSections(const ConfigFile& config, std::string& error, bool validateVpv)
		{
			if (!ConfigSchema::ValidateSection(config, "ambient", Ambient::SchemaRules(), error) ||
				Ambient::PortClashesWithProjector(config, error))
				return false;
			std::string globalHotkeys;
			if (config.TryGetString("shortcuts", "global_hotkeys", globalHotkeys) &&
				!RendererProfileConfig::IsBoolean(globalHotkeys))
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

		namespace
		{
			std::string TrimAndAsciiLower(const std::string& raw)
			{
				std::string lower = ConfigFile::Trim(raw);
				for (size_t i = 0; i < lower.size(); ++i)
					lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(lower[i])));
				return lower;
			}

			std::string StripConfigComment(const std::string& value)
			{
				for (size_t i = 0; i < value.size(); ++i)
				{
					const char c = value[i];
					if ((c == '#' || c == ';') && (i == 0 || std::isspace(static_cast<unsigned char>(value[i - 1]))))
						return value.substr(0, i);
				}
				return value;
			}

			struct RawDiskInventory
			{
				bool available = false;
				std::set<std::string> sections;
				std::map<std::string, std::vector<std::pair<std::string, std::string>>> entries;
			};

			RawDiskInventory ParseRawDiskInventoryStream(std::istream& file)
			{
				RawDiskInventory inv;
				std::string currentSection;
				std::string line;
				int lineNumber = 0;
				while (std::getline(file, line))
				{
					++lineNumber;
					if (lineNumber == 1 && line.size() >= 3 &&
						static_cast<unsigned char>(line[0]) == 0xEF &&
						static_cast<unsigned char>(line[1]) == 0xBB &&
						static_cast<unsigned char>(line[2]) == 0xBF)
					{
						line.erase(0, 3);
					}
					line = ConfigFile::Trim(StripConfigComment(line));
					if (line.empty())
						continue;
					if (line.front() == '[' || line.back() == ']')
					{
						if (line.front() == '[' && line.back() == ']' && line.size() >= 2)
						{
							currentSection = ConfigFile::NormalizeName(line.substr(1, line.size() - 2));
							if (!currentSection.empty())
								inv.sections.insert(currentSection);
						}
						continue;
					}
					const size_t colonPos = line.find(':');
					const size_t equalPos = line.find('=');
					const size_t separatorPos =
						colonPos == std::string::npos ? equalPos :
						(equalPos == std::string::npos ? colonPos : (std::min)(colonPos, equalPos));
					if (separatorPos == std::string::npos || currentSection.empty())
						continue;
					const std::string key = ConfigFile::NormalizeName(line.substr(0, separatorPos));
					const std::string val = ConfigFile::Trim(line.substr(separatorPos + 1));
					if (!key.empty())
					{
						inv.entries[currentSection].push_back(std::make_pair(key, val));
					}
				}
				if (file.bad())
					return RawDiskInventory{};
				inv.available = true;
				return inv;
			}

			RawDiskInventory ParseRawDiskInventory(const ConfigFile& config, const std::wstring& rawDiskWidePath)
			{
#ifdef _WIN32
				const std::wstring widePath = !rawDiskWidePath.empty()
					? rawDiskWidePath
					: Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(config.GetLoadedPath());
				if (widePath.empty())
					return RawDiskInventory{};
				std::string rawBytes;
				if (!Vpv::SidecarConfig::ReadConfigRawBytesW(widePath, rawBytes))
					return RawDiskInventory{};
				std::istringstream mem(rawBytes);
				return ParseRawDiskInventoryStream(mem);
#else
				(void)rawDiskWidePath;
				const std::string& path = config.GetLoadedPath();
				if (path.empty())
					return RawDiskInventory{};
				std::ifstream file(path);
				if (!file.is_open())
					return RawDiskInventory{};
				return ParseRawDiskInventoryStream(file);
#endif
			}

			bool IsVpvShortcutChordKey(const std::string& key)
			{
				return key == "room_lights" ||
					key == "state_report" ||
					key == "raw_capture" ||
					key == "dv_compare_capture" ||
					key == "toggle_activity_toast";
			}

			bool IsVpvChromaValue(const std::string& raw)
			{
				const std::string n = ConfigFile::NormalizeName(raw);
				return n == "auto" || n == "upscaler" || n == "catmull_rom" ||
					n == "bilinear" || n == "bicubic" || n == "lanczos" ||
					n == "ewa_lanczos" || n == "ewa_lanczossharp";
			}

			bool IsVpvDitherValue(const std::string& raw)
			{
				const std::string n = ConfigFile::NormalizeName(raw);
				for (const Vpv::DitherChoice& choice : Vpv::VpvDitherChoices())
				{
					if (ConfigFile::NormalizeName(choice.data) == n)
						return true;
				}
				return false;
			}

			bool IsVpvRendererProfileSection(const std::string& sec, std::string& groupOut)
			{
				groupOut.clear();
				if (sec == "vprenderer" || sec == "vpvr.display" || sec == "display")
					return true;
				if (sec.rfind("profiles.display.", 0) == 0)
					return true;
				if (sec.rfind("vprenderer.scaling.", 0) == 0 || sec == "vprenderer.scaling" ||
					sec.rfind("profiles.scaling.", 0) == 0)
				{
					groupOut = "scaling";
					return true;
				}
				if (sec.rfind("vprenderer.motion.", 0) == 0 || sec == "vprenderer.motion" ||
					sec.rfind("profiles.motion.", 0) == 0)
				{
					groupOut = "motion";
					return true;
				}
				if (sec.rfind("vprenderer.viewport.", 0) == 0 || sec == "vprenderer.viewport" ||
					sec.rfind("profiles.viewport.", 0) == 0)
				{
					groupOut = "viewport";
					return true;
				}
				if (sec.rfind("vprenderer.input.", 0) == 0 || sec == "vprenderer.input" ||
					sec.rfind("profiles.input.", 0) == 0)
				{
					groupOut = "input";
					return true;
				}
				if (sec.rfind("vprenderer.", 0) == 0)
				{
					const std::string rest = sec.substr(11);
					if (rest.empty())
						return false;
					const size_t dot = rest.find('.');
					if (dot == std::string::npos)
						return true;
					const std::string sub = rest.substr(0, dot);
					if (sub == "input_processing" || sub == "color" || sub == "output" ||
						sub == "zoom" || sub == "subtitles")
						return false;
					return true;
				}
				return false;
			}

			bool ValidateSectionAllowUnknownKeys(
				const ConfigFile& config,
				const std::string& section,
				const std::vector<ConfigSchema::KeyRule>& rules,
				std::vector<std::string>* unknownKeyWarnings,
				std::string& error)
			{
				if (!unknownKeyWarnings)
					return ConfigSchema::ValidateSection(config, section, rules, error);
				const auto* values = config.GetSectionValues(section);
				if (!values)
					return true;
				for (const auto& value : *values)
				{
					const auto rule = std::find_if(rules.begin(), rules.end(),
						[&value](const ConfigSchema::KeyRule& candidate) { return candidate.key == value.first; });
					if (rule == rules.end())
					{
						unknownKeyWarnings->push_back("[" + section + "] unknown key '" + value.first + "' (ignored)");
						continue;
					}
					if (rule->validator && !rule->validator(value.second))
					{
						error = "[" + section + "] key '" + value.first +
							"' must be " + rule->expected + "; got '" + value.second + "'";
						return false;
					}
				}
				return true;
			}

			bool ValidateVpvRendererKey(const std::string& sec, const std::string& specificGroup,
				bool allowChromaDither, const std::string& k, const std::string& v,
				std::vector<std::string>* unknownKeyWarnings, std::string& error)
			{
				using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
				if (k == "when")
				{
					std::string exprError;
					if (!Vpv::RuleExpression::Validate(v, exprError, true))
					{
						error = "[" + sec + "] invalid when: " + exprError;
						return false;
					}
					return true;
				}
				if (allowChromaDither && k == "chroma_upscaler")
				{
					if (!IsVpvChromaValue(v))
					{
						error = "[" + sec + "] invalid chroma_upscaler '" + v + "'";
						return false;
					}
					return true;
				}
				if (allowChromaDither && k == "dithering")
				{
					if (!IsVpvDitherValue(v))
					{
						error = "[" + sec + "] invalid dithering '" + v + "'";
						return false;
					}
					return true;
				}
				Verdict verdict = Verdict::NotMine;
				if (!specificGroup.empty())
				{
					verdict = RendererProfileConfig::ProfileSchemaHooks::Validate(specificGroup, k, v);
				}
				else
				{
					static const char* const kGroups[] = { "input", "motion", "scaling", "viewport", "base" };
					for (const char* group : kGroups)
					{
						const Verdict candidate = RendererProfileConfig::ProfileSchemaHooks::Validate(group, k, v);
						if (candidate != Verdict::NotMine)
						{
							verdict = candidate;
							break;
						}
					}
				}
				if (verdict == Verdict::Valid)
					return true;
				if (verdict == Verdict::Invalid)
				{
					error = "[" + sec + "] invalid " + k + " '" + v + "'";
					return false;
				}
				if (unknownKeyWarnings)
				{
					unknownKeyWarnings->push_back("[" + sec + "] unknown VP-V key '" + k + "' (ignored)");
					return true;
				}
				error = "[" + sec + "] unknown VP-V key '" + k + "'";
				return false;
			}

			bool IsShaderParamIdentValid(const std::string& name)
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

			bool IsShaderParamValueValid(const std::string& name, const std::string& rawValue)
			{
				const std::string trimmed = ConfigFile::Trim(rawValue);
				if (trimmed.empty())
					return false;
				if (name == "quality")
				{
					const std::string q = ConfigFile::NormalizeName(trimmed);
					if (q == "low" || q == "medium" || q == "high" ||
						q == "very high" || q == "very_high" || q == "veryhigh")
						return true;
				}
				else if (name == "geometry")
				{
					const std::string g = ConfigFile::NormalizeName(trimmed);
					if (g == "classic" || g == "protected" || g == "center protected" ||
						g == "center_protected" || g == "centerprotected")
						return true;
				}
				std::istringstream iss(trimmed);
				iss.imbue(std::locale::classic());
				double numeric = 0.0;
				return (iss >> numeric) && iss.eof() && std::isfinite(numeric);
			}

			bool LoadSiblingBillConfig(
				const ConfigFile& vpvConfig,
				const std::wstring& logicalTargetWidePath,
				ConfigFile& billOut)
			{
#ifdef _WIN32
				const std::wstring ownerW = !logicalTargetWidePath.empty()
					? logicalTargetWidePath
					: Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(vpvConfig.GetLoadedPath());
				if (ownerW.empty())
					return false;
				const std::wstring billNameW = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(ConfigFile::DEFAULT_FILENAME);
				const size_t slash = ownerW.find_last_of(L"\\/");
				const std::wstring siblingW = (slash == std::wstring::npos)
					? billNameW
					: (ownerW.substr(0, slash + 1) + billNameW);
				return Vpv::SidecarConfig::LoadConfigFileW(siblingW, billOut);
#else
				(void)logicalTargetWidePath;
				const std::string& loadedPath = vpvConfig.GetLoadedPath();
				if (loadedPath.empty())
					return false;
				const size_t slash = loadedPath.find_last_of("\\/");
				const std::string siblingPath = (slash == std::string::npos)
					? std::string(ConfigFile::DEFAULT_FILENAME)
					: (loadedPath.substr(0, slash + 1) + ConfigFile::DEFAULT_FILENAME);
				return billOut.Load(siblingPath, ConfigFile::ReadPolicy::Fresh);
#endif
			}

			bool ValidateSidecarShaderOverrideSection(
				const ConfigFile& vpvConfig,
				const ConfigFile* siblingBillConfig,
				const std::string& sec,
				std::string& error)
			{
				const auto* values = vpvConfig.GetSectionValues(sec);
				if (!values)
					return true;
				if (siblingBillConfig && siblingBillConfig->HasSection(sec))
				{
					std::string billType;
					if (siblingBillConfig->TryGetString(sec, "shader_type", billType) &&
						ConfigFile::NormalizeName(billType) != "custom")
					{
						error = "[" + sec + "] sidecar param_* overrides require shader_type=custom in VideoProcessor.cfg";
						return false;
					}
				}
				for (const auto& kv : *values)
				{
					if (kv.first.compare(0, 6, "param_") != 0)
					{
						error = "[" + sec + "] sidecar shader override allows only param_* keys (got '" + kv.first + "')";
						return false;
					}
					const std::string paramName = kv.first.substr(6);
					if (!IsShaderParamIdentValid(paramName))
					{
						error = "[" + sec + "] invalid shader parameter name '" + paramName + "'";
						return false;
					}
					if (!IsShaderParamValueValid(paramName, kv.second))
					{
						error = "[" + sec + "] parameter '" + paramName + "' must be a finite number, got '" + kv.second + "'";
						return false;
					}
				}
				return true;
			}

			bool ValidateVpvRendererSection(const ConfigFile& config, const std::string& sec,
				const std::string& specificGroup, const RawDiskInventory* rawDisk,
				std::vector<std::string>* unknownKeyWarnings, std::string& error)
			{
				const bool allowChromaDither = specificGroup.empty() || specificGroup == "scaling";
				const bool filterSynthetic = rawDisk && rawDisk->available &&
					(sec == "vprenderer" || sec.rfind("vprenderer.", 0) == 0);
				if (filterSynthetic)
				{
					// Validate every raw on-disk (key, value) pair unconditionally so Bill's
					// QualityProfileMigration in-place overwrites on [vprenderer.scaling*]
					// and duplicate keys can never mask invalid values.
					const auto rawSecIt = rawDisk->entries.find(sec);
					if (rawSecIt != rawDisk->entries.end())
					{
						for (const auto& rawKv : rawSecIt->second)
						{
							if (!ValidateVpvRendererKey(sec, specificGroup, allowChromaDither, rawKv.first, rawKv.second, unknownKeyWarnings, error))
								return false;
						}
					}
					return true;
				}
				const auto* values = config.GetSectionValues(sec);
				if (!values)
					return true;
				for (const auto& kv : *values)
				{
					if (!ValidateVpvRendererKey(sec, specificGroup, allowChromaDither, kv.first, kv.second, unknownKeyWarnings, error))
						return false;
				}
				return true;
			}

			bool ValidateVpvBaseSectionAllowUnknown(
				const ConfigFile& config,
				std::string& error,
				std::vector<std::string>& unknownKeyWarnings)
			{
				namespace Hooks = RendererProfileConfig::ProfileSchemaHooks;
				if (const auto* vpvValues = config.GetSectionValues("vpv"))
				{
					for (const auto& value : *vpvValues)
					{
						if (!Hooks::IsKnownGlobalKey("vpv", value.first) && !RetiredSettings::FindVpvKey(value.first))
						{
							unknownKeyWarnings.push_back("[vpv] unknown key '" + value.first + "' (ignored)");
							continue;
						}
						if (value.first == "rpc_sidecar_allow_lan")
						{
							if (!RendererProfileConfig::IsBoolean(value.second))
							{
								error = "[vpv] invalid " + value.first + " '" + value.second + "'";
								return false;
							}
							continue;
						}
						if (value.first == "activity_toast")
						{
							VpvActivityToast::Mode mode = VpvActivityToast::Mode::Off;
							if (!VpvActivityToast::ParseMode(value.second, mode))
							{
								error = "[vpv] invalid " + value.first + " '" + value.second + "'";
								return false;
							}
							continue;
						}
						if (value.first == "activity_toast_corner")
						{
							VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomLeft;
							if (!VpvActivityToast::ParseCorner(value.second, corner))
							{
								error = "[vpv] invalid " + value.first + " '" + value.second + "'";
								return false;
							}
							continue;
						}
						if (value.first == "activity_toast_seconds")
						{
							int seconds = 0;
							if (!VpvActivityToast::ParseSeconds(value.second, seconds))
							{
								error = "[vpv] invalid " + value.first + " '" + value.second + "'";
								return false;
							}
							continue;
						}
						if (Hooks::Validate("base", value.first, value.second) != Hooks::Verdict::Valid)
						{
							error = "[vpv] invalid " + value.first + " '" + value.second + "'";
							return false;
						}
					}
				}
				return ValidateExtraSectionsImpl(config, error, &unknownKeyWarnings);
			}
		}

		bool ValidateVpvConfig(const ConfigFile& config, std::string& error)
		{
			return ValidateVpvConfigForPaths(config, std::wstring(), std::wstring(), error);
		}

		static bool ValidateVpvConfigForPathsImpl(
			const ConfigFile& config,
			const std::wstring& rawDiskWidePath,
			const std::wstring& logicalTargetWidePath,
			std::string& error,
			std::vector<std::string>* unknownKeyWarnings)
		{
			error.clear();
			if (!config.GetWarnings().empty())
			{
				error = config.GetWarnings().front();
				return false;
			}
			const RawDiskInventory rawDisk = ParseRawDiskInventory(config, rawDiskWidePath);
			ConfigFile siblingBillConfig;
			bool siblingBillLoaded = false;
			bool siblingBillChecked = false;
			bool hasSidecarShaderOverride = false;
			std::vector<std::string> fullShaderSections;
			const std::vector<std::string> sections = config.GetSectionNames();
			for (const std::string& rawSection : sections)
			{
				const std::string sec = ConfigFile::NormalizeName(rawSection);
				if (sec == "vpv" || sec == "vpv.camera" || sec == "vpv.skeleton")
					continue;
				if (sec.rfind("vpv.", 0) == 0)
				{
					error = "unknown VP-V section [" + sec + "]";
					return false;
				}
				if (sec == "ambient")
					continue;
				if (LedDrive::OwnsSection(sec) || Calibration::OwnsSection(sec))
					continue;
				if (sec == "shortcuts")
				{
					const auto* values = config.GetSectionValues(sec);
					if (!values)
						continue;
					for (const auto& kv : *values)
					{
						if (kv.first == "global_hotkeys")
						{
							if (!RendererProfileConfig::IsBoolean(kv.second))
							{
								error = "[shortcuts] key 'global_hotkeys' must be true or false; got '" + kv.second + "'";
								return false;
							}
						}
						else if (kv.first == "global_actions")
						{
							std::string unknown;
							if (!ShortcutGlobalActionsValid(kv.second, unknown))
							{
								error = "[shortcuts] global_actions: '" + unknown +
									"' is not a shortcut action (use keys such as config_editor, toggle_noui)";
								return false;
							}
						}
						else if (IsVpvShortcutChordKey(kv.first))
						{
							const std::string trimmed = ConfigFile::Trim(kv.second);
							std::string canonical;
							if (!trimmed.empty() && !RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical))
							{
								error = "[shortcuts] key '" + kv.first + "' has invalid shortcut '" + kv.second + "'";
								return false;
							}
						}
						else
						{
							if (unknownKeyWarnings)
							{
								unknownKeyWarnings->push_back("[shortcuts] unknown VP-V key '" + kv.first + "' (ignored)");
								continue;
							}
							error = "[shortcuts] unknown VP-V key '" + kv.first + "'";
							return false;
						}
					}
					continue;
				}
				if (sec == "general" || sec == "command_line")
				{
					std::vector<ConfigSchema::KeyRule> rules = MainConfigSchema::SchemaHooks::VpRules("general");
					ConfigSchema::KeyRule recoveryRule;
					recoveryRule.key = "bounded_invalid_capture_recovery";
					recoveryRule.validator = [](const std::string& value) {
						return RendererProfileConfig::IsBoolean(value);
					};
					recoveryRule.expected = "true or false";
					rules.push_back(std::move(recoveryRule));
					if (!ValidateSectionAllowUnknownKeys(config, sec, rules, unknownKeyWarnings, error))
						return false;
					continue;
				}
				if (sec == "decklink")
				{
					std::vector<ConfigSchema::KeyRule> rules = {
						{
							"ycbcr_12bit_capture",
							[](const std::string& value)
							{
								const std::string norm = ConfigFile::NormalizeName(value);
								return norm == "auto" || norm == "v210" || norm == "rgb12" || norm == "off";
							},
							"one of: auto, rgb12, v210, off"
						}
					};
					rules.push_back(ConfigSchema::Choice("rgb_8bit_packing", { "AUTO", "ARGB", "BGRA" }));
					rules.push_back(ConfigSchema::Choice("rgb_10bit_packing", { "AUTO", "R210", "R10B", "R10L" }));
					rules.push_back(ConfigSchema::Choice("rgb_12bit_packing", { "AUTO", "R12B", "R12L" }));
					if (!ValidateSectionAllowUnknownKeys(config, sec, rules, unknownKeyWarnings, error))
						return false;
					continue;
				}
				if (sec == "directshow.conversion")
				{
					const std::vector<ConfigSchema::KeyRule> rules = {
						ConfigSchema::Choice("conversion_method", { "auto", "simd", "optimized", "standard" }),
						ConfigSchema::Integer("min_core_count", 1, INT_MAX),
						ConfigSchema::Integer("max_core_count", 1, INT_MAX),
						ConfigSchema::Choice("chroma_downsampling", { "AVERAGE", "LEGACY", "ADVANCED" })
					};
					if (!ValidateSectionAllowUnknownKeys(config, sec, rules, unknownKeyWarnings, error))
						return false;
					continue;
				}
				if (sec == "directshow.ppm")
				{
					const std::vector<ConfigSchema::KeyRule> rules = {
						{
							"ppm",
							[](const std::string& value)
							{
								const std::string normalized = ConfigFile::NormalizeName(value);
								if (normalized == "auto") return true;
								try
								{
									const std::string trimmed = ConfigFile::Trim(value);
									size_t consumed = 0;
									const long long parsed = std::stoll(trimmed, &consumed);
									return consumed == trimmed.size() &&
										parsed >= -1000000 && parsed <= 1000000;
								}
								catch (const std::exception&) { return false; }
							},
							"AUTO or an integer from -1000000 to 1000000"
						}
					};
					if (!ValidateSectionAllowUnknownKeys(config, sec, rules, unknownKeyWarnings, error))
						return false;
					continue;
				}
				if (sec == "shader.standard" || sec.rfind("shader.standard.", 0) == 0)
				{
					const auto* values = config.GetSectionValues(sec);
					const bool hasBillShaderKeys = values &&
						(values->find("shader_type") != values->end() ||
						 values->find("glsl_file") != values->end() ||
						 values->find("hlsl_file") != values->end() ||
						 values->find("type") != values->end());
					if (hasBillShaderKeys)
					{
						fullShaderSections.push_back(sec);
					}
					else
					{
						hasSidecarShaderOverride = true;
						if (!siblingBillChecked)
						{
							siblingBillChecked = true;
							siblingBillLoaded = LoadSiblingBillConfig(config, logicalTargetWidePath, siblingBillConfig);
						}
						if (!ValidateSidecarShaderOverrideSection(
							config, siblingBillLoaded ? &siblingBillConfig : nullptr, sec, error))
						{
							return false;
						}
					}
					continue;
				}
				if (sec == "logging")
				{
					if (!ValidateSectionAllowUnknownKeys(config, sec, MainConfigSchema::SchemaHooks::VpRules("logging"), unknownKeyWarnings, error))
						return false;
					continue;
				}
				if (sec == "queue" || sec.rfind("queue.", 0) == 0 || sec.rfind("profiles.queue.", 0) == 0)
				{
					const bool allowWhen = sec.rfind("queue.", 0) == 0 || sec.rfind("profiles.queue.", 0) == 0;
					std::vector<ConfigSchema::KeyRule> rules = MainConfigSchema::SchemaHooks::VpRules("queue");
					ConfigSchema::KeyRule lookaheadRule;
					lookaheadRule.key = "active_picture_lookahead_frames";
					lookaheadRule.validator = [](const std::string& value) {
						if (TrimAndAsciiLower(value) == "auto")
							return true;
						int parsed = 0;
						return RendererProfileConfig::ParseInteger(value, -1, 8, parsed);
					};
					lookaheadRule.expected = "auto, -1, or an integer from 0 to 8";
					rules.push_back(std::move(lookaheadRule));
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							if (allowWhen && kv.first == "when")
							{
								std::string exprError;
								if (!Vpv::RuleExpression::Validate(kv.second, exprError, true))
								{
									error = "[" + sec + "] invalid when: " + exprError;
									return false;
								}
								continue;
							}
							const auto rule = std::find_if(rules.begin(), rules.end(),
								[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
							if (rule == rules.end())
							{
								if (unknownKeyWarnings)
								{
									unknownKeyWarnings->push_back("[" + sec + "] unknown key '" + kv.first + "' (ignored)");
									continue;
								}
								error = "[" + sec + "] unknown key '" + kv.first + "'";
								return false;
							}
							if (rule->validator && !rule->validator(kv.second))
							{
								error = "[" + sec + "] key '" + kv.first +
									"' must be " + rule->expected + "; got '" + kv.second + "'";
								return false;
							}
						}
					}
					continue;
				}
				std::string group;
				if (IsVpvRendererProfileSection(sec, group))
				{
					if (rawDisk.available &&
						(sec == "vprenderer" || sec.rfind("vprenderer.", 0) == 0) &&
						rawDisk.sections.count(sec) == 0)
					{
						continue;
					}
					if (!ValidateVpvRendererSection(config, sec, group, &rawDisk, unknownKeyWarnings, error))
						return false;
					continue;
				}
				error = "unknown VP-V section [" + sec + "]";
				return false;
			}
			if (!ValidateSectionAllowUnknownKeys(config, "ambient", Ambient::SchemaRules(), unknownKeyWarnings, error) ||
				Ambient::PortClashesWithProjector(config, error))
				return false;
			if (!LedDrive::Validate(config, error))
				return false;
			if (!Calibration::ValidateConfig(config, error))
				return false;
			if (!hasSidecarShaderOverride)
			{
				if (!ShaderConfigValidation::Validate(config, error))
					return false;
			}
			else if (!fullShaderSections.empty())
			{
				// Validate full shader sections through ShaderConfigValidation::Validate (never skip full
				// schema rules just because sibling param_*-only override sections also exist in vpv.cfg).
				std::ostringstream stagedBuf;
				for (const std::string& sec : fullShaderSections)
				{
					stagedBuf << "[" << sec << "]\n";
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
							stagedBuf << kv.first << ": " << kv.second << "\n";
					}
					stagedBuf << "\n";
				}
				const std::string stagedBytes = stagedBuf.str();
				static std::atomic<uint64_t> sShaderValTempSeq{ 0 };
				const uint64_t seq = sShaderValTempSeq.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef _WIN32
				auto tryNarrowAcp = [](const std::wstring& src) -> std::string {
					BOOL usedDefault = FALSE;
					const int req = WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, src.c_str(), static_cast<int>(src.size()),
						nullptr, 0, nullptr, &usedDefault);
					if (req <= 0 || usedDefault)
						return std::string();
					std::string out(static_cast<size_t>(req), '\0');
					WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, src.c_str(), static_cast<int>(src.size()),
						&out[0], req, nullptr, &usedDefault);
					return usedDefault ? std::string() : out;
				};
				std::vector<std::wstring> candidateDirs;
				wchar_t tempBuf[MAX_PATH * 4] = {};
				const DWORD tempLen = GetTempPathW(ARRAYSIZE(tempBuf), tempBuf);
				if (tempLen > 0 && tempLen < ARRAYSIZE(tempBuf))
				{
					candidateDirs.emplace_back(tempBuf, tempLen);
					wchar_t shortBuf[MAX_PATH * 4] = {};
					const DWORD stLen = GetShortPathNameW(tempBuf, shortBuf, ARRAYSIZE(shortBuf));
					if (stLen > 0 && stLen < ARRAYSIZE(shortBuf))
						candidateDirs.emplace_back(shortBuf, stLen);
				}
				wchar_t winBuf[MAX_PATH * 2] = {};
				const DWORD winLen = GetWindowsDirectoryW(winBuf, ARRAYSIZE(winBuf));
				if (winLen > 0 && winLen < ARRAYSIZE(winBuf))
					candidateDirs.push_back(std::wstring(winBuf, winLen) + L"\\Temp\\");

				std::wstring dirW;
				std::string dirA;
				for (size_t i = 0; i < candidateDirs.size(); ++i)
				{
					std::wstring d = candidateDirs[i];
					if (!d.empty() && d.back() != L'\\' && d.back() != L'/')
						d.push_back(L'\\');
					const DWORD attrs = GetFileAttributesW(d.c_str());
					if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
						continue;
					const std::string na = tryNarrowAcp(d);
					if (!na.empty())
					{
						dirW = d;
						dirA = na;
						break;
					}
				}
				if (dirW.empty())
				{
					error = "vpv.cfg: unable to resolve temporary directory for shader validation";
					return false;
				}
				const std::string leaf = "vpv_shader_val_" +
					std::to_string(static_cast<unsigned long long>(GetCurrentProcessId())) + "_" +
					std::to_string(static_cast<unsigned long long>(GetCurrentThreadId())) + "_" +
					std::to_string(static_cast<unsigned long long>(seq)) + ".cfg";
				const std::wstring tempPathW = dirW + std::wstring(leaf.begin(), leaf.end());
				const std::string tempPath = dirA + leaf;
				struct TempFileCleanupW
				{
					std::wstring path;
					~TempFileCleanupW() noexcept
					{
						if (!path.empty())
							DeleteFileW(path.c_str());
					}
				} cleanup{ tempPathW };
				const HANDLE hFile = CreateFileW(
					tempPathW.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (hFile == INVALID_HANDLE_VALUE)
				{
					error = "vpv.cfg: unable to stage shader sections for validation";
					return false;
				}
				DWORD written = 0;
				const bool writeOk = stagedBytes.empty() ||
					(WriteFile(hFile, stagedBytes.data(), static_cast<DWORD>(stagedBytes.size()), &written, nullptr) != FALSE &&
					 written == static_cast<DWORD>(stagedBytes.size()));
				CloseHandle(hFile);
				if (!writeOk)
				{
					error = "vpv.cfg: failed writing staged shader sections for validation";
					return false;
				}
#else
				std::string tempDir;
				if (const char* t = std::getenv("TMPDIR"))
					tempDir.assign(t);
				if (!tempDir.empty() && tempDir.back() != '/')
					tempDir.push_back('/');
				const std::string tempPath = tempDir + "vpv_shader_val_" +
					std::to_string(static_cast<unsigned long long>(seq)) + ".cfg";
				struct TempFileCleanup
				{
					std::string path;
					~TempFileCleanup() noexcept { if (!path.empty()) std::remove(path.c_str()); }
				} cleanup{ tempPath };
				std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
				if (!out.is_open() || !(out << stagedBytes) || !(out.flush(), out.good()))
				{
					error = "vpv.cfg: unable to stage shader sections for validation";
					return false;
				}
				out.close();
#endif
				ConfigFile fullOnlyConfig;
				const std::string logicalPath = config.GetLoadedPath().empty() ? tempPath : config.GetLoadedPath();
				if (!fullOnlyConfig.LoadStagedCandidate(tempPath, logicalPath, ConfigFile::ReadPolicy::Fresh))
				{
					error = "vpv.cfg: failed to parse staged shader sections for validation";
					return false;
				}
				if (!ShaderConfigValidation::Validate(fullOnlyConfig, error))
					return false;
			}
			if (unknownKeyWarnings)
			{
				if (!ValidateVpvBaseSectionAllowUnknown(config, error, *unknownKeyWarnings))
					return false;
			}
			else if (!RendererProfileConfig::ProfileSchemaHooks::ValidateSections(config, error))
			{
				return false;
			}
			return true;
		}

		bool ValidateVpvConfigForPaths(
			const ConfigFile& config,
			const std::wstring& rawDiskWidePath,
			const std::wstring& logicalTargetWidePath,
			std::string& error)
		{
			return ValidateVpvConfigForPathsImpl(config, rawDiskWidePath, logicalTargetWidePath, error, nullptr);
		}

		namespace
		{
			bool ParseCleanStrictInt(const std::string& raw, int lo, int hi, int& out)
			{
				const std::string trimmed = ConfigFile::Trim(raw);
				if (trimmed.empty())
					return false;
				char* end = nullptr;
				const long v = std::strtol(trimmed.c_str(), &end, 10);
				if (end == trimmed.c_str() || *end != '\0' || v < lo || v > hi)
					return false;
				out = static_cast<int>(v);
				return true;
			}

			bool ParseCleanStrictDouble(const std::string& raw, double& out)
			{
				return DisplayRuleExpression::ParseNumber(ConfigFile::Trim(raw), out) && std::isfinite(out);
			}

			bool StageConfigFromBytes(
				const std::string& stagedBytes,
				const std::string& logicalHint,
				ConfigFile& outConfig,
				std::string& error)
			{
				static std::atomic<uint64_t> sCleanTempSeq{ 0 };
				const uint64_t seq = sCleanTempSeq.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef _WIN32
				auto tryNarrowAcp = [](const std::wstring& src) -> std::string {
					BOOL usedDefault = FALSE;
					const int req = WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, src.c_str(), static_cast<int>(src.size()),
						nullptr, 0, nullptr, &usedDefault);
					if (req <= 0 || usedDefault)
						return std::string();
					std::string out(static_cast<size_t>(req), '\0');
					WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, src.c_str(), static_cast<int>(src.size()),
						&out[0], req, nullptr, &usedDefault);
					return usedDefault ? std::string() : out;
				};
				std::vector<std::wstring> candidateDirs;
				wchar_t tempBuf[MAX_PATH * 4] = {};
				const DWORD tempLen = GetTempPathW(ARRAYSIZE(tempBuf), tempBuf);
				if (tempLen > 0 && tempLen < ARRAYSIZE(tempBuf))
				{
					candidateDirs.emplace_back(tempBuf, tempLen);
					wchar_t shortBuf[MAX_PATH * 4] = {};
					const DWORD stLen = GetShortPathNameW(tempBuf, shortBuf, ARRAYSIZE(shortBuf));
					if (stLen > 0 && stLen < ARRAYSIZE(shortBuf))
						candidateDirs.emplace_back(shortBuf, stLen);
				}
				wchar_t winBuf[MAX_PATH * 2] = {};
				const DWORD winLen = GetWindowsDirectoryW(winBuf, ARRAYSIZE(winBuf));
				if (winLen > 0 && winLen < ARRAYSIZE(winBuf))
					candidateDirs.push_back(std::wstring(winBuf, winLen) + L"\\Temp\\");

				std::wstring dirW;
				std::string dirA;
				for (size_t i = 0; i < candidateDirs.size(); ++i)
				{
					std::wstring d = candidateDirs[i];
					if (!d.empty() && d.back() != L'\\' && d.back() != L'/')
						d.push_back(L'\\');
					const DWORD attrs = GetFileAttributesW(d.c_str());
					if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
						continue;
					const std::string na = tryNarrowAcp(d);
					if (!na.empty())
					{
						dirW = d;
						dirA = na;
						break;
					}
				}
				if (dirW.empty())
				{
					error = "vpv.cfg: unable to resolve temporary directory for runtime config cleaning";
					return false;
				}
				const std::string leaf = "vpv_clean_" +
					std::to_string(static_cast<unsigned long long>(GetCurrentProcessId())) + "_" +
					std::to_string(static_cast<unsigned long long>(GetCurrentThreadId())) + "_" +
					std::to_string(static_cast<unsigned long long>(seq)) + ".cfg";
				const std::wstring tempPathW = dirW + std::wstring(leaf.begin(), leaf.end());
				const std::string tempPath = dirA + leaf;
				struct TempFileCleanupW
				{
					std::wstring path;
					~TempFileCleanupW() noexcept
					{
						if (!path.empty())
							DeleteFileW(path.c_str());
					}
				} cleanup{ tempPathW };
				const HANDLE hFile = CreateFileW(
					tempPathW.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (hFile == INVALID_HANDLE_VALUE)
				{
					error = "vpv.cfg: unable to create temporary file for runtime config cleaning";
					return false;
				}
				DWORD written = 0;
				const bool writeOk = stagedBytes.empty() ||
					(WriteFile(hFile, stagedBytes.data(), static_cast<DWORD>(stagedBytes.size()), &written, nullptr) != FALSE &&
					 written == static_cast<DWORD>(stagedBytes.size()));
				CloseHandle(hFile);
				if (!writeOk)
				{
					error = "vpv.cfg: failed writing temporary file for runtime config cleaning";
					return false;
				}
#else
				std::string tempDir;
				if (const char* t = std::getenv("TMPDIR"))
					tempDir.assign(t);
				if (!tempDir.empty() && tempDir.back() != '/')
					tempDir.push_back('/');
				const std::string tempPath = tempDir + "vpv_clean_" +
					std::to_string(static_cast<unsigned long long>(seq)) + ".cfg";
				struct TempFileCleanup
				{
					std::string path;
					~TempFileCleanup() noexcept { if (!path.empty()) std::remove(path.c_str()); }
				} cleanup{ tempPath };
				std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
				if (!out.is_open() || !(out << stagedBytes) || !(out.flush(), out.good()))
				{
					error = "vpv.cfg: unable to create temporary file for runtime config cleaning";
					return false;
				}
				out.close();
#endif
				const std::string logicalPath = logicalHint.empty() ? tempPath : logicalHint;
				if (!outConfig.LoadStagedCandidate(tempPath, logicalPath, ConfigFile::ReadPolicy::Fresh))
				{
					error = "vpv.cfg: failed to parse cleaned runtime config";
					return false;
				}
				return true;
			}

			std::string SerializeKeptSections(
				const std::vector<std::string>& order,
				const std::map<std::string, std::map<std::string, std::string>>& sections)
			{
				std::ostringstream buf;
				for (const std::string& sec : order)
				{
					const auto it = sections.find(sec);
					if (it == sections.end() || it->second.empty())
						continue;
					buf << "[" << sec << "]\n";
					for (const auto& kv : it->second)
						buf << kv.first << ": " << kv.second << "\n";
					buf << "\n";
				}
				return buf.str();
			}
		}

		bool ValidateAndCleanVpvConfigForRuntime(
			const ConfigFile& config,
			ConfigFile& cleanedOut,
			std::vector<RuntimeConfigIssue>& issuesOut)
		{
			issuesOut.clear();
			cleanedOut = ConfigFile();

			if (!config.GetWarnings().empty())
			{
				issuesOut.push_back(RuntimeConfigIssue{ "", "", config.GetWarnings().front(), false });
				return false;
			}

			std::vector<std::string> keptOrder;
			std::map<std::string, std::map<std::string, std::string>> keptSections;
			std::set<std::string> keptSeen;

			auto addIssue = [&](const std::string& sec, const std::string& key,
				const std::string& reason, bool isWarningOnly) {
				issuesOut.push_back(RuntimeConfigIssue{ sec, key, reason, isWarningOnly });
			};
			auto keepKey = [&](const std::string& sec, const std::string& key, const std::string& val) {
				if (keptSeen.insert(sec).second)
					keptOrder.push_back(sec);
				keptSections[sec][key] = val;
			};
			auto dropSection = [&](const std::string& sec) {
				keptSections.erase(sec);
			};
			auto cleanWithRules = [&](const std::string& sec, const std::vector<ConfigSchema::KeyRule>& rules) {
				const auto* values = config.GetSectionValues(sec);
				if (!values)
					return;
				for (const auto& kv : *values)
				{
					const auto rule = std::find_if(rules.begin(), rules.end(),
						[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
					if (rule == rules.end())
					{
						addIssue(sec, kv.first, "unknown key '" + kv.first + "' (ignored)", true);
						continue;
					}
					if (rule->validator && !rule->validator(kv.second))
					{
						addIssue(sec, kv.first, "must be " + rule->expected + "; got '" + kv.second + "'", false);
						continue;
					}
					keepKey(sec, kv.first, kv.second);
				}
			};

			const RawDiskInventory rawDisk = ParseRawDiskInventory(config, std::wstring());
			ConfigFile siblingBillConfig;
			bool siblingBillLoaded = false;
			bool siblingBillChecked = false;
			const std::vector<std::string> sections = config.GetSectionNames();

			static const char* const kCamBools[] = {
				"camera_model", "camera_labels_gpu",
				"camera_meas_model_global", "camera_meas_guided_candidate", "camera_meas_narrow_window",
				"camera_meas_e1_skip", "camera_meas_static_gate", "camera_meas_cut_skip",
				"camera_meas_fade_normalised", "camera_meas_flash_bridge", "camera_meas_temporal_seed",
				"camera_meas_tiny_mover_roi",
				"camera_use_grain", "camera_use_detail", "camera_use_dither",
				"camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive",
				"camera_ahead_fit",
				"camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera"
			};
			const std::vector<ConfigSchema::KeyRule> projectorRules = LedDrive::ProjectorRules();
			const std::vector<ConfigSchema::KeyRule> ledRules = LedDrive::LedDriveRules();
			const std::vector<ConfigSchema::KeyRule>& calibrationRules = Calibration::ConfigRules();

			for (const std::string& rawSection : sections)
			{
				const std::string sec = ConfigFile::NormalizeName(rawSection);
				if (sec == "vpv")
				{
					namespace Hooks = RendererProfileConfig::ProfileSchemaHooks;
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							if (!Hooks::IsKnownGlobalKey("vpv", kv.first) && !RetiredSettings::FindVpvKey(kv.first))
							{
								addIssue(sec, kv.first, "unknown key '" + kv.first + "' (ignored)", true);
								continue;
							}
							bool ok = true;
							if (kv.first == "rpc_sidecar_allow_lan")
								ok = RendererProfileConfig::IsBoolean(kv.second);
							else if (kv.first == "activity_toast")
							{
								VpvActivityToast::Mode mode = VpvActivityToast::Mode::Off;
								ok = VpvActivityToast::ParseMode(kv.second, mode);
							}
							else if (kv.first == "activity_toast_corner")
							{
								VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomLeft;
								ok = VpvActivityToast::ParseCorner(kv.second, corner);
							}
							else if (kv.first == "activity_toast_seconds")
							{
								int seconds = 0;
								ok = VpvActivityToast::ParseSeconds(kv.second, seconds);
							}
							else
								ok = (Hooks::Validate("base", kv.first, kv.second) == Hooks::Verdict::Valid);
							if (!ok)
							{
								addIssue(sec, kv.first, "invalid value '" + kv.second + "'", false);
								continue;
							}
							keepKey(sec, kv.first, kv.second);
						}
					}
					continue;
				}
				if (sec == "vpv.camera")
				{
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							const std::string norm = ConfigFile::NormalizeName(kv.second);
							if (kv.first == "camera_model_overlay")
							{
								if (norm != "off" && norm != "labels" && norm != "residual" && norm != "vectors")
								{
									addIssue(sec, kv.first, "invalid camera_model_overlay '" + kv.second + "'", false);
									continue;
								}
								keepKey(sec, kv.first, kv.second);
								continue;
							}
							bool isBoolKey = false;
							for (const char* k : kCamBools)
								isBoolKey = isBoolKey || kv.first == k;
							if (!isBoolKey)
							{
								addIssue(sec, kv.first, "unknown key '" + kv.first + "' (ignored)", true);
								continue;
							}
							if (norm != "on" && norm != "off")
							{
								addIssue(sec, kv.first, "invalid value '" + kv.second + "'", false);
								continue;
							}
							keepKey(sec, kv.first, kv.second);
						}
					}
					continue;
				}
				if (sec == "vpv.skeleton")
				{
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							const std::string& k = kv.first;
							const std::string norm = ConfigFile::NormalizeName(kv.second);
							bool ok = false;
							bool known = true;
							int parsedInt = 0;
							if (k == "analysis_lane")
								ok = (norm == "off" || norm == "shadow" || norm == "on");
							else if (k == "analysis_lane_chunk_us" || k == "analysis_lane_test_wait_ms")
								ok = ParseCleanStrictInt(kv.second, 0, 4000000, parsedInt);
							else if (k == "analysis_lane_deterministic")
								ok = (norm == "auto" || norm == "on" || norm == "off");
							else if (k == "skeleton_gpu_gap")
								ok = (norm == "off" || norm == "after_render");
							else if (k == "grain_split_storage")
								ok = (norm == "full" || norm == "compact");
							else if (k == "lane_tap_source")
								ok = (norm == "auto" || norm == "cpu");
							else if (k == "camera_link")
								ok = (norm == "off" || norm == "report");
							else if (k == "source_stats_walk")
								ok = (norm == "original" || norm == "lane");
							else if (k == "face_detect")
								ok = (norm == "off" || norm == "on");
							else
								known = false;
							if (!known)
							{
								addIssue(sec, k, "unknown key '" + k + "' (ignored)", true);
								continue;
							}
							if (!ok)
							{
								addIssue(sec, k, "invalid value '" + kv.second + "'", false);
								continue;
							}
							keepKey(sec, k, kv.second);
						}
					}
					continue;
				}
				if (sec.rfind("vpv.", 0) == 0)
				{
					addIssue(sec, "", "unknown VP-V section [" + sec + "] (ignored)", true);
					continue;
				}
				if (sec == "ambient")
				{
					cleanWithRules(sec, Ambient::SchemaRules());
					continue;
				}
				if (LedDrive::OwnsSection(sec))
				{
					const bool projector = LedDrive::IsProjectorSection(sec);
					const bool led = LedDrive::IsLedDriveSection(sec);
					const auto& rules = projector ? projectorRules : ledRules;
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							if (led && kv.first == "led_response_ms")
							{
								addIssue(sec, kv.first, "has moved: use led_latency_ms in [projector.Default] (ignored)", true);
								continue;
							}
							if (led && kv.first == "lead_ms")
							{
								addIssue(sec, kv.first, "was removed: lead is derived from lookahead and led_latency_ms (ignored)", true);
								continue;
							}
							const auto rule = std::find_if(rules.begin(), rules.end(),
								[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
							if (rule == rules.end())
							{
								addIssue(sec, kv.first, "unknown key '" + kv.first + "' (ignored)", true);
								continue;
							}
							if (rule->validator && !rule->validator(kv.second))
							{
								addIssue(sec, kv.first, "must be " + rule->expected + "; got '" + kv.second + "'", false);
								continue;
							}
							keepKey(sec, kv.first, kv.second);
						}
					}
					continue;
				}
				if (Calibration::OwnsSection(sec))
				{
					cleanWithRules(sec, calibrationRules);
					continue;
				}
				if (sec == "shortcuts")
				{
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							if (kv.first == "global_hotkeys")
							{
								if (!RendererProfileConfig::IsBoolean(kv.second))
								{
									addIssue(sec, kv.first, "must be true or false; got '" + kv.second + "'", false);
									continue;
								}
								keepKey(sec, kv.first, kv.second);
							}
							else if (kv.first == "global_actions")
							{
								std::string unknown;
								if (!ShortcutGlobalActionsValid(kv.second, unknown))
								{
									addIssue(sec, kv.first, "'" + unknown + "' is not a shortcut action", false);
									continue;
								}
								keepKey(sec, kv.first, kv.second);
							}
							else if (IsVpvShortcutChordKey(kv.first))
							{
								const std::string trimmed = ConfigFile::Trim(kv.second);
								std::string canonical;
								if (!trimmed.empty() && !RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical))
								{
									addIssue(sec, kv.first, "invalid shortcut '" + kv.second + "'", false);
									continue;
								}
								keepKey(sec, kv.first, kv.second);
							}
							else
							{
								addIssue(sec, kv.first, "unknown VP-V key '" + kv.first + "' (ignored)", true);
							}
						}
					}
					continue;
				}
				if (sec == "general" || sec == "command_line")
				{
					std::vector<ConfigSchema::KeyRule> rules = MainConfigSchema::SchemaHooks::VpRules("general");
					ConfigSchema::KeyRule recoveryRule;
					recoveryRule.key = "bounded_invalid_capture_recovery";
					recoveryRule.validator = [](const std::string& value) {
						return RendererProfileConfig::IsBoolean(value);
					};
					recoveryRule.expected = "true or false";
					rules.push_back(std::move(recoveryRule));
					cleanWithRules(sec, rules);
					continue;
				}
				if (sec == "decklink")
				{
					std::vector<ConfigSchema::KeyRule> rules = {
						{
							"ycbcr_12bit_capture",
							[](const std::string& value)
							{
								const std::string norm = ConfigFile::NormalizeName(value);
								return norm == "auto" || norm == "v210" || norm == "rgb12" || norm == "off";
							},
							"one of: auto, rgb12, v210, off"
						}
					};
					rules.push_back(ConfigSchema::Choice("rgb_8bit_packing", { "AUTO", "ARGB", "BGRA" }));
					rules.push_back(ConfigSchema::Choice("rgb_10bit_packing", { "AUTO", "R210", "R10B", "R10L" }));
					rules.push_back(ConfigSchema::Choice("rgb_12bit_packing", { "AUTO", "R12B", "R12L" }));
					cleanWithRules(sec, rules);
					continue;
				}
				if (sec == "directshow.conversion")
				{
					const std::vector<ConfigSchema::KeyRule> rules = {
						ConfigSchema::Choice("conversion_method", { "auto", "simd", "optimized", "standard" }),
						ConfigSchema::Integer("min_core_count", 1, INT_MAX),
						ConfigSchema::Integer("max_core_count", 1, INT_MAX),
						ConfigSchema::Choice("chroma_downsampling", { "AVERAGE", "LEGACY", "ADVANCED" })
					};
					cleanWithRules(sec, rules);
					continue;
				}
				if (sec == "directshow.ppm")
				{
					const std::vector<ConfigSchema::KeyRule> rules = {
						{
							"ppm",
							[](const std::string& value)
							{
								const std::string normalized = ConfigFile::NormalizeName(value);
								if (normalized == "auto") return true;
								try
								{
									const std::string trimmed = ConfigFile::Trim(value);
									size_t consumed = 0;
									const long long parsed = std::stoll(trimmed, &consumed);
									return consumed == trimmed.size() &&
										parsed >= -1000000 && parsed <= 1000000;
								}
								catch (const std::exception&) { return false; }
							},
							"AUTO or an integer from -1000000 to 1000000"
						}
					};
					cleanWithRules(sec, rules);
					continue;
				}
				if (sec == "shader.standard" || sec.rfind("shader.standard.", 0) == 0)
				{
					const auto* values = config.GetSectionValues(sec);
					const bool hasBillShaderKeys = values &&
						(values->find("shader_type") != values->end() ||
						 values->find("glsl_file") != values->end() ||
						 values->find("hlsl_file") != values->end() ||
						 values->find("type") != values->end());
					if (hasBillShaderKeys)
					{
						std::ostringstream secBuf;
						secBuf << "[" << sec << "]\n";
						if (values)
						{
							for (const auto& kv : *values)
								secBuf << kv.first << ": " << kv.second << "\n";
						}
						ConfigFile oneShader;
						std::string shaderErr;
						if (StageConfigFromBytes(secBuf.str(), config.GetLoadedPath(), oneShader, shaderErr) &&
							ShaderConfigValidation::Validate(oneShader, shaderErr))
						{
							if (values)
								for (const auto& kv : *values)
									keepKey(sec, kv.first, kv.second);
						}
						else
						{
							addIssue(sec, "", shaderErr.empty() ? "invalid shader section (skipped)" : shaderErr, false);
						}
					}
					else
					{
						if (!siblingBillChecked)
						{
							siblingBillChecked = true;
							siblingBillLoaded = LoadSiblingBillConfig(config, std::wstring(), siblingBillConfig);
						}
						bool shaderTypeBad = false;
						if (siblingBillLoaded && siblingBillConfig.HasSection(sec))
						{
							std::string billType;
							if (siblingBillConfig.TryGetString(sec, "shader_type", billType) &&
								ConfigFile::NormalizeName(billType) != "custom")
							{
								addIssue(sec, "", "sidecar param_* overrides require shader_type=custom in VideoProcessor.cfg (section skipped)", false);
								shaderTypeBad = true;
							}
						}
						if (!shaderTypeBad && values)
						{
							for (const auto& kv : *values)
							{
								if (kv.first.compare(0, 6, "param_") != 0)
								{
									addIssue(sec, kv.first, "sidecar shader override allows only param_* keys (ignored)", true);
									continue;
								}
								const std::string paramName = kv.first.substr(6);
								if (!IsShaderParamIdentValid(paramName))
								{
									addIssue(sec, kv.first, "invalid shader parameter name '" + paramName + "'", false);
									continue;
								}
								if (!IsShaderParamValueValid(paramName, kv.second))
								{
									addIssue(sec, kv.first, "parameter '" + paramName + "' must be a finite number, got '" + kv.second + "'", false);
									continue;
								}
								keepKey(sec, kv.first, kv.second);
							}
						}
					}
					continue;
				}
				if (sec == "logging")
				{
					cleanWithRules(sec, MainConfigSchema::SchemaHooks::VpRules("logging"));
					continue;
				}
				if (sec == "queue" || sec.rfind("queue.", 0) == 0 || sec.rfind("profiles.queue.", 0) == 0)
				{
					const bool allowWhen = sec.rfind("queue.", 0) == 0 || sec.rfind("profiles.queue.", 0) == 0;
					std::vector<ConfigSchema::KeyRule> rules = MainConfigSchema::SchemaHooks::VpRules("queue");
					ConfigSchema::KeyRule lookaheadRule;
					lookaheadRule.key = "active_picture_lookahead_frames";
					lookaheadRule.validator = [](const std::string& value) {
						if (TrimAndAsciiLower(value) == "auto")
							return true;
						int parsed = 0;
						return RendererProfileConfig::ParseInteger(value, -1, 8, parsed);
					};
					lookaheadRule.expected = "auto, -1, or an integer from 0 to 8";
					rules.push_back(std::move(lookaheadRule));
					bool badWhen = false;
					if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
						{
							if (allowWhen && kv.first == "when")
							{
								std::string exprError;
								if (!Vpv::RuleExpression::Validate(kv.second, exprError, true))
								{
									addIssue(sec, "when", "invalid when: " + exprError + " (profile skipped)", false);
									badWhen = true;
									break;
								}
								keepKey(sec, kv.first, kv.second);
								continue;
							}
							const auto rule = std::find_if(rules.begin(), rules.end(),
								[&kv](const ConfigSchema::KeyRule& candidate) { return candidate.key == kv.first; });
							if (rule == rules.end())
							{
								addIssue(sec, kv.first, "unknown key '" + kv.first + "' (ignored)", true);
								continue;
							}
							if (rule->validator && !rule->validator(kv.second))
							{
								addIssue(sec, kv.first, "must be " + rule->expected + "; got '" + kv.second + "'", false);
								continue;
							}
							keepKey(sec, kv.first, kv.second);
						}
					}
					if (badWhen)
						dropSection(sec);
					continue;
				}
				std::string group;
				if (IsVpvRendererProfileSection(sec, group))
				{
					if (rawDisk.available &&
						(sec == "vprenderer" || sec.rfind("vprenderer.", 0) == 0) &&
						rawDisk.sections.count(sec) == 0)
					{
						continue;
					}
					const bool allowChromaDither = group.empty() || group == "scaling";
					const bool filterSynthetic = rawDisk.available &&
						(sec == "vprenderer" || sec.rfind("vprenderer.", 0) == 0);
					bool badWhen = false;
					std::set<std::string> badKeysInSec;

					auto checkRendererEntry = [&](const std::string& k, const std::string& v) {
						if (badWhen)
							return;
						if (k == "when")
						{
							std::string exprError;
							if (!Vpv::RuleExpression::Validate(v, exprError, true))
							{
								addIssue(sec, k, "invalid when: " + exprError + " (profile skipped)", false);
								badWhen = true;
								return;
							}
							keepKey(sec, k, v);
							return;
						}
						std::string keyErr;
						std::vector<std::string> keyWarn;
						if (!ValidateVpvRendererKey(sec, group, allowChromaDither, k, v, &keyWarn, keyErr))
						{
							addIssue(sec, k, keyErr, false);
							badKeysInSec.insert(k);
							return;
						}
						if (!keyWarn.empty())
						{
							addIssue(sec, k, "unknown VP-V key '" + k + "' (ignored)", true);
							badKeysInSec.insert(k);
							return;
						}
						if (badKeysInSec.count(k) == 0)
							keepKey(sec, k, v);
					};

					if (filterSynthetic)
					{
						const auto rawSecIt = rawDisk.entries.find(sec);
						if (rawSecIt != rawDisk.entries.end())
						{
							for (const auto& rawKv : rawSecIt->second)
								checkRendererEntry(rawKv.first, rawKv.second);
						}
					}
					else if (const auto* values = config.GetSectionValues(sec))
					{
						for (const auto& kv : *values)
							checkRendererEntry(kv.first, kv.second);
					}
					if (badWhen)
					{
						dropSection(sec);
					}
					else if (!badKeysInSec.empty())
					{
						const auto keptIt = keptSections.find(sec);
						if (keptIt != keptSections.end())
						{
							for (const std::string& badKey : badKeysInSec)
								keptIt->second.erase(badKey);
						}
					}
					continue;
				}
				addIssue(sec, "", "unknown VP-V section [" + sec + "] (ignored)", true);
			}

			// Paired / cross-key group checks: drop the WHOLE violating group to defaults and name it.
			{
				const auto ambIt = keptSections.find("ambient");
				if (ambIt != keptSections.end())
				{
					const auto modeIt = ambIt->second.find("mode");
					const auto ambPortIt = ambIt->second.find("port");
					if (modeIt != ambIt->second.end() && ConfigFile::NormalizeName(modeIt->second) == "sensor" &&
						ambPortIt != ambIt->second.end())
					{
						const std::string projSec = LedDrive::ResolveProjectorSection(config);
						const auto projIt = keptSections.find(projSec);
						if (projIt != keptSections.end())
						{
							const auto projPortIt = projIt->second.find("port");
							if (projPortIt != projIt->second.end() &&
								ConfigFile::NormalizeName(ambPortIt->second) == ConfigFile::NormalizeName(projPortIt->second))
							{
								addIssue("ambient", "",
									"ambient.port " + ConfigFile::Trim(ambPortIt->second) +
									" is the projector's RS-232 port; dropped ambient sensor port group to defaults",
									false);
								ambIt->second.erase("mode");
								ambIt->second.erase("port");
								ambIt->second.erase("baud");
							}
						}
					}
				}
			}

			for (const std::string& sec : keptOrder)
			{
				if (!LedDrive::IsLedDriveSection(sec))
					continue;
				auto it = keptSections.find(sec);
				if (it == keptSections.end())
					continue;
				auto& kv = it->second;
				auto getInt = [&](const char* key, int lo, int hi, int& dst) -> bool {
					const auto found = kv.find(key);
					return found != kv.end() && ParseCleanStrictInt(found->second, lo, hi, dst);
				};
				auto getNum = [&](const char* key, double& dst) -> bool {
					const auto found = kv.find(key);
					return found != kv.end() && ParseCleanStrictDouble(found->second, dst);
				};

				int ceiling = 255, floor = 100, floorBlack = 60, floorReactive = 100;
				getInt("led_ceiling", 1, 255, ceiling);
				getInt("led_floor", 0, 255, floor);
				getInt("led_floor_black", 0, 255, floorBlack);
				const bool hasReactive = getInt("led_floor_reactive", 0, 255, floorReactive);
				if (floor > ceiling || floorBlack > floor)
				{
					addIssue(sec, "", "needs led_floor_black <= led_floor <= led_ceiling (dropped floor/ceiling group to defaults)", false);
					kv.erase("led_ceiling");
					kv.erase("led_floor");
					kv.erase("led_floor_black");
					kv.erase("led_floor_reactive");
				}
				else if (hasReactive && floorReactive > ceiling)
				{
					addIssue(sec, "", "needs led_floor_reactive <= led_ceiling (dropped led_floor_reactive and led_ceiling to defaults)", false);
					kv.erase("led_ceiling");
					kv.erase("led_floor_reactive");
				}

				double recMin = 20.0, recMax = 400.0;
				const bool hasRecMin = getNum("recovery_rate_min", recMin);
				const bool hasRecMax = getNum("recovery_rate_max", recMax);
				if ((hasRecMin || hasRecMax) && recMin > recMax)
				{
					addIssue(sec, "", "needs recovery_rate_min <= recovery_rate_max (dropped recovery_rate group to defaults)", false);
					kv.erase("recovery_rate_min");
					kv.erase("recovery_rate_max");
				}

				double ansiLo = 0.01, ansiHi = 0.10;
				const bool hasAnsiLo = getNum("shadow_lift_ansi_ramp_lo", ansiLo);
				const bool hasAnsiHi = getNum("shadow_lift_ansi_ramp_hi", ansiHi);
				if ((hasAnsiLo || hasAnsiHi) && ansiLo >= ansiHi)
				{
					addIssue(sec, "", "needs shadow_lift_ansi_ramp_lo < shadow_lift_ansi_ramp_hi (dropped shadow_lift_ansi_ramp group to defaults)", false);
					kv.erase("shadow_lift_ansi_ramp_lo");
					kv.erase("shadow_lift_ansi_ramp_hi");
				}

				double areaSmall = 0.005, areaLarge = 0.05;
				getNum("highlight_area_small", areaSmall);
				getNum("highlight_area_large", areaLarge);
				if (areaSmall >= areaLarge)
				{
					addIssue(sec, "", "needs highlight_area_small < highlight_area_large (dropped highlight_area group to defaults)", false);
					kv.erase("highlight_area_small");
					kv.erase("highlight_area_large");
				}

				int customStart = 40, customFloor = 0;
				getInt("ftb_custom_start", 1, 40, customStart);
				getInt("ftb_custom_floor", 0, 39, customFloor);
				if (customFloor >= customStart)
				{
					addIssue(sec, "", "needs ftb_custom_floor < ftb_custom_start (dropped ftb_custom group to defaults)", false);
					kv.erase("ftb_custom_floor");
					kv.erase("ftb_custom_start");
				}
			}

			std::string stageErr;
			if (!StageConfigFromBytes(SerializeKeptSections(keptOrder, keptSections), config.GetLoadedPath(), cleanedOut, stageErr))
			{
				addIssue("", "", stageErr, false);
				return false;
			}

			bool droppedRates = false;
			for (const std::string& sec : keptOrder)
			{
				if (!LedDrive::IsLedDriveSection(sec))
					continue;
				auto it = keptSections.find(sec);
				if (it == keptSections.end())
					continue;
				auto& kv = it->second;
				bool namesRates = false;
				for (const char* key : { "rate_preset", "rate_min_up", "rate_max_up", "rate_min_down", "rate_max_down" })
					namesRates = namesRates || kv.count(key) != 0;
				if (!namesRates)
					continue;
				LedDrive::LedDriveConfig speeds;
				LedDrive::ApplyLedDriveSection(cleanedOut, sec, speeds);
				const std::string rateErr = LedDrive::RateOrderError(speeds);
				if (!rateErr.empty())
				{
					addIssue(sec, "", rateErr + " (dropped rate group to defaults)", false);
					for (const char* key : { "rate_preset", "rate_min_up", "rate_max_up", "rate_min_down", "rate_max_down", "rate_up", "rate_down" })
						kv.erase(key);
					droppedRates = true;
				}
			}
			if (droppedRates)
			{
				if (!StageConfigFromBytes(SerializeKeptSections(keptOrder, keptSections), config.GetLoadedPath(), cleanedOut, stageErr))
				{
					addIssue("", "", stageErr, false);
					return false;
				}
			}

			for (const RuntimeConfigIssue& issue : issuesOut)
			{
				if (!issue.isWarningOnly)
					return false;
			}
			return true;
		}

		bool ValidateVpvConfigForRuntime(
			const ConfigFile& config,
			std::string& error,
			std::vector<std::string>& unknownKeyWarnings)
		{
			error.clear();
			unknownKeyWarnings.clear();
			ConfigFile cleaned;
			std::vector<RuntimeConfigIssue> issues;
			const bool ok = ValidateAndCleanVpvConfigForRuntime(config, cleaned, issues);
			for (const RuntimeConfigIssue& issue : issues)
			{
				std::string msg;
				if (!issue.section.empty())
					msg += "[" + issue.section + "] ";
				if (!issue.key.empty())
					msg += issue.key + ": ";
				msg += issue.reason;
				if (issue.isWarningOnly)
					unknownKeyWarnings.push_back(msg);
				else if (error.empty())
					error = msg;
			}
			return ok;
		}
	}

	namespace ApplyPolicy
	{
		namespace
		{
			ConfigurationApplyPolicy::Action ClassifyOne(const ConfigurationApplyPolicy::Change& change,
				bool directShowActive)
			{
				const std::string section = ConfigurationApplyPolicy::NormalizeSection(change.section);
				const std::string key = ConfigurationApplyPolicy::NormalizeSection(change.key);
				if (Vpv::ApplyPolicyDetail::IsVpvRestartKey(section, key))
					return ConfigurationApplyPolicy::Action::RestartRenderer;
				if (section == "vpv" && key == "rpc_sidecar_allow_lan")
					return ConfigurationApplyPolicy::Action::SaveOnly;   // read when the sidecar server starts
				if (Vpv::ApplyPolicyDetail::IsVpvInterfaceKey(section, key))
					return ConfigurationApplyPolicy::Action::ApplyInterface;
				if (Vpv::ApplyPolicyDetail::IsVpvLiveSection(section))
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
			if (normalized == "calibration" || ConfigurationApplyPolicy::HasPrefix(normalized, "calibration"))
				return "Calibration";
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

namespace Vpv
{
	namespace RuleExpression
	{
		namespace
		{
			enum class Op { Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, Contains };
			enum class TokKind
			{
				End, Word, LParen, RParen, And, Or, Not,
				Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, Contains, Alternative, Invalid
			};
			struct Tok
			{
				TokKind kind = TokKind::End;
				std::string text;
				bool quoted = false;
			};

			bool IsProfileSelVar(const std::string& name)
			{
				return DisplayRuleExpression::IsProfileVariable(name, "profile.") ||
					DisplayRuleExpression::IsProfileVariable(name, "previous_profile.") ||
					(name.size() > 9 && name.compare(0, 9, "previous.") == 0 &&
						DisplayRuleExpression::IsProfileVariable(name.substr(9), "profile."));
			}

			class VpvLexer
			{
			public:
				explicit VpvLexer(const std::string& src) : m_src(src) {}

				Tok Next()
				{
					while (m_pos < m_src.size() &&
						std::isspace(static_cast<unsigned char>(m_src[m_pos])))
						++m_pos;
					if (m_pos >= m_src.size())
						return Tok{};
					const char c = m_src[m_pos];
					auto matchTwo = [&](char a, char b, TokKind kind, Tok& out) -> bool {
						if (c == a && m_pos + 1 < m_src.size() && m_src[m_pos + 1] == b)
						{
							out.kind = kind;
							out.text = std::string() + a + b;
							out.quoted = false;
							m_pos += 2;
							return true;
						}
						return false;
					};
					Tok t;
					if (matchTwo('&', '&', TokKind::And, t)) return t;
					if (matchTwo('|', '|', TokKind::Or, t)) return t;
					if (matchTwo('=', '=', TokKind::Equal, t)) return t;
					if (matchTwo('!', '=', TokKind::NotEqual, t)) return t;
					if (matchTwo('<', '=', TokKind::LessEqual, t)) return t;
					if (matchTwo('>', '=', TokKind::GreaterEqual, t)) return t;
					if (matchTwo('~', '=', TokKind::Contains, t)) return t;
					if (c == '(') { ++m_pos; return Tok{ TokKind::LParen, "(", false }; }
					if (c == ')') { ++m_pos; return Tok{ TokKind::RParen, ")", false }; }
					if (c == '!') { ++m_pos; return Tok{ TokKind::Not, "!", false }; }
					if (c == '=') { ++m_pos; return Tok{ TokKind::Equal, "=", false }; }
					if (c == '<') { ++m_pos; return Tok{ TokKind::Less, "<", false }; }
					if (c == '>') { ++m_pos; return Tok{ TokKind::Greater, ">", false }; }
					if (c == '|') { ++m_pos; return Tok{ TokKind::Alternative, "|", false }; }
					if (c == '"' || c == '\'')
					{
						const char quote = c;
						++m_pos;
						std::string text;
						while (m_pos < m_src.size() && m_src[m_pos] != quote)
						{
							if (m_src[m_pos] == '\\' && m_pos + 1 < m_src.size())
								++m_pos;
							text.push_back(m_src[m_pos++]);
						}
						if (m_pos >= m_src.size() || m_src[m_pos] != quote)
							return Tok{ TokKind::Invalid, "unterminated string literal", false };
						++m_pos;
						return Tok{ TokKind::Word, text, true };
					}
					if (c == '&' || c == '~')
						return Tok{ TokKind::Invalid, std::string("unexpected operator '") + c + "'", false };
					std::string word;
					while (m_pos < m_src.size())
					{
						const char ch = m_src[m_pos];
						if (std::isspace(static_cast<unsigned char>(ch)) ||
							ch == '(' || ch == ')' || ch == '&' || ch == '|' ||
							ch == '!' || ch == '=' || ch == '<' || ch == '>' ||
							ch == '~' || ch == '"' || ch == '\'')
							break;
						word.push_back(ch);
						++m_pos;
					}
					return Tok{ TokKind::Word, word, false };
				}

			private:
				const std::string& m_src;
				size_t m_pos = 0;
			};
		}

		struct Expression::Node
		{
			enum class Kind { Comparison, Not, And, Or };
			Kind kind = Kind::Comparison;
			std::string variable;
			DisplayRuleExpression::ValueType type = DisplayRuleExpression::ValueType::Text;
			Op operation = Op::Equal;
			std::vector<std::string> expected;
			std::shared_ptr<const Node> left;
			std::shared_ptr<const Node> right;

			bool Evaluate(const DisplayRuleExpression::ValueLookup& lookup, bool& value, int& specificity) const
			{
				if (kind == Kind::Not)
				{
					if (!left->Evaluate(lookup, value, specificity))
						return false;
					value = !value;
					return true;
				}
				if (kind == Kind::And || kind == Kind::Or)
				{
					bool leftVal = false;
					bool rightVal = false;
					int leftSpec = 0;
					int rightSpec = 0;
					if (!left->Evaluate(lookup, leftVal, leftSpec) ||
						!right->Evaluate(lookup, rightVal, rightSpec))
						return false;
					if (kind == Kind::And)
					{
						value = leftVal && rightVal;
						specificity = leftSpec + rightSpec;
					}
					else
					{
						value = leftVal || rightVal;
						specificity = (leftVal && rightVal)
							? (std::max)(leftSpec, rightSpec)
							: (leftVal ? leftSpec : rightSpec);
					}
					return true;
				}

				specificity = variable == "key" ? 0 : 1;
				std::string actual;
				if (!lookup || !lookup(variable, actual) || actual.empty())
				{
					value = false;
					return true;
				}
				if (variable == "key")
				{
					std::string canonicalActual;
					if (RendererProfileConfig::CanonicalizeKeyChord(actual, canonicalActual))
						actual = canonicalActual;
				}
				else
				{
					actual = IsProfileSelVar(variable)
						? DisplayRuleExpression::NormalizeProfileComparisonName(actual)
						: ConfigFile::NormalizeName(actual);
				}
				if (type == DisplayRuleExpression::ValueType::Number)
				{
					double actualNum = 0.0;
					if (!DisplayRuleExpression::ParseNumber(actual, actualNum))
					{
						value = false;
						return true;
					}
					if (operation == Op::Equal || operation == Op::NotEqual)
					{
						bool eq = false;
						const double tol =
							(variable == "cadence" || variable == "actual_refresh" ||
							 variable == "requested_refresh" || variable == "previous_refresh") ? 0.0005 : 0.0;
						for (size_t i = 0; i < expected.size(); ++i)
						{
							double lo = 0.0;
							double hi = 0.0;
							DisplayRuleExpression::ParseNumberOrRange(expected[i], lo, hi);
							if (actualNum >= lo - tol && actualNum <= hi + tol)
								eq = true;
						}
						value = (operation == Op::Equal) ? eq : !eq;
						return true;
					}
					double expNum = 0.0;
					DisplayRuleExpression::ParseNumber(expected.front(), expNum);
					switch (operation)
					{
					case Op::Less: value = actualNum < expNum; break;
					case Op::LessEqual: value = actualNum <= expNum; break;
					case Op::Greater: value = actualNum > expNum; break;
					case Op::GreaterEqual: value = actualNum >= expNum; break;
					default: value = false; break;
					}
					return true;
				}
				if (operation == Op::Contains)
				{
					value = actual.find(expected.front()) != std::string::npos;
					return true;
				}
				const bool eq = std::find(expected.begin(), expected.end(), actual) != expected.end();
				value = (operation == Op::Equal) ? eq : !eq;
				return true;
			}
		};

		namespace
		{
			class VpvParser
			{
			public:
				VpvParser(const std::string& src, bool strict)
					: m_lexer(src), m_strict(strict) {}

				bool Parse(std::shared_ptr<const Expression::Node>& root,
					std::set<std::string>& variables, std::string& error)
				{
					m_vars = &variables;
					Advance();
					if (m_cur.kind == TokKind::End)
					{
						error = "expression is empty";
						return false;
					}
					if (!ParseOr(root, error))
						return false;
					if (m_cur.kind != TokKind::End)
					{
						error = "unexpected token '" + m_cur.text + "'";
						return false;
					}
					return true;
				}

			private:
				void Advance() { m_cur = m_lexer.Next(); }

				bool ParseOr(std::shared_ptr<const Expression::Node>& node, std::string& error)
				{
					if (!ParseAnd(node, error))
						return false;
					while (m_cur.kind == TokKind::Or)
					{
						Advance();
						std::shared_ptr<const Expression::Node> rhs;
						if (!ParseAnd(rhs, error))
							return false;
						std::shared_ptr<Expression::Node> combined(new Expression::Node());
						combined->kind = Expression::Node::Kind::Or;
						combined->left = node;
						combined->right = rhs;
						node = combined;
					}
					return true;
				}

				bool ParseAnd(std::shared_ptr<const Expression::Node>& node, std::string& error)
				{
					if (!ParseNot(node, error))
						return false;
					while (m_cur.kind == TokKind::And)
					{
						Advance();
						std::shared_ptr<const Expression::Node> rhs;
						if (!ParseNot(rhs, error))
							return false;
						std::shared_ptr<Expression::Node> combined(new Expression::Node());
						combined->kind = Expression::Node::Kind::And;
						combined->left = node;
						combined->right = rhs;
						node = combined;
					}
					return true;
				}

				bool ParseNot(std::shared_ptr<const Expression::Node>& node, std::string& error)
				{
					if (m_cur.kind == TokKind::Not)
					{
						Advance();
						std::shared_ptr<const Expression::Node> inner;
						if (!ParseNot(inner, error))
							return false;
						std::shared_ptr<Expression::Node> negated(new Expression::Node());
						negated->kind = Expression::Node::Kind::Not;
						negated->left = inner;
						node = negated;
						return true;
					}
					return ParsePrimary(node, error);
				}

				bool ParsePrimary(std::shared_ptr<const Expression::Node>& node, std::string& error)
				{
					if (m_cur.kind == TokKind::Invalid)
					{
						error = m_cur.text;
						return false;
					}
					if (m_cur.kind == TokKind::LParen)
					{
						Advance();
						if (!ParseOr(node, error))
							return false;
						if (m_cur.kind != TokKind::RParen)
						{
							error = "missing closing ')'";
							return false;
						}
						Advance();
						return true;
					}
					return ParseComparison(node, error);
				}

				bool ParseComparison(std::shared_ptr<const Expression::Node>& node, std::string& error)
				{
					if (m_cur.kind != TokKind::Word)
					{
						error = "expected a variable";
						return false;
					}
					const std::string ref = m_cur.text;
					std::string varText = ref;
					if (varText.size() >= 2 && varText[0] == '$' && varText[1] == '{')
					{
						if (varText.size() < 4 || varText.back() != '}')
						{
							error = "unterminated variable reference '" + ref + "'";
							return false;
						}
						varText = varText.substr(2, varText.size() - 3);
					}
					else if (!varText.empty() && varText.front() == '$')
					{
						varText.erase(0, 1);
					}
					const std::string variable = ConfigFile::NormalizeName(varText);
					DisplayRuleExpression::ValueType type = DisplayRuleExpression::ValueType::Text;
					if (!Vpv::RuleExpression::GetVariableType(variable, type))
					{
						error = "unknown variable '${" + variable + "}'";
						return false;
					}
					m_vars->insert(variable);
					Advance();

					Op op = Op::Equal;
					const std::string opText = m_cur.text;
					switch (m_cur.kind)
					{
					case TokKind::Contains: op = Op::Contains; Advance(); break;
					case TokKind::Equal: op = Op::Equal; Advance(); break;
					case TokKind::NotEqual: op = Op::NotEqual; Advance(); break;
					case TokKind::Less: op = Op::Less; Advance(); break;
					case TokKind::LessEqual: op = Op::LessEqual; Advance(); break;
					case TokKind::Greater: op = Op::Greater; Advance(); break;
					case TokKind::GreaterEqual: op = Op::GreaterEqual; Advance(); break;
					default:
						if (type != DisplayRuleExpression::ValueType::Boolean)
						{
							error = "expected comparison operator after '${" + variable + "}'";
							return false;
						}
						break;
					}
					if (m_strict && opText == "=")
					{
						error = "unified expressions require '==' rather than '='";
						return false;
					}

					std::vector<std::string> expected;
					std::vector<bool> quoted;
					if (m_cur.kind == TokKind::Word)
					{
						expected.push_back(variable == "key" ? m_cur.text :
							(IsProfileSelVar(variable)
								? DisplayRuleExpression::NormalizeProfileComparisonName(m_cur.text)
								: ConfigFile::NormalizeName(m_cur.text)));
						quoted.push_back(m_cur.quoted);
						Advance();
						while (m_cur.kind == TokKind::Alternative)
						{
							if (m_strict)
							{
								error = "unified expressions require full comparisons joined by '||'";
								return false;
							}
							Advance();
							if (m_cur.kind != TokKind::Word)
							{
								error = "expected value after '|'";
								return false;
							}
							expected.push_back(variable == "key" ? m_cur.text :
								(IsProfileSelVar(variable)
									? DisplayRuleExpression::NormalizeProfileComparisonName(m_cur.text)
									: ConfigFile::NormalizeName(m_cur.text)));
							quoted.push_back(m_cur.quoted);
							Advance();
						}
					}
					else if (type == DisplayRuleExpression::ValueType::Boolean && op == Op::Equal)
					{
						expected.push_back("true");
						quoted.push_back(false);
					}
					else
					{
						error = "expected comparison value for '${" + variable + "}'";
						return false;
					}

					if (op == Op::Contains)
					{
						if (type != DisplayRuleExpression::ValueType::Text || variable == "key")
						{
							error = "'${" + variable + "}' does not support ~=";
							return false;
						}
						if (expected.size() != 1 || !quoted.front() || expected.front().empty())
						{
							error = "~= requires exactly one non-empty quoted substring";
							return false;
						}
					}
					if (variable == "key")
					{
						if (op != Op::Equal || expected.size() != 1 || !quoted.front() ||
							!RendererProfileConfig::IsRegistrableKeyChord(expected.front()))
						{
							error = "'${key}' requires == with a single quoted registrable shortcut";
							return false;
						}
						std::string canonicalChord;
						if (RendererProfileConfig::CanonicalizeKeyChord(expected.front(), canonicalChord))
							expected.front() = canonicalChord;
					}
					if (type == DisplayRuleExpression::ValueType::Boolean)
					{
						for (size_t i = 0; i < expected.size(); ++i)
						{
							if (expected[i] != "true" && expected[i] != "false")
							{
								error = "'${" + variable + "}' accepts only true or false";
								return false;
							}
						}
					}
					if (type == DisplayRuleExpression::ValueType::Number)
					{
						if (op != Op::Equal && op != Op::NotEqual && expected.size() != 1)
						{
							error = "numeric comparisons accept exactly one value";
							return false;
						}
						for (size_t i = 0; i < expected.size(); ++i)
						{
							double lo = 0.0;
							double hi = 0.0;
							if (!DisplayRuleExpression::ParseNumberOrRange(expected[i], lo, hi))
							{
								error = "'${" + variable + "}' requires a numeric value";
								return false;
							}
							if (op != Op::Equal && op != Op::NotEqual && lo != hi)
							{
								error = "'${" + variable + "}' ranges are supported only with = or !=";
								return false;
							}
						}
					}
					else if (op != Op::Equal && op != Op::NotEqual && op != Op::Contains)
					{
						error = "'${" + variable + "}' supports only == and !=";
						return false;
					}

					std::shared_ptr<Expression::Node> cmp(new Expression::Node());
					cmp->kind = Expression::Node::Kind::Comparison;
					cmp->variable = variable;
					cmp->type = type;
					cmp->operation = op;
					cmp->expected = std::move(expected);
					node = cmp;
					return true;
				}

				VpvLexer m_lexer;
				bool m_strict = false;
				Tok m_cur;
				std::set<std::string>* m_vars = nullptr;
			};
		}

		bool IsVpvVariable(const std::string& name)
		{
			std::string norm = ConfigFile::NormalizeName(name);
			if (norm.size() > 9 && norm.compare(0, 9, "previous.") == 0)
				norm.erase(0, 9);
			return norm == "source" || norm == "content" || norm == "ambient" || norm == "hdr_inferred";
		}

		bool GetVariableType(const std::string& name, DisplayRuleExpression::ValueType& type)
		{
			std::string norm = ConfigFile::NormalizeName(name);
			if (norm.size() > 9 && norm.compare(0, 9, "previous.") == 0)
				norm.erase(0, 9);
			if (norm == "source" || norm == "content" || norm == "ambient")
			{
				type = DisplayRuleExpression::ValueType::Text;
				return true;
			}
			if (norm == "hdr_inferred")
			{
				type = DisplayRuleExpression::ValueType::Boolean;
				return true;
			}
			return DisplayRuleExpression::GetVariableType(name, type);
		}

		Expression::Expression() = default;
		Expression::~Expression() = default;
		Expression::Expression(const Expression&) = default;
		Expression& Expression::operator=(const Expression&) = default;
		Expression::Expression(Expression&&) noexcept = default;
		Expression& Expression::operator=(Expression&&) noexcept = default;

		bool Expression::Compile(const std::string& source, std::string& error, bool strict)
		{
			m_source = source;
			m_root.reset();
			m_variables.clear();
			error.clear();
			VpvParser parser(source, strict);
			return parser.Parse(m_root, m_variables, error);
		}

		bool Expression::Matches(const DisplayRuleExpression::ValueLookup& lookup, int& specificity, std::string& error) const
		{
			error.clear();
			specificity = 0;
			if (!m_root)
			{
				error = "expression was not compiled";
				return false;
			}
			bool matched = false;
			return m_root->Evaluate(lookup, matched, specificity) && matched;
		}

		bool Validate(const std::string& expression, std::string& error, bool strict)
		{
			Expression compiled;
			return compiled.Compile(expression, error, strict);
		}

		bool Matches(const std::string& expression, const DisplayRuleExpression::ValueLookup& lookup,
			int& specificity, std::string& error, bool strict)
		{
			Expression compiled;
			return compiled.Compile(expression, error, strict) &&
				compiled.Matches(lookup, specificity, error);
		}
	}

	namespace ProfileRules
	{
		namespace
		{
			bool IsChildRendererGroupName(const std::string& name)
			{
				return name == "input" || name == "scaling" || name == "motion" ||
					name == "viewport" || name == "zoom" || name == "color" ||
					name == "output" || name == "subtitles" || name == "input_processing";
			}

			std::mutex& ActiveRuleVariablesMutex()
			{
				static std::mutex m;
				return m;
			}

			RuleVariables& ActiveRuleVariablesStorage()
			{
				static RuleVariables vars;
				return vars;
			}

			bool ClassifySidecarRendererSection(
				const std::string& rawSection,
				std::string& groupOut,
				std::string& nameOut)
			{
				const std::string sec = ConfigFile::NormalizeName(rawSection);
				groupOut.clear();
				nameOut.clear();
				static const char* const kChildGroups[] = { "input", "scaling", "motion", "viewport" };
				for (size_t i = 0; i < 4; ++i)
				{
					const std::string group(kChildGroups[i]);
					const std::string vpPrefix = "vprenderer." + group + ".";
					if (sec.rfind(vpPrefix, 0) == 0 && sec.size() > vpPrefix.size())
					{
						groupOut = group;
						nameOut = sec.substr(vpPrefix.size());
						return true;
					}
					const std::string legacyPrefix = "profiles." + group + ".";
					if (sec.rfind(legacyPrefix, 0) == 0 && sec.size() > legacyPrefix.size())
					{
						groupOut = group;
						nameOut = sec.substr(legacyPrefix.size());
						return true;
					}
				}
				if (sec.rfind("profiles.display.", 0) == 0 && sec.size() > 17)
				{
					groupOut = "display";
					nameOut = sec.substr(17);
					return true;
				}
				if (sec.rfind("vprenderer.", 0) == 0 && sec.size() > 11)
				{
					const std::string rest = sec.substr(11);
					if (rest.find('.') == std::string::npos && !IsChildRendererGroupName(rest))
					{
						groupOut = "display";
						nameOut = rest;
						return true;
					}
				}
				return false;
			}

			bool ClassifySidecarQueueSection(
				const std::string& rawSection,
				std::string& nameOut)
			{
				const std::string sec = ConfigFile::NormalizeName(rawSection);
				nameOut.clear();
				if (sec.rfind("queue.", 0) == 0 && sec.size() > 6 && sec.find('.', 6) == std::string::npos)
				{
					nameOut = sec.substr(6);
					return true;
				}
				if (sec.rfind("profiles.queue.", 0) == 0 && sec.size() > 15 && sec.find('.', 15) == std::string::npos)
				{
					nameOut = sec.substr(15);
					return true;
				}
				return false;
			}
		}

		DisplayRuleExpression::ValueLookup WrapLookup(
			const DisplayRuleExpression::ValueLookup& base,
			const RuleVariables& vars)
		{
			return [base, vars](const std::string& rawName, std::string& result) -> bool
			{
				const std::string name = ConfigFile::NormalizeName(rawName);
				if (name == "source")
				{
					if (vars.source.empty())
						return base ? base(rawName, result) : false;
					result = vars.source;
					return true;
				}
				if (name == "ambient")
				{
					if (vars.ambient.empty())
						return base ? base(rawName, result) : false;
					result = vars.ambient;
					return true;
				}
				if (name == "content")
				{
					if (vars.content.empty())
						return base ? base(rawName, result) : false;
					result = vars.content;
					return true;
				}
				if (name == "hdr_inferred")
				{
					if (!vars.hasHdrInferred)
						return base ? base(rawName, result) : false;
					result = vars.hdrInferred ? "true" : "false";
					return true;
				}
				if (base && base(rawName, result))
					return true;
				if (name == "renderer" && !vars.renderer.empty())
				{
					result = vars.renderer;
					return true;
				}
				if (name == "actual_refresh" && std::isfinite(vars.actualRefreshHz) && vars.actualRefreshHz > 0.0)
				{
					std::ostringstream text;
					text.imbue(std::locale::classic());
					text.precision(17);
					text << vars.actualRefreshHz;
					result = text.str();
					return true;
				}
				return false;
			};
		}

		std::string SerializeRuleVariables(const RuleVariables& vars)
		{
			auto sanitize = [](std::string s) {
				for (size_t i = 0; i < s.size(); ++i)
				{
					if (s[i] == '\n' || s[i] == '\r' || s[i] == ';')
						s[i] = ' ';
				}
				return s;
			};
			std::ostringstream out;
			out.imbue(std::locale::classic());
			out << "source=" << sanitize(vars.source)
				<< ";ambient=" << sanitize(vars.ambient)
				<< ";content=" << sanitize(vars.content)
				<< ";hdr_inferred=" << (vars.hasHdrInferred ? (vars.hdrInferred ? "true" : "false") : "");
			if (!vars.renderer.empty())
				out << ";renderer=" << sanitize(vars.renderer);
			if (std::isfinite(vars.actualRefreshHz) && vars.actualRefreshHz > 0.0)
			{
				out.precision(17);
				out << ";actual_refresh=" << vars.actualRefreshHz;
			}
			return out.str();
		}

		bool ParseRuleVariables(const std::string& text, RuleVariables& out)
		{
			out = RuleVariables{};
			bool sawKnownKey = false;
			size_t start = 0;
			while (start <= text.size())
			{
				const size_t sep = text.find(';', start);
				const std::string token = text.substr(start, sep == std::string::npos ? std::string::npos : sep - start);
				const size_t eq = token.find('=');
				if (eq != std::string::npos)
				{
					const std::string key = ConfigFile::NormalizeName(token.substr(0, eq));
					const std::string val = ConfigFile::Trim(token.substr(eq + 1));
					if (key == "source")
					{
						out.source = ConfigFile::NormalizeName(val);
						sawKnownKey = true;
					}
					else if (key == "ambient")
					{
						out.ambient = ConfigFile::NormalizeName(val);
						sawKnownKey = true;
					}
					else if (key == "content")
					{
						out.content = ConfigFile::NormalizeName(val);
						sawKnownKey = true;
					}
					else if (key == "hdr_inferred")
					{
						const std::string norm = ConfigFile::NormalizeName(val);
						if (norm == "true" || norm == "1" || norm == "on")
						{
							out.hasHdrInferred = true;
							out.hdrInferred = true;
						}
						else if (norm == "false" || norm == "0" || norm == "off")
						{
							out.hasHdrInferred = true;
							out.hdrInferred = false;
						}
						else
						{
							out.hasHdrInferred = false;
							out.hdrInferred = false;
						}
						sawKnownKey = true;
					}
					else if (key == "renderer")
					{
						out.renderer = val;
						sawKnownKey = true;
					}
					else if (key == "actual_refresh")
					{
						std::istringstream iss(val);
						iss.imbue(std::locale::classic());
						double hz = 0.0;
						if ((iss >> hz) && (iss >> std::ws).eof() && std::isfinite(hz) && hz > 0.0)
							out.actualRefreshHz = hz;
						sawKnownKey = true;
					}
				}
				if (sep == std::string::npos)
					break;
				start = sep + 1;
			}
			return sawKnownKey;
		}

		void SetActiveRuleVariables(const RuleVariables& vars)
		{
			std::lock_guard<std::mutex> guard(ActiveRuleVariablesMutex());
			ActiveRuleVariablesStorage() = vars;
		}

		RuleVariables ActiveRuleVariables()
		{
			std::lock_guard<std::mutex> guard(ActiveRuleVariablesMutex());
			return ActiveRuleVariablesStorage();
		}

		bool SelectSidecarRendererSections(
			const ConfigFile& vpvConfig,
			const DisplayRuleExpression::ValueLookup& lookup,
			std::vector<MatchedSection>& outMatched,
			std::string* errorOut)
		{
			outMatched.clear();
			if (errorOut)
				errorOut->clear();

			struct BestMatch
			{
				bool matched = false;
				int specificity = -1;
				MatchedSection section;
			};
			// F15: preserve unmatched base ("default") sections separately so a more-specific
			// matched profile never drops [vprenderer.Default] / [vprenderer.<group>.Default].
			std::map<std::string, BestMatch> baseByGroup;
			std::map<std::string, BestMatch> bestByGroup;

			const std::vector<std::string> sections = vpvConfig.GetSectionNames();
			for (size_t i = 0; i < sections.size(); ++i)
			{
				std::string group;
				std::string name;
				if (!ClassifySidecarRendererSection(sections[i], group, name))
					continue;
				std::string whenRaw;
				const bool hasWhen = vpvConfig.TryGetString(sections[i], "when", whenRaw);
				const std::string whenTrimmed = hasWhen ? ConfigFile::Trim(whenRaw) : std::string();
				int specificity = 0;
				bool contentGated = false;
				if (whenTrimmed.empty())
				{
					if (name != "default" || hasWhen)
						continue;
					BestMatch& base = baseByGroup[group];
					base.matched = true;
					base.specificity = -1;
					base.section.group = group;
					base.section.name = name;
					base.section.section = ConfigFile::NormalizeName(sections[i]);
					base.section.contentGated = false;
					continue;
				}
				else
				{
					RuleExpression::Expression expr;
					std::string exprErr;
					if (!expr.Compile(whenTrimmed, exprErr, false))
					{
						if (errorOut && errorOut->empty())
							*errorOut = "[" + sections[i] + "] invalid when: " + exprErr;
						continue;
					}
					if (!expr.Matches(lookup, specificity, exprErr))
					{
						if (!exprErr.empty() && errorOut && errorOut->empty())
							*errorOut = exprErr;
						continue;
					}
					contentGated = expr.Variables().count("content") != 0;
				}
				BestMatch& best = bestByGroup[group];
				if (!best.matched || specificity > best.specificity)
				{
					best.matched = true;
					best.specificity = specificity;
					best.section.group = group;
					best.section.name = name;
					best.section.section = ConfigFile::NormalizeName(sections[i]);
					best.section.contentGated = contentGated;
				}
			}

			static const char* const kGroupOrder[] = { "display", "input", "scaling", "motion", "viewport" };
			for (size_t i = 0; i < 5; ++i)
			{
				const auto baseIt = baseByGroup.find(kGroupOrder[i]);
				if (baseIt != baseByGroup.end() && baseIt->second.matched)
					outMatched.push_back(baseIt->second.section);
				const auto it = bestByGroup.find(kGroupOrder[i]);
				if (it != bestByGroup.end() && it->second.matched &&
					(baseIt == baseByGroup.end() || !baseIt->second.matched ||
					 it->second.section.section != baseIt->second.section.section))
				{
					outMatched.push_back(it->second.section);
				}
			}
			return !outMatched.empty();
		}

		bool SelectSidecarQueueProfile(
			const ConfigFile& vpvConfig,
			const DisplayRuleExpression::ValueLookup& lookup,
			std::string& outProfileName,
			std::string& outSection,
			std::string* errorOut)
		{
			outProfileName.clear();
			outSection.clear();
			if (errorOut)
				errorOut->clear();

			bool matchedAny = false;
			int bestSpecificity = -1;
			const std::vector<std::string> sections = vpvConfig.GetSectionNames();
			for (size_t i = 0; i < sections.size(); ++i)
			{
				std::string name;
				if (!ClassifySidecarQueueSection(sections[i], name))
					continue;
				std::string whenRaw;
				if (!vpvConfig.TryGetString(sections[i], "when", whenRaw))
					continue;
				const std::string whenTrimmed = ConfigFile::Trim(whenRaw);
				if (whenTrimmed.empty())
					continue;
				RuleExpression::Expression expr;
				std::string exprErr;
				if (!expr.Compile(whenTrimmed, exprErr, false))
				{
					if (errorOut && errorOut->empty())
						*errorOut = "[" + sections[i] + "] invalid when: " + exprErr;
					continue;
				}
				int specificity = 0;
				if (!expr.Matches(lookup, specificity, exprErr))
				{
					if (!exprErr.empty() && errorOut && errorOut->empty())
						*errorOut = exprErr;
					continue;
				}
				if (!matchedAny || specificity > bestSpecificity)
				{
					matchedAny = true;
					bestSpecificity = specificity;
					outProfileName = name;
					outSection = ConfigFile::NormalizeName(sections[i]);
				}
			}
			return matchedAny;
		}

		bool ReadDisplayProfiles(const ConfigFile& config, Model& model, std::string& error)
		{
			model = Model{};
			error.clear();
			if (!Vpv::Schema::ValidateVpvConfig(config, error))
				return false;
			const std::vector<std::string> sections = config.GetSectionNames();
			for (size_t i = 0; i < sections.size(); ++i)
			{
				const std::string sec = ConfigFile::NormalizeName(sections[i]);
				if (sec.rfind("vprenderer.", 0) != 0)
					continue;
				const std::string name = sec.substr(11);
				if (name.empty() || name.find('.') != std::string::npos || IsChildRendererGroupName(name))
					continue;
				Profile profile;
				profile.name = name;
				profile.section = sec;
				if (const auto* values = config.GetSectionValues(sec))
				{
					for (auto it = values->begin(); it != values->end(); ++it)
					{
						if (it->first == "when")
							profile.when = it->second;
						else
							profile.settings[it->first] = it->second;
					}
				}
				if (!profile.when.empty())
				{
					std::string exprError;
					if (!profile.whenExpression.Compile(profile.when, exprError, true))
					{
						error = "[" + sec + "] invalid when: " + exprError;
						return false;
					}
					if (profile.whenExpression.Variables().count("content") != 0)
					{
						for (auto it = profile.settings.begin(); it != profile.settings.end(); ++it)
						{
							if (RendererProfileConfig::IsContentClassifierInput(it->first))
							{
								model.warnings.push_back("[profile display." + profile.name + "] " + it->first +
									" is ignored: the profile's when= reads content, which this key changes");
							}
						}
					}
				}
				else if (model.defaultProfile.empty())
				{
					model.defaultProfile = profile.name;
				}
				model.profiles.push_back(std::move(profile));
			}
			if (model.defaultProfile.empty() && !model.profiles.empty())
				model.defaultProfile = model.profiles.front().name;
			return true;
		}

		bool SelectDisplayProfile(const Model& model, const DisplayRuleExpression::ValueLookup& lookup,
			std::string& selectedProfile, std::string& error)
		{
			error.clear();
			selectedProfile = model.defaultProfile;
			int bestSpecificity = -1;
			for (size_t i = 0; i < model.profiles.size(); ++i)
			{
				const Profile& profile = model.profiles[i];
				if (profile.when.empty())
					continue;
				int specificity = 0;
				std::string exprError;
				if (profile.whenExpression.Matches(lookup, specificity, exprError))
				{
					if (specificity > bestSpecificity)
					{
						bestSpecificity = specificity;
						selectedProfile = profile.name;
					}
				}
				else if (!exprError.empty())
				{
					error = exprError;
					return false;
				}
			}
			return true;
		}
	}
}
