// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>
#include <VP-V/core/lib/CaptureDisplayFixes.h>
#include <DebugLog.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace
{
	bool QueryTargetNativeSize(
		const DISPLAYCONFIG_PATH_INFO& path, uint32_t& width, uint32_t& height)
	{
		DISPLAYCONFIG_TARGET_PREFERRED_MODE preferred = {};
		preferred.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
		preferred.header.size = sizeof(preferred);
		preferred.header.adapterId = path.targetInfo.adapterId;
		preferred.header.id = path.targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&preferred.header) != ERROR_SUCCESS ||
			preferred.width == 0 || preferred.height == 0)
			return false;
		width = preferred.width;
		height = preferred.height;
		return true;
	}
}

namespace Vpv
{
	namespace DisplayTopologyPolicy
	{
		double CanonicalRefreshRateHz(double rate)
		{
			if (!(rate > 0.0) || !std::isfinite(rate))
				return rate;
			const double n = std::floor(rate * 1.001 + 0.5);
			if (n < 11.0)
				return rate;
			const double fractional = n * 1000.0 / 1001.0;
			if (std::abs(rate - fractional) >= 0.01)
				return rate;
			return std::floor(fractional * 1000.0 + 0.5) / 1000.0;
		}

		bool IsMaximumModeCandidate(const DisplayModeCandidate& mode, bool fixes)
		{
			return mode.bitsPerPixel >= 32 && mode.width != 0 && mode.height != 0 &&
				mode.refreshHz != 0 && (!fixes || !mode.interlaced);
		}

		bool DisplayModeRanksAbove(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			bool fixes)
		{
			const uint64_t area = static_cast<uint64_t>(candidate.width) * candidate.height;
			const uint64_t bestArea = static_cast<uint64_t>(best.width) * best.height;
			if (!fixes)
			{
				return candidate.refreshHz > best.refreshHz ||
					(candidate.refreshHz == best.refreshHz && area > bestArea);
			}
			return area > bestArea ||
				(area == bestArea && candidate.refreshHz > best.refreshHz);
		}

		bool FitsNativeMode(
			const DisplayModeCandidate& mode,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			if (!fixes || nativeWidth == 0 || nativeHeight == 0)
				return true;
			return mode.width <= nativeWidth && mode.height <= nativeHeight;
		}

		bool DisplayModeRanksAboveNative(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			if (fixes && nativeWidth != 0 && nativeHeight != 0)
			{
				const bool candidateNative =
					candidate.width == nativeWidth && candidate.height == nativeHeight;
				const bool bestNative =
					best.width == nativeWidth && best.height == nativeHeight;
				if (candidateNative != bestNative)
					return candidateNative;
			}
			return DisplayModeRanksAbove(candidate, best, fixes);
		}

		int ChooseMaximumMode(
			const std::vector<DisplayModeCandidate>& modes,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			for (int pass = 0; pass < 2; ++pass)
			{
				const bool restrict = pass == 0;
				int bestIndex = -1;
				for (size_t i = 0; i < modes.size(); ++i)
				{
					const DisplayModeCandidate& mode = modes[i];
					if (!IsMaximumModeCandidate(mode, fixes))
						continue;
					if (restrict && !FitsNativeMode(mode, nativeWidth, nativeHeight, fixes))
						continue;
					if (bestIndex < 0 || DisplayModeRanksAboveNative(
						mode,
						modes[static_cast<size_t>(bestIndex)],
						restrict ? nativeWidth : 0u,
						restrict ? nativeHeight : 0u,
						fixes))
					{
						bestIndex = static_cast<int>(i);
					}
				}
				if (bestIndex >= 0 || !fixes || nativeWidth == 0 || nativeHeight == 0)
					return bestIndex;
			}
			return -1;
		}

		bool ApplyMaximumDisplayModePolicy(
			const DISPLAYCONFIG_PATH_INFO& path,
			const std::wstring& device,
			std::string& error)
		{
			const bool fixes = CaptureDisplayFixes::Enabled();
			std::vector<DEVMODEW> enumerated;
			std::vector<DisplayModeCandidate> candidates;
			for (DWORD index = 0;; ++index)
			{
				DEVMODEW candidate = {};
				candidate.dmSize = sizeof(candidate);
				if (!EnumDisplaySettingsExW(device.c_str(), index, &candidate, 0))
					break;
				enumerated.push_back(candidate);
				DisplayModeCandidate described;
				described.width = candidate.dmPelsWidth;
				described.height = candidate.dmPelsHeight;
				described.refreshHz = candidate.dmDisplayFrequency;
				described.bitsPerPixel = candidate.dmBitsPerPel;
				described.interlaced = (candidate.dmDisplayFlags & DM_INTERLACED) != 0;
				candidates.push_back(described);
			}
			uint32_t nativeWidth = 0;
			uint32_t nativeHeight = 0;
			const bool nativeKnown =
				fixes && QueryTargetNativeSize(path, nativeWidth, nativeHeight);
			if (!nativeKnown)
				nativeWidth = nativeHeight = 0;
			const int chosen = ChooseMaximumMode(candidates, nativeWidth, nativeHeight, fixes);
			const bool found = chosen >= 0;
			DEVMODEW best = found ? enumerated[static_cast<size_t>(chosen)] : DEVMODEW{};
			if (!found ||
				ChangeDisplaySettingsExW(device.c_str(), &best, nullptr, CDS_TEST, nullptr) !=
					DISP_CHANGE_SUCCESSFUL ||
				ChangeDisplaySettingsExW(device.c_str(), &best, nullptr, 0, nullptr) !=
					DISP_CHANGE_SUCCESSFUL)
			{
				error = "cannot apply maximum compatible display mode";
				return false;
			}
			DebugLog::Log(
				"Display maximum mode applied: device=%S resolution=%lux%lu refresh=%luHz "
				"native=%ux%u%s",
				device.c_str(), best.dmPelsWidth, best.dmPelsHeight,
				best.dmDisplayFrequency, nativeWidth, nativeHeight,
				nativeKnown ? "" : " (unknown)");
			return true;
		}

		bool RecoverDisplayTopologyStartupPolicy(
			const std::string& statePath,
			const char* reason,
			const char* recoveryKey,
			const std::function<bool(std::string&)>& readRecovery,
			const std::function<bool(const std::string&, std::string&, LONG&)>& tryAllowChanges,
			const std::function<bool(const std::string&, std::string&)>& quarantineRecord,
			bool& restored,
			bool& quarantined,
			std::string& error)
		{
			restored = false;
			quarantined = false;
			error.clear();
			std::string exactError;
			if (DisplayTopologySession::RestorePending(statePath, reason, restored, exactError))
				return true;

			std::string encoded;
			if (!readRecovery(encoded))
			{
				error = exactError;
				return false;
			}

			std::string fallback = "none";
			std::string decodeError;
			LONG result = ERROR_SUCCESS;
			if (tryAllowChanges(encoded, decodeError, result))
			{
				fallback = "allow-changes";
			}
			else if (decodeError.empty())
			{
				// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
				DebugLog::Log(
					"Display topology startup fallback: allow-changes failed windows_error=%ld",
					result);
				result = SetDisplayConfig(
					0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
				if (result == ERROR_SUCCESS)
					fallback = "extend";
				else
					// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
					DebugLog::Log(
						"Display topology startup fallback: extend failed windows_error=%ld",
						result);
			}

			SYSTEMTIME now = {};
			GetLocalTime(&now);
			char stamp[32];
			snprintf(stamp, sizeof(stamp), "%04u%02u%02u-%02u%02u%02u",
				now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
			const std::string quarantineKey =
				std::string(recoveryKey) + ".quarantined-" + stamp;
			std::string quarantineError;
			quarantined = quarantineRecord(quarantineKey, quarantineError);
			restored = fallback != "none";
			error = exactError;
			if (!decodeError.empty())
				error += "; " + decodeError;
			if (!quarantineError.empty())
				error += "; quarantine: " + quarantineError;
			// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
			DebugLog::Log(
				"Display topology startup recovery: reason=%s exact=failed fallback=%s "
				"quarantined=%d key=%s error=%s",
				reason, fallback.c_str(), quarantined ? 1 : 0,
				quarantineKey.c_str(), error.c_str());
			return restored;
		}

		bool RecoverPendingAtStartup(
			const std::string& statePath,
			const char* reason,
			bool& restored,
			bool& quarantined,
			std::string& error)
		{
			constexpr const char* kRecoveryKey = "display_recovery.v1";
			auto readEntry = [](const std::string& line, std::string& key, std::string& value) {
				const size_t colon = line.find(':');
				if (colon == std::string::npos)
					return false;
				auto trim = [](std::string s) {
					size_t b = 0;
					while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
						++b;
					size_t e = s.size();
					while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
						--e;
					return s.substr(b, e - b);
				};
				key = trim(line.substr(0, colon));
				value = trim(line.substr(colon + 1));
				return !key.empty();
			};
			auto readRecovery = [&](std::string& encoded) {
				std::ifstream in(statePath);
				std::string line;
				while (std::getline(in, line))
				{
					std::string k, v;
					if (readEntry(line, k, v) && k == kRecoveryKey && !v.empty())
					{
						encoded = v;
						return true;
					}
				}
				return false;
			};
			auto tryAllowChanges = [](const std::string& encoded, std::string& decErr, LONG& status) {
				decErr.clear();
				status = ERROR_SUCCESS;
				// Wire format matches DisplayTopologySession.cpp (display_recovery.v1, VPR1 + FNV-1a checksum).
				constexpr uint32_t kRecoveryMagic = 0x31525056u; // "VPR1"
				struct RecoveryHeader
				{
					uint32_t magic;
					uint32_t version;
					uint32_t pathSize;
					uint32_t modeSize;
					uint32_t pathCount;
					uint32_t modeCount;
					uint32_t checksum;
				};
				auto hexDigit = [](char c) -> int {
					if (c >= '0' && c <= '9') return c - '0';
					if (c >= 'a' && c <= 'f') return c - 'a' + 10;
					if (c >= 'A' && c <= 'F') return c - 'A' + 10;
					return -1;
				};
				if (encoded.empty() || (encoded.size() % 2) != 0)
				{
					decErr = "display recovery record is not valid hexadecimal data";
					return false;
				}
				std::vector<uint8_t> bytes(encoded.size() / 2);
				for (size_t i = 0; i < bytes.size(); ++i)
				{
					const int hi = hexDigit(encoded[i * 2]);
					const int lo = hexDigit(encoded[i * 2 + 1]);
					if (hi < 0 || lo < 0)
					{
						decErr = "display recovery record is not valid hexadecimal data";
						return false;
					}
					bytes[i] = static_cast<uint8_t>((hi << 4) | lo);
				}
				if (bytes.size() < sizeof(RecoveryHeader))
				{
					decErr = "display recovery record is truncated";
					return false;
				}
				RecoveryHeader header{};
				std::memcpy(&header, bytes.data(), sizeof(header));
				if (header.magic != kRecoveryMagic || header.version != 1 ||
					header.pathSize != sizeof(DISPLAYCONFIG_PATH_INFO) ||
					header.modeSize != sizeof(DISPLAYCONFIG_MODE_INFO))
				{
					decErr = "display recovery record version or structure size is incompatible";
					return false;
				}
				const size_t payloadAvail = bytes.size() - sizeof(header);
				if (header.pathCount == 0 ||
					header.pathCount > payloadAvail / header.pathSize ||
					header.modeCount > payloadAvail / header.modeSize)
				{
					decErr = "display recovery record length is invalid";
					return false;
				}
				const size_t pathBytes = static_cast<size_t>(header.pathCount) * header.pathSize;
				const size_t modeBytes = static_cast<size_t>(header.modeCount) * header.modeSize;
				if (pathBytes > payloadAvail || modeBytes > payloadAvail - pathBytes ||
					pathBytes + modeBytes != payloadAvail)
				{
					decErr = "display recovery record length is invalid";
					return false;
				}
				// FNV-1a 32-bit checksum over the payload matching DisplayTopologySession::Checksum.
				uint32_t hash = 2166136261u;
				const uint8_t* const payload = bytes.data() + sizeof(header);
				for (size_t i = 0; i < payloadAvail; ++i)
				{
					hash ^= payload[i];
					hash *= 16777619u;
				}
				if (hash != header.checksum)
				{
					decErr = "display recovery record checksum failed";
					return false;
				}
				std::vector<DISPLAYCONFIG_PATH_INFO> paths(header.pathCount);
				std::vector<DISPLAYCONFIG_MODE_INFO> modes(header.modeCount);
				std::memcpy(paths.data(), payload, pathBytes);
				if (modeBytes > 0)
					std::memcpy(modes.data(), payload + pathBytes, modeBytes);
				// Decode succeeded: leave decErr empty so RecoverDisplayTopologyStartupPolicy
				// falls through to SDC_TOPOLOGY_EXTEND if SDC_ALLOW_CHANGES fails.
				status = SetDisplayConfig(
					static_cast<UINT32>(paths.size()),
					paths.data(),
					static_cast<UINT32>(modes.size()),
					modes.empty() ? nullptr : modes.data(),
					SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
				return status == ERROR_SUCCESS;
			};
			auto quarantineRecord = [&](const std::string& qKey, std::string& qErr) {
				std::vector<std::string> lines;
				std::string quarantinedValue;
				{
					std::ifstream in(statePath);
					std::string line;
					while (std::getline(in, line))
					{
						std::string k, v;
						if (readEntry(line, k, v) && k == kRecoveryKey)
						{
							quarantinedValue = v;
							continue;
						}
						lines.push_back(line);
					}
				}
				if (lines.empty())
					lines.push_back("# Managed by VideoProcessor.");
				if (!quarantinedValue.empty())
					lines.push_back(qKey + ": " + quarantinedValue);
				const std::string tmpPath = statePath + ".tmp";
				{
					std::ofstream out(tmpPath, std::ios::out | std::ios::trunc);
					if (!out)
					{
						qErr = "cannot write quarantined state file";
						return false;
					}
					for (const std::string& l : lines)
						out << l << "\n";
					out.flush();
					if (!out)
					{
						qErr = "cannot flush quarantined state file";
						return false;
					}
				}
				if (!MoveFileExA(tmpPath.c_str(), statePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
				{
					DeleteFileA(tmpPath.c_str());
					qErr = "cannot replace state file during quarantine";
					return false;
				}
				return true;
			};
			return RecoverDisplayTopologyStartupPolicy(
				statePath,
				reason,
				kRecoveryKey,
				readRecovery,
				tryAllowChanges,
				quarantineRecord,
				restored,
				quarantined,
				error);
		}

		bool ActivateInactiveDisplayTargetPolicy(
			const DISPLAYCONFIG_PATH_INFO& selected,
			const std::wstring& friendlyName,
			const std::string& statePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, LONG&)>& applyFallback,
			const std::function<bool()>& waitForOnlyTarget,
			const std::function<bool(DISPLAYCONFIG_PATH_INFO&)>& querySingleActivePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, std::string&)>& applyMaximumMode,
			std::string& error)
		{
			DISPLAYCONFIG_PATH_INFO path = selected;
			path.flags |= DISPLAYCONFIG_PATH_ACTIVE;
			path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
			path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
			LONG result = ERROR_SUCCESS;
			const UINT32 supplied = SDC_TOPOLOGY_SUPPLIED | SDC_ALLOW_PATH_ORDER_CHANGES;
			bool applied = SetDisplayConfig(1, &path, 0, nullptr,
				SDC_VALIDATE | supplied) == ERROR_SUCCESS &&
				(result = SetDisplayConfig(1, &path, 0, nullptr,
					SDC_APPLY | supplied)) == ERROR_SUCCESS;
			if (!applied)
				applied = applyFallback(path, result);
			if (!applied || !waitForOnlyTarget())
			{
				error = applied ?
					"configured inactive target did not become the only active display" :
					"SetDisplayConfig could not activate the inactive target (Windows error " +
						std::to_string(result) + ")";
				bool restored = false;
				std::string restoreError;
				DisplayTopologySession::RestorePending(
					statePath, "target-only-inactive-activation-failure", restored, restoreError);
				if (!restoreError.empty())
					error += "; restore: " + restoreError;
				return false;
			}
			DISPLAYCONFIG_PATH_INFO activatedPath = {};
			if (!querySingleActivePath(activatedPath))
			{
				error = "cannot read the activated target's display path";
				bool restored = false;
				std::string restoreError;
				DisplayTopologySession::RestorePending(
					statePath, "target-only-inactive-query-failure", restored, restoreError);
				return false;
			}
			std::string maximumModeError;
			if (!applyMaximumMode(activatedPath, maximumModeError))
			{
				error = maximumModeError;
				bool restored = false;
				std::string restoreError;
				DisplayTopologySession::RestorePending(
					statePath, "target-only-maximum-mode-failure", restored, restoreError);
				if (!restoreError.empty())
					error += "; restore: " + restoreError;
				return false;
			}
			DebugLog::Log("Target-only display topology active: target='%S' "
				"activated_from_inactive=1 recovery_pending=1", friendlyName.c_str());
			return true;
		}
	}
}
