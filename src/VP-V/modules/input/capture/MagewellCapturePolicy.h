// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <magewell/MagewellBackend.h>

#include <chrono>
#include <cstdint>

namespace MagewellBackend
{
	void SetRecoverFaults(bool on);
	bool RecoverFaults();
	bool OriginalPathway();
	void SetOriginalPathway(bool originalPathway);
	void SetFaultRecoveryDisabled(bool disabled);
	bool IsFaultRecoveryDisabled();
	uint64_t MissedFramesBetween(
		int64_t previousStart100ns,
		int64_t currentStart100ns,
		uint32_t framePeriod100ns,
		uint64_t maxGapFrames = 1000);
	void OrderPrimariesByChromaticity(
		const double x[3],
		const double y[3],
		int& redIndex,
		int& greenIndex,
		int& blueIndex);
	bool RecoverableHoldOff(
		bool haveState,
		uint32_t consecutiveFaults,
		bool realSignalChange,
		std::chrono::steady_clock::time_point now,
		std::chrono::steady_clock::time_point retryAfter);
	uint32_t RecoverableFaultBackoffMs(uint32_t consecutiveFaults);
}
