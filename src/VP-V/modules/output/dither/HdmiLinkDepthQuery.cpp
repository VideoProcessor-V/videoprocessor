// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/modules/output/dither/HdmiLinkDepthQuery.h>

#include "../../../../../3rdparty/nvapi/nvapi.h"

#include <cstring>
#include <utility>

namespace OutputDepthPolicy
{
	namespace
	{
		// Verify NvBpcCode enum values match 3rdparty/nvapi/nvapi.h at compile time.
		static_assert(static_cast<int>(NvBpcCode::Default) == static_cast<int>(NV_BPC_DEFAULT),
			"NvBpcCode::Default must match NV_BPC_DEFAULT");
		static_assert(static_cast<int>(NvBpcCode::Bpc6) == static_cast<int>(NV_BPC_6),
			"NvBpcCode::Bpc6 must match NV_BPC_6");
		static_assert(static_cast<int>(NvBpcCode::Bpc8) == static_cast<int>(NV_BPC_8),
			"NvBpcCode::Bpc8 must match NV_BPC_8");
		static_assert(static_cast<int>(NvBpcCode::Bpc10) == static_cast<int>(NV_BPC_10),
			"NvBpcCode::Bpc10 must match NV_BPC_10");
		static_assert(static_cast<int>(NvBpcCode::Bpc12) == static_cast<int>(NV_BPC_12),
			"NvBpcCode::Bpc12 must match NV_BPC_12");
		static_assert(static_cast<int>(NvBpcCode::Bpc16) == static_cast<int>(NV_BPC_16),
			"NvBpcCode::Bpc16 must match NV_BPC_16");

		// Official NVAPI interface IDs from 3rdparty/nvapi/nvapi_interface.h.
		constexpr unsigned int kNvApiIdInitialize = 0x0150e828u;
		constexpr unsigned int kNvApiIdUnload = 0xd22bdd7eu;
		constexpr unsigned int kNvApiIdGetErrorMessage = 0x6c2d048cu;
		constexpr unsigned int kNvApiIdDispColorControl = 0x92f9d80du;
		constexpr unsigned int kNvApiIdDispGetDisplayIdByDisplayName = 0xae457190u;

#if defined(_WIN64)
		constexpr const wchar_t* kNvApiDllName = L"nvapi64.dll";
		constexpr const char* kNvApiDllLabel = "nvapi64.dll";
#else
		constexpr const wchar_t* kNvApiDllName = L"nvapi.dll";
		constexpr const char* kNvApiDllLabel = "nvapi.dll";
#endif

		using QueryInterfaceFn = void* (__cdecl*)(unsigned int id);
		using InitializeFn = NvAPI_Status(__cdecl*)();
		using UnloadFn = NvAPI_Status(__cdecl*)();
		using GetErrorMessageFn = NvAPI_Status(__cdecl*)(NvAPI_Status nr, NvAPI_ShortString szDesc);
		using GetDisplayIdByDisplayNameFn = NvAPI_Status(__cdecl*)(const char* displayName, NvU32* displayId);
		using DispColorControlFn = NvAPI_Status(__cdecl*)(NvU32 displayId, NV_COLOR_DATA* pColorData);

		LinkDepthQueryStatus ClassifyNvApiFailure(NvAPI_Status status) noexcept
		{
			switch (status)
			{
			case NVAPI_LIBRARY_NOT_FOUND:
				return LinkDepthQueryStatus::LibraryUnavailable;
			case NVAPI_NVIDIA_DEVICE_NOT_FOUND:
			case NVAPI_DRIVER_NOTRUNNING:
				return LinkDepthQueryStatus::DeviceNotFound;
			case NVAPI_NOT_SUPPORTED:
			case NVAPI_NO_IMPLEMENTATION:
			case NVAPI_EXPECTED_DIGITAL_FLAT_PANEL:
				return LinkDepthQueryStatus::Unsupported;
			default:
				return LinkDepthQueryStatus::QueryFailed;
			}
		}

		std::string WideToUtf8(const wchar_t* wide)
		{
			if (!wide || wide[0] == L'\0')
				return {};
			const int required = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
			if (required <= 1)
				return {};
			std::string out(static_cast<size_t>(required - 1), '\0');
			const int written = WideCharToMultiByte(CP_UTF8, 0, wide, -1, &out[0], required, nullptr, nullptr);
			if (written <= 1)
				return {};
			return out;
		}
	}

	NvapiLinkDepthBackend::~NvapiLinkDepthBackend()
	{
		Shutdown();
	}

	void NvapiLinkDepthBackend::Shutdown() noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (initialized_ && fnUnload_)
		{
			const auto unload = reinterpret_cast<UnloadFn>(fnUnload_);
			(void)unload();
		}
		initialized_ = false;
		fnInitialize_ = nullptr;
		fnUnload_ = nullptr;
		fnGetErrorMessage_ = nullptr;
		fnGetDisplayId_ = nullptr;
		fnColorControl_ = nullptr;
		if (module_)
		{
			FreeLibrary(module_);
			module_ = nullptr;
		}
	}

	bool NvapiLinkDepthBackend::IsInitialized() const noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return initialized_;
	}

	std::string NvapiLinkDepthBackend::FormatErrorLocked(const char* operation, int status) const
	{
		std::string text = operation ? std::string(operation) : std::string("NVAPI");
		text += " failed";
		if (fnGetErrorMessage_)
		{
			const auto getMessage = reinterpret_cast<GetErrorMessageFn>(fnGetErrorMessage_);
			NvAPI_ShortString desc{};
			if (getMessage(static_cast<NvAPI_Status>(status), desc) == NVAPI_OK && desc[0] != '\0')
			{
				desc[NVAPI_SHORT_STRING_MAX - 1] = '\0';
				text += ": ";
				text += desc;
			}
		}
		text += " (";
		text += std::to_string(status);
		text += ")";
		return text;
	}

	bool NvapiLinkDepthBackend::EnsureInitializedLocked(LinkDepthResult& errorOut)
	{
		if (initialized_)
			return true;

		if (!module_)
		{
			module_ = LoadLibraryExW(kNvApiDllName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module_)
			{
				errorOut.status = LinkDepthQueryStatus::LibraryUnavailable;
				errorOut.nvapiStatus = static_cast<int>(NVAPI_LIBRARY_NOT_FOUND);
				errorOut.errorDetail = std::string(kNvApiDllLabel) + " not available";
				return false;
			}

			const auto queryInterface = reinterpret_cast<QueryInterfaceFn>(
				GetProcAddress(module_, "nvapi_QueryInterface"));
			if (!queryInterface)
			{
				FreeLibrary(module_);
				module_ = nullptr;
				errorOut.status = LinkDepthQueryStatus::LibraryUnavailable;
				errorOut.nvapiStatus = static_cast<int>(NVAPI_FUNCTION_NOT_FOUND);
				errorOut.errorDetail = "nvapi_QueryInterface export missing";
				return false;
			}

			fnInitialize_ = queryInterface(kNvApiIdInitialize);
			fnUnload_ = queryInterface(kNvApiIdUnload);
			fnGetErrorMessage_ = queryInterface(kNvApiIdGetErrorMessage);
			fnGetDisplayId_ = queryInterface(kNvApiIdDispGetDisplayIdByDisplayName);
			fnColorControl_ = queryInterface(kNvApiIdDispColorControl);

			if (!fnInitialize_ || !fnUnload_ || !fnGetDisplayId_ || !fnColorControl_)
			{
				fnInitialize_ = nullptr;
				fnUnload_ = nullptr;
				fnGetErrorMessage_ = nullptr;
				fnGetDisplayId_ = nullptr;
				fnColorControl_ = nullptr;
				FreeLibrary(module_);
				module_ = nullptr;
				errorOut.status = LinkDepthQueryStatus::Unsupported;
				errorOut.nvapiStatus = static_cast<int>(NVAPI_NO_IMPLEMENTATION);
				errorOut.errorDetail = "required NVAPI display color control entry point missing";
				return false;
			}
		}

		const auto initFn = reinterpret_cast<InitializeFn>(fnInitialize_);
		const NvAPI_Status initStatus = initFn();
		if (initStatus != NVAPI_OK)
		{
			errorOut.status = ClassifyNvApiFailure(initStatus);
			errorOut.nvapiStatus = static_cast<int>(initStatus);
			errorOut.errorDetail = FormatErrorLocked("NvAPI_Initialize", static_cast<int>(initStatus));
			return false;
		}

		initialized_ = true;
		return true;
	}

	LinkDepthResult NvapiLinkDepthBackend::QueryLinkDepth(HMONITOR monitor)
	{
		LinkDepthResult result;
		if (!monitor)
		{
			result.status = LinkDepthQueryStatus::InvalidMonitor;
			result.errorDetail = "null monitor handle";
			return result;
		}

		MONITORINFOEXW monitorInfo{};
		monitorInfo.cbSize = sizeof(monitorInfo);
		if (!GetMonitorInfoW(monitor, &monitorInfo) || monitorInfo.szDevice[0] == L'\0')
		{
			result.status = LinkDepthQueryStatus::InvalidMonitor;
			result.errorDetail = "GetMonitorInfoW failed";
			return result;
		}

		result.displayName = WideToUtf8(monitorInfo.szDevice);
		if (result.displayName.empty())
		{
			result.status = LinkDepthQueryStatus::InvalidMonitor;
			result.errorDetail = "display name conversion failed";
			return result;
		}

		std::lock_guard<std::mutex> lock(mutex_);
		if (!EnsureInitializedLocked(result))
			return result;

		const auto getDisplayId = reinterpret_cast<GetDisplayIdByDisplayNameFn>(fnGetDisplayId_);
		NvU32 displayId = 0;
		const NvAPI_Status idStatus = getDisplayId(result.displayName.c_str(), &displayId);
		if (idStatus != NVAPI_OK)
		{
			result.nvapiStatus = static_cast<int>(idStatus);
			// On dual-GPU / Optimus hosts where NvAPI_Initialize() succeeds on the discrete GPU
			// but the active GDI-validated monitor (e.g. an iGPU panel) is not driven by NVIDIA,
			// NvAPI_DISP_GetDisplayIdByDisplayName returns NVAPI_INVALID_ARGUMENT (-5),
			// NVAPI_ERROR (-1), or NVAPI_NVIDIA_DEVICE_NOT_FOUND (-6) (nvapi.h:9016-9019).
			if (idStatus == NVAPI_INVALID_ARGUMENT ||
				idStatus == NVAPI_ERROR ||
				idStatus == NVAPI_NVIDIA_DEVICE_NOT_FOUND)
			{
				result.status = LinkDepthQueryStatus::DeviceNotFound;
				result.errorDetail = "display " + result.displayName + " is not driven by an NVIDIA GPU";
			}
			else
			{
				result.status = ClassifyNvApiFailure(idStatus);
				result.errorDetail = FormatErrorLocked("NvAPI_DISP_GetDisplayIdByDisplayName", static_cast<int>(idStatus));
			}
			return result;
		}

		const auto colorControl = reinterpret_cast<DispColorControlFn>(fnColorControl_);
		NV_COLOR_DATA colorDataV5{};
		colorDataV5.version = NV_COLOR_DATA_VER;
		colorDataV5.size = static_cast<NvU16>(sizeof(colorDataV5));
		colorDataV5.cmd = NV_COLOR_CMD_GET;

		NvAPI_Status colorStatus = colorControl(displayId, &colorDataV5);
		NV_BPC reportedBpc = colorDataV5.data.bpc;

		// Fallback to V4/V3 struct versions only when an older driver rejects V5.
		if (colorStatus == NVAPI_INCOMPATIBLE_STRUCT_VERSION)
		{
			NV_COLOR_DATA_V4 colorDataV4{};
			colorDataV4.version = NV_COLOR_DATA_VER4;
			colorDataV4.size = static_cast<NvU16>(sizeof(colorDataV4));
			colorDataV4.cmd = NV_COLOR_CMD_GET;
			colorStatus = colorControl(displayId, reinterpret_cast<NV_COLOR_DATA*>(&colorDataV4));
			reportedBpc = colorDataV4.data.bpc;
		}
		if (colorStatus == NVAPI_INCOMPATIBLE_STRUCT_VERSION)
		{
			NV_COLOR_DATA_V3 colorDataV3{};
			colorDataV3.version = NV_COLOR_DATA_VER3;
			colorDataV3.size = static_cast<NvU16>(sizeof(colorDataV3));
			colorDataV3.cmd = NV_COLOR_CMD_GET;
			colorStatus = colorControl(displayId, reinterpret_cast<NV_COLOR_DATA*>(&colorDataV3));
			reportedBpc = colorDataV3.data.bpc;
		}

		if (colorStatus != NVAPI_OK)
		{
			result.status = ClassifyNvApiFailure(colorStatus);
			result.nvapiStatus = static_cast<int>(colorStatus);
			result.errorDetail = FormatErrorLocked("NvAPI_Disp_ColorControl", static_cast<int>(colorStatus));
			return result;
		}

		result.nvapiStatus = static_cast<int>(NVAPI_OK);
		result.rawNvBpc = static_cast<int>(reportedBpc);
		result.linkBpc = MapNvBpcToBits(result.rawNvBpc);

		if (result.linkBpc <= 0)
		{
			result.status = LinkDepthQueryStatus::UnknownDefault;
			result.errorDetail = (reportedBpc == NV_BPC_DEFAULT)
				? std::string("driver reported NV_BPC_DEFAULT")
				: ("unrecognized NV_BPC value " + std::to_string(result.rawNvBpc));
			return result;
		}

		result.status = LinkDepthQueryStatus::Ok;
		result.errorDetail.clear();
		return result;
	}

	CachedLinkDepthQuery::CachedLinkDepthQuery(ILinkDepthBackend* backend) noexcept
		: backend_(backend)
	{
	}

	CachedLinkDepthQuery::CachedLinkDepthQuery(std::unique_ptr<ILinkDepthBackend> ownedBackend) noexcept
		: ownedBackend_(std::move(ownedBackend))
		, backend_(ownedBackend_.get())
	{
	}

	void CachedLinkDepthQuery::SetBackend(ILinkDepthBackend* backend) noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		ownedBackend_.reset();
		backend_ = backend;
		hasCache_ = false;
		cachedEpoch_ = 0;
		cachedMonitor_ = nullptr;
		epoch_.fetch_add(1, std::memory_order_acq_rel);
	}

	void CachedLinkDepthQuery::SetOwnedBackend(std::unique_ptr<ILinkDepthBackend> ownedBackend) noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		ownedBackend_ = std::move(ownedBackend);
		backend_ = ownedBackend_.get();
		hasCache_ = false;
		cachedEpoch_ = 0;
		cachedMonitor_ = nullptr;
		epoch_.fetch_add(1, std::memory_order_acq_rel);
	}

	void CachedLinkDepthQuery::Invalidate() noexcept
	{
		epoch_.fetch_add(1, std::memory_order_acq_rel);
	}

	uint64_t CachedLinkDepthQuery::Epoch() const noexcept
	{
		return epoch_.load(std::memory_order_acquire);
	}

	uint64_t CachedLinkDepthQuery::BackendQueryCount() const noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return queryCount_;
	}

	bool CachedLinkDepthQuery::HasCachedResult() const noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return hasCache_ && cachedEpoch_ == epoch_.load(std::memory_order_acquire);
	}

	HMONITOR CachedLinkDepthQuery::CachedMonitor() const noexcept
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return (hasCache_ && cachedEpoch_ == epoch_.load(std::memory_order_acquire)) ? cachedMonitor_ : nullptr;
	}

	LinkDepthResult CachedLinkDepthQuery::LastResult() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return cachedResult_;
	}

	LinkDepthResult CachedLinkDepthQuery::Query(HMONITOR monitor)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const uint64_t currentEpoch = epoch_.load(std::memory_order_acquire);
		if (hasCache_ && cachedMonitor_ == monitor && cachedEpoch_ == currentEpoch)
			return cachedResult_;

		if (!backend_)
		{
			LinkDepthResult missing;
			missing.status = LinkDepthQueryStatus::LibraryUnavailable;
			missing.errorDetail = "no link-depth backend configured";
			cachedResult_ = missing;
			hasCache_ = false;
			cachedEpoch_ = 0;
			cachedMonitor_ = nullptr;
			return missing;
		}

		LinkDepthResult queried = backend_->QueryLinkDepth(monitor);
		++queryCount_;

		// Only publish as cached if no concurrent Invalidate() raced with the backend query.
		if (epoch_.load(std::memory_order_acquire) == currentEpoch)
		{
			cachedResult_ = queried;
			cachedMonitor_ = monitor;
			cachedEpoch_ = currentEpoch;
			hasCache_ = true;
		}
		else
		{
			cachedResult_ = queried;
			hasCache_ = false;
			cachedEpoch_ = 0;
			cachedMonitor_ = nullptr;
		}
		return queried;
	}

	LinkDepthResult CachedLinkDepthQuery::QueryForWindow(HWND window)
	{
		return Query(MonitorForWindow(window));
	}
}
