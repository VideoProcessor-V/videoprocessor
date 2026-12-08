// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// P6-RATE (CB-A-3): the unmeasured-rate fallbacks that are in force right now, so the host can
// show them (FallbackCatalog::RateAssumed) instead of leaving them in the log only. Updated by
// GeneralRate::NoteFallback on transitions only (entering the fallback, or the rate being
// measured again). One registry per module image (the EXE and the renderer DLL each own theirs
// and each surfaces its own). Pure and thread-safe; no logger, no clock.
namespace GeneralRate
{
	struct AssumedRate
	{
		std::string site;
		double hz = 0.0;
	};

	namespace Detail
	{
		struct AssumedEntry
		{
			double hz = 0.0;
			size_t owners = 0;   // active FallbackNotice owners (AcquireAssumed / ReleaseAssumed)
			bool direct = false; // set by idempotent MarkAssumed without a FallbackNotice owner
		};

		struct AssumedRegistry
		{
			std::mutex lock;
			std::map<std::string, AssumedEntry> rates;   // sorted by site
			std::atomic<size_t> count{ 0 };
			std::atomic<uint64_t> generation{ 0 };
		};
		inline AssumedRegistry& Registry()
		{
			static AssumedRegistry registry;
			return registry;
		}
		// Caller must hold `r.lock`.
		inline void AcquireAssumedLocked(AssumedRegistry& r, const char* site, double hz)
		{
			AssumedEntry& entry = r.rates[site ? site : ""];
			entry.hz = hz;
			++entry.owners;
			r.count.store(r.rates.size(), std::memory_order_release);
		}
		// Caller must hold `r.lock`. Returns true iff the site entry was erased.
		inline bool ReleaseAssumedLocked(AssumedRegistry& r, const char* site)
		{
			const auto it = r.rates.find(site ? site : "");
			if (it == r.rates.end())
				return false;
			if (it->second.owners > 0)
				--it->second.owners;
			if (it->second.owners == 0 && !it->second.direct)
			{
				r.rates.erase(it);
				r.count.store(r.rates.size(), std::memory_order_release);
				return true;
			}
			return false;
		}
	}

	// One FallbackNotice instance enters the fallback for `site` (ref-counted so sibling instances sharing a site
	// cannot cross-erase each other when one instance observes a measured rate).
	inline void AcquireAssumed(const char* site, double hz)
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		{
			std::lock_guard<std::mutex> guard(r.lock);
			Detail::AcquireAssumedLocked(r, site, hz);
		}
		r.generation.fetch_add(1, std::memory_order_release);
	}

	// One FallbackNotice instance leaves the fallback for `site`; clears the site once its last owner releases it.
	inline void ReleaseAssumed(const char* site)
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		if (r.count.load(std::memory_order_acquire) == 0)
			return;
		bool erased = false;
		{
			std::lock_guard<std::mutex> guard(r.lock);
			erased = Detail::ReleaseAssumedLocked(r, site);
		}
		if (erased)
			r.generation.fetch_add(1, std::memory_order_release);
	}

	// The site starts assuming `hz` (or its assumed value changed); idempotent for direct callers without FallbackNotice.
	inline void MarkAssumed(const char* site, double hz)
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		{
			std::lock_guard<std::mutex> guard(r.lock);
			Detail::AssumedEntry& entry = r.rates[site ? site : ""];
			entry.hz = hz;
			entry.direct = true;
			r.count.store(r.rates.size(), std::memory_order_release);
		}
		r.generation.fetch_add(1, std::memory_order_release);
	}

	// The site's rate is measured again (direct idempotent clear for callers/tests resetting a site outright;
	// fast-path when no assumed rates exist so callers can clear stale entries without per-frame locking).
	inline void MarkMeasured(const char* site)
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		if (r.count.load(std::memory_order_acquire) == 0)
			return;
		bool erased = false;
		{
			std::lock_guard<std::mutex> guard(r.lock);
			erased = r.rates.erase(site ? site : "") != 0;
			if (erased)
				r.count.store(r.rates.size(), std::memory_order_release);
		}
		if (erased)
			r.generation.fetch_add(1, std::memory_order_release);
	}

	// Changes whenever the set of assumed sites (or a value) changes; a cheap atomic read.
	inline uint64_t AssumedRatesGeneration()
	{
		return Detail::Registry().generation.load(std::memory_order_acquire);
	}

	// The sites assuming a rate now, sorted by site.
	inline std::vector<AssumedRate> AssumedRatesSnapshot()
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		std::vector<AssumedRate> out;
		std::lock_guard<std::mutex> guard(r.lock);
		out.reserve(r.rates.size());
		for (const auto& entry : r.rates)
			out.push_back({ entry.first, entry.second.hz });
		return out;
	}
}
