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
		struct AssumedRegistry
		{
			std::mutex lock;
			std::map<std::string, double> rates;   // sorted by site
			std::atomic<size_t> count{ 0 };
			std::atomic<uint64_t> generation{ 0 };
		};
		inline AssumedRegistry& Registry()
		{
			static AssumedRegistry registry;
			return registry;
		}
	}

	// The site starts assuming `hz` (or its assumed value changed).
	inline void MarkAssumed(const char* site, double hz)
	{
		Detail::AssumedRegistry& r = Detail::Registry();
		{
			std::lock_guard<std::mutex> guard(r.lock);
			r.rates[site ? site : ""] = hz;
			r.count.store(r.rates.size(), std::memory_order_release);
		}
		r.generation.fetch_add(1, std::memory_order_release);
	}

	// The site's rate is measured again (fast-path when no assumed rates exist so callers can clear stale
	// entries left by an earlier renderer instance without per-frame locking).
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
			out.push_back({ entry.first, entry.second });
		return out;
	}
}
