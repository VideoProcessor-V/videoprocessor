// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// F7 (GRANT-F7-STARTUP-SPLIT): declaration-only header (implementation in StartupConfigSplit.cpp).

#include <functional>
#include <string>

namespace Vpv
{
	namespace StartupConfigSplit
	{
		enum class SplitOutcome
		{
			NotNeeded,
			SidecarAlreadyExists,
			ReadFailed,
			Declined,
			BackupFailed,
			WriteFailed,
			Completed,
		};

		using PromptFn = std::function<bool(const std::wstring& hostPathW, const std::wstring& sidecarPathW)>;
		using BackupFn = std::function<bool(const std::wstring& hostPathW, const std::wstring& backupPathW, unsigned long& errorOut)>;

		SplitOutcome OfferSplitForConfigPath(
			const std::wstring& hostPathW,
			const PromptFn& prompt = PromptFn(),
			const BackupFn& backupFn = BackupFn(),
			std::string* messageOut = nullptr);

		bool OfferSplitBeforeValidation() noexcept;
	}
}
