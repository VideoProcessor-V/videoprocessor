// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <DisplayTopologySession.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Vpv
{
	namespace DisplayTopologyPolicy
	{
		struct DisplayModeCandidate
		{
			uint32_t width = 0;
			uint32_t height = 0;
			uint32_t refreshHz = 0;
			uint32_t bitsPerPixel = 0;
			bool interlaced = false;
		};

		double CanonicalRefreshRateHz(double rate);
		bool IsMaximumModeCandidate(const DisplayModeCandidate& mode, bool fixes);
		bool DisplayModeRanksAbove(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			bool fixes);
		bool FitsNativeMode(
			const DisplayModeCandidate& mode,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes);
		bool DisplayModeRanksAboveNative(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes);
		int ChooseMaximumMode(
			const std::vector<DisplayModeCandidate>& modes,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes);
		bool ApplyMaximumDisplayModePolicy(
			const DISPLAYCONFIG_PATH_INFO& path,
			const std::wstring& device,
			std::string& error);
		bool HasPendingRecovery(const std::string& statePath);
		bool RestorePending(
			const std::string& statePath,
			const char* reason,
			bool& restored,
			std::string& error);
		bool BeginTargetOnly(
			const std::wstring& friendlyName,
			const std::string& statePath,
			std::string& error);
		bool RecoverDisplayTopologyStartupPolicy(
			const std::string& statePath,
			const char* reason,
			const char* recoveryKey,
			const std::function<bool(std::string&)>& readRecovery,
			const std::function<bool(const std::string&, std::string&, LONG&)>& tryAllowChanges,
			const std::function<bool(const std::string&, std::string&)>& quarantineRecord,
			bool& restored,
			bool& quarantined,
			std::string& error);
		bool RecoverPendingAtStartup(
			const std::string& statePath,
			const char* reason,
			bool& restored,
			bool& quarantined,
			std::string& error);
		bool ActivateInactiveDisplayTargetPolicy(
			const DISPLAYCONFIG_PATH_INFO& selected,
			const std::wstring& friendlyName,
			const std::string& statePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, LONG&)>& applyFallback,
			const std::function<bool()>& waitForOnlyTarget,
			const std::function<bool(DISPLAYCONFIG_PATH_INFO&)>& querySingleActivePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, std::string&)>& applyMaximumMode,
			std::string& error);
	}
}
