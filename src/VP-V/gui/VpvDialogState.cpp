// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VpvDialogState.h"
#include "VpvGuiController.h"
#include <VP-V/core/lib/SessionEndShutdown.h>

#include <mutex>
#include <unordered_map>

namespace VpvGuiInternal
{
namespace
{
struct StateRegistry
{
	std::mutex mutex;
	std::unordered_map<const void*, std::shared_ptr<DialogState>> states;
};

StateRegistry& Registry()
{
	static StateRegistry registry;
	return registry;
}
} // namespace

std::shared_ptr<DialogState> GetOrCreateState(const void* owner)
{
	StateRegistry& registry = Registry();
	std::lock_guard<std::mutex> lock(registry.mutex);
	auto& slot = registry.states[owner];
	if (!slot)
		slot = std::make_shared<DialogState>();
	return slot;
}

std::shared_ptr<DialogState> FindState(const void* owner)
{
	StateRegistry& registry = Registry();
	std::lock_guard<std::mutex> lock(registry.mutex);
	const auto it = registry.states.find(owner);
	return it != registry.states.end() ? it->second : nullptr;
}

void StopVirtualCapture(DialogState& state)
{
	CComPtr<ACaptureDeviceDiscoverer> discoverer;
	{
		std::lock_guard<std::mutex> lock(state.virtualCaptureMutex);
		state.virtualCaptureStopped = true;
		discoverer.Attach(state.virtualCaptureDiscoverer.Detach());
	}
	if (discoverer)
	{
		discoverer->Stop();
		discoverer.Release();
	}
}

void EraseState(const void* owner)
{
	std::shared_ptr<DialogState> removed;
	{
		StateRegistry& registry = Registry();
		std::lock_guard<std::mutex> lock(registry.mutex);
		const auto it = registry.states.find(owner);
		if (it != registry.states.end())
		{
			removed = std::move(it->second);
			registry.states.erase(it);
		}
	}
	// Quiesce detached workers and destroy removed state outside the registry lock to prevent lock inversion & exit UAF.
	if (removed)
	{
		StopVirtualCapture(*removed);
		removed->sidecarRpcServer.Stop();
		removed->ambientSensor.Stop();
		VpvGui::CancelProjectorTestForExit(*removed,
			ShutdownDeadline::ProjectorTestCancelTimeoutMs, "erase-state");
		removed->reportRun.WaitForExit(
			GetTickCount64() + ShutdownDeadline::WorkerQuiesceTimeoutMs,
			ShutdownDeadline::WorkerQuiesceTimeoutMs);
		removed->activityToast.Shutdown();
	}
	removed.reset();
}

void ClearStagedExtensionSettings(DialogState& state)
{
	state.stagedAmbient = Ambient::Settings();
	state.stagedStateReport = StateReportSettings::Settings();
	state.stagedDelta6 = StagedDelta6Settings();
	state.stagedActivityToast = VpvActivityToast::Config();
}

void ClearStagedExtensionSettings(const void* owner)
{
	const auto state = FindState(owner);
	if (state)
		ClearStagedExtensionSettings(*state);
}
} // namespace VpvGuiInternal
