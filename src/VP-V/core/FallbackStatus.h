#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../modules/control/diagnostics/VpEventLine.h"

// "Fallbacks engaged" (owner rule vp-no-silent-fallbacks, 2026-10-20; r6 fix 7, 2026-10-24).
// Every AUTOMATIC fallback or quality downgrade is visible, never log-only, under ONE heading in
// the Ctrl+I overlay, the Config status and the Ctrl+Alt+D bundle:
//
//   Fallbacks engaged: capture GPU unpack (CPU formatters for the session: <reason>); render-ahead (off: ...)
//   Fallbacks engaged: none
//
// plus a brief one-time notice (no always-on OSD) the first time each fallback engages in a session.
//
// A component that can fall back owns a stable id (the entry's name) and calls Engage(id, reason)
// when it falls back and Release(id) when it recovers; nothing else is needed. The renderer
// publishes Heading() through IVideoRenderer::GetFallbacksStatus; the GUI shows it and asks
// Notices::Take for the entries it has not announced yet.
//
// Header-only and pure (no Windows, no clock): shared by the EXE, the renderer DLL and the tests.
namespace FallbackStatus
{
	constexpr const char* kHeading = "Fallbacks engaged: ";
	constexpr const char* kNone = "none";
	constexpr const char* kSeparator = "; ";

	struct Entry
	{
		std::string id;       // stable short name, e.g. "capture GPU unpack"
		std::string reason;   // short reason / active path, e.g. "CPU formatters for the session: <error>"
	};

	// "Fallbacks engaged: a (why); b (why)" or "Fallbacks engaged: none". Ids keep engagement order.
	// Bodies compiled in FallbackStatus.cpp (VideoProcessor-Lib) so Bill TUs carry declarations only.
	std::string Format(const std::vector<Entry>& entries);

	// The ids in a Format()ted heading (for the GUI's one-time notices). Reasons may contain
	// "; " inside parentheses; only top-level separators split.
	std::vector<std::string> Ids(const std::string& heading);

	// A heading with one more (host-owned) entry; "none" or empty is replaced by the entry.
	std::string AppendEntry(const std::string& heading, const Entry& entry);

	// The engaged fallbacks of one component (thread-safe). Engage/Release return true when the
	// heading changed, so the caller can log once.
	class Registry
	{
	public:
		bool Engage(const std::string& id, const std::string& reason)
		{
			{
				std::lock_guard<std::mutex> guard(mutex);
				bool found = false;
				for (Entry& e : entries)
					if (e.id == id)
					{
						if (e.reason == reason)
							return false;
						e.reason = reason;
						found = true;
						break;
					}
				if (!found)
					entries.push_back({ id, reason });
				entryCount_.store(entries.size(), std::memory_order_release);
			}
			VpEvent::Emit(VpEvent::Kind::fallback, { { "state", "engaged" }, { "id", id }, { "reason", reason } });
			return true;
		}
		bool Release(const std::string& id)
		{
			if (entryCount_.load(std::memory_order_acquire) == 0)
				return false;
			std::string reason;
			{
				std::lock_guard<std::mutex> guard(mutex);
				const auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return e.id == id; });
				if (it == entries.end())
					return false;
				reason = it->reason;
				entries.erase(it);
				entryCount_.store(entries.size(), std::memory_order_release);
			}
			VpEvent::Emit(VpEvent::Kind::fallback, { { "state", "released" }, { "id", id }, { "reason", reason } });
			return true;
		}
		bool Release(const char* id)
		{
			if (!id || entryCount_.load(std::memory_order_acquire) == 0)
				return false;
			std::string releasedId;
			std::string reason;
			{
				std::lock_guard<std::mutex> guard(mutex);
				const auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return e.id == id; });
				if (it == entries.end())
					return false;
				releasedId = it->id;
				reason = it->reason;
				entries.erase(it);
				entryCount_.store(entries.size(), std::memory_order_release);
			}
			VpEvent::Emit(VpEvent::Kind::fallback, { { "state", "released" }, { "id", releasedId }, { "reason", reason } });
			return true;
		}
		bool Engaged(const std::string& id) const
		{
			if (entryCount_.load(std::memory_order_acquire) == 0)
				return false;
			std::lock_guard<std::mutex> guard(mutex);
			return std::any_of(entries.begin(), entries.end(), [&](const Entry& e) { return e.id == id; });
		}
		bool Engaged(const char* id) const
		{
			if (!id || entryCount_.load(std::memory_order_acquire) == 0)
				return false;
			std::lock_guard<std::mutex> guard(mutex);
			return std::any_of(entries.begin(), entries.end(), [&](const Entry& e) { return e.id == id; });
		}
		std::vector<Entry> Entries() const
		{
			if (entryCount_.load(std::memory_order_acquire) == 0)
				return std::vector<Entry>();
			std::lock_guard<std::mutex> guard(mutex);
			return entries;
		}
		void EntriesInto(std::vector<Entry>& out) const
		{
			if (entryCount_.load(std::memory_order_acquire) == 0)
			{
				out.clear();
				return;
			}
			std::lock_guard<std::mutex> guard(mutex);
			out.assign(entries.begin(), entries.end());
		}
		std::string Heading() const
		{
			if (entryCount_.load(std::memory_order_acquire) == 0)
			{
				std::string text;
				text.reserve(std::strlen(kHeading) + std::strlen(kNone));
				text.append(kHeading);
				text.append(kNone);
				return text;
			}
			return Format(Entries());
		}
		bool Empty() const
		{
			return entryCount_.load(std::memory_order_acquire) == 0;
		}
		void Clear()
		{
			std::lock_guard<std::mutex> guard(mutex);
			entries.clear();
			entryCount_.store(entries.size(), std::memory_order_release);
		}

	private:
		mutable std::mutex mutex;
		std::vector<Entry> entries;
		std::atomic<size_t> entryCount_{ 0 };
	};

	// The GUI side: each fallback id is announced once per session (a brief transient notice),
	// however often it engages and releases afterwards.
	class Notices
	{
	public:
		// The ids in `heading` not announced yet (now marked announced).
		std::vector<std::string> Take(const std::string& heading)
		{
			return Take(heading, std::vector<std::string>());
		}
		// FP2 D1c: an id in `reannounceIds` is announced again whenever its reason text differs from the last announced one.
		std::vector<std::string> Take(const std::string& heading, const std::vector<std::string>& reannounceIds)
		{
			std::vector<std::string> fresh;
			for (const std::string& id : Ids(heading))
			{
				const bool again = std::find(reannounceIds.begin(), reannounceIds.end(), id) != reannounceIds.end();
				const std::string reason = again ? ReasonOf(heading, id) : std::string();
				if (announced.insert(id).second)
				{
					if (again) lastReason[id] = reason;
					fresh.push_back(id);
				}
				else if (again && lastReason[id] != reason)
				{
					lastReason[id] = reason;
					fresh.push_back(id);
				}
			}
			return fresh;
		}
		bool Announced(const std::string& id) const { return announced.count(id) != 0; }

	private:
		// The reason text of `id` in a Format()ted heading ("id (reason)"); "" when it has none.
		static std::string ReasonOf(const std::string& heading, const std::string& id)
		{
			const size_t at = heading.find(id + " (");
			if (at == std::string::npos)
				return std::string();
			const size_t open = at + id.size() + 2;
			int depth = 1;
			size_t i = open;
			for (; i < heading.size() && depth > 0; ++i)
				depth += heading[i] == '(' ? 1 : (heading[i] == ')' ? -1 : 0);
			return heading.substr(open, (depth == 0 ? i - 1 : i) - open);
		}
		std::set<std::string> announced;
		std::map<std::string, std::string> lastReason;
	};
}
