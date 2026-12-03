// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Deploy-safety log-ring observer slot (DIV-LOG-02, owner 2026-10-15).
// Kept in src/VP-V/ so Bill's DebugLog.h stays at 4 unpacked seam units (1 #include + 3 stmts)
// with zero observer-slot storage or rollover code inside Bill's header. C++14, header-only.

#include <atomic>

namespace Vpv
{
	namespace CrashLogObserver
	{
		using Fn = void(__cdecl*)(int level, const char* message);

		inline std::atomic<Fn>& Slot() noexcept
		{
			static std::atomic<Fn> s_observer(nullptr);
			return s_observer;
		}

		inline Fn Load() noexcept
		{
			return Slot().load(std::memory_order_acquire);
		}

		inline void Set(Fn fn) noexcept
		{
			Slot().store(fn, std::memory_order_release);
		}

		inline void Notify(Fn fn, const char* message) noexcept
		{
			if (fn)
				fn(0, message);
		}
	}
}
