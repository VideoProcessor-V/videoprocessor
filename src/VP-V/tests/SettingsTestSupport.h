// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Shared helpers of the CPU settings tests (SettingsFingerprintStructureTests, SettingsDefaultsGoldenTests):
// the repository root from __FILE__, whole-file reads, and the renderer DLL's settings exports
// (Describe: key=value lines; Fingerprint: '|'-separated EffectiveSettingsFingerprint) loaded WITHOUT
// creating a device, as IntentInterpreterTests / HdrInferenceChoiceWiringTests do.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

namespace SettingsTestSupport
{
	// The repository root with a trailing backslash (the part of this file's path before "\src\").
	inline std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	inline std::string ReadFile(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	// The renderer profile schema source: the host header plus the VP-V schema header it includes
	// (M2 P3-7 moved the VP-V keys and the [vpv] list there). Source-text tests read this.
	inline std::string ProfileSchemaSourceText()
	{
		return ReadFile(RepoRoot() + "src\\VideoProcessor-Lib\\RendererProfileConfig.h") + "\n" +
			ReadFile(RepoRoot() + "src\\VP-V\\modules\\control\\config\\VpvSchemaKeys.h");
	}

	inline std::string Here()
	{
		char here[MAX_PATH] = {};
		HMODULE self = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&Here), &self);
		GetModuleFileNameA(self, here, MAX_PATH);
		const std::string binary(here);
		return binary.substr(0, binary.find_last_of("\\/") + 1);
	}

	// Resolves `relative` under `folder` first, then falls back to its parent folder
	// (Bill v2.0.11 stages VideoProcessor-TestBeta.dll under tests-beta\, one level below vprenderer\).
	inline std::string ResolveBesideOrParent(const std::string& folder, const std::string& relative)
	{
		std::string base = folder;
		while (!base.empty() && (base.back() == '\\' || base.back() == '/'))
			base.pop_back();
		const std::string direct = base.empty() ? relative : (base + "\\" + relative);
		if (GetFileAttributesA(direct.c_str()) != INVALID_FILE_ATTRIBUTES)
			return direct;
		const size_t slash = base.find_last_of("\\/");
		if (slash != std::string::npos)
		{
			const std::string parent = base.substr(0, slash) + "\\" + relative;
			if (GetFileAttributesA(parent.c_str()) != INVALID_FILE_ATTRIBUTES)
				return parent;
		}
		return direct;
	}

	inline std::wstring ResolveBesideOrParentW(const std::wstring& folder, const std::wstring& relative)
	{
		std::wstring base = folder;
		while (!base.empty() && (base.back() == L'\\' || base.back() == L'/'))
			base.pop_back();
		const std::wstring direct = base.empty() ? relative : (base + L"\\" + relative);
		if (GetFileAttributesW(direct.c_str()) != INVALID_FILE_ATTRIBUTES)
			return direct;
		const size_t slash = base.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
		{
			const std::wstring parent = base.substr(0, slash) + L"\\" + relative;
			if (GetFileAttributesW(parent.c_str()) != INVALID_FILE_ATTRIBUTES)
				return parent;
		}
		return direct;
	}

	// Splits on a single character, keeping empty fields.
	inline std::vector<std::string> Split(const std::string& text, char sep)
	{
		std::vector<std::string> parts;
		size_t start = 0;
		for (;;)
		{
			const size_t at = text.find(sep, start);
			if (at == std::string::npos) { parts.push_back(text.substr(start)); break; }
			parts.push_back(text.substr(start, at - start));
			start = at + 1;
		}
		return parts;
	}

	// Stage C helper: writes explicit pure-Bill host config to `hostCfgPath` and sibling `vpv.cfg`
	// when `vpvText` is non-empty (deleting any stale sibling `vpv.cfg` when empty). Returns the
	// sibling `vpv.cfg` path if written, or empty string otherwise.
	inline std::string WriteExplicitSplitConfigFiles(
		const std::string& hostCfgPath,
		const std::string& billText,
		const std::string& vpvText)
	{
		{
			std::ofstream hostOut(hostCfgPath, std::ios::trunc | std::ios::binary);
			hostOut << billText;
		}
		const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostCfgPath);
		if (!vpvText.empty())
		{
			std::ofstream vpvOut(vpvPath, std::ios::trunc | std::ios::binary);
			vpvOut << vpvText;
			return vpvPath;
		}
		DeleteFileA(vpvPath.c_str());
		return std::string();
	}

	// Stage C helper: splits mixed INI text via Vpv::SidecarConfig::SplitMixedConfigText and writes
	// pure-Bill text to `hostCfgPath` and VP-V text to sibling `vpv.cfg` (deleting any stale sibling
	// `vpv.cfg` when empty). Returns sibling `vpv.cfg` path if written, or empty string otherwise.
	inline std::string WriteSplitConfigFiles(
		const std::string& hostCfgPath,
		const std::string& mixedText)
	{
		std::string billText, vpvText;
		Vpv::SidecarConfig::SplitMixedConfigText(mixedText, billText, vpvText);
		return WriteExplicitSplitConfigFiles(hostCfgPath, billText, vpvText);
	}

	// RAII isolated temp directory holding `VideoProcessor.cfg` + optional sibling `vpv.cfg`.
	// Guarantees sibling `vpv.cfg` never collides across tests and is deleted on cleanup.
	struct ScopedSplitConfigDir
	{
		std::string dir;
		std::string hostPath;
		std::string vpvPath;

		ScopedSplitConfigDir(const char* prefix, const std::string& mixedText)
		{
			InitDir(prefix);
			vpvPath = WriteSplitConfigFiles(hostPath, mixedText);
		}

		ScopedSplitConfigDir(const char* prefix, const std::string& billText, const std::string& vpvText)
		{
			InitDir(prefix);
			vpvPath = WriteExplicitSplitConfigFiles(hostPath, billText, vpvText);
		}

		~ScopedSplitConfigDir()
		{
			const std::string resolvedVpv = Vpv::SidecarConfig::ResolveVpvConfigPath(hostPath);
			if (!resolvedVpv.empty()) DeleteFileA(resolvedVpv.c_str());
			if (!hostPath.empty()) DeleteFileA(hostPath.c_str());
			if (!dir.empty()) RemoveDirectoryA(dir.c_str());
		}

		ScopedSplitConfigDir(const ScopedSplitConfigDir&) = delete;
		ScopedSplitConfigDir& operator=(const ScopedSplitConfigDir&) = delete;

	private:
		void InitDir(const char* prefix)
		{
			static std::atomic<unsigned long long> sSeq{ 0 };
			char temp[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, temp);
			const unsigned long long id = ++sSeq;
			dir = std::string(temp) + (prefix && prefix[0] ? prefix : "vp-split-cfg") + "-" +
				std::to_string(GetCurrentProcessId()) + "-" + std::to_string(id);
			CreateDirectoryA(dir.c_str(), nullptr);
			hostPath = dir + "\\VideoProcessor.cfg";
		}
	};

	// One evaluation of a configuration text by the renderer's own loader.
	struct Evaluation
	{
		bool ok = false;
		std::string describe;                    // key=value lines, '\n' only
		std::vector<std::string> fingerprint;    // fields without configurationIdentity / configurationPath
	};

	class Renderer
	{
	public:
		Renderer()
		{
			const std::string dll = ResolveBesideOrParent(Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			module_ = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module_) return;
			describe_ = reinterpret_cast<Export>(GetProcAddress(module_, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			fingerprint_ = reinterpret_cast<Export>(GetProcAddress(module_, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			static std::atomic<unsigned long long> sFolderSeq{ 0 };
			char temp[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, temp);
			folder_ = std::string(temp) + "vp-settings-tests-" +
				std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++sFolderSeq) + "\\";
			CreateDirectoryA(folder_.c_str(), nullptr);
		}
		~Renderer()
		{
			for (const std::string& path : written_) DeleteFileA(path.c_str());
			for (auto it = dirs_.rbegin(); it != dirs_.rend(); ++it) RemoveDirectoryA(it->c_str());
			if (!folder_.empty()) RemoveDirectoryA(folder_.c_str());
			if (module_)
			{
				FreeLibrary(module_);
				module_ = nullptr;
			}
		}
		Renderer(const Renderer&) = delete;
		Renderer& operator=(const Renderer&) = delete;

		bool Ready() const { return module_ && describe_ && fingerprint_; }

		// Writes `text` split into pure-Bill `VideoProcessor.cfg` + sibling `vpv.cfg` inside a NEW
		// per-case subfolder (preventing ConfigFile mtime cache hits and cross-case vpv.cfg bleed)
		// and asks the renderer for its settings.
		Evaluation Evaluate(const std::string& text)
		{
			std::string billText, vpvText;
			Vpv::SidecarConfig::SplitMixedConfigText(text, billText, vpvText);
			return EvaluateExplicit(billText, vpvText);
		}

		Evaluation EvaluateExplicit(const std::string& billText, const std::string& vpvText)
		{
			Evaluation e;
			const std::string caseDir = folder_ + "c" + std::to_string(counter_++);
			CreateDirectoryA(caseDir.c_str(), nullptr);
			dirs_.push_back(caseDir);
			const std::string path = caseDir + "\\VideoProcessor.cfg";
			const std::string vpvPath = WriteExplicitSplitConfigFiles(path, billText, vpvText);
			written_.push_back(path);
			if (!vpvPath.empty()) written_.push_back(vpvPath);
			std::vector<char> buffer(1 << 20);
			const int described = describe_(path.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			if (described <= 0) return e;
			e.describe = buffer.data();
			e.describe.erase(std::remove(e.describe.begin(), e.describe.end(), '\r'), e.describe.end());
			std::fill(buffer.begin(), buffer.end(), '\0');
			const int fingerprinted = fingerprint_(path.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			if (fingerprinted <= 0) return e;
			std::vector<std::string> fields = Split(buffer.data(), '|');
			// The first two fields are configurationIdentity and configurationPath (machine / path dependent).
			if (fields.size() > 2) fields.erase(fields.begin(), fields.begin() + 2);
			e.fingerprint = fields;
			e.ok = true;
			return e;
		}

	private:
		using Export = int(__cdecl*)(const char*, char*, int);
		HMODULE module_ = nullptr;
		Export describe_ = nullptr;
		Export fingerprint_ = nullptr;
		std::string folder_;
		std::vector<std::string> written_;
		std::vector<std::string> dirs_;
		int counter_ = 0;
	};

	// The value of `key=` in a Describe dump, or "(missing)".
	inline std::string DescribeValue(const std::string& dump, const std::string& key, bool* found = nullptr)
	{
		const std::string needle = "\n" + key + "=";
		const size_t at = ("\n" + dump).find(needle);
		if (found) *found = at != std::string::npos;
		if (at == std::string::npos) return "(missing)";
		const std::string padded = "\n" + dump;
		const size_t start = at + needle.size();
		return padded.substr(start, padded.find('\n', start) - start);
	}

	// The [vpv] keys: the validator list of the configuration loader (static const char* const vpvKeys[]).
	inline std::vector<std::string> VpvKeys(const std::string& text)
	{
		std::vector<std::string> keys;
		const size_t at = text.find("vpvKeys[] = {");
		if (at == std::string::npos) return keys;
		const size_t end = text.find("};", at);
		const std::string body = text.substr(at, end - at);
		static const std::regex quoted(R"re("([^"]+)")re");
		for (std::sregex_iterator it(body.begin(), body.end(), quoted), last; it != last; ++it)
			keys.push_back((*it)[1].str());
		return keys;
	}

	inline std::string Base()
	{
		return "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
	}
}
