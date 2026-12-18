// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Projector RS-232 connection test and automatic calibration RPC handlers in
// namespace VpvGui (zero out-of-line Bill methods).
#include "pch.h"

#include "VpvGuiController.h"
#include <VP-V/gui/VpvProjectorTestGate.h>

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
		return VpvGui::MakeProjectorTestErrorFrame(operation, message);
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
	if (!TryPrepareProjectorTestSlot(
			s.projectorTestPending,
			s.projectorTestSharedMutex,
			s.projectorTestShared,
			pending,
			[&]() { HandleProjectorTestDoneMessage(s, renderer, false, rpcServer); }))
	{
		rpcServer.Complete(pending);
		return;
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
	const auto shared = ClaimProjectorTestSlot(
		s.projectorTestPending, s.projectorTestSharedMutex, s.projectorTestShared, pending);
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
		if (!notifyHwnd || !::PostMessageW(notifyHwnd, kWmProjectorTestDone,
				static_cast<WPARAM>(shared->generation), 0))
		{
			if (pending)
			{
				bool claimFallback = false;
				{
					std::lock_guard<std::mutex> guard(shared->mutex);
					if (!shared->completed)
					{
						shared->completed = true;
						pending->response = std::move(response);
						claimFallback = true;
					}
				}
				if (claimFallback && pending->completion)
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
		const std::string watchedBillPath = s.watchedConfig.billPath;
		auto resolveActiveBillPath = [watchedBillPath]() -> std::string
		{
			if (!watchedBillPath.empty())
				return watchedBillPath;
			const std::string configured = ConfigFile::GetRendererConfigurationPath();
			return configured.empty() ? std::string(ConfigFile::DEFAULT_FILENAME) : configured;
		};
		hooks.displayName = [resolveActiveBillPath]()
		{
			ConfigFile config;
			std::string name;
			const std::string path = resolveActiveBillPath();
			if (config.Load(path.c_str(), ConfigFile::ReadPolicy::Fresh))
				config.TryGetString("general", "fullscreen_monitor_name", name);
			return ConfigFile::Trim(name);
		};
		hooks.applied = [notifyHwnd]()
		{
			if (notifyHwnd)
				::PostMessageW(notifyHwnd, kWmCalibrationApplied, 0, 0);
		};
		hooks.configPath = [resolveActiveBillPath]()
		{
			ConfigFile active;
			const std::string path = resolveActiveBillPath();
			return active.Load(path.c_str(), ConfigFile::ReadPolicy::Fresh)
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
	VpvRpcSidecarServer& rpcServer,
	uint32_t expectedGeneration)
{
	const bool drained = CompleteProjectorTestSlot(
		s.projectorTestPending,
		s.projectorTestSharedMutex,
		s.projectorTestShared,
		[](const std::shared_ptr<VpvRpcSidecarServer::Pending>& pending)
		{
			return !pending->completion ||
				::WaitForSingleObject(static_cast<HANDLE>(pending->completion), 0) != WAIT_OBJECT_0;
		},
		[&](const std::shared_ptr<VpvRpcSidecarServer::Pending>& pending)
		{
			rpcServer.Complete(pending);
		},
		expectedGeneration);
	if (!drained)
		return 0;
	if (s.projectorTestSuspendedRenderer && renderer && !wantToTerminate)
		VpvCalls::ResumeLedDriveAfterTest(renderer);
	s.projectorTestSuspendedRenderer = false;
	return 0;
}
} // namespace VpvGui
