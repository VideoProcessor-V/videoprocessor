// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Internal VP-V GUI dialog extension state (Pimpl behind CVideoProcessorDlg::m_extensionState).
// Included ONLY by compiled src/VP-V/gui/*.cpp translation units, NEVER by Bill headers/sources.

#include <AmbientConfig.h>
#include <AmbientSensor.h>
#include <AmbientState.h>
#include <DolbyVisionTunnelHandoff.h>
#include <GuiLifecyclePolicy.h>
#include <HdrInference.h>
#include <HdrVetoCaptureGate.h>
#include <IRenderer.h>
#include <QueueLatency.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/gui/VpvActivityToast.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsReportRun.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationController.h>
#include "ConfigurationRpcServer.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class CVideoProcessorDlg;

namespace VpvGuiInternal
{
struct ShutdownWatchdogState
{
	std::mutex mutex;
	std::condition_variable wake;
	bool cancelled = false;
	CVideoProcessorDlg* dialog = nullptr;
};

struct DialogState
{
	// HDR inference, SDR veto, and DV tunnel hand-off state
	HdrInferenceTracker hdrInference;
	bool hdrInferenceSdrVeto = true;
	std::string hdrInferenceProblem;
	bool hdrInferredApplied = false;
	std::string lastHdrInferenceEligibilityLog;
	uint64_t hdrVetoUnsupportedLoggedGeneration = 0;
	HdrVetoCaptureGate hdrVetoGate;
	std::vector<uint16_t> hdrVetoGrid;
	bool dvTunnelHandoffEnabled = true;
	bool dvTunnelOriginalPathway = false;
	bool hdrInferenceCliOverride = false;
	bool hdrInferenceCliOriginal = false;
	bool dvTunnelHandedOff = false;
	uint64_t dvTunnelHandedOffGeneration = 0;
	std::atomic<bool> dvTunnelTakeBackPending{ false };
	DolbyVisionTunnelHandoffProbe dvTunnelHandoffCaptureProbe;
	uint64_t dvTunnelHandoffCaptureGeneration = 0;
	bool dvTunnelHandoffCaptureActive = false;
	const void* dvTunnelTakeBackRenderer = nullptr;
	uint64_t dvTunnelTakeBackHeldFrames = 0;
	std::string dvTunnelHandoffReason;

	// Report-a-problem and diagnostic history state
	StateReportSettings::Settings stateReportSettings;
	StateReportSettings::Settings stagedStateReport;
	VpDiagnostics::ReportRun reportRun;
	uint64_t diagnosticLastCapturedFrames = 0;
	ULONGLONG diagnosticLastStatsTick = 0;

	// Stage 9 ambient, content intent, intent interpreter, and fallbacks
	Ambient::Settings ambientConfigured;
	Ambient::Settings stagedAmbient;
	Ambient::State ambientState;
	bool ambientOverride = false;
	Ambient::Room ambientOverrideRoom = Ambient::Room::Dark;
	std::string ambientValue;
	bool ambientKeyOffLogged = false;
	Ambient::SensorReader ambientSensor;
	uint64_t ambientSensorSequence = 0;
	ContentIntentStatus contentStatus;
	ContentRuleHold contentRuleHold;
	IntentStatus intentStatus;
	FallbackStatus::Notices fallbackNotices;
	std::string intentLogKeys[4];

	// Queue target latency & lookahead state
	QueueLatency::TargetDecision queueTargetDecision;
	bool activePictureLookaheadLoggedConfigured = false;
	bool activePictureLookaheadAutomatic = true;

	// Shutdown deadline / watchdog / Windows session end
	ShutdownDeadline::Tracker shutdownDeadline;
	std::atomic<bool> forcedShutdownStarted{ false };
	const DWORD uiThreadId = ::GetCurrentThreadId();
	std::shared_ptr<ShutdownWatchdogState> shutdownWatchdog;
	bool sessionEndRan = false;

	// Automatic calibration and projector test state
	std::unique_ptr<Calibration::CalibrationController> calibration;
	std::shared_ptr<ConfigurationRpcServer::Pending> projectorTestPending;
	bool projectorTestSuspendedRenderer = false;

	// Live Activity Corner Toast state (UI thread only; timer active only while toasts visible)
	VpvActivityToast::Config activityToastConfigured;
	VpvActivityToast::Config stagedActivityToast;
	VpvGui::ActivityToastController activityToast;
};

inline DialogState& StateOf(const std::shared_ptr<void>& slot)
{
	return *static_cast<DialogState*>(slot.get());
}
} // namespace VpvGuiInternal
