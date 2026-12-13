// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Projector RS-232 connection test and automatic calibration RPC handlers in
// namespace VpvGui (zero out-of-line Bill methods).
#include "pch.h"

#include "VpvGuiController.h"

#include <ActiveProfileStatus.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/modules/drive/projector_control/ConnectionTest.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>

#include <mutex>
#include <string>
#include <thread>

namespace
{
	ConfigurationRpcProtocol::Frame ConfigurationRpcError(
		uint16_t operation, const std::string& message)
	{
		ConfigurationRpcProtocol::Frame response;
		response.operation = static_cast<uint16_t>(operation |
			ConfigurationRpcProtocol::ResponseFlag |
			ConfigurationRpcProtocol::ErrorFlag);
		ConfigurationRpcProtocol::WriteString(response.payload, message);
		return response;
	}

	ConfigurationRpcProtocol::Frame ProjectorTestResponse(bool pass, bool refused,
		const std::string& summary, const std::string& details)
	{
		using namespace ConfigurationRpcProtocol;
		Frame response;
		response.operation = static_cast<uint16_t>(
			VpvGui::kRpcOpProjectorTest | ResponseFlag);
		response.payload.push_back(pass ? 1 : 0);
		response.payload.push_back(refused ? 1 : 0);
		WriteString(response.payload, summary.substr(0, 400));
		WriteString(response.payload, details.substr(0, 4000));
		return response;
	}
}

namespace VpvGui
{
void ShutdownCalibrationController(VpvGuiInternal::DialogState& s)
{
	if (s.calibration)
		s.calibration->Shutdown();
}

void NotifyCalibrationRendererGoing(VpvGuiInternal::DialogState& s)
{
	if (s.calibration)
		s.calibration->RendererGoing();
}

// UI thread: the renderer frees the port (refused while video plays), then a
// worker runs the test on a read-back connection; HandleProjectorTestDoneMessage
// restarts the LED drive and answers Config.
void StartProjectorTest(VpvGuiInternal::DialogState& s,
	HWND notifyHwnd,
	IVideoRenderer* renderer,
	VpvRpcSidecarServer& rpcServer,
	const std::shared_ptr<VpvRpcSidecarServer::Pending>& pending)
{
	if (!pending)
		return;
	if (s.projectorTestPending)
	{
		bool previousDone = false;
		std::shared_ptr<VpvGuiInternal::ProjectorTestShared> previousShared;
		{
			std::lock_guard<std::mutex> lock(s.projectorTestSharedMutex);
			previousShared = s.projectorTestShared;
		}
		if (previousShared)
		{
			std::lock_guard<std::mutex> guard(previousShared->mutex);
			previousDone = previousShared->done;
		}
		if (previousDone)
		{
			HandleProjectorTestDoneMessage(s, renderer, false, rpcServer);
		}
		else
		{
			pending->response = ConfigurationRpcError(pending->request.operation,
				"A projector test is already running.");
			rpcServer.Complete(pending);
			return;
		}
	}
	CString reason;
	if (renderer && !VpvCalls::SuspendLedDriveForTest(renderer, reason))
	{
		DebugLog::Log("RS-232 connection test refused: %S",
			static_cast<LPCTSTR>(reason));
		pending->response = ProjectorTestResponse(
			false, true, std::string(CStringA(reason)), std::string());
		rpcServer.Complete(pending);
		return;
	}
	s.projectorTestSuspendedRenderer = renderer != nullptr;
	s.projectorTestPending = pending;
	auto shared = std::make_shared<VpvGuiInternal::ProjectorTestShared>();
	{
		std::lock_guard<std::mutex> lock(s.projectorTestSharedMutex);
		s.projectorTestShared = shared;
	}
	std::thread([shared, pending, notifyHwnd]()
	{
		ConfigFile config;
		LedDrive::ConnectionTestResult result;
		if (!VpvGui::LoadEffectiveVpvConfig(config))
			result.summary = "FAIL: VideoProcessor could not read its configuration";
		else
		{
			LedDrive::ConnectionTestPlan plan;
			plan.cancel = shared->cancel;
			result = LedDrive::RunConnectionTestOnNewConnection(
				LedDrive::ReadProjectorConfig(config),
				[] { return LedDrive::CreateWin32SerialPort(); }, plan);
		}
		std::string details;
		for (const std::string& line : result.lines)
			details += line + "\n";
		DebugLog::Log("RS-232 connection test: %s", result.summary.c_str());
		ConfigurationRpcProtocol::Frame response = ProjectorTestResponse(
			result.pass, false, result.summary, details);
		{
			std::lock_guard<std::mutex> guard(shared->mutex);
			shared->response = response;
			shared->done = true;
		}
		shared->doneChanged.notify_all();
		if (!notifyHwnd || !::PostMessageW(notifyHwnd, kWmProjectorTestDone, 0, 0))
		{
			if (pending)
			{
				pending->response = std::move(response);
				if (pending->completion)
					::SetEvent(static_cast<HANDLE>(pending->completion));
			}
		}
	}).detach();
}

// Automatic calibration: the wizard's commands. The controller answers at
// once; measurements run on its worker thread.
ConfigurationRpcProtocol::Frame HandleCalibrationRpc(
	VpvGuiInternal::DialogState& s,
	HWND notifyHwnd,
	const std::function<std::shared_ptr<IVideoRenderer>()>& getRenderer,
	const ConfigurationRpcProtocol::Frame& request)
{
	using namespace ConfigurationRpcProtocol;
	size_t cursor = 2;
	std::string command;
	std::string arguments;
	if (!ReadString(request.payload, cursor, command) ||
		command.empty() || command.size() > 32 ||
		!ReadString(request.payload, cursor, arguments) ||
		arguments.size() > 4096 ||
		cursor != request.payload.size())
	{
		return ConfigurationRpcError(request.operation,
			"Invalid calibration request.");
	}
	if (!s.calibration)
	{
		Calibration::CalibrationController::Hooks hooks;
		hooks.renderer = getRenderer;
		hooks.activeColorProfile = []()
		{
			ActiveProfileStatus::Snapshot snapshot;
			if (!ActiveProfileStatus::Read(GetCurrentProcessId(), snapshot))
				return std::string();
			return std::string(
				snapshot.color, strnlen_s(snapshot.color, sizeof(snapshot.color)));
		};
		hooks.activeDisplayProfile = []()
		{
			ActiveProfileStatus::Snapshot snapshot;
			if (!ActiveProfileStatus::Read(GetCurrentProcessId(), snapshot))
				return std::string();
			return std::string(
				snapshot.renderer, strnlen_s(snapshot.renderer, sizeof(snapshot.renderer)));
		};
		hooks.displayName = []()
		{
			ConfigFile config;
			std::string name;
			if (config.Load(ConfigFile::DEFAULT_FILENAME, ConfigFile::ReadPolicy::Fresh))
				config.TryGetString("general", "fullscreen_monitor_name", name);
			return ConfigFile::Trim(name);
		};
		hooks.applied = [notifyHwnd]()
		{
			if (notifyHwnd)
				::PostMessageW(notifyHwnd, kWmCalibrationApplied, 0, 0);
		};
		hooks.configPath = []()
		{
			ConfigFile active;
			return active.Load(ConfigFile::DEFAULT_FILENAME, ConfigFile::ReadPolicy::Fresh)
				? active.GetLoadedPath()
				: std::string();
		};
		// Ambient sensor outlives s.calibration by DialogState member declaration order.
		Ambient::SensorReader* sensor = &s.ambientSensor;
		hooks.roomLux = [sensor](double& lux)
		{
			uint64_t sequence = 0;
			return sensor->Newest(sequence, lux);
		};
		s.calibration.reset(new Calibration::CalibrationController(hooks));
	}
	const std::string text = s.calibration->Handle(command, arguments);
	Frame response;
	response.operation = static_cast<uint16_t>(request.operation | ResponseFlag);
	if (!WriteString(response.payload, text))
	{
		return ConfigurationRpcError(request.operation,
			"The calibration status exceeded the RPC limit.");
	}
	return response;
}

LRESULT HandleCalibrationAppliedMessage(
	const std::function<bool()>& applySavedConfig)
{
	DebugLog::Log("Calibration: applying the saved configuration (calibration LUTs)");
	if (!applySavedConfig || !applySavedConfig())
	{
		DebugLog::Log(
			"Calibration: the saved configuration could not be applied at once; it applies on the next restart");
	}
	return 0;
}

LRESULT HandleProjectorTestDoneMessage(VpvGuiInternal::DialogState& s,
	IVideoRenderer* renderer,
	bool wantToTerminate,
	VpvRpcSidecarServer& rpcServer)
{
	if (renderer && !wantToTerminate)
		VpvCalls::ResumeLedDriveAfterTest(renderer);
	s.projectorTestSuspendedRenderer = false;
	const auto pending = std::move(s.projectorTestPending);
	s.projectorTestPending.reset();
	std::shared_ptr<VpvGuiInternal::ProjectorTestShared> shared;
	{
		std::lock_guard<std::mutex> lock(s.projectorTestSharedMutex);
		shared = std::move(s.projectorTestShared);
	}
	if (pending && shared &&
		(!pending->completion ||
		 ::WaitForSingleObject(static_cast<HANDLE>(pending->completion), 0) != WAIT_OBJECT_0))
	{
		std::lock_guard<std::mutex> guard(shared->mutex);
		pending->response = shared->response;
		rpcServer.Complete(pending);
	}
	return 0;
}
} // namespace VpvGui
