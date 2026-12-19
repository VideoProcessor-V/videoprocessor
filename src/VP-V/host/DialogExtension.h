// VPV-HOOK-FILE
/*
 * Copyright(C) 2021 Dennis Fleurbaaij <mail@dennisfleurbaaij.com>
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */
// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V seam file; Bill's notice kept from the regraft template.

#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define VPV_DIALOG_EXT_DEFINED_NOMINMAX 1
#define NOMINMAX
#endif
#include <DebugLog.h>
#ifdef VPV_DIALOG_EXT_DEFINED_NOMINMAX
#undef NOMINMAX
#undef VPV_DIALOG_EXT_DEFINED_NOMINMAX
#endif

// Main dialog extension point: an extension is told about the dialog's one-second timer, may
// answer remote requests, add statistics rows, adjust the renderer-failure policy and take
// shortcut ids, without the dialog knowing it. With nothing registered every call below does
// nothing and returns the dialog's own value.
//
// Registration contract: Register() is called only at start-up, before the dialog creates its
// timers or worker threads, and the registry is read-only afterwards (UI thread only, no locks).
// Registration order is call order. Extensions are not owned and must outlive the registry.
// No MFC types appear here so the registry can be unit tested.
namespace DialogExtension
{
	using StatsRow = std::pair<std::wstring, std::wstring>;

	class IDialogExtension
	{
	public:
		virtual ~IDialogExtension() = default;

		// Once per second from the dialog's timer.
		virtual void OnTimer() {}
		// True when the request was handled; `reply` then holds the answer.
		virtual bool OnRpcRequest(const std::string& verb, const std::string& payload, std::string& reply)
		{ (void)verb; (void)payload; (void)reply; return false; }
		// Append rows to the statistics list.
		virtual void StatsRows(std::vector<StatsRow>& rows) { (void)rows; }
		// Receives the policy the dialog chose and returns the policy to use.
		virtual int OnRendererFailure(int billPolicy) { return billPolicy; }
		// True when the shortcut id was taken.
		virtual bool OnShortcut(int id) { (void)id; return false; }
	};

	namespace Detail
	{
		inline std::vector<IDialogExtension*>& Registry()
		{
			static std::vector<IDialogExtension*> registry;
			return registry;
		}

		inline std::atomic<uint64_t>& FaultCount() noexcept
		{
			static std::atomic<uint64_t> count(0);
			return count;
		}

		inline void RecordFailure(const char* op, const char* what) noexcept
		{
			const uint64_t n = FaultCount().fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("DialogExtension::%s exception (count=%llu): %s",
						op ? op : "?",
						static_cast<unsigned long long>(n),
						what ? what : "unknown");
				}
				catch (...) {}
			}
		}
	}

	inline uint64_t FailureCount() noexcept
	{
		return Detail::FaultCount().load(std::memory_order_relaxed);
	}

	// Start-up only. A null pointer is ignored.
	inline void Register(IDialogExtension* extension) noexcept
	{
		try { if (extension) Detail::Registry().push_back(extension); }
		catch (const std::exception& e) { Detail::RecordFailure("Register", e.what()); }
		catch (...) { Detail::RecordFailure("Register", "unknown"); }
	}

	inline void OnTimer() noexcept
	{
		try
		{
			for (IDialogExtension* e : Detail::Registry())
			{
				try { e->OnTimer(); }
				catch (const std::exception& ex) { Detail::RecordFailure("OnTimer", ex.what()); }
				catch (...) { Detail::RecordFailure("OnTimer", "unknown"); }
			}
		}
		catch (const std::exception& ex) { Detail::RecordFailure("OnTimer", ex.what()); }
		catch (...) { Detail::RecordFailure("OnTimer", "unknown"); }
	}

	// First extension that returns true wins.
	inline bool OnRpcRequest(const std::string& verb, const std::string& payload, std::string& reply) noexcept
	{
		try
		{
			for (IDialogExtension* e : Detail::Registry())
			{
				try { if (e->OnRpcRequest(verb, payload, reply)) return true; }
				catch (const std::exception& ex) { Detail::RecordFailure("OnRpcRequest", ex.what()); }
				catch (...) { Detail::RecordFailure("OnRpcRequest", "unknown"); }
			}
		}
		catch (const std::exception& ex) { Detail::RecordFailure("OnRpcRequest", ex.what()); }
		catch (...) { Detail::RecordFailure("OnRpcRequest", "unknown"); }
		return false;
	}

	inline void StatsRows(std::vector<StatsRow>& rows) noexcept
	{
		try
		{
			for (IDialogExtension* e : Detail::Registry())
			{
				try { e->StatsRows(rows); }
				catch (const std::exception& ex) { Detail::RecordFailure("StatsRows", ex.what()); }
				catch (...) { Detail::RecordFailure("StatsRows", "unknown"); }
			}
		}
		catch (const std::exception& ex) { Detail::RecordFailure("StatsRows", ex.what()); }
		catch (...) { Detail::RecordFailure("StatsRows", "unknown"); }
	}

	// Each extension sees the previous one's answer; an extension that throws is skipped.
	inline int OnRendererFailure(int billPolicy) noexcept
	{
		int policy = billPolicy;
		try
		{
			for (IDialogExtension* e : Detail::Registry())
			{
				try { policy = e->OnRendererFailure(policy); }
				catch (const std::exception& ex) { Detail::RecordFailure("OnRendererFailure", ex.what()); }
				catch (...) { Detail::RecordFailure("OnRendererFailure", "unknown"); }
			}
		}
		catch (const std::exception& ex) { Detail::RecordFailure("OnRendererFailure", ex.what()); }
		catch (...) { Detail::RecordFailure("OnRendererFailure", "unknown"); }
		return policy;
	}

	// First extension that returns true wins.
	inline bool OnShortcut(int id) noexcept
	{
		try
		{
			for (IDialogExtension* e : Detail::Registry())
			{
				try { if (e->OnShortcut(id)) return true; }
				catch (const std::exception& ex) { Detail::RecordFailure("OnShortcut", ex.what()); }
				catch (...) { Detail::RecordFailure("OnShortcut", "unknown"); }
			}
		}
		catch (const std::exception& ex) { Detail::RecordFailure("OnShortcut", ex.what()); }
		catch (...) { Detail::RecordFailure("OnShortcut", "unknown"); }
		return false;
	}

	// Tests only.
	inline void ResetForTesting() noexcept
	{
		try { Detail::Registry().clear(); }
		catch (const std::exception& ex) { Detail::RecordFailure("ResetForTesting", ex.what()); }
		catch (...) { Detail::RecordFailure("ResetForTesting", "unknown"); }
	}
}
