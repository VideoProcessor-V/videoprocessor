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
#include <ConfigurationIdentity.h>
#include <RendererProfileConfig.h>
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
#include <atomic>
#include <cctype>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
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

	std::wstring CanonicalFullLongPathLowerW(const std::wstring& pathW)
	{
		if (pathW.empty())
			return std::wstring();
		std::vector<wchar_t> fullBuf(32768, L'\0');
		const DWORD fullLen = GetFullPathNameW(pathW.c_str(), static_cast<DWORD>(fullBuf.size()), fullBuf.data(), nullptr);
		std::wstring result = (fullLen > 0 && fullLen < fullBuf.size())
			? std::wstring(fullBuf.data(), fullLen)
			: pathW;
		std::vector<wchar_t> longBuf(32768, L'\0');
		const DWORD longLen = GetLongPathNameW(result.c_str(), longBuf.data(), static_cast<DWORD>(longBuf.size()));
		if (longLen > 0 && longLen < longBuf.size())
			result.assign(longBuf.data(), longLen);
		for (size_t i = 0; i < result.size(); ++i)
		{
			if (result[i] == L'/')
				result[i] = L'\\';
			result[i] = static_cast<wchar_t>(towlower(result[i]));
		}
		return result;
	}

	std::string FullPathLowerWToUtf8(const std::wstring& pathW)
	{
		return Vpv::SidecarConfig::WidePathToUtf8(CanonicalFullLongPathLowerW(pathW));
	}

	std::string FullPathLowerA(const std::string& path)
	{
		if (path.empty())
			return std::string();
		const std::wstring wide = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(path);
		if (!wide.empty())
		{
			const std::string canon = FullPathLowerWToUtf8(wide);
			if (!canon.empty())
				return canon;
		}
		std::vector<char> buf(32768, '\0');
		const DWORD len = GetFullPathNameA(path.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
		std::string result = (len > 0 && len < buf.size()) ? std::string(buf.data(), len) : path;
		for (size_t i = 0; i < result.size(); ++i)
		{
			if (result[i] == '/')
				result[i] = '\\';
			result[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(result[i])));
		}
		return result;
	}

	std::string BasenameLowerA(const std::string& path)
	{
		const size_t slash = path.find_last_of("\\/");
		std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
		for (size_t i = 0; i < base.size(); ++i)
			base[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(base[i])));
		return base;
	}

	bool IsSidecarOrStagedBaseLowerA(const std::string& base)
	{
		if (base.empty())
			return false;
		return base == "vpv.cfg" ||
			base.compare(0, 8, "vpv.cfg.") == 0 ||
			base.compare(0, 9, ".vpv-val-") == 0 ||
			base.compare(0, 14, "vpv-wide-load-") == 0 ||
			base.compare(0, 10, "vpv_clean_") == 0 ||
			base.compare(0, 15, "vpv_shader_val_") == 0 ||
			base == "vpv-validate.cfg";
	}

	bool IsSidecarOrStagedVpvPath(const std::string& path)
	{
		if (IsSidecarOrStagedBaseLowerA(BasenameLowerA(path)))
			return true;
		const std::string canon = FullPathLowerA(path);
		return !canon.empty() && IsSidecarOrStagedBaseLowerA(BasenameLowerA(canon));
	}

	bool IsSidecarOrStagedVpvPathW(const std::wstring& pathW)
	{
		if (pathW.empty())
			return false;
		const std::string utf8 = Vpv::SidecarConfig::WidePathToUtf8(pathW);
		if (IsSidecarOrStagedBaseLowerA(BasenameLowerA(utf8)))
			return true;
		const std::string canon = FullPathLowerWToUtf8(pathW);
		return !canon.empty() && IsSidecarOrStagedBaseLowerA(BasenameLowerA(canon));
	}

	thread_local bool g_suppressUnsplitExtraction = false;
	thread_local std::string g_scopedActiveHostConfigKey;

	struct ActiveHostConfigRegistry
	{
		std::mutex mutex;
		std::set<std::string> keys;
	};

	ActiveHostConfigRegistry& GetActiveHostConfigRegistry()
	{
		static ActiveHostConfigRegistry reg;
		return reg;
	}

	// Bill's ConfigEditorCore::ValidateCandidate writes "<config>.vpconfig-validate.tmp" beside the
	// active config file (ConfigEditorCore.cpp:628). Accept an exact registered path OR a registered
	// path followed by this exact suffix (nothing else).
	constexpr const char kConfigValidateTmpSuffix[] = ".vpconfig-validate.tmp";

	bool IsExactOrValidateTmpMatch(const std::string& candidate, const std::string& registered)
	{
		if (registered.empty() || candidate.empty())
			return false;
		if (candidate == registered)
			return true;
		const size_t suffixLen = sizeof(kConfigValidateTmpSuffix) - 1;
		return candidate.size() == registered.size() + suffixLen &&
			candidate.compare(0, registered.size(), registered) == 0 &&
			candidate.compare(registered.size(), suffixLen, kConfigValidateTmpSuffix) == 0;
	}

	bool IsRegisteredActiveHostConfigPath(const std::string& canonicalKey)
	{
		if (canonicalKey.empty())
			return false;
		if (IsExactOrValidateTmpMatch(canonicalKey, g_scopedActiveHostConfigKey))
			return true;
		const std::string configuredRenderer = ConfigFile::GetRendererConfigurationPath();
		if (!configuredRenderer.empty() && IsExactOrValidateTmpMatch(canonicalKey, FullPathLowerA(configuredRenderer)))
			return true;
		ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
		std::lock_guard<std::mutex> lock(reg.mutex);
		for (std::set<std::string>::const_iterator it = reg.keys.begin(); it != reg.keys.end(); ++it)
		{
			if (IsExactOrValidateTmpMatch(canonicalKey, *it))
				return true;
		}
		return false;
	}

	// Delegate to Vpv::SidecarConfig::IsBillIncompatibleVpvKey (defined below) so
	// ExtractUnsplitVpvFromHostConfig, LoadEffective, and SplitMixedConfigText share
	// one authoritative Bill-compatibility check.
	bool IsBillIncompatibleVpvKey(
		const std::string& normSec,
		const std::string& normKey,
		const std::string& rawValue)
	{
		return Vpv::SidecarConfig::IsBillIncompatibleVpvKey(normSec, normKey, rawValue);
	}

	struct InMemoryConfigBuildPayload
	{
		const std::map<std::string, std::map<std::string, std::string>>* sections = nullptr;
		const std::vector<std::string>* sectionOrder = nullptr;
		uint64_t contentIdentity = ConfigurationIdentity::Seed;
		bool applied = false;
	};

	thread_local InMemoryConfigBuildPayload* g_inMemoryConfigBuild = nullptr;

	struct UnsplitVpvEntry
	{
		uint64_t contentIdentity = 0;
		std::vector<std::string> sectionOrder;
		std::map<std::string, std::map<std::string, std::string>> sections;
	};

	struct UnsplitVpvStash
	{
		std::mutex mutex;
		std::unordered_map<std::string, UnsplitVpvEntry> entries;
	};

	UnsplitVpvStash& GetUnsplitVpvStash()
	{
		static UnsplitVpvStash stash;
		return stash;
	}

	struct UncopiedKeyWarningStore
	{
		std::mutex mutex;
		std::unordered_map<std::string, std::string> warningsByVpvPath;
	};

	UncopiedKeyWarningStore& GetUncopiedKeyWarningStore()
	{
		static UncopiedKeyWarningStore store;
		return store;
	}

	std::string ResolveNulDevicePath()
	{
		char winDir[MAX_PATH] = {};
		const UINT len = GetWindowsDirectoryA(winDir, ARRAYSIZE(winDir));
		if (len >= 2 && std::isalpha(static_cast<unsigned char>(winDir[0])) && winDir[1] == ':')
			return std::string(1, winDir[0]) + ":\\NUL";
		return std::string("NUL");
	}

	uint64_t ComputeSectionsIdentity(
		const std::vector<std::string>& order,
		const std::map<std::string, std::map<std::string, std::string>>& sections)
	{
		uint64_t hash = ConfigurationIdentity::Seed;
		for (size_t i = 0; i < order.size(); ++i)
		{
			const std::map<std::string, std::map<std::string, std::string>>::const_iterator it =
				sections.find(order[i]);
			if (it == sections.end())
				continue;
			ConfigurationIdentity::AppendLine(hash, "[" + order[i] + "]");
			for (std::map<std::string, std::string>::const_iterator kv = it->second.begin();
				kv != it->second.end(); ++kv)
			{
				ConfigurationIdentity::AppendLine(hash, kv->first + ": " + kv->second);
			}
		}
		return hash;
	}

	bool TryGetUnsplitVpvStash(
		const std::string& hostPath,
		uint64_t contentIdentity,
		UnsplitVpvEntry& outEntry)
	{
		const std::string key = FullPathLowerA(hostPath);
		if (key.empty())
			return false;
		UnsplitVpvStash& stash = GetUnsplitVpvStash();
		std::lock_guard<std::mutex> lock(stash.mutex);
		const std::unordered_map<std::string, UnsplitVpvEntry>::const_iterator it = stash.entries.find(key);
		if (it == stash.entries.end())
			return false;
		if (contentIdentity != 0 && it->second.contentIdentity != 0 &&
			it->second.contentIdentity != contentIdentity)
			return false;
		outEntry = it->second;
		return true;
	}

	void SetUncopiedKeyWarningForVpvPath(const std::string& vpvKey, const std::string& warning)
	{
		if (vpvKey.empty())
			return;
		UncopiedKeyWarningStore& store = GetUncopiedKeyWarningStore();
		std::lock_guard<std::mutex> lock(store.mutex);
		if (warning.empty())
			store.warningsByVpvPath.erase(vpvKey);
		else
		{
			if (store.warningsByVpvPath.size() >= 256 && store.warningsByVpvPath.find(vpvKey) == store.warningsByVpvPath.end())
				store.warningsByVpvPath.clear();
			store.warningsByVpvPath[vpvKey] = warning;
		}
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

	bool WhenUsesValidVpvVariable(const std::string& rawValue)
	{
		const std::string trimmed = ConfigFile::Trim(rawValue);
		if (trimmed.empty())
			return false;
		Vpv::RuleExpression::Expression expr;
		std::string err;
		if (!expr.Compile(trimmed, err, false))
			return false;
		const std::set<std::string>& vars = expr.Variables();
		for (std::set<std::string>::const_iterator it = vars.begin(); it != vars.end(); ++it)
		{
			if (Vpv::RuleExpression::IsVpvVariable(*it))
				return true;
		}
		return false;
	}

	bool ValidateVpStartupRule(const char* listName, const std::string& normKey, const std::string& rawValue)
	{
		const std::vector<ConfigSchema::KeyRule> rules = MainConfigSchema::SchemaHooks::VpRules(listName);
		for (size_t i = 0; i < rules.size(); ++i)
		{
			if (rules[i].key == normKey)
				return !rules[i].validator || rules[i].validator(rawValue);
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
			std::wstring effectiveHost = hostConfigPath;
			if (effectiveHost.empty())
			{
				const std::string configured = ConfigFile::GetRendererConfigurationPath();
				if (!configured.empty())
					effectiveHost = DecodeUtf8OrAcpPathToWide(configured);
			}
			const std::wstring parent = ParentDirW(effectiveHost);
			if (!parent.empty())
			{
				const wchar_t sep = (effectiveHost.find(L'/') != std::wstring::npos &&
					effectiveHost.find(L'\\') == std::wstring::npos) ? L'/' : L'\\';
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
			if (RegularFileExistsA(ResolveVpvConfigPath(hostConfigPath)))
				return true;
			return RegularFileExistsW(ResolveVpvConfigPathW(DecodeUtf8OrAcpPathToWide(hostConfigPath)));
		}

		bool SidecarExistsForW(const std::wstring& hostConfigPath)
		{
			return RegularFileExistsW(ResolveVpvConfigPathW(hostConfigPath));
		}

		std::string WidePathToUtf8(const std::wstring& pathW)
		{
			if (pathW.empty())
				return std::string();
			const int req = WideCharToMultiByte(
				CP_UTF8, 0, pathW.c_str(), static_cast<int>(pathW.size()),
				nullptr, 0, nullptr, nullptr);
			if (req <= 0)
				return std::string();
			std::string out(static_cast<size_t>(req), '\0');
			WideCharToMultiByte(
				CP_UTF8, 0, pathW.c_str(), static_cast<int>(pathW.size()),
				&out[0], req, nullptr, nullptr);
			return out;
		}

		std::wstring DecodeUtf8OrAcpPathToWide(const std::string& path)
		{
			if (path.empty())
				return std::wstring();
			int req = MultiByteToWideChar(
				CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), nullptr, 0);
			UINT cp = CP_UTF8;
			DWORD flags = MB_ERR_INVALID_CHARS;
			if (req <= 0)
			{
				cp = CP_ACP;
				flags = 0;
				req = MultiByteToWideChar(
					CP_ACP, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
			}
			if (req <= 0)
				return std::wstring(path.begin(), path.end());
			std::wstring wide(static_cast<size_t>(req), L'\0');
			MultiByteToWideChar(
				cp, flags, path.data(), static_cast<int>(path.size()), &wide[0], req);
			return wide;
		}

		bool ReadConfigRawBytesW(const std::wstring& pathW, std::string& outBytes)
		{
			outBytes.clear();
			if (pathW.empty() || !RegularFileExistsW(pathW))
				return false;
			const HANDLE hIn = CreateFileW(
				pathW.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hIn == INVALID_HANDLE_VALUE)
				return false;
			LARGE_INTEGER fileSize{};
			if (!GetFileSizeEx(hIn, &fileSize) || fileSize.QuadPart < 0 || fileSize.QuadPart > (64LL * 1024LL * 1024LL))
			{
				CloseHandle(hIn);
				return false;
			}
			outBytes.resize(static_cast<size_t>(fileSize.QuadPart), '\0');
			size_t off = 0;
			while (off < outBytes.size())
			{
				DWORD got = 0;
				const size_t rem = outBytes.size() - off;
				const DWORD want = rem > 0x40000000u ? 0x40000000u : static_cast<DWORD>(rem);
				if (!ReadFile(hIn, &outBytes[off], want, &got, nullptr) || got == 0)
				{
					CloseHandle(hIn);
					outBytes.clear();
					return false;
				}
				off += got;
			}
			CloseHandle(hIn);
			return true;
		}

		bool LoadConfigFileW(
			const std::wstring& configPathW,
			ConfigFile& outConfig,
			const std::wstring& logicalPathOverrideW)
		{
			if (configPathW.empty() || !RegularFileExistsW(configPathW))
				return false;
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

			const std::wstring& logicalW = logicalPathOverrideW.empty() ? configPathW : logicalPathOverrideW;
			struct SuppressUnsplitScope
			{
				bool prev;
				explicit SuppressUnsplitScope(bool suppress)
					: prev(g_suppressUnsplitExtraction)
				{
					if (suppress)
						g_suppressUnsplitExtraction = true;
				}
				~SuppressUnsplitScope()
				{
					g_suppressUnsplitExtraction = prev;
				}
			} suppressScope(IsSidecarOrStagedVpvPathW(logicalW) || IsSidecarOrStagedVpvPathW(configPathW));

			std::string logicalStr = tryNarrowAcp(logicalW);
			if (logicalStr.empty())
				logicalStr = WidePathToUtf8(logicalW);

			std::string directNarrow = tryNarrowAcp(configPathW);
			if (directNarrow.empty())
			{
				wchar_t shortBuf[MAX_PATH * 4] = {};
				const DWORD shortLen = GetShortPathNameW(configPathW.c_str(), shortBuf, ARRAYSIZE(shortBuf));
				if (shortLen > 0 && shortLen < ARRAYSIZE(shortBuf))
					directNarrow = tryNarrowAcp(std::wstring(shortBuf, shortLen));
			}
			if (!directNarrow.empty())
			{
				if (logicalPathOverrideW.empty() && logicalStr == directNarrow)
					return outConfig.Load(directNarrow, ConfigFile::ReadPolicy::Fresh);
				return outConfig.LoadStagedCandidate(
					directNarrow,
					logicalStr.empty() ? directNarrow : logicalStr,
					ConfigFile::ReadPolicy::Fresh);
			}

			// Non-ACP path on a volume with 8.3 short names disabled: read raw bytes via UTF-16
			// CreateFileW and parse via an ACP-safe temporary file while preserving logicalStr.
			std::string rawBytes;
			if (!ReadConfigRawBytesW(configPathW, rawBytes))
				return false;

			std::vector<std::wstring> candidateDirs;
			wchar_t tempDirBuf[MAX_PATH * 4] = {};
			const DWORD tempLen = GetTempPathW(ARRAYSIZE(tempDirBuf), tempDirBuf);
			if (tempLen > 0 && tempLen < ARRAYSIZE(tempDirBuf))
			{
				candidateDirs.emplace_back(tempDirBuf, tempLen);
				wchar_t shortTemp[MAX_PATH * 4] = {};
				const DWORD stLen = GetShortPathNameW(tempDirBuf, shortTemp, ARRAYSIZE(shortTemp));
				if (stLen > 0 && stLen < ARRAYSIZE(shortTemp))
					candidateDirs.emplace_back(shortTemp, stLen);
			}
			wchar_t winDirBuf[MAX_PATH * 2] = {};
			const DWORD winLen = GetWindowsDirectoryW(winDirBuf, ARRAYSIZE(winDirBuf));
			if (winLen > 0 && winLen < ARRAYSIZE(winDirBuf))
				candidateDirs.push_back(std::wstring(winDirBuf, winLen) + L"\\Temp\\");

			std::wstring chosenDirW;
			std::string chosenDirA;
			for (size_t i = 0; i < candidateDirs.size(); ++i)
			{
				std::wstring d = candidateDirs[i];
				if (!d.empty() && d.back() != L'\\' && d.back() != L'/')
					d.push_back(L'\\');
				const DWORD attrs = GetFileAttributesW(d.c_str());
				if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
					continue;
				const std::string narrowD = tryNarrowAcp(d);
				if (!narrowD.empty())
				{
					chosenDirW = d;
					chosenDirA = narrowD;
					break;
				}
			}
			if (chosenDirW.empty())
				return false;

			static std::atomic<unsigned int> sStageSeq(0u);
			const unsigned int seq = sStageSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
			const std::string leaf = "vpv-wide-load-" + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(GetCurrentThreadId()) + "-" + std::to_string(seq) + ".cfg";
			const std::wstring stageW = chosenDirW + std::wstring(leaf.begin(), leaf.end());
			const std::string stageA = chosenDirA + leaf;

			const HANDLE hOut = CreateFileW(
				stageW.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hOut == INVALID_HANDLE_VALUE)
				return false;
			bool writeOk = true;
			size_t writeOff = 0;
			while (writeOff < rawBytes.size())
			{
				DWORD wrote = 0;
				const size_t rem = rawBytes.size() - writeOff;
				const DWORD chunk = rem > 0x40000000u ? 0x40000000u : static_cast<DWORD>(rem);
				if (!WriteFile(hOut, rawBytes.data() + writeOff, chunk, &wrote, nullptr) || wrote != chunk)
				{
					writeOk = false;
					break;
				}
				writeOff += wrote;
			}
			CloseHandle(hOut);
			if (!writeOk)
			{
				DeleteFileW(stageW.c_str());
				return false;
			}
			const bool loaded = outConfig.LoadStagedCandidate(
				stageA,
				logicalStr.empty() ? stageA : logicalStr,
				ConfigFile::ReadPolicy::Fresh);
			DeleteFileW(stageW.c_str());
			return loaded;
		}

		bool LoadConfigFileUtf8OrAcp(const std::string& path, ConfigFile& outConfig)
		{
			if (path.empty())
				return false;
			if (RegularFileExistsA(path) && outConfig.Load(path, ConfigFile::ReadPolicy::Fresh))
				return true;
			return LoadConfigFileW(DecodeUtf8OrAcpPathToWide(path), outConfig);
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

			const std::wstring hostPathW = DecodeUtf8OrAcpPathToWide(hostPath);
			const std::wstring vpvPathW = ResolveVpvConfigPathW(hostPathW);
			const bool existsNarrow = RegularFileExistsA(vpvPath);
			const bool existsWide = !existsNarrow && RegularFileExistsW(vpvPathW);
			if (existsNarrow || existsWide)
			{
				ConfigFile loaded;
				const bool loadOk = existsNarrow
					? loaded.Load(vpvPath, ConfigFile::ReadPolicy::Fresh)
					: LoadConfigFileW(vpvPathW, loaded);
				if (!loadOk)
				{
					const std::string msg = "vpv.cfg: failed to load '" + vpvPath + "'";
					LogSidecarNotice(msg);
					if (errorOut)
						*errorOut = msg;
					return false;
				}
				if (!loaded.GetWarnings().empty())
				{
					std::string detail = loaded.GetWarnings().front();
					// F6: include the exact bad line text when ConfigFile reported "Line N: ...".
					if (detail.compare(0, 5, "Line ") == 0)
					{
						size_t colon = detail.find(':');
						if (colon != std::string::npos && colon > 5)
						{
							size_t badLineNo = 0;
							bool okNum = true;
							for (size_t i = 5; i < colon; ++i)
							{
								const unsigned char ch = static_cast<unsigned char>(detail[i]);
								if (ch < '0' || ch > '9') { okNum = false; break; }
								badLineNo = badLineNo * 10u + static_cast<size_t>(ch - '0');
							}
							if (okNum && badLineNo > 0)
							{
								std::string rawBytes;
								if (ReadConfigRawBytesW(existsNarrow ? DecodeUtf8OrAcpPathToWide(vpvPath) : vpvPathW, rawBytes))
								{
									std::istringstream iss(rawBytes);
									std::string fileLine;
									for (size_t ln = 1; ln <= badLineNo && std::getline(iss, fileLine); ++ln)
									{
										if (ln == badLineNo)
										{
											while (!fileLine.empty() && (fileLine.back() == '\r' || fileLine.back() == '\n'))
												fileLine.pop_back();
											if (!fileLine.empty())
												detail += " [text: " + fileLine + "]";
										}
									}
								}
							}
						}
					}
					const std::string msg = "vpv.cfg: parse warning in '" + vpvPath + "': " + detail;
					LogSidecarNotice(msg);
					if (errorOut)
						*errorOut = msg;
					return false;
				}
				outVpvConfig = loaded;
				// F107 / S4: warn (non-blocking, logged AND surfaced on screen) when VideoProcessor.cfg
				// still contains uncopied VP-V-owned keys while vpv.cfg exists — including keys extracted
				// in memory from an unsplit mixed host file by GRANT-F7B.
				{
					size_t uncopiedCount = 0;
					std::string sampleKeys;
					std::set<std::pair<std::string, std::string>> seenUncopied;
					auto recordUncopied = [&](const std::string& sec, const std::string& key, const std::string& display) {
						if (!seenUncopied.insert(std::make_pair(sec, key)).second)
							return;
						if (uncopiedCount < 8)
						{
							if (!sampleKeys.empty())
								sampleKeys += ", ";
							sampleKeys += display;
						}
						++uncopiedCount;
					};
					auto scanSectionsForUncopied = [&](
						const std::vector<std::string>& secNames,
						const std::map<std::string, std::map<std::string, std::string>>* mapPtr,
						const ConfigFile* cfgPtr) {
						for (size_t si = 0; si < secNames.size(); ++si)
						{
							const std::string& sec = secNames[si];
							const std::string normSec = ConfigFile::NormalizeName(sec);
							const bool wholeSection = IsVpvOwnedSection(normSec);
							const std::map<std::string, std::string>* vals = nullptr;
							if (mapPtr)
							{
								const auto it = mapPtr->find(sec);
								if (it != mapPtr->end())
									vals = &it->second;
							}
							else if (cfgPtr)
							{
								vals = cfgPtr->GetSectionValues(sec);
							}
							if (!vals || vals->empty())
							{
								if (wholeSection && !loaded.HasSection(sec))
									recordUncopied(normSec, std::string(), "[" + sec + "]");
								continue;
							}
							for (std::map<std::string, std::string>::const_iterator kv = vals->begin();
								kv != vals->end(); ++kv)
							{
								const std::string normKey = ConfigFile::NormalizeName(kv->first);
								const bool owned = wholeSection || IsBillIncompatibleVpvKey(normSec, normKey, kv->second);
								if (!owned && IsVpvSharedKey(normSec, normKey))
									continue;
								if (!owned)
									continue;
								std::string existingVpvVal;
								if (loaded.TryGetString(sec, kv->first, existingVpvVal))
									continue;
								recordUncopied(normSec, normKey, sec + "." + kv->first);
							}
						}
					};
					scanSectionsForUncopied(hostConfig.GetSectionNames(), nullptr, &hostConfig);
					UnsplitVpvEntry stashed;
					if (TryGetUnsplitVpvStash(hostPath, hostConfig.GetContentIdentity(), stashed))
						scanSectionsForUncopied(stashed.sectionOrder, &stashed.sections, nullptr);

					const std::string vpvWarnKey = vpvFull.empty() ? FullPathLowerA(vpvPath) : vpvFull;
					if (uncopiedCount > 0)
					{
						const std::string warningDetail =
							"host VideoProcessor.cfg still contains " + std::to_string(uncopiedCount) +
							" uncopied VP-V key(s) (" + sampleKeys +
							(uncopiedCount > 8 ? ", ..." : "") +
							"); run Config migration to review";
						SetUncopiedKeyWarningForVpvPath(vpvWarnKey, warningDetail);
						static std::mutex sUncopiedLogMutex;
						static std::set<std::string> sLoggedUncopied;
						const std::string logKey = vpvWarnKey + "|" +
							std::to_string(uncopiedCount) + "|" + sampleKeys;
						bool shouldLog = false;
						{
							std::lock_guard<std::mutex> guard(sUncopiedLogMutex);
							shouldLog = sLoggedUncopied.insert(logKey).second;
						}
						if (shouldLog)
							LogSidecarNotice("vpv.cfg: " + warningDetail);
					}
					else
					{
						SetUncopiedKeyWarningForVpvPath(vpvWarnKey, std::string());
					}
				}
				return true;
			}

			// Non-destructive legacy fallback in memory until the user saves to vpv.cfg.
			SetUncopiedKeyWarningForVpvPath(vpvFull.empty() ? FullPathLowerA(vpvPath) : vpvFull, std::string());
			UnsplitVpvEntry stashed;
			if (TryGetUnsplitVpvStash(hostPath, hostConfig.GetContentIdentity(), stashed))
			{
				// F7 (GRANT-F7B): restore the in-memory VP-V sections and keys extracted from
				// this unsplit mixed host file on top of hostConfig's Bill/shared sections.
				std::vector<std::string> mergedOrder;
				std::set<std::string> seenSec;
				std::map<std::string, std::map<std::string, std::string>> mergedSections;
				const std::vector<std::string> hostSections = hostConfig.GetSectionNames();
				for (size_t i = 0; i < hostSections.size(); ++i)
				{
					const std::string normSec = ConfigFile::NormalizeName(hostSections[i]);
					if (seenSec.insert(normSec).second)
						mergedOrder.push_back(normSec);
					std::map<std::string, std::string>& dst = mergedSections[normSec];
					if (const std::map<std::string, std::string>* vals = hostConfig.GetSectionValues(hostSections[i]))
					{
						for (std::map<std::string, std::string>::const_iterator kv = vals->begin();
							kv != vals->end(); ++kv)
						{
							dst[ConfigFile::NormalizeName(kv->first)] = kv->second;
						}
					}
				}
				for (size_t i = 0; i < stashed.sectionOrder.size(); ++i)
				{
					const std::string normSec = ConfigFile::NormalizeName(stashed.sectionOrder[i]);
					if (seenSec.insert(normSec).second)
						mergedOrder.push_back(normSec);
					std::map<std::string, std::string>& dst = mergedSections[normSec];
					const std::map<std::string, std::map<std::string, std::string>>::const_iterator it =
						stashed.sections.find(stashed.sectionOrder[i]);
					if (it != stashed.sections.end())
					{
						for (std::map<std::string, std::string>::const_iterator kv = it->second.begin();
							kv != it->second.end(); ++kv)
						{
							dst[ConfigFile::NormalizeName(kv->first)] = kv->second;
						}
					}
				}
				if (!BuildConfigFileInMemory(
						mergedSections, mergedOrder, hostPath, hostConfig.GetContentIdentity(), outVpvConfig))
				{
					outVpvConfig = hostConfig;
				}
			}
			else
			{
				outVpvConfig = hostConfig;
			}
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

		bool ValidateVpvConfigForPaths(
			const ConfigFile& config,
			const std::wstring& rawDiskWidePath,
			const std::wstring& logicalTargetWidePath,
			std::string& error)
		{
			return Vpv::Schema::ValidateVpvConfigForPaths(
				config, rawDiskWidePath, logicalTargetWidePath, error);
		}

		bool ValidateAndCleanVpvConfigForRuntime(
			const ConfigFile& config,
			ConfigFile& cleanedOut,
			std::vector<Vpv::Schema::RuntimeConfigIssue>& issuesOut)
		{
			return Vpv::Schema::ValidateAndCleanVpvConfigForRuntime(config, cleanedOut, issuesOut);
		}

		std::string FormatRuntimeConfigIssues(
			const std::vector<Vpv::Schema::RuntimeConfigIssue>& issues)
		{
			std::string out;
			for (size_t i = 0; i < issues.size(); ++i)
			{
				const Vpv::Schema::RuntimeConfigIssue& issue = issues[i];
				if (!out.empty())
					out += "; ";
				if (!issue.section.empty())
					out += "[" + issue.section + "]";
				if (!issue.key.empty())
					out += (issue.section.empty() ? "" : " ") + issue.key;
				if (!issue.section.empty() || !issue.key.empty())
					out += ": ";
				if (issue.isWarningOnly)
					out += "(warning) ";
				out += issue.reason;
			}
			return out;
		}

		namespace
		{
			struct AcceptedRuntimeEntry
			{
				ConfigFile config;
				bool usedLegacy = false;
			};

			struct AcceptedRuntimeStore
			{
				std::mutex mutex;
				std::unordered_map<std::string, AcceptedRuntimeEntry> entries;
			};

			AcceptedRuntimeStore& GetAcceptedRuntimeStore()
			{
				static AcceptedRuntimeStore store;
				return store;
			}

			std::string NormalizeAcceptedRuntimeKey(const std::string& hostConfigPath)
			{
				const std::string resolved = ResolveVpvConfigPath(hostConfigPath);
				if (resolved.empty())
					return std::string();
				std::string key = FullPathLowerA(resolved);
				for (size_t i = 0; i < key.size(); ++i)
				{
					if (key[i] == '/')
						key[i] = '\\';
				}
				return key;
			}
		}

		bool TryLoadAcceptedRuntimeConfig(
			const std::string& hostConfigPath,
			ConfigFile& outConfig,
			bool* usedLegacyOut)
		{
			const std::string key = NormalizeAcceptedRuntimeKey(hostConfigPath);
			if (key.empty())
				return false;
			AcceptedRuntimeStore& store = GetAcceptedRuntimeStore();
			std::lock_guard<std::mutex> lock(store.mutex);
			const auto it = store.entries.find(key);
			if (it == store.entries.end())
				return false;
			outConfig = it->second.config;
			if (usedLegacyOut)
				*usedLegacyOut = it->second.usedLegacy;
			return true;
		}

		void StoreAcceptedRuntimeConfig(
			const std::string& hostConfigPath,
			const ConfigFile& config,
			bool usedLegacy)
		{
			const std::string key = NormalizeAcceptedRuntimeKey(hostConfigPath);
			if (key.empty())
				return;
			AcceptedRuntimeStore& store = GetAcceptedRuntimeStore();
			std::lock_guard<std::mutex> lock(store.mutex);
			store.entries[key] = AcceptedRuntimeEntry{ config, usedLegacy };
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

		bool IsBillIncompatibleVpvKey(const std::string& normalizedSection,
			const std::string& normalizedKey,
			const std::string& rawValue)
		{
			const std::string normSec = ConfigFile::NormalizeName(normalizedSection);
			const std::string normKey = ConfigFile::NormalizeName(normalizedKey);
			// Rule 3: Bill's ShaderConfigValidation & MadVRShaderLoader accept param_* and
			// cinema_only in [shader.standard.*], so never strip shader.standard keys.
			if (normSec == "shader.standard" || normSec.rfind("shader.standard.", 0) == 0)
				return false;
			if ((normSec == "general" || normSec == "command_line") &&
				normKey == "bounded_invalid_capture_recovery")
				return false;
			if (normSec == "decklink" &&
				(normKey == "rgb_8bit_packing" ||
				 normKey == "rgb_10bit_packing" ||
				 normKey == "rgb_12bit_packing"))
				return false;
			if (IsVpvOwnedSection(normSec))
				return true;
			if (normSec == "shortcuts")
			{
				if (normKey == "global_hotkeys")
					return RendererProfileConfig::IsBoolean(rawValue);
				if (normKey == "global_actions")
				{
					std::string unknown;
					return Vpv::Schema::ShortcutGlobalActionsValid(rawValue, unknown);
				}
				if (IsVpvShortcutKey(normKey))
				{
					const std::string trimmed = ConfigFile::Trim(rawValue);
					std::string canonical;
					return trimmed.empty() || RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical);
				}
				return false;
			}
			if (normSec == "general" || normSec == "command_line")
				return ValidateVpStartupRule("general", normKey, rawValue);
			if (normSec == "decklink")
				return ValidateVpStartupRule("decklink", normKey, rawValue);
			if (normSec == "logging")
				return ValidateVpStartupRule("logging", normKey, rawValue);
			if (IsQueueSectionName(normSec))
			{
				if (normKey == "active_picture_lookahead_frames")
				{
					const std::string val = LowerTrimmed(rawValue);
					return val == "auto" || val == "-1";
				}
				if (normKey == "when" && normSec != "queue")
					return WhenUsesValidVpvVariable(rawValue);
				return ValidateVpStartupRule("queue", normKey, rawValue);
			}
			std::string group;
			if (RendererSectionGroup(normSec, group))
			{
				const bool allowChromaDither = group.empty() || group == "scaling";
				// Must-Fix #1 (GRANT-F7B): Bill's RendererProfileConfig accepts every valid
				// dithering choice (including ordered_lut and all ten error_diffusion_* modes),
				// so dithering is NEVER Bill-incompatible and must NEVER be stripped.
				if (allowChromaDither && normKey == "dithering")
					return false;
				// Only auto, upscaler, and catmull_rom are rejected by Bill's chroma_upscaler validator.
				if (allowChromaDither && normKey == "chroma_upscaler")
				{
					const std::string normVal = LowerTrimmed(rawValue);
					return normVal == "auto" || normVal == "upscaler" || normVal == "catmull_rom";
				}
				if (normKey == "when")
					return WhenUsesValidVpvVariable(rawValue);
				// Never strip any non-when renderer key+value accepted by Bill's own validator
				// (e.g., subtitle_hold_ms, subtitle_near_bar_px, or any future Bill setting).
				{
					std::string billExpected;
					if (!group.empty() &&
						RendererProfileConfig::ValidateProfileSetting(group, normKey, rawValue, billExpected))
					{
						return false;
					}
					if (group.empty() &&
						(RendererProfileConfig::ValidateBaseSetting(normKey, rawValue) ||
						 RendererProfileConfig::ValidateCanonicalDisplaySetting(normKey, rawValue)))
					{
						return false;
					}
				}
				// Rule 3: strip ONLY keys/values that Bill refuses AND VP-V accepts.
				// Bad VP-V values (Verdict::Invalid) return false so they are reported by name, never stripped.
				if (RetiredSettings::FindKey(normKey) || RetiredSettings::FindVpvKey(normKey))
					return true;
				using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
				if (!group.empty())
					return RendererProfileConfig::ProfileSchemaHooks::Validate(group, normKey, rawValue) == Verdict::Valid;
				static const char* const kGroups[] = { "input", "motion", "scaling", "viewport", "base" };
				for (size_t i = 0; i < 5; ++i)
				{
					if (RendererProfileConfig::ProfileSchemaHooks::Validate(kGroups[i], normKey, rawValue) == Verdict::Valid)
						return true;
				}
			}
			return false;
		}

		void RegisterActiveHostConfigPath(const std::string& hostConfigPath)
		{
			if (hostConfigPath.empty() || IsSidecarOrStagedVpvPath(hostConfigPath))
				return;
			const std::string key = FullPathLowerA(hostConfigPath);
			if (key.empty())
				return;
			ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			if (reg.keys.size() >= 256)
				reg.keys.clear();
			reg.keys.insert(key);
		}

		void RegisterActiveHostConfigPathW(const std::wstring& hostConfigPathW)
		{
			if (hostConfigPathW.empty() || IsSidecarOrStagedVpvPathW(hostConfigPathW))
				return;
			const std::string key = FullPathLowerWToUtf8(hostConfigPathW);
			if (key.empty())
				return;
			ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			if (reg.keys.size() >= 256)
				reg.keys.clear();
			reg.keys.insert(key);
		}

		void UnregisterActiveHostConfigPath(const std::string& hostConfigPath)
		{
			if (hostConfigPath.empty())
				return;
			const std::string key = FullPathLowerA(hostConfigPath);
			if (key.empty())
				return;
			ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			reg.keys.erase(key);
		}

		void UnregisterActiveHostConfigPathW(const std::wstring& hostConfigPathW)
		{
			if (hostConfigPathW.empty())
				return;
			const std::string key = FullPathLowerWToUtf8(hostConfigPathW);
			if (key.empty())
				return;
			ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			reg.keys.erase(key);
		}

		void ClearActiveHostConfigPath()
		{
			ActiveHostConfigRegistry& reg = GetActiveHostConfigRegistry();
			std::lock_guard<std::mutex> lock(reg.mutex);
			reg.keys.clear();
		}

		ScopedActiveHostConfigPath::ScopedActiveHostConfigPath(const std::string& hostConfigPath)
			: previousKey(g_scopedActiveHostConfigKey)
		{
			if (!hostConfigPath.empty() && !IsSidecarOrStagedVpvPath(hostConfigPath))
				g_scopedActiveHostConfigKey = FullPathLowerA(hostConfigPath);
			else
				g_scopedActiveHostConfigKey.clear();
		}

		ScopedActiveHostConfigPath::~ScopedActiveHostConfigPath()
		{
			g_scopedActiveHostConfigKey = previousKey;
		}

		bool ShouldSkipCopiedBillSharedValue(
			const std::string& normalizedSection,
			const std::string& normalizedKey,
			const std::string& rawValue)
		{
			const std::string sec = ConfigFile::NormalizeName(normalizedSection);
			const std::string key = ConfigFile::NormalizeName(normalizedKey);
			if (!IsVpvSharedKey(sec, key))
				return false;
			const std::string normVal = LowerTrimmed(rawValue);
			if (key == "chroma_upscaler" && normVal == "lanczos")
				return true;
			if (key == "dithering" && normVal == "white_noise")
				return true;
			return false;
		}

		void ExtractUnsplitVpvFromHostConfig(
			const std::string& loadedPath,
			uint64_t& contentIdentity,
			std::map<std::string, std::map<std::string, std::string>>& sections,
			std::vector<std::string>& sectionOrder)
		{
			if (g_inMemoryConfigBuild != nullptr)
			{
				sections = *g_inMemoryConfigBuild->sections;
				sectionOrder = *g_inMemoryConfigBuild->sectionOrder;
				contentIdentity = g_inMemoryConfigBuild->contentIdentity;
				g_inMemoryConfigBuild->applied = true;
				return;
			}

			if (g_suppressUnsplitExtraction || loadedPath.empty() || IsSidecarOrStagedVpvPath(loadedPath))
				return;

			const std::string canonicalKey = FullPathLowerA(loadedPath);
			// Rule 1: extract ONLY for the registered active host configuration path
			// or its exact ".vpconfig-validate.tmp" validation copy
			// (never arbitrary temp, snippet, or unrelated test files).
			if (!IsRegisteredActiveHostConfigPath(canonicalKey))
				return;

			auto sectionHasVpvWhenRule = [](
				const std::string& normSec,
				const std::map<std::string, std::string>& kvs) -> bool
			{
				for (std::map<std::string, std::string>::const_iterator kv = kvs.begin();
					kv != kvs.end(); ++kv)
				{
					if (ConfigFile::NormalizeName(kv->first) == "when" &&
						IsBillIncompatibleVpvKey(normSec, "when", kv->second))
					{
						return true;
					}
				}
				return false;
			};

			bool hasVpvOwned = false;
			bool hasBillOnly = false;
			for (size_t i = 0; i < sectionOrder.size(); ++i)
			{
				const std::string& sec = sectionOrder[i];
				const std::string normSec = ConfigFile::NormalizeName(sec);
				if (IsVpvOwnedSection(normSec))
				{
					hasVpvOwned = true;
					continue;
				}
				const std::map<std::string, std::map<std::string, std::string>>::const_iterator secIt =
					sections.find(sec);
				if (secIt == sections.end() || secIt->second.empty())
				{
					hasBillOnly = true;
					continue;
				}
				if (sectionHasVpvWhenRule(normSec, secIt->second))
				{
					hasVpvOwned = true;
					continue;
				}
				for (std::map<std::string, std::string>::const_iterator kv = secIt->second.begin();
					kv != secIt->second.end(); ++kv)
				{
					const std::string normKey = ConfigFile::NormalizeName(kv->first);
					if (IsBillIncompatibleVpvKey(normSec, normKey, kv->second))
						hasVpvOwned = true;
					else if (!IsVpvSharedKey(normSec, normKey))
						hasBillOnly = true;
				}
			}

			if (!hasVpvOwned)
			{
				// Pure Bill file (including a previously-mixed file after a completed split):
				// remove any stale unsplit stash entry for this path and leave Bill's data untouched.
				if (!canonicalKey.empty())
				{
					UnsplitVpvStash& stash = GetUnsplitVpvStash();
					std::lock_guard<std::mutex> lock(stash.mutex);
					stash.entries.erase(canonicalKey);
				}
				return;
			}

			if (!hasBillOnly)
				return;

			UnsplitVpvEntry extracted;
			extracted.contentIdentity = contentIdentity;
			std::vector<std::string> remainingOrder;
			remainingOrder.reserve(sectionOrder.size());

			for (size_t i = 0; i < sectionOrder.size(); ++i)
			{
				const std::string sec = sectionOrder[i];
				const std::string normSec = ConfigFile::NormalizeName(sec);
				std::map<std::string, std::map<std::string, std::string>>::iterator secIt =
					sections.find(sec);
				if (secIt == sections.end())
					continue;

				// Rule 4: whole VP-V sections and profile sections whose `when:` uses a VP-V
				// variable are moved completely out of Bill's in-memory copy into the stash.
				if (IsVpvOwnedSection(normSec) || sectionHasVpvWhenRule(normSec, secIt->second))
				{
					extracted.sectionOrder.push_back(sec);
					extracted.sections[sec] = std::move(secIt->second);
					sections.erase(secIt);
					continue;
				}

				std::map<std::string, std::string> extractedKeys;
				for (std::map<std::string, std::string>::iterator kv = secIt->second.begin();
					kv != secIt->second.end(); )
				{
					const std::string normKey = ConfigFile::NormalizeName(kv->first);
					if (IsBillIncompatibleVpvKey(normSec, normKey, kv->second))
					{
						extractedKeys[kv->first] = kv->second;
						kv = secIt->second.erase(kv);
					}
					else
					{
						++kv;
					}
				}
				if (!extractedKeys.empty())
				{
					extracted.sectionOrder.push_back(sec);
					extracted.sections[sec] = std::move(extractedKeys);
				}

				remainingOrder.push_back(sec);
			}

			sectionOrder.swap(remainingOrder);
			if (!canonicalKey.empty())
			{
				UnsplitVpvStash& stash = GetUnsplitVpvStash();
				std::lock_guard<std::mutex> lock(stash.mutex);
				if (stash.entries.size() >= 256 && stash.entries.find(canonicalKey) == stash.entries.end())
					stash.entries.clear();
				stash.entries[canonicalKey] = std::move(extracted);
			}
		}

		bool BuildConfigFileInMemory(
			const std::map<std::string, std::map<std::string, std::string>>& sections,
			const std::vector<std::string>& sectionOrder,
			const std::string& logicalPath,
			uint64_t contentIdentity,
			ConfigFile& outConfig)
		{
			std::vector<std::string> normOrder;
			std::set<std::string> seen;
			std::map<std::string, std::map<std::string, std::string>> normSections;

			auto addSection = [&](const std::string& rawSec, const std::map<std::string, std::string>& kvs) {
				const std::string normSec = ConfigFile::NormalizeName(rawSec);
				if (normSec.empty())
					return;
				if (seen.insert(normSec).second)
					normOrder.push_back(normSec);
				std::map<std::string, std::string>& dst = normSections[normSec];
				for (std::map<std::string, std::string>::const_iterator kv = kvs.begin();
					kv != kvs.end(); ++kv)
				{
					const std::string normKey = ConfigFile::NormalizeName(kv->first);
					if (!normKey.empty())
						dst[normKey] = kv->second;
				}
			};

			for (size_t i = 0; i < sectionOrder.size(); ++i)
			{
				const std::map<std::string, std::map<std::string, std::string>>::const_iterator it =
					sections.find(sectionOrder[i]);
				if (it != sections.end())
					addSection(sectionOrder[i], it->second);
			}
			for (std::map<std::string, std::map<std::string, std::string>>::const_iterator it = sections.begin();
				it != sections.end(); ++it)
			{
				if (seen.find(ConfigFile::NormalizeName(it->first)) == seen.end())
					addSection(it->first, it->second);
			}

			const uint64_t effectiveIdentity = (contentIdentity != 0)
				? contentIdentity
				: ComputeSectionsIdentity(normOrder, normSections);
			const std::string effectiveLogicalPath = logicalPath.empty() ? std::string(kFilename) : logicalPath;

			InMemoryConfigBuildPayload payload;
			payload.sections = &normSections;
			payload.sectionOrder = &normOrder;
			payload.contentIdentity = effectiveIdentity;
			payload.applied = false;

			struct PayloadScope
			{
				InMemoryConfigBuildPayload* prev;
				explicit PayloadScope(InMemoryConfigBuildPayload* next)
					: prev(g_inMemoryConfigBuild)
				{
					g_inMemoryConfigBuild = next;
				}
				~PayloadScope()
				{
					g_inMemoryConfigBuild = prev;
				}
			} scope(&payload);

			const std::string nulPath = ResolveNulDevicePath();
			bool ok = outConfig.LoadStagedCandidate(nulPath, effectiveLogicalPath, ConfigFile::ReadPolicy::Fresh);
			if (!ok && nulPath != "NUL")
				ok = outConfig.LoadStagedCandidate("NUL", effectiveLogicalPath, ConfigFile::ReadPolicy::Fresh);
			return ok && payload.applied;
		}

		std::string GetLastUncopiedKeyWarning(const std::string& configPath)
		{
			if (configPath.empty())
				return std::string();
			const std::string base = BasenameLowerA(configPath);
			const std::string vpvKey = (base == "vpv.cfg")
				? FullPathLowerA(configPath)
				: FullPathLowerA(ResolveVpvConfigPath(configPath));
			if (vpvKey.empty())
				return std::string();
			UncopiedKeyWarningStore& store = GetUncopiedKeyWarningStore();
			std::lock_guard<std::mutex> lock(store.mutex);
			const std::unordered_map<std::string, std::string>::const_iterator it =
				store.warningsByVpvPath.find(vpvKey);
			return (it == store.warningsByVpvPath.end()) ? std::string() : it->second;
		}

		namespace
		{
			// Returns true when SplitMixedConfigText must keep a key in Bill's VideoProcessor.cfg
			// rather than moving it to vpv.cfg:
			//  - [shader.standard*] keys (Bill's ShaderConfigValidation accepts param_* and cinema_only).
			//  - dithering (Bill accepts every valid choice including ordered_lut and error_diffusion_*).
			//  - Bill-known renderer keys shared with VpvSchemaKeys.h (subtitle_hold_ms, subtitle_near_bar_px),
			//    even when their value is invalid so Bill's validator owns them.
			//  - Any non-when renderer key+value accepted by Bill's own validator.
			// VP-V-only keys (including invalid values) return false so they route to vpv.cfg and are
			// dropped there alone by name instead of making Bill refuse all profiles.
			bool ShouldKeepInBillOnSplit(
				const std::string& normSec,
				const std::string& normKey,
				const std::string& rawVal)
			{
				if (normKey == "when")
					return false;
				// Preserve legacy mixed-config migration split semantics for these Bill-owned keys.
				if ((normSec == "general" || normSec == "command_line") &&
					normKey == "bounded_invalid_capture_recovery")
					return false;
				if (normSec == "decklink" &&
					(normKey == "rgb_8bit_packing" ||
					 normKey == "rgb_10bit_packing" ||
					 normKey == "rgb_12bit_packing"))
					return false;
				if (normSec == "shader.standard" || normSec.rfind("shader.standard.", 0) == 0)
					return true;
				std::string group;
				if (RendererSectionGroup(normSec, group))
				{
					const bool allowChromaDither = group.empty() || group == "scaling";
					if (allowChromaDither && normKey == "dithering")
						return true;
					if (normKey == "subtitle_hold_ms" || normKey == "subtitle_near_bar_px")
						return true;
					std::string billExpected;
					if (!group.empty() &&
						RendererProfileConfig::ValidateProfileSetting(group, normKey, rawVal, billExpected))
					{
						return true;
					}
					if (group.empty() &&
						(RendererProfileConfig::ValidateBaseSetting(normKey, rawVal) ||
						 RendererProfileConfig::ValidateCanonicalDisplaySetting(normKey, rawVal)))
					{
						return true;
					}
				}
				return false;
			}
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
				// Keep Bill-accepted and Bill-known keys in outBillText (dithering, param_*,
				// subtitle_hold_ms, subtitle_near_bar_px, and any value Bill validates).
				// Route VP-V-only keys to outVpvText even when their value is invalid so
				// vpv.cfg drops only that key by name without making Bill refuse all profiles.
				const bool keepInBill = ShouldKeepInBillOnSplit(currentNormSection, normKey, rawVal);
				const bool toVpv =
					!keepInBill &&
					(IsVpvOwnedKey(currentNormSection, normKey, rawVal) ||
					 (normKey == "when" && WhenUsesVpvVariable(rawVal)));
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
					// preserve shared keys (active_picture_lookahead_frames, non-overridden
					// chroma_upscaler/dithering values, and conditional profile `when:` rules)
					// via IsVpvSharedKey so B2 single-authority and conditional profiles honour
					// what the mixed file set. F106: never copy Bill's lanczos or white_noise
					// into vpv.cfg so they stay Bill-overridden rather than explicit VP-V choices.
					// Conditional `when:` rules are emitted only for sections that actually
					// contain at least one VP-V key in vpv.cfg.
					if (IsVpvSharedKey(currentNormSection, normKey) &&
						!ShouldSkipCopiedBillSharedValue(currentNormSection, normKey, rawVal))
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
