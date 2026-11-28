#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace DisplayTopologySession
{
	// Restores a durable pre-session topology, if present. A successful no-op
	// returns true with restored=false. The recovery record is removed only
	// after SetDisplayConfig succeeds and the restored targets are active.
	bool RestorePending(const std::string& statePath, const char* reason,
		bool& restored, std::string& error);

	bool HasPendingRecovery(const std::string& statePath);

	bool RecoverPendingAtStartup(const std::string& statePath,
		const char* reason, bool& restored, bool& quarantined,
		std::string& error);

	double CanonicalRefreshRateHz(double rate);

	struct DisplayModeCandidate
	{
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t refreshHz = 0;
		uint32_t bitsPerPixel = 0;
		bool interlaced = false;
	};

	bool IsMaximumModeCandidate(const DisplayModeCandidate& mode, bool fixes = true);
	bool DisplayModeRanksAbove(const DisplayModeCandidate& candidate, const DisplayModeCandidate& best, bool fixes = true);
	bool FitsNativeMode(const DisplayModeCandidate& mode, uint32_t nativeWidth, uint32_t nativeHeight, bool fixes = true);
	bool DisplayModeRanksAboveNative(const DisplayModeCandidate& candidate, const DisplayModeCandidate& best, uint32_t nativeWidth, uint32_t nativeHeight, bool fixes = true);
	int ChooseMaximumMode(const std::vector<DisplayModeCandidate>& modes, uint32_t nativeWidth, uint32_t nativeHeight, bool fixes = true);

	// Captures and persists the current topology, then atomically replaces it
	// with the one uniquely connected target matching friendlyName. The target
	// may currently be inactive. Existing topology is restored on any failure
	// after persistence.
	bool BeginTargetOnly(const std::wstring& friendlyName,
		const std::string& statePath, std::string& error);
}
