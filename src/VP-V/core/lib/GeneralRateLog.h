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
		if (measured)
		{
			// Lock-free steady-state fast path when already measured.
			if (!notice.InFallback())
				return true;
			Detail::AssumedRegistry& r = Detail::Registry();
			bool erased = false;
			{
				// Execute notice.Clear() and ReleaseAssumedLocked atomically under r.lock so concurrent
				// enter/leave calls on a shared FallbackNotice cannot reorder and leak `owners`.
				std::lock_guard<std::mutex> guard(r.lock);
				if (notice.Clear())
					erased = Detail::ReleaseAssumedLocked(r, site);
			}
			if (erased)
				r.generation.fetch_add(1, std::memory_order_release);
			return true;
		}
		if (notice.InFallback())
			return false;
		uint64_t useCount = 0;
		bool entered = false;
		{
			Detail::AssumedRegistry& r = Detail::Registry();
			{
				std::lock_guard<std::mutex> guard(r.lock);
				if (notice.Use(false))
				{
					entered = true;
					useCount = notice.Uses();
					Detail::AcquireAssumedLocked(r, site, fallbackHz);   // P6-RATE: shown as "rate assumed", not log-only
				}
			}
			if (entered)
				r.generation.fetch_add(1, std::memory_order_release);
		}
		if (entered)
		{
			DebugLog::Log("Rate fallback: %s has no measured rate; assuming %.3f Hz until it is measured (use %llu)",
				site, fallbackHz, static_cast<unsigned long long>(useCount));
		}
		return false;
	}
}
