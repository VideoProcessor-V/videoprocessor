// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "VpvSidecarConfig.h"
#include "VpvProfilePolicy.h"

#include <ConfigFile.h>
#ifndef VP_CONFIGFILE_STANDALONE
#include <DebugLog.h>
#endif
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/host/MainSchemaHooks.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoices.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	std::string ParentDirA(const std::string& path)
	{
		const size_t slash = path.find_last_of("\\/");
		if (slash == std::string::npos)
			return std::string();
		return path.substr(0, slash);
	}

	std::wstring ParentDirW(const std::wstring& path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		if (slash == std::wstring::npos)
			return std::wstring();
		return path.substr(0, slash);
	}

	bool RegularFileExistsA(const std::string& path)
	{
		if (path.empty())
			return false;
		const DWORD attrs = GetFileAttributesA(path.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
	}

	bool RegularFileExistsW(const std::wstring& path)
	{
		if (path.empty())
			return false;
		const DWORD attrs = GetFileAttributesW(path.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
	}

	std::string FullPathLowerA(const std::string& path)
	{
		if (path.empty())
			return std::string();
		std::vector<char> buf(32768, '\0');
		const DWORD len = GetFullPathNameA(path.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
		std::string result = (len > 0 && len < buf.size()) ? std::string(buf.data(), len) : path;
		for (size_t i = 0; i < result.size(); ++i)
			result[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(result[i])));
		return result;
	}

	void LogSidecarNotice(const std::string& message)
	{
#ifndef VP_CONFIGFILE_STANDALONE
		DebugLog::Log("%s", message.c_str());
#else
		OutputDebugStringA((message + "\n").c_str());
#endif
	}

	std::string LowerTrimmed(const std::string& raw)
	{
		std::string value = ConfigFile::Trim(raw);
		for (size_t i = 0; i < value.size(); ++i)
			value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
		return value;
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

	bool IsQueueSectionName(const std::string& sec)
	{
		return sec == "queue" ||
			sec.rfind("queue.", 0) == 0 ||
			sec.rfind("profiles.queue.", 0) == 0;
	}

	bool WhenUsesVpvVariable(const std::string& rawValue)
	{
		const std::string trimmed = ConfigFile::Trim(rawValue);
		if (trimmed.empty())
			return false;
		Vpv::RuleExpression::Expression expr;
		std::string err;
		expr.Compile(trimmed, err, false);
		const std::set<std::string>& vars = expr.Variables();
		for (std::set<std::string>::const_iterator it = vars.begin(); it != vars.end(); ++it)
		{
			if (Vpv::RuleExpression::IsVpvVariable(*it))
				return true;
		}
		return false;
	}

	bool IsVpvShortcutKey(const std::string& key)
	{
		return key == "room_lights" ||
			key == "state_report" ||
			key == "raw_capture" ||
			key == "dv_compare_capture" ||
			key == "toggle_activity_toast" ||
			key == "global_hotkeys" ||
			key == "global_actions";
	}

	bool HasRuleKey(const std::vector<ConfigSchema::KeyRule>& rules, const std::string& key)
	{
		for (size_t i = 0; i < rules.size(); ++i)
		{
			if (rules[i].key == key)
				return true;
		}
		return false;
	}

	bool RendererSectionGroup(const std::string& sec, std::string& groupOut)
	{
		groupOut.clear();
		if (sec == "vprenderer" || sec == "vpvr.display" || sec == "display" ||
			sec.rfind("profiles.display.", 0) == 0)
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
			return sub != "input_processing" && sub != "color" && sub != "output" &&
				sub != "zoom" && sub != "subtitles";
		}
		return false;
	}
}

namespace Vpv
{
	namespace SidecarConfig
	{
		std::string ResolveVpvConfigPath(const std::string& hostConfigPath)
		{
			std::string effectiveHost = hostConfigPath;
			if (effectiveHost.empty())
				effectiveHost = ConfigFile::GetRendererConfigurationPath();

			const std::string parent = ParentDirA(effectiveHost);
			if (!parent.empty())
			{
				const char sep = (effectiveHost.find('/') != std::string::npos &&
					effectiveHost.find('\\') == std::string::npos) ? '/' : '\\';
				return parent + sep + kFilename;
			}

			// No directory component: match ConfigFile::DEFAULT_FILENAME resolution
			// (check executable directory and up to 2 parent levels for vpv.cfg or VideoProcessor.cfg,
			// otherwise resolve in working directory).
			char modulePath[MAX_PATH] = {};
			const DWORD moduleLen = GetModuleFileNameA(nullptr, modulePath, ARRAYSIZE(modulePath));
			if (moduleLen != 0 && moduleLen < ARRAYSIZE(modulePath))
			{
				std::string dir = ParentDirA(std::string(modulePath, moduleLen));
				for (int i = 0; i < 3 && !dir.empty(); ++i)
				{
					const std::string vpvCandidate = dir + "\\" + kFilename;
					if (RegularFileExistsA(vpvCandidate))
						return vpvCandidate;
					if (RegularFileExistsA(dir + "\\" + ConfigFile::DEFAULT_FILENAME))
						return vpvCandidate;
					dir = ParentDirA(dir);
				}
			}
			return std::string(kFilename);
		}

		std::wstring ResolveVpvConfigPathW(const std::wstring& hostConfigPath)
		{
			const std::wstring parent = ParentDirW(hostConfigPath);
			if (!parent.empty())
			{
				const wchar_t sep = (hostConfigPath.find(L'/') != std::wstring::npos &&
					hostConfigPath.find(L'\\') == std::wstring::npos) ? L'/' : L'\\';
				return parent + sep + L"vpv.cfg";
			}

			wchar_t modulePath[MAX_PATH] = {};
			const DWORD moduleLen = GetModuleFileNameW(nullptr, modulePath, ARRAYSIZE(modulePath));
			if (moduleLen != 0 && moduleLen < ARRAYSIZE(modulePath))
			{
				std::wstring dir = ParentDirW(std::wstring(modulePath, moduleLen));
				for (int i = 0; i < 3 && !dir.empty(); ++i)
				{
					const std::wstring vpvCandidate = dir + L"\\vpv.cfg";
					if (RegularFileExistsW(vpvCandidate))
						return vpvCandidate;
					if (RegularFileExistsW(dir + L"\\VideoProcessor.cfg"))
						return vpvCandidate;
					dir = ParentDirW(dir);
				}
			}
			return std::wstring(L"vpv.cfg");
		}

		bool SidecarExistsFor(const std::string& hostConfigPath)
		{
			return RegularFileExistsA(ResolveVpvConfigPath(hostConfigPath));
		}

		bool LoadEffective(
			const ConfigFile& hostConfig,
			ConfigFile& outVpvConfig,
			bool* usedLegacyFallback,
			std::string* errorOut)
		{
			if (usedLegacyFallback)
				*usedLegacyFallback = false;
			if (errorOut)
				errorOut->clear();

			const std::string hostPath = hostConfig.GetLoadedPath();
			if (hostPath.empty())
			{
				outVpvConfig = hostConfig;
				if (usedLegacyFallback)
					*usedLegacyFallback = true;
				return true;
			}

			const std::string vpvPath = ResolveVpvConfigPath(hostPath);
			const std::string hostFull = FullPathLowerA(hostPath);
			const std::string vpvFull = FullPathLowerA(vpvPath);
			if (!hostFull.empty() && hostFull == vpvFull)
			{
				outVpvConfig = hostConfig;
				return true;
			}

			if (RegularFileExistsA(vpvPath))
			{
				ConfigFile loaded;
				if (!loaded.Load(vpvPath, ConfigFile::ReadPolicy::Fresh))
				{
					const std::string msg = "vpv.cfg: failed to load '" + vpvPath + "'";
					LogSidecarNotice(msg);
					if (errorOut)
						*errorOut = msg;
					return false;
				}
				if (!loaded.GetWarnings().empty())
				{
					const std::string msg = "vpv.cfg: parse warning in '" + vpvPath + "': " +
						loaded.GetWarnings().front();
					LogSidecarNotice(msg);
					if (errorOut)
						*errorOut = msg;
					return false;
				}
				outVpvConfig = loaded;
				return true;
			}

			// Non-destructive legacy fallback in memory until the user saves to vpv.cfg.
			outVpvConfig = hostConfig;
			if (usedLegacyFallback)
				*usedLegacyFallback = true;

			{
				static std::mutex sLogMutex;
				static std::set<std::string> sLoggedPaths;
				const std::string key = vpvFull.empty() ? vpvPath : vpvFull;
				bool shouldLog = false;
				{
					std::lock_guard<std::mutex> guard(sLogMutex);
					shouldLog = sLoggedPaths.insert(key).second;
				}
				if (shouldLog)
				{
					LogSidecarNotice(
						"vpv.cfg: '" + vpvPath + "' not found; using non-destructive legacy fallback from '" +
						hostPath + "' until saved to vpv.cfg");
				}
			}
			return true;
		}

		bool ValidateVpvConfig(const ConfigFile& config, std::string& error)
		{
			return Vpv::Schema::ValidateVpvConfig(config, error);
		}

		bool IsVpvOwnedSection(const std::string& normalizedSection)
		{
			const std::string sec = ConfigFile::NormalizeName(normalizedSection);
			return sec == "vpv" ||
				sec == "vpv.camera" ||
				sec == "vpv.skeleton" ||
				sec == "ambient" ||
				LedDrive::OwnsSection(sec) ||
				Calibration::OwnsSection(sec);
		}

		bool IsVpvSharedKey(const std::string& normalizedSection,
			const std::string& normalizedKey)
		{
			const std::string sec = ConfigFile::NormalizeName(normalizedSection);
			const std::string key = ConfigFile::NormalizeName(normalizedKey);
			if (IsQueueSectionName(sec))
			{
				if (key == "active_picture_lookahead_frames")
					return true;
				if (key == "when" && sec != "queue")
					return true;
				return false;
			}
			std::string group;
			if (RendererSectionGroup(sec, group))
			{
				const bool allowChromaDither = group.empty() || group == "scaling";
				if (allowChromaDither && (key == "chroma_upscaler" || key == "dithering"))
					return true;
				if (key == "when")
					return true;
			}
			return false;
		}

		bool IsVpvOwnedKey(const std::string& normalizedSection,
			const std::string& normalizedKey,
			const std::string& rawValue)
		{
			const std::string sec = ConfigFile::NormalizeName(normalizedSection);
			const std::string key = ConfigFile::NormalizeName(normalizedKey);
			if (IsVpvOwnedSection(sec))
				return true;
			if (sec == "shortcuts")
				return IsVpvShortcutKey(key);
			if (sec == "general" || sec == "command_line")
				return key == "bounded_invalid_capture_recovery" ||
					HasRuleKey(MainConfigSchema::SchemaHooks::VpRules("general"), key);
			if (sec == "decklink")
				return key == "rgb_8bit_packing" || key == "rgb_10bit_packing" || key == "rgb_12bit_packing" ||
					HasRuleKey(MainConfigSchema::SchemaHooks::VpRules("decklink"), key);
			if (sec == "directshow.conversion")
				return key == "conversion_method" || key == "min_core_count" ||
					key == "max_core_count" || key == "chroma_downsampling";
			if (sec == "directshow.ppm")
				return key == "ppm";
			if (sec == "logging")
				return HasRuleKey(MainConfigSchema::SchemaHooks::VpRules("logging"), key);
			if (sec == "shader.standard" || sec.rfind("shader.standard.", 0) == 0)
				return key.rfind("param_", 0) == 0;
			if (IsQueueSectionName(sec))
			{
				if (HasRuleKey(MainConfigSchema::SchemaHooks::VpRules("queue"), key))
					return true;
				if (key == "active_picture_lookahead_frames")
				{
					const std::string val = LowerTrimmed(rawValue);
					return val == "auto" || val == "-1";
				}
				if (key == "when" && sec != "queue")
					return WhenUsesVpvVariable(rawValue);
				return false;
			}
			std::string group;
			if (RendererSectionGroup(sec, group))
			{
				if (key == "when")
					return WhenUsesVpvVariable(rawValue);
				if (RetiredSettings::FindKey(key) || RetiredSettings::FindVpvKey(key))
					return true;
				const bool allowChromaDither = group.empty() || group == "scaling";
				if (allowChromaDither && key == "chroma_upscaler")
				{
					const std::string normVal = LowerTrimmed(rawValue);
					return normVal == "auto" || normVal == "upscaler" || normVal == "catmull_rom";
				}
				if (allowChromaDither && key == "dithering")
				{
					const std::string normVal = LowerTrimmed(rawValue);
					if (normVal.empty() || Vpv::IsOriginalDither(normVal))
						return false;
					for (const Vpv::DitherChoice& choice : Vpv::VpvDitherChoices())
					{
						if (LowerTrimmed(choice.data) == normVal)
							return true;
					}
					return false;
				}
				using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
				if (!group.empty())
					return RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, rawValue) != Verdict::NotMine;
				static const char* const kGroups[] = { "input", "motion", "scaling", "viewport", "base" };
				for (size_t i = 0; i < 5; ++i)
				{
					if (RendererProfileConfig::ProfileSchemaHooks::Validate(kGroups[i], key, rawValue) != Verdict::NotMine)
						return true;
				}
			}
			return false;
		}

		void SplitMixedConfigText(
			const std::string& mixedText,
			std::string& outBillText,
			std::string& outVpvText)
		{
			outBillText.clear();
			outVpvText.clear();

			struct PendingVpvLine
			{
				std::string sectionHeader;
				std::string normSection;
				std::string line;
				bool isHeaderOnly = false;
				bool requireSectionVpvKey = false;
			};
			std::vector<PendingVpvLine> vpvLines;
			std::set<std::string> sectionsWithVpvContent;
			bool hasVpvOwned = false;

			std::istringstream input(mixedText);
			std::string rawLine;
			std::string currentHeader;
			std::string currentNormSection;
			bool currentSectionIsVpv = false;
			size_t lineNumber = 0;

			while (std::getline(input, rawLine))
			{
				++lineNumber;
				if (!rawLine.empty() && rawLine.back() == '\r')
					rawLine.pop_back();
				if (lineNumber == 1 && rawLine.size() >= 3 &&
					static_cast<unsigned char>(rawLine[0]) == 0xEF &&
					static_cast<unsigned char>(rawLine[1]) == 0xBB &&
					static_cast<unsigned char>(rawLine[2]) == 0xBF)
				{
					rawLine.erase(0, 3);
				}

				const std::string parsed = ConfigFile::Trim(StripConfigComment(rawLine));
				if (parsed.empty())
				{
					if (currentSectionIsVpv)
						vpvLines.push_back({ currentHeader, currentNormSection, rawLine, false, false });
					else
						outBillText += rawLine + "\n";
					continue;
				}

				if (parsed.front() == '[' && parsed.back() == ']' && parsed.size() >= 2)
				{
					currentHeader = ConfigFile::Trim(parsed.substr(1, parsed.size() - 2));
					currentNormSection = ConfigFile::NormalizeName(currentHeader);
					currentSectionIsVpv = IsVpvOwnedSection(currentNormSection);
					if (currentSectionIsVpv)
					{
						hasVpvOwned = true;
						sectionsWithVpvContent.insert(currentNormSection);
						vpvLines.push_back({ currentHeader, currentNormSection, std::string(), true, false });
					}
					else
					{
						outBillText += "[" + currentHeader + "]\n";
					}
					continue;
				}

				if (currentSectionIsVpv)
				{
					hasVpvOwned = true;
					sectionsWithVpvContent.insert(currentNormSection);
					vpvLines.push_back({ currentHeader, currentNormSection, rawLine, false, false });
					continue;
				}

				const size_t colonPos = parsed.find(':');
				const size_t equalPos = parsed.find('=');
				const size_t separatorPos =
					colonPos == std::string::npos ? equalPos :
					(equalPos == std::string::npos ? colonPos : (std::min)(colonPos, equalPos));
				if (separatorPos == std::string::npos || currentNormSection.empty())
				{
					outBillText += rawLine + "\n";
					continue;
				}

				const std::string normKey = ConfigFile::NormalizeName(parsed.substr(0, separatorPos));
				const std::string rawVal = ConfigFile::Trim(parsed.substr(separatorPos + 1));
				const bool toVpv =
					IsVpvOwnedKey(currentNormSection, normKey, rawVal) ||
					(normKey == "when" && WhenUsesVpvVariable(rawVal));
				if (toVpv)
				{
					hasVpvOwned = true;
					sectionsWithVpvContent.insert(currentNormSection);
					vpvLines.push_back({ currentHeader, currentNormSection, rawLine, false, false });
				}
				else
				{
					outBillText += rawLine + "\n";
					// When splitting a mixed single-file INI that produces a sibling vpv.cfg,
					// preserve all shared keys (chroma_upscaler, dithering,
					// active_picture_lookahead_frames, and conditional profile `when:` rules)
					// via IsVpvSharedKey so B2 single-authority and conditional profiles honour
					// what the mixed file set. Conditional `when:` rules are emitted only for
					// sections that actually contain at least one VP-V key in vpv.cfg.
					if (IsVpvSharedKey(currentNormSection, normKey))
					{
						const bool isWhenRule = (normKey == "when");
						if (!isWhenRule)
							sectionsWithVpvContent.insert(currentNormSection);
						vpvLines.push_back({ currentHeader, currentNormSection, rawLine, false, isWhenRule });
					}
				}
			}

			if (!hasVpvOwned)
				return;

			std::string emittedHeader;
			bool headerActive = false;
			for (const PendingVpvLine& item : vpvLines)
			{
				if (item.requireSectionVpvKey &&
					sectionsWithVpvContent.find(item.normSection) == sectionsWithVpvContent.end())
				{
					continue;
				}
				if (!item.sectionHeader.empty() && (!headerActive || emittedHeader != item.sectionHeader))
				{
					outVpvText += "[" + item.sectionHeader + "]\n";
					emittedHeader = item.sectionHeader;
					headerActive = true;
				}
				if (!item.isHeaderOnly)
					outVpvText += item.line + "\n";
			}
		}
	}
}
