// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace OutputDepthPolicy
{
	// Outcome of querying the active HDMI/DP link colour depth (BPC) for a monitor.
	enum class LinkDepthQueryStatus
	{
		Ok = 0,
		UnknownDefault,     // Driver reported NV_BPC_DEFAULT or unrecognized enum value
		InvalidMonitor,     // Null HMONITOR or GetMonitorInfoW failed
		LibraryUnavailable, // nvapi64.dll / nvapi_QueryInterface not available (non-NVIDIA or no driver)
		DeviceNotFound,     // NVAPI reported no NVIDIA GPU / display driving this output
		Unsupported,        // Driver / GPU does not support NvAPI_Disp_ColorControl
		QueryFailed,        // Other NVAPI error (see nvapiStatus and errorDetail)
	};

	// Official NV_BPC enum values from 3rdparty/nvapi/nvapi.h (verified via static_assert in .cpp).
	enum class NvBpcCode : int
	{
		Default = 0,
		Bpc6 = 1,
		Bpc8 = 2,
		Bpc10 = 3,
		Bpc12 = 4,
		Bpc16 = 5,
	};

	inline const char* ToString(LinkDepthQueryStatus status) noexcept
	{
		switch (status)
		{
		case LinkDepthQueryStatus::Ok: return "ok";
		case LinkDepthQueryStatus::UnknownDefault: return "driver reported default BPC";
		case LinkDepthQueryStatus::InvalidMonitor: return "invalid monitor";
		case LinkDepthQueryStatus::LibraryUnavailable: return "NVAPI library unavailable";
		case LinkDepthQueryStatus::DeviceNotFound: return "NVIDIA display not found";
		case LinkDepthQueryStatus::Unsupported: return "color control unsupported";
		case LinkDepthQueryStatus::QueryFailed: return "NVAPI query failed";
		default: return "unknown";
		}
	}

	// Maps an NV_BPC enum integer value to bits per component (0 for NV_BPC_DEFAULT / unrecognized).
	inline int MapNvBpcToBits(int nvBpc) noexcept
	{
		switch (static_cast<NvBpcCode>(nvBpc))
		{
		case NvBpcCode::Bpc6: return 6;
		case NvBpcCode::Bpc8: return 8;
		case NvBpcCode::Bpc10: return 10;
		case NvBpcCode::Bpc12: return 12;
		case NvBpcCode::Bpc16: return 16;
		case NvBpcCode::Default:
		default:
			return 0;
		}
	}

	inline int MapNvBpcToBits(NvBpcCode nvBpc) noexcept
	{
		return MapNvBpcToBits(static_cast<int>(nvBpc));
	}

	struct LinkDepthResult
	{
		LinkDepthQueryStatus status = LinkDepthQueryStatus::LibraryUnavailable;
		int linkBpc = 0;           // 6 / 8 / 10 / 12 / 16 when status == Ok; 0 otherwise
		int rawNvBpc = 0;          // Raw NV_BPC value returned by driver (0 = NV_BPC_DEFAULT)
		int nvapiStatus = 0;       // Raw NvAPI_Status integer (0 = NVAPI_OK)
		std::string displayName;   // GDI device name e.g. "\\\\.\\DISPLAY1"
		std::string errorDetail;   // Exact diagnostic reason when status != Ok

		bool HasValidLinkDepth() const noexcept
		{
			return status == LinkDepthQueryStatus::Ok && linkBpc > 0;
		}
	};

	// Injectable backend interface for querying the physical link BPC of a monitor.
	// CPU tests inject deterministic fakes; production uses NvapiLinkDepthBackend.
	class ILinkDepthBackend
	{
	public:
		virtual ~ILinkDepthBackend() = default;
		virtual LinkDepthResult QueryLinkDepth(HMONITOR monitor) = 0;
	};

	inline HMONITOR MonitorForWindow(HWND window) noexcept
	{
		return window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
	}

	// Real NVAPI link-depth backend.
	// Loads nvapi64.dll (x64) / nvapi.dll (x86) dynamically from System32 via nvapi_QueryInterface
	// so every project (renderer and test DLLs alike) links cleanly without requiring nvapi64.lib.
	// Lazily calls NvAPI_Initialize() on first query and pairs it with NvAPI_Unload() + FreeLibrary()
	// on Shutdown() or destruction. Never runs per-frame when wrapped in CachedLinkDepthQuery.
	class NvapiLinkDepthBackend final : public ILinkDepthBackend
	{
	public:
		NvapiLinkDepthBackend() noexcept = default;
		~NvapiLinkDepthBackend() override;

		NvapiLinkDepthBackend(const NvapiLinkDepthBackend&) = delete;
		NvapiLinkDepthBackend& operator=(const NvapiLinkDepthBackend&) = delete;
		NvapiLinkDepthBackend(NvapiLinkDepthBackend&&) = delete;
		NvapiLinkDepthBackend& operator=(NvapiLinkDepthBackend&&) = delete;

		LinkDepthResult QueryLinkDepth(HMONITOR monitor) override;
		void Shutdown() noexcept;
		bool IsInitialized() const noexcept;

	private:
		bool EnsureInitializedLocked(LinkDepthResult& errorOut);
		std::string FormatErrorLocked(const char* operation, int status) const;

		mutable std::mutex mutex_;
		HMODULE module_ = nullptr;
		bool initialized_ = false;
		void* fnInitialize_ = nullptr;
		void* fnUnload_ = nullptr;
		void* fnGetErrorMessage_ = nullptr;
		void* fnGetDisplayId_ = nullptr;
		void* fnColorControl_ = nullptr;
	};

	// Per-(HMONITOR, epoch) cache around ILinkDepthBackend.
	// Steady-state rendering on an unchanged monitor executes 0 backend/NVAPI calls per frame.
	// Invalidate() is lock-free and safe to call from OnRefreshSwitchDone / mode or settings changes.
	class CachedLinkDepthQuery
	{
	public:
		explicit CachedLinkDepthQuery(ILinkDepthBackend* backend = nullptr) noexcept;
		explicit CachedLinkDepthQuery(std::unique_ptr<ILinkDepthBackend> ownedBackend) noexcept;

		CachedLinkDepthQuery(const CachedLinkDepthQuery&) = delete;
		CachedLinkDepthQuery& operator=(const CachedLinkDepthQuery&) = delete;
		CachedLinkDepthQuery(CachedLinkDepthQuery&&) = delete;
		CachedLinkDepthQuery& operator=(CachedLinkDepthQuery&&) = delete;

		void SetBackend(ILinkDepthBackend* backend) noexcept;
		void SetOwnedBackend(std::unique_ptr<ILinkDepthBackend> ownedBackend) noexcept;

		LinkDepthResult Query(HMONITOR monitor);
		LinkDepthResult QueryForWindow(HWND window);

		void Invalidate() noexcept;

		uint64_t Epoch() const noexcept;
		uint64_t BackendQueryCount() const noexcept;
		bool HasCachedResult() const noexcept;
		HMONITOR CachedMonitor() const noexcept;
		LinkDepthResult LastResult() const;

	private:
		mutable std::mutex mutex_;
		std::unique_ptr<ILinkDepthBackend> ownedBackend_;
		ILinkDepthBackend* backend_ = nullptr;
		std::atomic<uint64_t> epoch_{ 1 };
		uint64_t cachedEpoch_ = 0;
		uint64_t queryCount_ = 0;
		HMONITOR cachedMonitor_ = nullptr;
		bool hasCache_ = false;
		LinkDepthResult cachedResult_{};
	};
}
