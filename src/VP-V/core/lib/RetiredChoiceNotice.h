// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "RetiredSettings.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// D11 (owner 2026-12-05): the choices dither_vectors=own and interpolation_grain=blend are removed. A saved file that
// still holds one migrates to the default (Config rewrites it on load, editor/Migrations.cpp) and, when the file is
// parsed without Config ever opening it, the parser runs the default and reports the old value here, once per session
// per key. The renderer shows the report as the "retired setting value" entry of "Fallbacks engaged" (Ctrl+I, Config
// status, one-time notice) through FallbackCatalog::RetiredSettingValues; it is never only a log line.
// Header-only, no Windows, no clock: shared by the renderer DLL, the Config editor and tests.
namespace RetiredChoice
{
	struct Migration
	{
		const char* key;
		const char* oldValue;   // compared after ConfigFile::NormalizeName
		const char* newValue;   // the default that runs instead
	};

	inline const Migration* Table(size_t& count)
	{
		static const Migration table[] = {
			{ "interpolation_grain", "blend", "preserve" },
			{ "dither_vectors", "own", "auto" },
			{ "ambient_adapt", "on", "off" },   // retired 2026-11-12: a saved "on" does nothing now (one notice)
		};
		count = sizeof(table) / sizeof(table[0]);
		return table;
	}

	inline const Migration* Find(const std::string& key, const std::string& value)
	{
		size_t count = 0;
		const Migration* table = Table(count);
		const std::string normalized = ConfigFile::NormalizeName(value);
		for (size_t i = 0; i < count; ++i)
			if (key == table[i].key && normalized == table[i].oldValue) return &table[i];
		return nullptr;
	}

	// The Config notice, one sentence naming the profile section, key, old and new value.
	inline std::string Note(const std::string& section, const Migration& m)
	{
		return "[" + section + "] " + m.key + ": " + m.oldValue + " was removed; now " + m.newValue;
	}

	namespace detail
	{
		struct Session
		{
			std::mutex lock;
			std::vector<std::string> keys;                   // one entry per key, in report order
			std::vector<std::vector<std::string>> sections;  // the profile sections that held the old value, per key
			std::vector<const Migration*> migrations;
			std::atomic<size_t> count{ 0 };
			std::atomic<uint64_t> generation{ 0 };         // bumped only when SessionText() would change
		};

		inline Session& State()
		{
			static Session session;
			return session;
		}
	}

	// The parser met `oldValue` for `key` in `section`: true the first time this session for that key (the one notice),
	// false for every later report (other profiles of the same key only extend the sections the notice names).
	inline bool Report(const std::string& section, const std::string& key, const std::string& oldValue)
	{
		const Migration* migration = Find(key, oldValue);
		if (migration == nullptr) return false;
		detail::Session& s = detail::State();
		std::lock_guard<std::mutex> guard(s.lock);
		for (size_t i = 0; i < s.keys.size(); ++i)
			if (s.keys[i] == key)
			{
				bool known = false;
				for (const std::string& name : s.sections[i]) known = known || name == section;
				if (!known)
				{
					s.sections[i].push_back(section);
					s.generation.fetch_add(1, std::memory_order_release);   // a new section: the text changed
				}
				return false;
			}
		s.keys.push_back(key);
		s.sections.push_back({ section });
		s.migrations.push_back(migration);
		s.count.store(s.keys.size(), std::memory_order_release);
		s.generation.fetch_add(1, std::memory_order_release);   // a new key: the text changed
		return true;
	}

	// The session's reports as one line ("interpolation_grain: blend -> preserve in [vprenderer.Film]; ..."), empty when
	// none. Cheap when empty (called once per frame by the renderer's fallback sync).
	inline std::string SessionText()
	{
		detail::Session& s = detail::State();
		if (s.count.load(std::memory_order_acquire) == 0) return std::string();
		std::lock_guard<std::mutex> guard(s.lock);
		std::string out;
		for (size_t i = 0; i < s.keys.size(); ++i)
		{
			if (!out.empty()) out += "; ";
			out += s.keys[i] + ": " + s.migrations[i]->oldValue + " -> " + s.migrations[i]->newValue + " in ";
			for (size_t j = 0; j < s.sections[i].size(); ++j)
				out += (j ? ", [" : "[") + s.sections[i][j] + "]";
		}
		return out;
	}

	// Changes exactly when SessionText() would return different text (a new key or a new section of a known key); lets the
	// per-frame sync skip building the string. Starts at 0.
	inline uint64_t SessionGeneration()
	{
		return detail::State().generation.load(std::memory_order_acquire);
	}

	// Number of keys reported this session (the number of notices raised).
	inline size_t SessionCount()
	{
		return detail::State().count.load(std::memory_order_acquire);
	}

	// Forget the session's reports (called at the start of each settings load so fixed values release the notice).
	inline void ResetSession()
	{
		detail::Session& s = detail::State();
		std::lock_guard<std::mutex> guard(s.lock);
		const bool hadReports = !s.keys.empty();
		s.keys.clear();
		s.sections.clear();
		s.migrations.clear();
		s.count.store(0, std::memory_order_release);
		if (hadReports) s.generation.fetch_add(1, std::memory_order_release);
	}

	// Tests only: forget the session's reports.
	inline void ResetSessionForTests()
	{
		ResetSession();
	}
}
