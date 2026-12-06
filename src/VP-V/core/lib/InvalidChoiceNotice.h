// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// SR-13: a saved value the parser does not recognise (today: source_resolution) keeps the base setting and says so. The
// parser reports the section, the key, the bad value and the value that runs instead, once per (section, key, bad value)
// per session; the renderer shows the report as the "invalid setting value" entry of "Fallbacks engaged" (Ctrl+I, Config
// status, one-time notice) through FallbackCatalog::InvalidSettingValues. It is never only a log line.
// Same shape as RetiredChoiceNotice.h. Header-only, no Windows, no clock: shared by the renderer DLL, the Config editor and tests.
namespace InvalidChoice
{
	namespace detail
	{
		struct Entry { std::string section, key, bad, used; };
		struct Session
		{
			std::mutex lock;
			std::vector<Entry> entries;
			std::atomic<size_t> count{ 0 };
			std::atomic<uint64_t> generation{ 0 };   // bumped only when SessionText() would change
			size_t dropped = 0;   // distinct reports past kMaxEntries (named in SessionText as "and N more")
		};

		inline Session& State()
		{
			static Session session;
			return session;
		}

		constexpr size_t kMaxEntries = 8;   // a hand-edited file cannot grow the status line without bound
	}

	// True the first time this session for this (section, key, bad value): the one notice. Later repeats, and entries past the
	// cap, return false.
	inline bool Report(const std::string& section, const std::string& key, const std::string& badValue, const std::string& usedValue)
	{
		detail::Session& s = detail::State();
		std::lock_guard<std::mutex> guard(s.lock);
		for (const detail::Entry& e : s.entries)
			if (e.section == section && e.key == key && e.bad == badValue) return false;
		if (s.entries.size() >= detail::kMaxEntries)
		{
			++s.dropped;
			s.generation.fetch_add(1, std::memory_order_release);
			return false;
		}
		s.entries.push_back({ section, key, badValue, usedValue });
		s.count.store(s.entries.size(), std::memory_order_release);
		s.generation.fetch_add(1, std::memory_order_release);
		return true;
	}

	// The session's reports as one line ("[Film] source_resolution: '1234x' is not recognised; using 'native'; ..."), empty when
	// none. Cheap when empty (called once per frame by the renderer's fallback sync).
	inline std::string SessionText()
	{
		detail::Session& s = detail::State();
		if (s.count.load(std::memory_order_acquire) == 0) return std::string();
		std::lock_guard<std::mutex> guard(s.lock);
		std::string out;
		for (const detail::Entry& e : s.entries)
		{
			if (!out.empty()) out += "; ";
			out += "[" + e.section + "] " + e.key + ": '" + e.bad + "' is not recognised; using '" + e.used + "'";
		}
		if (s.dropped > 0) out += "; and " + std::to_string(s.dropped) + " more";
		return out;
	}

	// Changes exactly when SessionText() would return different text (a new report, overflow count bump, or reset);
	// lets per-frame polling skip locking and string rebuild when unchanged. Starts at 0.
	inline uint64_t SessionGeneration()
	{
		return detail::State().generation.load(std::memory_order_acquire);
	}

	inline uint64_t Generation()
	{
		return SessionGeneration();
	}

	inline size_t SessionCount()
	{
		return detail::State().count.load(std::memory_order_acquire);
	}

	// Forget the session's reports (called at the start of each settings load so fixed values release the notice).
	inline void ResetSession()
	{
		detail::Session& s = detail::State();
		std::lock_guard<std::mutex> guard(s.lock);
		const bool hadReports = !s.entries.empty() || s.dropped > 0;
		s.entries.clear();
		s.dropped = 0;
		s.count.store(0, std::memory_order_release);
		if (hadReports)
			s.generation.fetch_add(1, std::memory_order_release);
	}

	// Tests only: forget the session's reports.
	inline void ResetSessionForTests()
	{
		ResetSession();
	}
}
