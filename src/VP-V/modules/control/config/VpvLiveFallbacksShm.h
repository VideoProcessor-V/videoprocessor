// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// F4: Header-only named shared-memory mirror for the running player's
// "Fallbacks engaged" heading so the detached Config process can display it
// even when config.live.fallbacks is not a child label in Config's window.
// Safe no-op when no player is running.

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace Vpv
{
namespace LiveFallbacksShm
{
	constexpr uint32_t kMagic = 0x56464231u; // 'VFB1'
	constexpr uint32_t kVersion = 1u;
	constexpr size_t kMaxTextBytes = 1024u;

#ifdef _WIN32
	inline const wchar_t* MappingName()
	{
		return L"Local\\VPV_LiveFallbacks_v1";
	}

	struct Layout
	{
		uint32_t magic;
		uint32_t version;
		volatile LONG seq; // seqlock: even = stable, odd = writer updating
		uint32_t pid;
		uint64_t tickMs;
		char text[kMaxTextBytes];
	};

	inline bool IsProcessAlive(uint32_t pid)
	{
		if (pid == 0)
			return false;
		if (pid == GetCurrentProcessId())
			return true;
		HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
		if (!proc)
			return false;
		const DWORD wait = WaitForSingleObject(proc, 0);
		CloseHandle(proc);
		return wait == WAIT_TIMEOUT;
	}

	// Publishes the current "Fallbacks engaged" heading from the player process.
	inline bool Write(const std::string& heading)
	{
		static std::mutex sMutex;
		static HANDLE sMapping = nullptr;
		static Layout* sView = nullptr;

		std::lock_guard<std::mutex> lock(sMutex);
		if (!sMapping)
		{
			sMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
				0, static_cast<DWORD>(sizeof(Layout)), MappingName());
			if (!sMapping)
				return false;
			sView = static_cast<Layout*>(MapViewOfFile(sMapping, FILE_MAP_ALL_ACCESS,
				0, 0, sizeof(Layout)));
			if (!sView)
			{
				CloseHandle(sMapping);
				sMapping = nullptr;
				return false;
			}
		}

		// Begin seqlock write (move seq to odd).
		LONG seq = InterlockedCompareExchange(&sView->seq, 0, 0);
		if ((seq & 1) != 0)
			++seq;
		InterlockedExchange(&sView->seq, seq + 1);
		MemoryBarrier();

		sView->magic = kMagic;
		sView->version = kVersion;
		sView->pid = GetCurrentProcessId();
		sView->tickMs = GetTickCount64();

		const size_t copyLen = heading.size() < (kMaxTextBytes - 1) ? heading.size() : (kMaxTextBytes - 1);
		if (copyLen > 0)
			std::memcpy(sView->text, heading.data(), copyLen);
		sView->text[copyLen] = '\0';

		// End seqlock write (move seq to even).
		MemoryBarrier();
		InterlockedExchange(&sView->seq, seq + 2);
		return true;
	}

	// Reads the latest heading if a live player has published one.
	// Returns false when no mapping exists, the writer process exited, or content tore repeatedly.
	inline bool Read(std::string& out)
	{
		out.clear();
		HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, MappingName());
		if (!mapping)
			return false;
		const Layout* view = static_cast<const Layout*>(MapViewOfFile(mapping, FILE_MAP_READ,
			0, 0, sizeof(Layout)));
		if (!view)
		{
			CloseHandle(mapping);
			return false;
		}

		bool ok = false;
		uint32_t pid = 0;
		char buf[kMaxTextBytes] = {};
		for (int attempt = 0; attempt < 4; ++attempt)
		{
			// Plain volatile 32-bit load (atomic on x86/x64); never use Interlocked* on FILE_MAP_READ views.
			const LONG s1 = *(&view->seq);
			if ((s1 & 1) != 0)
				continue;
			MemoryBarrier();
			const uint32_t magic = view->magic;
			const uint32_t version = view->version;
			pid = view->pid;
			std::memcpy(buf, view->text, kMaxTextBytes);
			buf[kMaxTextBytes - 1] = '\0';
			MemoryBarrier();
			const LONG s2 = *(&view->seq);
			if (s1 == s2 && magic == kMagic && version == kVersion)
			{
				ok = true;
				break;
			}
		}

		UnmapViewOfFile(view);
		CloseHandle(mapping);

		if (!ok || !IsProcessAlive(pid))
			return false;
		out = buf;
		return true;
	}
#else
	inline bool Write(const std::string&) { return false; }
	inline bool Read(std::string& out) { out.clear(); return false; }
#endif
}
}
