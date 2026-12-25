// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Free-function controller interface for all VP-V GUI helpers under
// src/VP-V/gui/. Bill's VideoProcessorDlg.{h,cpp} and VideoProcessorApp.h
// stay at 0 edits; every helper operates on explicit context structs,
// VpvGuiInternal::DialogState&, public Bill APIs, and VpvCalls::*.

#include "VpvDialogState.h"

#include <ACaptureDevice.h>
#include <BitDepth.h>
#include <ColorSpace.h>
#include <ConfigFile.h>
#include <ConfigurationRpcProtocol.h>
#include <EOTF.h>
#include <HDRData.h>
#include <IRenderer.h>
#include <ProfileChangeOverlay.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <VP-V/gui/VpvRpcSidecarServer.h>

#include <atlstr.h>
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class CVideoProcessorApp;
class CVideoProcessorDlg;

namespace VpvGui
{
	// VP-V private window messages (disjoint from Bill's WM_APP + 1..22).
	constexpr UINT kWmHdrInferencePicture = WM_APP + 100;
	constexpr UINT kWmDvTunnelHandoff = WM_APP + 101;
	constexpr UINT kWmProjectorTestDone = WM_APP + 102;
	constexpr UINT kWmCalibrationApplied = WM_APP + 103;
	constexpr UINT kWmStateReportDone = WM_APP + 104;
	constexpr UINT kWmSidecarRpcRequest = WM_APP + 105;

	// VP-V RPC extension operations (disjoint from Bill's Operation 1..9).
	constexpr uint16_t kRpcOpProjectorTest = 0x0100;
	constexpr uint16_t kRpcOpCalibration = 0x0101;

	struct StatsExtraRow
	{
		CString label;
		CString value;
	};

	struct QueueTargetStats
	{
		bool fromTime = false;
		size_t frames = 0;
		double effectiveMs = 0.0;
		int latencyMs = 0;
	};

	struct FallbackNoticeHost
	{
		unsigned int profileChangeDisplaySeconds = 0;
		uint32_t rendererGeneration = 0;
		std::function<void(const CString&, uint32_t)> showDetail;
		std::function<void(const std::vector<ProfileChangeOverlay::Item>&,
			bool, const char*)> showOverlay;
		std::function<void()> publishProfileStatus;
	};

	// ---- Ambient, content intent, intent interpreter, startup lookahead ----

	std::string CurrentAmbientValue(const VpvGuiInternal::DialogState& state);
	void UpdateAmbient(VpvGuiInternal::DialogState& state,
		const char* reason,
		const std::function<void(const char*)>& refreshProfiles = {});
	void ConfigureAmbientSensor(VpvGuiInternal::DialogState& state);
	void PollAmbientSensor(VpvGuiInternal::DialogState& state);
	void PollAmbientSensorOnTimer(VpvGuiInternal::DialogState& state,
		const std::function<void(const char*)>& refreshProfiles = {});
	void UpdateContentIntent(VpvGuiInternal::DialogState& state,
		IVideoRenderer* renderer,
		RendererState rendererState,
		const char* reason,
		const std::function<void(const char*)>& refreshProfiles = {});
	size_t StartupActivePictureLookaheadFrames(
		VpvGuiInternal::DialogState& state,
		CVideoProcessorApp& app,
		bool profileQueueDefaultsCaptured,
		size_t queueCapacity);
	void ApplyStartupActivePictureLookahead(
		VpvGuiInternal::DialogState& state,
		CVideoProcessorApp& app,
		IVideoRenderer* renderer,
		bool profileQueueDefaultsCaptured,
		size_t queueCapacity);
	void UpdateIntentInterpreter(VpvGuiInternal::DialogState& state,
		IVideoRenderer* renderer,
		RendererState rendererState);
	CString ContentIntentLine(const VpvGuiInternal::DialogState& state);
	CString AmbientOverlayLine(const VpvGuiInternal::DialogState& state);
	void OnCommandRoomLights(VpvGuiInternal::DialogState& state,
		const std::function<void(const char*)>& refreshProfiles = {});

	// ---- Capture pre/post render guards & fallback notices ----

	bool HandleCapturePreRenderGuards(
		VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		IVideoRenderer* renderer,
		bool probeTunnel,
		const VideoStateComPtr& tunnelState,
		uint64_t tunnelGen,
		bool& probedOut,
		bool measureVeto,
		const VideoStateComPtr& vetoState,
		uint64_t& vetoGenOut,
		bool& vetoBeforeOut,
		VideoFrame& frame);
	void HandleCapturePostRenderHooks(
		VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		bool probeTunnel,
		bool probedOut,
		const VideoStateComPtr& tunnelState,
		uint64_t tunnelGen,
		bool measureVeto,
		bool vetoBefore,
		const VideoStateComPtr& vetoState,
		uint64_t vetoGen,
		VideoFrame& frame,
		IVideoRenderer* renderer = nullptr);
	void UpdateFallbacksStatus(VpvGuiInternal::DialogState& state,
		const std::string& heading,
		const FallbackNoticeHost& host);
	void ShowFallbackNotice(const std::string& id,
		const std::string& heading,
		const FallbackNoticeHost& host);

	// ---- Delta 6 startup / staged / live-published dialog settings ----

	struct Delta6PublishHost
	{
		const ConfigFile* stagedConfiguration = nullptr;
		std::shared_ptr<IVideoRenderer> liveRenderer;
		bool statsOverlayActive = false;
		bool statsOverlayRequestedVisible = false;
		std::function<void()> toggleStatsOverlay;
		std::function<bool(bool)> syncUseFrameQueueCheck;
		std::function<void(bool)> syncQueueAutoResetCheck;
		std::function<void()> requestRendererRestart;
		std::function<void(const char*)> refreshProfiles;
	};

	void LoadStartupDialogSettings(VpvGuiInternal::DialogState& state,
		const ConfigFile& profileConfig,
		bool& statsOverlayRequestedVisibleOut,
		const std::shared_ptr<IVideoRenderer>& liveRenderer = {});
	std::string SidecarPathForBillConfig(const std::string& billConfigPath);
	bool LoadEffectiveVpvConfig(ConfigFile& outConfig,
		std::string* billPathOut = nullptr,
		std::string* effectivePathOut = nullptr,
		bool* usingSidecarOut = nullptr);
	bool StageDelta6RuntimeSettings(VpvGuiInternal::DialogState& state,
		const ConfigFile& config,
		std::string& error);
	void PublishDelta6RuntimeSettings(VpvGuiInternal::DialogState& state,
		const Delta6PublishHost& host);

	// ---- Display topology session helpers (VP-V bounded restore) ----

	bool BeginTargetOnlyDisplaySession(VpvGuiInternal::DialogState& state,
		const CString& target,
		const char* reason);
	bool RestoreDisplayTopologyBounded(VpvGuiInternal::DialogState& state,
		const char* reason,
		uint32_t lockTimeoutMs,
		bool* skipped = nullptr);
	bool RestoreDisplayTopologyLocked(VpvGuiInternal::DialogState& state,
		const char* reason);

	// ---- HDR inference, SDR picture veto, and DV tunnel hand-off ----

	struct HdrInferenceContext
	{
		const VideoState* captureState = nullptr;
		std::shared_ptr<IVideoRenderer> liveRenderer;
		bool useNewLldvHeuristic = false;
		BitDepth captureInputBitDepth = BitDepth::UNKNOWN;
		bool enableDolbyVisionTunnel = false;
		int profileDolbyVisionTunnelOverride = -1;
		bool isLibplaceboRenderer = false;
		bool hdrColorspaceRec709 = false;
		ColorSpace containerOverride = ColorSpace::UNKNOWN;
		bool lldvModesSelected = false;
		bool originalPathway = false;
	};

	struct HdrVetoUiCallbacks
	{
		IVideoRenderer* renderer = nullptr;
		RendererState rendererState = RendererState::RENDERSTATE_UNKNOWN;
		std::function<bool()> buildPushVideoState;
		std::function<VideoStateComPtr()> buildHdrVetoSdrState;
		std::function<void()> cancelLldvRestartTimer;
		std::function<void()> requestRendererRestart;
		std::function<void(const std::vector<ProfileChangeOverlay::Item>&,
			bool, const char*)> showOverlay;
	};

	struct LldvMetadataContext
	{
		bool useNewLldvHeuristic = false;
		std::shared_ptr<const UnifiedProfileRuntime::Snapshot> profileSnapshot;
		double cliMaxCll = -1.0;
		double cliMaxFall = -1.0;
		double cliMasteringMin = -1.0;
		double cliMasteringMax = -1.0;
	};

	bool HdrModesPermitInference(const VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx);
	int RefreshNewLldvCandidateEvent(VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx,
		bool* effectiveChangedOut = nullptr);
	bool RefreshNewLldvCandidateInferred(VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx);
	bool PollHdrInferenceCandidateOnTimer(VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx,
		const HdrVetoUiCallbacks& callbacks);
	const TCHAR* InferredEotfDisplayText(const VpvGuiInternal::DialogState& state);
	void UpdateHdrVetoMeasurement(VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx);
	VideoStateComPtr MeasureHdrVetoPicture(VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		const VideoStateComPtr& captureState,
		const VideoFrame& frame,
		uint64_t generation,
		IVideoRenderer* renderer = nullptr,
		bool beforeIngress = false);
	void RefreshHdrVetoGate(VpvGuiInternal::DialogState& state,
		const std::function<VideoStateComPtr()>& buildSdrState);
	LRESULT HandleHdrInferencePictureMessage(VpvGuiInternal::DialogState& state,
		WPARAM wParam,
		const HdrInferenceContext& ctx,
		const HdrVetoUiCallbacks& callbacks);
	bool ProbeDvTunnelHandoffTakeBack(VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		const VideoStateComPtr& captureState,
		const VideoFrame& frame,
		uint64_t generation);
	LRESULT HandleDvTunnelHandoffMessage(VpvGuiInternal::DialogState& state,
		WPARAM wParam,
		const HdrInferenceContext& ctx,
		const HdrVetoUiCallbacks& callbacks);
	void ApplyHdrInferenceVetoEvent(VpvGuiInternal::DialogState& state,
		int eventCode,
		bool effectiveChanged,
		const char* source,
		const HdrInferenceContext& ctx,
		const HdrVetoUiCallbacks& callbacks);
	void LogLldvDecisionAndRecordNote(VpvGuiInternal::DialogState& state,
		const HdrInferenceContext& ctx,
		bool isLldv,
		bool isLegacyLldv,
		bool hasVertex2Hdr,
		bool hasRawHdr,
		bool tunnelSwitchOn,
		const std::string& rawEotf,
		const std::string& rawColorspace);
	void ApplyLldvStaticMetadataToState(const LldvMetadataContext& ctx,
		HDRData& hdrData);
	void EvaluateAndApplyDolbyVisionTunnel(VpvGuiInternal::DialogState& state,
		const VideoState* captureState,
		VideoState& videoState,
		bool tunnelSwitchOn,
		bool isLibplacebo);
	void UpdateHdrInferredTransitionState(VpvGuiInternal::DialogState& state,
		const VideoState* builtVideoState,
		bool inferred,
		const std::string& rawEotf,
		const std::string& rawColorspace,
		const std::function<void(const std::vector<ProfileChangeOverlay::Item>&,
			bool, const char*)>& showOverlay = {});

	// ---- Key overrides, status polling, and Ctrl+I row helpers ----

	struct StatusPollContext
	{
		IVideoRenderer* renderer = nullptr;
		std::shared_ptr<IVideoRenderer> liveRenderer;
		const VideoState* captureState = nullptr;
		bool activeRendererIsDirectShow = false;
		double refreshRateHz = 0.0;
		double processCpuPercent = 0.0;
		uint32_t rendererGeneration = 0;
		std::shared_ptr<const UnifiedProfileRuntime::Snapshot> profileSnapshot;
		FallbackNoticeHost fallbackHost;
	};

	void EnableHdrInferenceSdrVeto(VpvGuiInternal::DialogState& state,
		bool enabled);
	void ApplyNewLldvHeuristicChoice(VpvGuiInternal::DialogState& state,
		bool useOriginal,
		bool isOriginalPath,
		const std::string& issueText,
		const std::string& logWhenOriginal,
		const std::string& logWhenVp,
		bool isCli,
		const std::shared_ptr<IVideoRenderer>& liveRenderer = {});
	void EnableDolbyVisionTunnelHandoff(VpvGuiInternal::DialogState& state,
		bool enabled);
	bool DvTunnelHandoffActive(const VpvGuiInternal::DialogState& state);
	bool ProfileTunnelClaimsSignal(const VpvGuiInternal::DialogState& state,
		int profileDolbyVisionTunnelOverride,
		const VideoState* captureState);
	bool DvTunnelHandedOff(const VpvGuiInternal::DialogState& state);
	void NoteKeyOverride(VpvGuiInternal::DialogState& state,
		const char* what,
		const CString& value);
	void ToggleKeyOverride(VpvGuiInternal::DialogState& state,
		const char* what,
		const CString& value);
	CString KeyOverrideSummary(const VpvGuiInternal::DialogState& state,
		const UnifiedProfileRuntime::Snapshot* snapshot = nullptr,
		const std::vector<std::string>& sessionOverrideGroups = {});
	bool FullscreenOutputHasFocus(bool fullscreenChecked,
		HWND fullscreenHostHwnd);
	std::shared_ptr<void> PollDialogStatusAndRecordCrashState(
		VpvGuiInternal::DialogState& state,
		const StatusPollContext& ctx);
	void FillDialogCtrlIRows(const VpvGuiInternal::DialogState& state,
		std::vector<StatsExtraRow>& beforeShaders,
		std::vector<StatsExtraRow>& afterList,
		const std::shared_ptr<void>& statusToken,
		bool alphaRenderer,
		const UnifiedProfileRuntime::Snapshot* snapshot = nullptr,
		const std::vector<std::string>& sessionOverrideGroups = {});

	// ---- Queue policy bridge ----

	struct QueuePolicyRequest
	{
		bool hasTargetLatencyMs = false;
		int targetLatencyMs = 0;
		bool lowLatencyPath = false;
		bool generalRateFixes = false;
		size_t lookAheadQueueFrames = 0;
		size_t profileBaseTargetFrames = 0;
		size_t profileBaseStartupPrerollFrames = 0;
		size_t profileBaseActivePictureLookaheadFrames = 0;
		size_t queueCapacity = 0;
		double sourceRateHz = 0.0;
		bool capacityChanged = false;
		// When true, explicitLookaheadConfigured/Frames override snapshot.queue.hasActivePictureLookaheadFrames
		// so vpv.cfg single-authority (including "auto" / -1) is respected without modifying Bill's Snapshot.
		bool hasExplicitLookahead = false;
		bool explicitLookaheadConfigured = false;
		size_t explicitLookaheadFrames = 0;
	};

	void ApplyUnifiedQueueTargetAndLookahead(
		VpvGuiInternal::DialogState& state,
		CVideoProcessorApp& app,
		IVideoRenderer* renderer,
		const UnifiedProfileRuntime::Snapshot& snapshot,
		const QueuePolicyRequest& request,
		bool& policyChanged);
	void LogQueueTargetFromTimeIfNeeded(
		const VpvGuiInternal::DialogState& state,
		bool policyChanged);
	void PopulateQueueTargetStats(const VpvGuiInternal::DialogState& state,
		QueueTargetStats& stats);

	// ---- Calibration & RS-232 projector test RPC extensions ----

	void ShutdownCalibrationController(VpvGuiInternal::DialogState& state);
	void NotifyCalibrationRendererGoing(VpvGuiInternal::DialogState& state);
	void StartProjectorTest(VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		IVideoRenderer* renderer,
		VpvRpcSidecarServer& rpcServer,
		const std::shared_ptr<VpvRpcSidecarServer::Pending>& pending);
	ConfigurationRpcProtocol::Frame HandleCalibrationRpc(
		VpvGuiInternal::DialogState& state,
		HWND notifyHwnd,
		const std::function<std::shared_ptr<IVideoRenderer>()>& getRenderer,
		const ConfigurationRpcProtocol::Frame& request);
	LRESULT HandleCalibrationAppliedMessage(
		const std::function<bool()>& applySavedConfig);
	LRESULT HandleProjectorTestDoneMessage(VpvGuiInternal::DialogState& state,
		IVideoRenderer* renderer,
		bool wantToTerminate,
		VpvRpcSidecarServer& rpcServer,
		uint32_t expectedGeneration = 0);

	// ---- Renderer failure retry, fullscreen teardown, shutdown watchdog ----

	struct RendererFailureHost
	{
		bool originalPathway = false;
		bool fullscreenIntent = false;
		HWND fullscreenHostHwnd = nullptr;
		bool queueLaunchContractTerminalFailure = false;
		std::function<void()> clearFullscreenCheck;
	};

	struct RetryPollContext
	{
		bool originalPathway = false;
		IVideoRenderer* renderer = nullptr;
		RendererState rendererState = RendererState::RENDERSTATE_UNKNOWN;
		bool wantToTerminate = false;
		bool queueLaunchContractTerminalFailure = false;
		bool rendererConstructionActive = false;
		bool rendererRetirementPending = false;
		bool hasFailedRendererRetirement = false;
		bool hasCaptureDevice = false;
		CaptureDeviceState captureDeviceState =
			CaptureDeviceState::CAPTUREDEVICESTATE_UNKNOWN;
		const VideoState* captureVideoState = nullptr;
		bool fullscreenIntent = false;
		std::function<void()> restoreFullscreenCheck;
		std::function<void()> restartRenderer;
	};

	struct FullscreenTeardownContext
	{
		bool wantToTerminate = false;
		bool fullscreenChecked = false;
		bool hasFullscreenWindow = false;
		bool preserveForProfileRestart = false;
		bool hasRenderer = false;
		bool rendererRetirementPending = false;
		bool hasFailedRendererRetirement = false;
		bool rendererConstructionActive = false;
		bool fullscreenRetargetPending = false;
		CaptureDeviceState captureDeviceState =
			CaptureDeviceState::CAPTUREDEVICESTATE_UNKNOWN;
		std::function<void()> destroyFullscreenWindow;
		std::function<void(const char*)> restoreDisplayTopology;
	};

	struct ShutdownRendererSources
	{
		std::function<std::shared_ptr<IVideoRenderer>()> currentRenderer;
		std::function<std::shared_ptr<IVideoRenderer>()> failedRetirementRenderer;
	};

	struct ShutdownBlockersContext
	{
		bool wantToTerminate = false;
		bool rendererRetirementPending = false;
		bool hasFailedRendererRetirement = false;
		bool shutdownRendererRetirementBlocked = false;
		bool rendererConstructionActive = false;
		bool captureStopInProgress = false;
		CaptureDeviceState captureDeviceState =
			CaptureDeviceState::CAPTUREDEVICESTATE_UNKNOWN;
		bool hasRenderer = false;
		bool hasCaptureDevice = false;
		RendererState rendererState = RendererState::RENDERSTATE_UNKNOWN;
		CString retiringRendererName;
		ShutdownRendererSources rendererSources;
	};

	struct ShutdownWorkersContext
	{
		std::function<void()> requestRetirementClose;
		HANDLE retirementThreadHandle = nullptr;
		std::function<void()> closeResetCoordinator;
		HANDLE resetCoordinatorThreadHandle = nullptr;
		HANDLE livenessWatchdogStopEvent = nullptr;
		std::function<bool(ULONGLONG)> waitLivenessWatchdog;
		HANDLE unifiedActionCancelEvent = nullptr;
		std::function<void()> cancelUnifiedActions;
		std::function<bool(ULONGLONG)> waitUnifiedActions;
	};

	void ResetRendererFailureRetry(VpvGuiInternal::DialogState& state,
		const char* reason);
	void TeardownUnwantedFullscreenHost(const char* site,
		const FullscreenTeardownContext& ctx);
	void BringShutdownDeadlineForwardForBlockedRetirement(
		VpvGuiInternal::DialogState& state);
	void CancelShutdownWatchdog(VpvGuiInternal::DialogState& state);
	void ArmShutdownDeadline(VpvGuiInternal::DialogState& state,
		const char* site,
		const ShutdownRendererSources& rendererSources);
	void PollShutdownDeadline(VpvGuiInternal::DialogState& state,
		ULONGLONG now,
		const ShutdownBlockersContext& ctx);
	void ForceExitProcess(VpvGuiInternal::DialogState& state,
		const char* reason,
		const char* blocking,
		const ShutdownRendererSources& rendererSources);
	std::vector<std::shared_ptr<IVideoRenderer>> RestoreLedForExit(
		VpvGuiInternal::DialogState& state,
		const char* site,
		bool uiThread,
		const ShutdownRendererSources& rendererSources);
	bool CancelProjectorTestForExit(VpvGuiInternal::DialogState& state,
		DWORD timeoutMs,
		const char* site);
	void HandleDialogCancel(const std::function<void()>& requestClose);
	BOOL HandleQueryEndSession(VpvGuiInternal::DialogState& state);
	void HandleEndSession(VpvGuiInternal::DialogState& state,
		BOOL ending,
		const ShutdownRendererSources& rendererSources);
	bool WaitForShutdownWorkers(VpvGuiInternal::DialogState& state,
		DWORD timeoutMs,
		const ShutdownWorkersContext& ctx);

	// ---- State report, diagnostic stats, VP commands, DV compare ----

	struct StateReportContext
	{
		HWND notifyHwnd = nullptr;
		IVideoRenderer* renderer = nullptr;
		std::shared_ptr<IVideoRenderer> liveRenderer;
		bool activeRendererIsDirectShow = false;
		uint32_t rendererGeneration = 0;
		RendererState rendererState = RendererState::RENDERSTATE_UNKNOWN;
		bool fullscreenWindowActive = false;
		bool hideUi = false;
		bool statsOverlayVisible = false;
		unsigned int profileChangeDisplaySeconds = 0;
		bool shortcutsForegroundOnly = false;
		const VideoState* captureVideoState = nullptr;
		std::shared_ptr<const UnifiedProfileRuntime::Snapshot> profileSnapshot;
		FallbackNoticeHost toastHost;
	};

	void DispatchVpCommand(VpvGuiInternal::DialogState& state,
		UINT commandId,
		const StateReportContext& reportCtx,
		const std::function<void(const char*)>& refreshProfiles = {});
	void ShowStateReportToast(const std::string& value,
		const FallbackNoticeHost& host);
	void MaybeAutoReport(VpvGuiInternal::DialogState& state,
		const char* reason,
		const StateReportContext& reportCtx);
	void RecordDiagnosticStats(VpvGuiInternal::DialogState& state,
		IVideoRenderer* renderer,
		const VideoState* captureVideoState,
		uint32_t rendererGeneration,
		double processCpuPercent,
		double sourceHz,
		double displayHz);
	void SaveStateReport(VpvGuiInternal::DialogState& state,
		const char* trigger,
		const StateReportContext& reportCtx);
	LRESULT HandleStateReportDoneMessage(VpvGuiInternal::DialogState& state,
		LPARAM lParam,
		const FallbackNoticeHost& host);
	void OnCommandDvCompareCapture(IVideoRenderer* renderer,
		uint32_t rendererGeneration,
		const std::function<void(const CString&, uint32_t)>& showDetail);
} // namespace VpvGui

namespace AppBootstrap
{
	// B9: shared declaration for VpvAppBootstrap.cpp and VpvGuiHost.cpp live shutdown teardown.
	bool EvaluateDialogModalExit(CVideoProcessorDlg& dlg,
		INT_PTR modalResult,
		bool fatalErrorRaised,
		const VpvGui::ShutdownWorkersContext& workersCtx,
		const VpvGui::ShutdownRendererSources& rendererSources);
} // namespace AppBootstrap
