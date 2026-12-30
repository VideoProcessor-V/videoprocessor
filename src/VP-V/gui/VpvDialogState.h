// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Internal VP-V GUI dialog/app extension state stored in a thread-safe map
// keyed by opaque owner pointer (or HWND), so Bill's VideoProcessorDlg.h and
// VideoProcessorApp.h remain completely untouched (0 edits).
// Included ONLY by compiled src/VP-V/gui/*.cpp translation units.

#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/colour/appearance/AmbientSensor.h>
#include <VP-V/modules/colour/appearance/AmbientState.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelHandoff.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/HdrVetoCaptureGate.h>
#include <BitDepth.h>
#include <ConfigFile.h>
#include <IRenderer.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/gui/VpvActivityToast.h>
#include <VP-V/gui/VpvLiveReloadStatus.h>
#include <VP-V/gui/VpvProjectorTestGate.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsReportRun.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationController.h>
#include <VP-V/gui/VpvRpcSidecarServer.h>
#include <ACaptureDeviceDiscoverer.h>
#include <ConfigurationRpcProtocol.h>

#include <atlstr.h>
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace VpvGuiInternal
{
using ProjectorTestShared = VpvGui::ProjectorTestShared;

struct ShutdownWatchdogState
{
	std::mutex mutex;
	std::condition_variable wake;
	bool cancelled = false;
	std::function<void(const char*, const char*)> onTimeout;
};

struct StagedDelta6Settings
{
	bool shortcutsGlobalHotkeys = false;
	std::set<std::string> shortcutsGlobalActions;
	bool statsOverlay = false;
	bool useFrameQueue = true;
	bool queueAutoReset = true;
	bool rendererFailureKeepFullscreen = true;
	bool magewellRecoverFaults = true;
	bool captureDisplayFixes = true;
	bool newlldvSdrVeto = true;
	bool dvTunnelHandoff = true;
};

struct DialogState
{
	// HDR inference, SDR veto, and DV tunnel hand-off state
	HdrInferenceTracker hdrInference;
	bool hdrInferenceSdrVeto = true;
	std::string hdrInferenceProblem;
	bool hdrInferredApplied = false;
	std::string lastHdrInferenceEligibilityLog;
	std::string lastLldvDecisionDiagnostic;
	bool lldvDiagnosticWasApplied = false;
	bool newLldvCandidateActive = false;
	bool newLldvCandidateConfirmed = false;
	uint64_t hdrVetoUnsupportedLoggedGeneration = 0;
	std::atomic<bool> hdrVetoMeasure{ false };
	std::atomic<uint64_t> hdrVetoGeneration{ 0 };
	bool hdrVetoPreviewing = false;
	VideoStateComPtr hdrVetoPreview;
	HdrVetoCaptureGate hdrVetoGate;
	std::vector<uint16_t> hdrVetoGrid;
	std::weak_ptr<IVideoRenderer> hdrVetoDemandRenderer;
	bool dvTunnelHandoffEnabled = true;
	std::atomic<bool> dvTunnelOriginalPathway{ false };
	bool hdrInferenceCliOverride = false;
	bool hdrInferenceCliOriginal = false;
	bool dvTunnelHandedOff = false;
	uint64_t dvTunnelHandedOffGeneration = 0;
	std::atomic<bool> dvTunnelHandoffProbe{ false };
	std::atomic<uint64_t> dvTunnelHandoffGeneration{ 0 };
	std::atomic<bool> dvTunnelTakeBackPending{ false };
	DolbyVisionTunnelHandoffProbe dvTunnelHandoffCaptureProbe;
	uint64_t dvTunnelHandoffCaptureGeneration = 0;
	bool dvTunnelHandoffCaptureActive = false;
	uint64_t dvTunnelHandoffSignalKey = 0;
	uint64_t dvTunnelHandoffCaptureSignalKey = 0;
	const void* dvTunnelTakeBackRenderer = nullptr;
	uint64_t dvTunnelTakeBackHeldFrames = 0;
	std::string dvTunnelHandoffReason;
	std::string lastDvTunnelDiagnostic;
	uint64_t latchedDiffuseGen = 0;
	bool latchedDiffuseActive = false;
	unsigned latchedDiffuseWhite = 0;
	unsigned latchedDiffuseCut = 0;

	// Report-a-problem and diagnostic history state
	StateReportSettings::Settings stateReportSettings;
	StateReportSettings::Settings stagedStateReport;
	VpDiagnostics::ReportRun reportRun;
	uint64_t diagnosticLastCapturedFrames = 0;
	ULONGLONG diagnosticLastStatsTick = 0;
	std::atomic<uint64_t> diagnosticCapturedFrames{ 0 };
	std::atomic<uint64_t> diagnosticRejectedFrames{ 0 };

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
	std::string contentValue;
	ContentIntentStatus contentStatus;
	ContentRuleHold contentRuleHold;
	IntentStatus intentStatus;
	FallbackStatus::Notices fallbackNotices;
	Vpv::Gui::LiveReloadStatus liveReload;   // CB-D-3: a rejected live vpv.cfg reload
	std::string lastFallbacksHeading;
	std::string intentLogKeys[3];

	// Delta 6 runtime settings and session key overrides
	bool shortcutsGlobalHotkeys = false;
	std::set<std::string> shortcutsGlobalActions;
	bool statsOverlayConfigured = false;
	bool useFrameQueueConfigured = true;
	bool queueAutoResetConfigured = true;
	// F78/F79: Bill's VideoProcessor.cfg baseline captured at startup so absent
	// vpv.cfg keys never override Bill and live VP-V -> Original restores Bill.
	bool hasBillDialogDefaults = false;
	bool billStatsOverlayRequested = false;
	bool billUseFrameQueue = true;
	bool billQueueAutoReset = true;
	bool hasBillBoundedRecovery = false;
	bool billBoundedInvalidCaptureRecovery = false;
	bool rendererFailureKeepFullscreen = true;
	bool fullscreenSuspendedByRendererFailure = false;
	uint32_t rendererFailureRetryAttempt = 0;
	ULONGLONG rendererFailureNextRetryTick = 0;
	ULONGLONG rendererRenderingSinceTick = 0;
	// F5: track last renderer state and fullscreen intent before Bill clears checkbox on FAILED.
	RendererState lastObservedRendererState = RendererState::RENDERSTATE_UNKNOWN;
	bool lastFullscreenIntentBeforeFailure = false;
	StagedDelta6Settings stagedDelta6;
	std::map<std::string, CString> keyOverrides;

	// Queue target latency & lookahead state
	QueueLatency::TargetDecision queueTargetDecision;
	int queueTargetLatencyMs = 0;
	int profileBaseTargetLatencyMs = 0;
	bool activePictureLookaheadConfigured = false;
	bool activePictureLookaheadLoggedConfigured = false;
	bool activePictureLookaheadAutomatic = true;

	// Display topology session state (VP-V bounded restore)
	bool targetOnlyDisplaySessionActive = false;
	std::string displayRecoveryStatePath;
	// F185: separate idempotency guards for OnClose() (Bill re-enters on phase=retry).
	// closeSafetyRan runs once on BOTH VP-V and Original; closeTeardownRan runs once on VP-V ONLY.
	std::atomic<bool> closeSafetyRan{ false };
	std::atomic<bool> closeTeardownRan{ false };

	// Shutdown deadline / watchdog / Windows session end
	ShutdownDeadline::Tracker shutdownDeadline;
	std::atomic<bool> forcedShutdownStarted{ false };
	const DWORD uiThreadId = ::GetCurrentThreadId();
	std::shared_ptr<ShutdownWatchdogState> shutdownWatchdog;
	bool sessionEndRan = false;
	std::mutex shutdownRetiringRendererMutex;
	std::weak_ptr<IVideoRenderer> shutdownRetiringRenderer;

	// Automatic calibration, projector test, and VP-V sidecar RPC server state
	std::unique_ptr<Calibration::CalibrationController> calibration;
	VpvRpcSidecarServer sidecarRpcServer;
	std::shared_ptr<VpvRpcSidecarServer::Pending> projectorTestPending;
	std::mutex projectorTestSharedMutex;
	std::shared_ptr<ProjectorTestShared> projectorTestShared;
	bool projectorTestSuspendedRenderer = false;

	// Live Activity Corner Toast state (UI thread only; timer active only while toasts visible)
	VpvActivityToast::Config activityToastConfigured;
	VpvActivityToast::Config stagedActivityToast;
	VpvGui::ActivityToastController activityToast;

	// VP-V extended shortcuts (room_lights, state_report, raw_capture, dv_compare_capture, toggle_activity_toast)
	std::vector<ACCEL> vpvAccelerators;

	// Live capture card bit depth and synced ADR-0020 queue delay budget
	BitDepth captureInputBitDepth = BitDepth::UNKNOWN;
	int lastSyncedQueueDelayBudgetMs = -1;
	const IVideoRenderer* lastSyncedQueueDelayRenderer = nullptr;
	bool vpvStoppedBillShortcutObserver = false;
	bool startupHideUiLatched = false;
	bool startupHideUi = false;
	std::string lastShortcutObserverSignature;
	const IVideoRenderer* lastSyncedRuleVarsRenderer = nullptr;
	std::string lastSyncedRuleVarsSerialized;

	// Window subclass, timer, thread keyboard hook, renderer replacement & vpv.cfg watcher state
	HWND subclassedHwnd = nullptr;
	bool vpvTimerActive = false;
	HHOOK threadKeyHook = nullptr;
	const IVideoRenderer* observedLiveRenderer = nullptr;
	uint32_t observedRendererGeneration = 0;
	struct WatchedConfigStamp
	{
		bool initialized = false;
		bool usingSidecar = false;
		std::string billPath;
		std::string watchedPath;
		uint64_t writeTime = 0;
		uint64_t fileSize = 0;
	};
	WatchedConfigStamp watchedConfig;
	// CB-D-3: retain the last-accepted effective config so a rejected live vpv.cfg edit
	// keeps prior settings & RunningPathway intact until the next valid reload.
	bool hasLastAcceptedVpvConfig = false;
	bool lastAcceptedUsingSidecar = false;
	ConfigFile lastAcceptedVpvConfig;
	// Soak V3 Stage 1: zero-Bill-line env-gated virtual capture feeder (OFF by default).
	std::mutex virtualCaptureMutex;
	CComPtr<ACaptureDeviceDiscoverer> virtualCaptureDiscoverer;
	bool virtualCaptureStopped = false;
	bool virtualCaptureTitleMarked = false;
};

// Thread-safe sidecar store keyed by opaque owner pointer (or HWND).
std::shared_ptr<DialogState> GetOrCreateState(const void* owner);
std::shared_ptr<DialogState> FindState(const void* owner);
void EraseState(const void* owner);
void StopVirtualCapture(DialogState& state);

inline std::shared_ptr<DialogState> GetOrCreateState(HWND hwnd)
{
	return GetOrCreateState(reinterpret_cast<const void*>(hwnd));
}

inline std::shared_ptr<DialogState> FindState(HWND hwnd)
{
	return FindState(reinterpret_cast<const void*>(hwnd));
}

inline void EraseState(HWND hwnd)
{
	EraseState(reinterpret_cast<const void*>(hwnd));
}

void ClearStagedExtensionSettings(DialogState& state);
void ClearStagedExtensionSettings(const void* owner);
} // namespace VpvGuiInternal
