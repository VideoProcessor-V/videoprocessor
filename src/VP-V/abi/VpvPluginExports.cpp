// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

// VP-V renderer-DLL C exports (compiled into VideoProcessor-VPRenderer and
// VideoProcessor-VPRendererBeta via .items.props so Bill's LibplaceboPluginExports.cpp
// stays at 2 minimal seam units: 1 #include + 1 CreateRenderer call).

#include <IRenderer.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/abi/VpBuildIdentity.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/drive/led_compensation/LedDriveHoldover.h>

#include <DebugLog.h>
#include <atomic>
#include <exception>
#include <mutex>
#include <unordered_map>

namespace
{
	std::mutex g_liveBridgeMutex;
	std::atomic<uint64_t> g_pluginExportFaults{ 0 };

	void RecordPluginExportFault(const char* op, const char* what) noexcept
	{
		const uint64_t n = g_pluginExportFaults.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VP-V plugin export fault in %s (#%llu): %s",
					op ? op : "unknown",
					static_cast<unsigned long long>(n),
					(what && what[0]) ? what : "unknown exception");
			}
			catch (...)
			{
			}
		}
	}
	std::unordered_map<const IVideoRenderer*, Vpv::RendererAbiBridge*> g_liveBridges;
}

namespace Vpv
{
	void RegisterLiveBridge(const IVideoRenderer* renderer, RendererAbiBridge* bridge)
	{
		if (!renderer || !bridge)
			return;
		std::lock_guard<std::mutex> lock(g_liveBridgeMutex);
		g_liveBridges[renderer] = bridge;
	}

	void UnregisterLiveBridge(const IVideoRenderer* renderer) noexcept
	{
		if (!renderer)
			return;
		try
		{
			std::lock_guard<std::mutex> lock(g_liveBridgeMutex);
			g_liveBridges.erase(renderer);
		}
		catch (const std::exception& e)
		{
			RecordPluginExportFault("UnregisterLiveBridge", e.what());
		}
		catch (...)
		{
			RecordPluginExportFault("UnregisterLiveBridge", nullptr);
		}
	}

	void* QueryLiveBridge(const IVideoRenderer* renderer, const char* iid) noexcept
	{
		if (!renderer || !iid)
			return nullptr;
		try
		{
			// Hold g_liveBridgeMutex across the leaf Query(iid) call so concurrent
			// UnregisterLiveBridge() cannot return and allow the bridge to be destroyed mid-call.
			std::lock_guard<std::mutex> lock(g_liveBridgeMutex);
			const auto it = g_liveBridges.find(renderer);
			if (it == g_liveBridges.end() || !it->second)
				return nullptr;
			return it->second->Query(iid);
		}
		catch (const std::exception& e)
		{
			RecordPluginExportFault("QueryLiveBridge", e.what());
			return nullptr;
		}
		catch (...)
		{
			RecordPluginExportFault("QueryLiveBridge", nullptr);
			return nullptr;
		}
	}
}

extern "C" __declspec(dllexport) const char* __cdecl
VideoProcessorLibplaceboGetBuildId()
{
	return VpBuildIdentity::Id();
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboEndHeldLedDrive()
{
	try
	{
		return LedDrive::EndHeldLedDrive("the VP Renderer filter is closing") ? 1 : 0;
	}
	catch (const std::exception& e)
	{
		RecordPluginExportFault("VideoProcessorLibplaceboEndHeldLedDrive", e.what());
		return 0;
	}
	catch (...)
	{
		RecordPluginExportFault("VideoProcessorLibplaceboEndHeldLedDrive", nullptr);
		return 0;
	}
}

extern "C" __declspec(dllexport) void* __cdecl
VideoProcessorLibplaceboVpvQueryExtension(const IVideoRenderer* renderer, const char* iid)
{
	return Vpv::QueryLiveBridge(renderer, iid);
}

void VpvShutdownEarlyUploadWorker() noexcept;

extern "C" __declspec(dllexport) void __cdecl
VideoProcessorLibplaceboShutdown()
{
	try
	{
		VpvShutdownEarlyUploadWorker();
		RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::Shutdown, nullptr);
	}
	catch (const std::exception& e)
	{
		RecordPluginExportFault("VideoProcessorLibplaceboShutdown", e.what());
	}
	catch (...)
	{
		RecordPluginExportFault("VideoProcessorLibplaceboShutdown", nullptr);
	}
}
