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

#include <ConfigEditorCore.h>
#include <ConfigFile.h>

#include <atomic>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

// Defined in src/VP-V/core/AtomicFileFlush.cpp.
bool TryFlushAtomicTempFileW(const std::wstring& path, unsigned long* win32ErrorOut = nullptr);
void FlushAtomicTempFile(const std::string& path);

namespace
{
	std::string WideToNarrowForConfigLoad(const std::wstring& wide)
	{
		if (wide.empty())
			return std::string();

		auto convertAcp = [](const std::wstring& src, BOOL& usedDefault) -> std::string {
			usedDefault = FALSE;
			const int required = WideCharToMultiByte(
				CP_ACP, WC_NO_BEST_FIT_CHARS,
				src.c_str(), static_cast<int>(src.size()),
				nullptr, 0, nullptr, &usedDefault);
			if (required <= 0)
				return std::string();
			std::string out(static_cast<size_t>(required), '\0');
			WideCharToMultiByte(
				CP_ACP, WC_NO_BEST_FIT_CHARS,
				src.c_str(), static_cast<int>(src.size()),
				&out[0], required, nullptr, &usedDefault);
			return out;
		};

		BOOL usedDefault = FALSE;
		std::string narrow = convertAcp(wide, usedDefault);
		if (!usedDefault && !narrow.empty())
			return narrow;

		// Fallback for paths containing characters outside the active code page:
		// ask Windows for the 8.3 short path of the existing temp file.
		wchar_t shortBuf[MAX_PATH * 4] = {};
		const DWORD shortLen = GetShortPathNameW(wide.c_str(), shortBuf, ARRAYSIZE(shortBuf));
		if (shortLen > 0 && shortLen < ARRAYSIZE(shortBuf))
		{
			BOOL shortDefault = FALSE;
			std::string shortNarrow = convertAcp(std::wstring(shortBuf, shortLen), shortDefault);
			if (!shortDefault && !shortNarrow.empty())
				return shortNarrow;
		}
		// Never return a '?' best-fit corrupted path when 8.3 short names are disabled on the volume.
		return std::string();
	}

	std::wstring NarrowToWidePath(const std::string& narrow)
	{
		if (narrow.empty())
			return std::wstring();
		const int required = MultiByteToWideChar(
			CP_ACP, 0, narrow.c_str(), static_cast<int>(narrow.size()), nullptr, 0);
		if (required <= 0)
			return std::wstring(narrow.begin(), narrow.end());
		std::wstring wide(static_cast<size_t>(required), L'\0');
		MultiByteToWideChar(
			CP_ACP, 0, narrow.c_str(), static_cast<int>(narrow.size()), &wide[0], required);
		return wide;
	}

	struct TempFileGuard
	{
		std::wstring path;
		bool armed = true;
		~TempFileGuard()
		{
			if (armed && !path.empty())
				DeleteFileW(path.c_str());
		}
	};

	bool WriteAllAndFlush(const std::wstring& path, const std::string& bytes, std::string& error)
	{
		const HANDLE file = CreateFileW(
			path.c_str(),
			GENERIC_WRITE,
			0,
			nullptr,
			CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			const DWORD createErr = GetLastError();
			error = "Cannot create temporary vpv.cfg beside the target configuration (Win32 error " +
				std::to_string(createErr) + ").";
			return false;
		}

		bool ok = true;
		size_t offset = 0;
		while (offset < bytes.size())
		{
			const size_t remaining = bytes.size() - offset;
			const DWORD chunk = remaining > 0x40000000u ? 0x40000000u : static_cast<DWORD>(remaining);
			DWORD written = 0;
			if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk)
			{
				const DWORD writeErr = GetLastError();
				ok = false;
				error = "Failed while writing temporary vpv.cfg (Win32 error " +
					std::to_string(writeErr) + ").";
				break;
			}
			offset += written;
		}

		if (ok && !FlushFileBuffers(file))
		{
			const DWORD flushErr = GetLastError();
			ok = false;
			error = "Failed to flush temporary vpv.cfg to storage (Win32 error " +
				std::to_string(flushErr) + ").";
		}
		CloseHandle(file);
		return ok;
	}

	bool IsBillOnlyRendererKey(const std::string& normKey)
	{
		return normKey == "upscaler" ||
			normKey == "downscaler" ||
			normKey == "sigmoid" ||
			normKey == "deband" ||
			normKey == "deband_strength" ||
			normKey == "display_bit_depth" ||
			normKey == "peak_detection" ||
			normKey == "contrast_recovery" ||
			normKey == "quality";
	}

	std::vector<std::string> SectionNamesAllowingBom(const ConfigEditorCore::ConfigDocument& doc)
	{
		std::vector<std::string> result;
		for (size_t i = 0; i < doc.lines.size(); ++i)
		{
			std::string raw = doc.lines[i];
			if (i == 0 && raw.size() >= 3 &&
				static_cast<unsigned char>(raw[0]) == 0xEF &&
				static_cast<unsigned char>(raw[1]) == 0xBB &&
				static_cast<unsigned char>(raw[2]) == 0xBF)
			{
				raw.erase(0, 3);
			}
			const std::string text = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
			if (text.size() >= 2 && text.front() == '[' && text.back() == ']')
				result.push_back(text.substr(1, text.size() - 2));
		}
		return result;
	}

	std::vector<std::pair<std::string, std::string>> SectionSettingsAllowingEquals(
		const ConfigEditorCore::ConfigDocument& doc,
		const std::string& wantedSection)
	{
		std::vector<std::pair<std::string, std::string>> result;
		const std::string normalizedWanted = ConfigFile::NormalizeName(wantedSection);
		bool inside = false;
		for (size_t i = 0; i < doc.lines.size(); ++i)
		{
			std::string raw = doc.lines[i];
			if (i == 0 && raw.size() >= 3 &&
				static_cast<unsigned char>(raw[0]) == 0xEF &&
				static_cast<unsigned char>(raw[1]) == 0xBB &&
				static_cast<unsigned char>(raw[2]) == 0xBF)
			{
				raw.erase(0, 3);
			}
			const std::string text = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
			if (text.size() >= 2 && text.front() == '[' && text.back() == ']')
			{
				inside = ConfigFile::NormalizeName(text.substr(1, text.size() - 2)) == normalizedWanted;
				continue;
			}
			if (!inside || text.empty())
				continue;
			const size_t colon = text.find(':');
			const size_t equal = text.find('=');
			const size_t sep = colon == std::string::npos ? equal :
				(equal == std::string::npos ? colon : (colon < equal ? colon : equal));
			if (sep == std::string::npos)
				continue;
			const std::string key = ConfigFile::Trim(text.substr(0, sep));
			if (!key.empty())
				result.emplace_back(key, ConfigFile::Trim(text.substr(sep + 1)));
		}
		return result;
	}

	bool RejectBillOnlyRendererKeys(const ConfigEditorCore::ConfigDocument& doc, std::string& error)
	{
		const std::vector<std::string> sections = SectionNamesAllowingBom(doc);
		for (size_t s = 0; s < sections.size(); ++s)
		{
			const std::string& rawSection = sections[s];
			const std::string normSection = ConfigFile::NormalizeName(rawSection);
			if (normSection != "vprenderer" && normSection.rfind("vprenderer.", 0) != 0)
				continue;
			const std::vector<std::pair<std::string, std::string>> settings = SectionSettingsAllowingEquals(doc, rawSection);
			for (size_t i = 0; i < settings.size(); ++i)
			{
				const std::string normKey = ConfigFile::NormalizeName(settings[i].first);
				if (IsBillOnlyRendererKey(normKey))
				{
					error = "[" + normSection + "] unknown VP-V key '" + normKey + "'";
					return false;
				}
			}
		}
		return true;
	}
}

namespace Vpv
{
	namespace SidecarConfig
	{
		bool MigrateFromHostConfig(
			const ConfigFile& hostConfig,
			ConfigEditorCore::ConfigDocument& outDoc)
		{
			if (outDoc.path.empty() && !hostConfig.GetLoadedPath().empty())
				outDoc.path = ResolveVpvConfigPathW(DecodeUtf8OrAcpPathToWide(hostConfig.GetLoadedPath()));

			const std::vector<std::string> sections = hostConfig.GetSectionNames();
			bool hasVpvOwned = false;
			std::set<std::string> sectionsWithVpvContent;
			for (size_t s = 0; s < sections.size(); ++s)
			{
				const std::string& section = sections[s];
				const std::string normSection = ConfigFile::NormalizeName(section);
				const std::map<std::string, std::string>* values = hostConfig.GetSectionValues(section);
				if (!values)
					continue;
				for (std::map<std::string, std::string>::const_iterator it = values->begin();
					it != values->end(); ++it)
				{
					const std::string normKey = ConfigFile::NormalizeName(it->first);
					if (IsVpvOwnedKey(normSection, normKey, it->second))
					{
						hasVpvOwned = true;
						sectionsWithVpvContent.insert(normSection);
					}
					else if (IsVpvSharedKey(normSection, normKey) && normKey != "when" &&
						!ShouldSkipCopiedBillSharedValue(normSection, normKey, it->second))
					{
						sectionsWithVpvContent.insert(normSection);
					}
				}
			}
			// F106: copy shared keys (active_picture_lookahead_frames and non-overridden
			// chroma_upscaler/dithering values) on first save from a plain Bill file, while
			// never copying Bill's lanczos or white_noise into vpv.cfg.
			if (!hasVpvOwned && sectionsWithVpvContent.empty())
				return false;

			bool migrated = false;
			for (size_t s = 0; s < sections.size(); ++s)
			{
				const std::string& section = sections[s];
				const std::string normSection = ConfigFile::NormalizeName(section);
				const std::map<std::string, std::string>* values = hostConfig.GetSectionValues(section);
				if (!values)
					continue;
				const bool sectionHasContent = sectionsWithVpvContent.find(normSection) != sectionsWithVpvContent.end();
				if (!sectionHasContent)
					continue;
				for (std::map<std::string, std::string>::const_iterator it = values->begin();
					it != values->end(); ++it)
				{
					const std::string normKey = ConfigFile::NormalizeName(it->first);
					const bool owned = IsVpvOwnedKey(normSection, normKey, it->second);
					const bool shared = !owned && IsVpvSharedKey(normSection, normKey) &&
						!ShouldSkipCopiedBillSharedValue(normSection, normKey, it->second) &&
						(normKey != "when" || sectionHasContent);
					if (!owned && !shared)
						continue;
					size_t existingLine = 0, existingStart = 0, existingEnd = 0;
					if (outDoc.Find(section, it->first, existingLine, existingStart, existingEnd))
						continue;
					if (!outDoc.SetKnown(section, it->first.c_str(), it->second))
					{
						outDoc.AddSection(section);
						outDoc.SetKnown(section, it->first.c_str(), it->second);
					}
					migrated = true;
				}
			}
			return migrated;
		}

		bool MigrateFromHostDocument(
			const ConfigEditorCore::ConfigDocument& hostDoc,
			ConfigEditorCore::ConfigDocument& outDoc)
		{
			if (outDoc.path.empty() && !hostDoc.path.empty())
				outDoc.path = ResolveVpvConfigPathW(hostDoc.path);

			// Preserve any keys already present in outDoc before migration, while allowing
			// duplicate keys inside hostDoc to follow last-wins semantics (matching ConfigFile::Load).
			std::set<std::pair<std::string, std::string>> preExisting;
			std::set<std::string> sectionsWithVpvContent;
			const std::vector<std::string> outSections = SectionNamesAllowingBom(outDoc);
			for (size_t i = 0; i < outSections.size(); ++i)
			{
				const std::string normOutSec = ConfigFile::NormalizeName(outSections[i]);
				const std::vector<std::pair<std::string, std::string>> existing = SectionSettingsAllowingEquals(outDoc, outSections[i]);
				for (size_t j = 0; j < existing.size(); ++j)
				{
					const std::string normExistingKey = ConfigFile::NormalizeName(existing[j].first);
					preExisting.insert(std::make_pair(normOutSec, normExistingKey));
					if (IsVpvOwnedKey(normOutSec, normExistingKey, existing[j].second) ||
						(IsVpvSharedKey(normOutSec, normExistingKey) && normExistingKey != "when"))
						sectionsWithVpvContent.insert(normOutSec);
				}
			}

			const std::vector<std::string> sections = SectionNamesAllowingBom(hostDoc);
			bool hasVpvOwned = false;
			for (size_t s = 0; s < sections.size(); ++s)
			{
				const std::string& section = sections[s];
				const std::string normSection = ConfigFile::NormalizeName(section);
				const std::vector<std::pair<std::string, std::string>> settings = SectionSettingsAllowingEquals(hostDoc, section);
				for (size_t k = 0; k < settings.size(); ++k)
				{
					const std::string normKey = ConfigFile::NormalizeName(settings[k].first);
					if (IsVpvOwnedKey(normSection, normKey, settings[k].second))
					{
						hasVpvOwned = true;
						sectionsWithVpvContent.insert(normSection);
					}
					else if (IsVpvSharedKey(normSection, normKey) && normKey != "when" &&
						!ShouldSkipCopiedBillSharedValue(normSection, normKey, settings[k].second))
					{
						sectionsWithVpvContent.insert(normSection);
					}
				}
			}
			// F106: copy shared keys (active_picture_lookahead_frames and non-overridden
			// chroma_upscaler/dithering values) on first save from a plain Bill file, while
			// never copying Bill's lanczos or white_noise into vpv.cfg.
			if (!hasVpvOwned && sectionsWithVpvContent.empty())
				return false;

			bool migrated = false;
			for (size_t s = 0; s < sections.size(); ++s)
			{
				const std::string& section = sections[s];
				const std::string normSection = ConfigFile::NormalizeName(section);
				const bool sectionHasContent = sectionsWithVpvContent.find(normSection) != sectionsWithVpvContent.end();
				if (!sectionHasContent)
					continue;
				const std::vector<std::pair<std::string, std::string>> settings = SectionSettingsAllowingEquals(hostDoc, section);
				for (size_t k = 0; k < settings.size(); ++k)
				{
					const std::string& key = settings[k].first;
					const std::string& value = settings[k].second;
					const std::string normKey = ConfigFile::NormalizeName(key);
					const bool owned = IsVpvOwnedKey(normSection, normKey, value);
					const bool shared = !owned && IsVpvSharedKey(normSection, normKey) &&
						!ShouldSkipCopiedBillSharedValue(normSection, normKey, value) &&
						(normKey != "when" || sectionHasContent);
					if (!owned && !shared)
						continue;
					if (preExisting.count(std::make_pair(normSection, normKey)) != 0)
						continue;
					if (!outDoc.SetKnown(section, key.c_str(), value))
					{
						outDoc.AddSection(section);
						outDoc.SetKnown(section, key.c_str(), value);
					}
					migrated = true;
				}
			}
			return migrated;
		}

		bool ValidateDocument(
			const ConfigEditorCore::ConfigDocument& doc,
			std::string& error)
		{
			error.clear();
			std::wstring basePath = doc.path;
			if (basePath.empty())
			{
				wchar_t tempDir[MAX_PATH] = {};
				const DWORD dirLen = GetTempPathW(MAX_PATH, tempDir);
				if (dirLen == 0 || dirLen >= MAX_PATH)
				{
					error = "Cannot resolve temporary directory to validate vpv.cfg.";
					return false;
				}
				basePath = std::wstring(tempDir) + L"vpv-validate.cfg";
			}

			static std::atomic<unsigned int> sValCounter(0u);
			const unsigned int seq = sValCounter.fetch_add(1u) + 1u;
			const std::wstring tempPath = basePath + L".vpv-val-" +
				std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(seq);
			TempFileGuard tempGuard;
			tempGuard.path = tempPath;

			if (!RejectBillOnlyRendererKeys(doc, error))
				return false;

			std::string candidateBytes = doc.Serialize();
			if (doc.loadedBytes.size() >= 3 &&
				static_cast<unsigned char>(doc.loadedBytes[0]) == 0xEF &&
				static_cast<unsigned char>(doc.loadedBytes[1]) == 0xBB &&
				static_cast<unsigned char>(doc.loadedBytes[2]) == 0xBF &&
				(candidateBytes.size() < 3 ||
				 static_cast<unsigned char>(candidateBytes[0]) != 0xEF ||
				 static_cast<unsigned char>(candidateBytes[1]) != 0xBB ||
				 static_cast<unsigned char>(candidateBytes[2]) != 0xBF))
			{
				candidateBytes.insert(0, "\xEF\xBB\xBF");
			}
			if (!WriteAllAndFlush(tempPath, candidateBytes, error))
				return false;

			ConfigFile parsed;
			if (!Vpv::SidecarConfig::LoadConfigFileW(tempPath, parsed, doc.path))
			{
				error = "The candidate vpv.cfg could not be parsed by ConfigFile::Load.";
				return false;
			}
			if (!parsed.GetWarnings().empty())
			{
				error = parsed.GetWarnings().front();
				return false;
			}
			return ValidateVpvConfigForPaths(parsed, tempPath, doc.path, error);
		}

		bool SaveDocument(
			ConfigEditorCore::ConfigDocument& doc,
			std::string& error)
		{
			error.clear();
			if (doc.remoteSource)
			{
				error = "Cannot save a remote configuration locally to vpv.cfg.";
				return false;
			}
			if (doc.path.empty())
			{
				error = "A vpv.cfg destination path is required.";
				return false;
			}
			if (!RejectBillOnlyRendererKeys(doc, error))
				return false;

			static std::atomic<unsigned int> sTempCounter(0u);
			const unsigned int seq = sTempCounter.fetch_add(1u) + 1u;
			const std::wstring tempPath = doc.path + L".vpv-tmp-" +
				std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(seq);
			TempFileGuard tempGuard;
			tempGuard.path = tempPath;

			std::string candidateBytes = doc.Serialize();
			if (doc.loadedBytes.size() >= 3 &&
				static_cast<unsigned char>(doc.loadedBytes[0]) == 0xEF &&
				static_cast<unsigned char>(doc.loadedBytes[1]) == 0xBB &&
				static_cast<unsigned char>(doc.loadedBytes[2]) == 0xBF &&
				(candidateBytes.size() < 3 ||
				 static_cast<unsigned char>(candidateBytes[0]) != 0xEF ||
				 static_cast<unsigned char>(candidateBytes[1]) != 0xBB ||
				 static_cast<unsigned char>(candidateBytes[2]) != 0xBF))
			{
				candidateBytes.insert(0, "\xEF\xBB\xBF");
			}
			if (!WriteAllAndFlush(tempPath, candidateBytes, error))
				return false;

			unsigned long flushErr = 0;
			if (!TryFlushAtomicTempFileW(tempPath, &flushErr))
			{
				error = "Failed to flush temporary vpv.cfg before atomic replace (Win32 error " +
					std::to_string(flushErr) + ").";
				return false;
			}

			ConfigFile parsed;
			if (!Vpv::SidecarConfig::LoadConfigFileW(tempPath, parsed, doc.path))
			{
				error = "The candidate vpv.cfg could not be parsed by ConfigFile::Load.";
				return false;
			}
			if (!parsed.GetWarnings().empty())
			{
				error = parsed.GetWarnings().front();
				return false;
			}
			if (!ValidateVpvConfigForPaths(parsed, tempPath, doc.path, error))
				return false;

			const DWORD destAttrs = GetFileAttributesW(doc.path.c_str());
			const bool destExists = destAttrs != INVALID_FILE_ATTRIBUTES &&
				(destAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
			std::wstring backupPath;
			if (destExists && doc.requiresMigrationBackup)
			{
				SYSTEMTIME st{};
				GetLocalTime(&st);
				wchar_t stamp[64] = {};
				swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u-%u",
					st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, seq);
				backupPath = doc.path + L".before-config-migration." + stamp + L".bak";
			}
			bool swapped = false;
			DWORD swapErr = ERROR_SUCCESS;
			if (destExists)
			{
				swapped = ReplaceFileW(
					doc.path.c_str(),
					tempPath.c_str(),
					backupPath.empty() ? nullptr : backupPath.c_str(),
					REPLACEFILE_WRITE_THROUGH | REPLACEFILE_IGNORE_MERGE_ERRORS,
					nullptr,
					nullptr) != FALSE;
				if (!swapped)
					swapErr = GetLastError();
			}
			if (!swapped)
			{
				const bool alreadyMovedToBackup = (swapErr == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) && !backupPath.empty();
				if (!backupPath.empty() && destExists && !alreadyMovedToBackup)
				{
					if (!CopyFileW(doc.path.c_str(), backupPath.c_str(), FALSE))
					{
						const DWORD bakErr = GetLastError();
						error = "Could not create pre-migration vpv.cfg backup (Win32 error " +
							std::to_string(bakErr) + "); the existing file was left untouched.";
						return false;
					}
				}
				swapped = MoveFileExW(
					tempPath.c_str(),
					doc.path.c_str(),
					MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
				if (!swapped)
				{
					swapErr = GetLastError();
					if (alreadyMovedToBackup)
						(void)MoveFileExW(backupPath.c_str(), doc.path.c_str(), MOVEFILE_WRITE_THROUGH);
				}
			}
			if (!swapped)
			{
				error = "Could not atomically replace vpv.cfg (Win32 error " +
					std::to_string(swapErr) + "); the existing file was left untouched.";
				return false;
			}

			tempGuard.armed = false;
			doc.loadedBytes = candidateBytes;
			doc.existedAtLoad = true;
			doc.requiresMigrationBackup = false;
			return true;
		}
	}
}
