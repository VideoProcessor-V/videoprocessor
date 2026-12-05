// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFB-LAT: the VP-V pathway's default queue delay. One named constant (the standard delay, derived from
// DelayBudget) and the AVR-safe ceiling derived from it; every reader of the default (queue extras, the
// Config row and its fallback) goes through this header so no second literal exists.
#pragma once

#include <VP-V/core/DelayBudget.h>

namespace Vpv
{
	namespace QueueDefaults
	{
		// Owner decisions 2026-11-11 / 11-14 / 12-05: the standard delay is the DelayBudget budget (250 ms, full
		// strength); the same derivation as TdV2::kDefaultQueueBudgetMs.
		constexpr int kStandardDelayMs = static_cast<int>(DelayBudget::Inputs().budgetMs);

		// AVR-safe: 4/5 of the standard (200 ms), a ceiling for AVRs that cap their audio delay, never a floor.
		constexpr int kAvrSafeDelayMs = (kStandardDelayMs * 4) / 5;

		// The default for a queue whose delay no section decided (VP-V pathway only; the caller never calls this for
		// Original). decided: a section wrote target_latency_ms, or a variant's own target_frames switched it off.
		// lowLatencyPath: the low-latency path keeps its budget at 0, so it gets no default. Returns true if applied.
		inline bool ApplyStandardIfUnset(bool decided, bool lowLatencyPath, bool& hasTargetLatencyMs, int& targetLatencyMs)
		{
			if (decided || hasTargetLatencyMs || lowLatencyPath) return false;
			hasTargetLatencyMs = true;
			targetLatencyMs = kStandardDelayMs;
			return true;
		}
	}
}
