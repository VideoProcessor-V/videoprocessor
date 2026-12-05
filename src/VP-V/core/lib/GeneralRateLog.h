// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "DebugLog.h"
#include <VP-V/core/lib/GeneralRate.h>
#include <VP-V/core/lib/GeneralRateAssumed.h>

// Fixed-constant batch B7 (2026-10-18, sweep #25): a log line whenever an unmeasured-rate fallback
// starts being used. The fallbacks stay (a value is needed until the rate is measured); the log
// says so, once per use (FallbackNotice), with the site and the value assumed. Kept apart from
// GeneralRate.h so the pure policy headers do not pull in the logger.
namespace GeneralRate
{
	// `measured`: whether the real rate was available this time. Returns `measured`.
	inline bool NoteFallback(FallbackNotice& notice, bool measured, const char* site, double fallbackHz)
	{
		const bool wasAssuming = notice.InFallback();
		if (notice.Use(measured))
		{
			MarkAssumed(site, fallbackHz);   // P6-RATE: shown as the "rate assumed" fallback, not log-only
			DebugLog::Log("Rate fallback: %s has no measured rate; assuming %.3f Hz until it is measured (use %llu)",
				site, fallbackHz, static_cast<unsigned long long>(notice.Uses()));
		}
		else if (measured && wasAssuming)
			MarkMeasured(site);
		return measured;
	}
}
