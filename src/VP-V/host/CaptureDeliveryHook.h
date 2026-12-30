// VPV-HOOK-FILE
/*
 * Copyright(C) 2025 Bill Slack <bslack@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */
// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V seam file; Bill's notice kept from the regraft template.

#pragma once

// Generic, inert observer points for captured-frame delivery. With nothing registered
// every helper returns immediately. Register() is called only during start-up, before
// any capture thread runs; afterwards the registry is read-only and dispatch takes no
// lock and allocates nothing. Registration order is dispatch order. Observers run on the
// capture thread: they must not block or lock. A throw from an observer is swallowed
// here and never reaches the capture path. ResetForTesting() is for unit tests only.

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define VPV_CAPTURE_DELIVERY_DEFINED_NOMINMAX 1
#define NOMINMAX
#endif
#include <DebugLog.h>
#ifdef VPV_CAPTURE_DELIVERY_DEFINED_NOMINMAX
#undef NOMINMAX
#undef VPV_CAPTURE_DELIVERY_DEFINED_NOMINMAX
#endif

class VideoFrame;
class VideoState;

struct CaptureFrameFacts
{
	int64_t sequence = -1;
	int64_t arrivalTicks = 0;
	int width = 0;
	int height = 0;
	int encoding = 0;
	double nominalRateHz = 0;
	bool formatChanged = false;
};

class ICaptureObserver
{
public:
	virtual ~ICaptureObserver() = default;
	virtual void OnCaptureFrame(const CaptureFrameFacts&) {}
	virtual void OnSourceFormatChange(const CaptureFrameFacts&) {}
	// The delivered frame by reference (valid only for the call). `state` is the source state when
	// the delivery point has it at hand, else nullptr; nothing is copied for the observer.
	virtual void OnCaptureFrameData(const VideoFrame&, const VideoState*) {}
};

namespace CaptureDeliveryHook
{
	using Registry = std::vector<std::unique_ptr<ICaptureObserver>>;

	// Single-module DLL-only invariant (M26): in production, ONLY VpvGuiHost.cpp (VideoProcessor.exe)
	// registers/dispatches observers; HookLayerTests.cpp includes this header directly inside
	// VideoProcessor-TestBeta.dll without linking renderer host TUs. Do NOT call from renderer DLLs.
	inline Registry& Observers() { static Registry registry; return registry; }
	inline void Register(std::unique_ptr<ICaptureObserver> observer)
	{
		if (observer) Observers().push_back(std::move(observer));
	}
	inline bool Any() { return !Observers().empty(); }
	inline void ResetForTesting() { Observers().clear(); }

	namespace Detail
	{
		inline std::atomic<uint64_t>& FaultCount() noexcept
		{
			static std::atomic<uint64_t> count(0);
			return count;
		}

		inline void RecordFault(const char* op, const char* what) noexcept
		{
			const uint64_t n = FaultCount().fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("CaptureDeliveryHook::%s observer exception (count=%llu): %s",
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

	inline void Frame(const CaptureFrameFacts& facts) noexcept
	{
		if (!Any()) return;
		for (auto& o : Observers())
		{
			try { o->OnCaptureFrame(facts); }
			catch (const std::exception& e) { Detail::RecordFault("Frame", e.what()); }
			catch (...) { Detail::RecordFault("Frame", "unknown"); }
		}
	}

	inline void FrameData(const VideoFrame& frame, const VideoState* state) noexcept
	{
		if (!Any()) return;
		for (auto& o : Observers())
		{
			try { o->OnCaptureFrameData(frame, state); }
			catch (const std::exception& e) { Detail::RecordFault("FrameData", e.what()); }
			catch (...) { Detail::RecordFault("FrameData", "unknown"); }
		}
	}

	inline void FormatChange(const CaptureFrameFacts& facts) noexcept
	{
		if (!Any()) return;
		for (auto& o : Observers())
		{
			try { o->OnSourceFormatChange(facts); }
			catch (const std::exception& e) { Detail::RecordFault("FormatChange", e.what()); }
			catch (...) { Detail::RecordFault("FormatChange", "unknown"); }
		}
	}
}
