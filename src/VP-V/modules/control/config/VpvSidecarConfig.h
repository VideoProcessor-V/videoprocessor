// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// External sidecar configuration (`vpv.cfg`) resolved next to Bill's `VideoProcessor.cfg`.
// Uses Bill's untouched ConfigFile::Load and ConfigEditorCore::ConfigDocument directly
// (zero duplicated INI parser or serializer).
//
// C++14-clean header; read/validate functions live in VpvSidecarConfig.cpp (compiled into
// VideoProcessor-Lib, Config, ConfigTests) and ConfigDocument migrate/save functions live
// in VpvSidecarConfigDoc.cpp (compiled into Config, ConfigTests, GUI, Test).

#include <string>
#include <vector>

class ConfigFile;

namespace ConfigEditorCore
{
	struct ConfigDocument;
}

namespace Vpv
{
	namespace Schema { struct RuntimeConfigIssue; }
	namespace SidecarConfig
	{
		static const char* const kFilename = "vpv.cfg";

		// Resolves sibling `vpv.cfg` in the exact same parent directory as `hostConfigPath`
		// (or alongside VideoProcessor.cfg when `hostConfigPath` has no directory or is empty).
		std::string ResolveVpvConfigPath(const std::string& hostConfigPath);
		std::wstring ResolveVpvConfigPathW(const std::wstring& hostConfigPath);

		// True when a regular sibling `vpv.cfg` file exists on disk for `hostConfigPath`.
		bool SidecarExistsFor(const std::string& hostConfigPath);
		bool SidecarExistsForW(const std::wstring& hostConfigPath);

		// UTF-8 <-> UTF-16 path conversion & raw disk read helpers for non-ACP volumes.
		std::string WidePathToUtf8(const std::wstring& pathW);
		std::wstring DecodeUtf8OrAcpPathToWide(const std::string& path);
		bool ReadConfigRawBytesW(const std::wstring& pathW, std::string& outBytes);

		// Loads an arbitrary UTF-16 configuration file path into Bill's ConfigFile::Load,
		// transparently staging through an ASCII-safe temporary file when the path contains
		// characters outside the active Windows ANSI code page and 8.3 short names are disabled.
		// When `logicalPathOverrideW` is non-empty, `outConfig.GetLoadedPath()` preserves that
		// logical path (lossless ACP or UTF-8) instead of the temporary file path.
		bool LoadConfigFileW(
			const std::wstring& configPathW,
			ConfigFile& outConfig,
			const std::wstring& logicalPathOverrideW = std::wstring());
		bool LoadConfigFileUtf8OrAcp(const std::string& path, ConfigFile& outConfig);

		// Loads effective VP-V configuration:
		//  - If sibling `vpv.cfg` exists on disk: loads strictly via Bill's ConfigFile::Load(vpvPath, Fresh).
		//    `vpv.cfg` is the single source of truth; stale keys in VideoProcessor.cfg are never merged.
		//    Returns false and surfaces a visible diagnostic if the existing `vpv.cfg` cannot be loaded.
		//  - If sibling `vpv.cfg` does NOT exist: falls back non-destructively in memory to `hostConfig`,
		//    sets *usedLegacyFallback = true, and logs one visible notice per path.
		bool LoadEffective(
			const ConfigFile& hostConfig,
			ConfigFile& outVpvConfig,
			bool* usedLegacyFallback = nullptr,
			std::string* errorOut = nullptr);

		// Validates `vpv.cfg` strictly via Vpv::Schema::ValidateVpvConfig.
		bool ValidateVpvConfig(const ConfigFile& config, std::string& error);
		bool ValidateVpvConfigForPaths(
			const ConfigFile& config,
			const std::wstring& rawDiskWidePath,
			const std::wstring& logicalTargetWidePath,
			std::string& error);
		// Runtime validation per Owner rule (2026-12-24): validates in ONE pass, removes
		// bad keys / violating groups / bad-`when` profiles / unknown sections from cleanedOut,
		// warns on unknown/retired keys and unknown sections, and returns true iff zero
		// non-warning errors occurred.
		bool ValidateAndCleanVpvConfigForRuntime(
			const ConfigFile& config,
			ConfigFile& cleanedOut,
			std::vector<Vpv::Schema::RuntimeConfigIssue>& issuesOut);
		std::string FormatRuntimeConfigIssues(
			const std::vector<Vpv::Schema::RuntimeConfigIssue>& issues);
		bool ValidateVpvConfigForRuntime(
			const ConfigFile& config,
			std::string& error,
			std::vector<std::string>& unknownKeyWarnings);

		// Shared process-wide cache of the last accepted runtime vpv.cfg, keyed by
		// normalized lowercase ResolveVpvConfigPath(hostConfigPath) ('/' -> '\').
		bool TryLoadAcceptedRuntimeConfig(
			const std::string& hostConfigPath,
			ConfigFile& outConfig,
			bool* usedLegacyOut = nullptr);
		void StoreAcceptedRuntimeConfig(
			const std::string& hostConfigPath,
			const ConfigFile& config,
			bool usedLegacy);

		// Ownership classification helpers (normalized lowercase section / key names).
		bool IsVpvOwnedSection(const std::string& normalizedSection);
		bool IsVpvOwnedKey(const std::string& normalizedSection,
			const std::string& normalizedKey,
			const std::string& rawValue = std::string());
		bool IsVpvSharedKey(const std::string& normalizedSection,
			const std::string& normalizedKey);

		// Splits mixed INI configuration text into pure Bill text (`outBillText`) and pure
		// VP-V sidecar text (`outVpvText`) using Bill's ConfigFile line rules, IsVpvOwnedSection,
		// IsVpvOwnedKey, and Vpv::RuleExpression::IsVpvVariable. Pure C++14, zero Win32 UI deps.
		void SplitMixedConfigText(
			const std::string& mixedText,
			std::string& outBillText,
			std::string& outVpvText);

		// Non-destructively copies legacy VP-V sections and keys from `hostConfig` / `hostDoc`
		// into `outDoc` targeting sibling `vpv.cfg`. Never modifies VideoProcessor.cfg.
		// Returns true if one or more legacy VP-V entries were copied into `outDoc`.
		bool MigrateFromHostConfig(
			const ConfigFile& hostConfig,
			ConfigEditorCore::ConfigDocument& outDoc);
		bool MigrateFromHostDocument(
			const ConfigEditorCore::ConfigDocument& hostDoc,
			ConfigEditorCore::ConfigDocument& outDoc);

		// Validates candidate bytes via sibling temp file + Bill's ConfigFile::Load +
		// ValidateVpvConfig without modifying any existing file on disk.
		bool ValidateDocument(
			const ConfigEditorCore::ConfigDocument& doc,
			std::string& error);

		// Validates candidate bytes via sibling temp file + Bill's ConfigFile::Load +
		// ValidateVpvConfig, flushes via FlushAtomicTempFile, and atomically replaces `vpv.cfg`.
		// On any validation or I/O error, leaves any existing `vpv.cfg` untouched.
		bool SaveDocument(
			ConfigEditorCore::ConfigDocument& doc,
			std::string& error);
	}
}
