// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Report-a-problem, diagnostic stats recording, VP command dispatch and DV
// compare capture toggle in namespace VpvGui (zero out-of-line Bill methods).
#include "pch.h"

#include "VpvGuiController.h"
#include "version.h"

#include <RendererProfileConfig.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsReportRun.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <VP-V/abi/VpBuildIdentity.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <cstdio>
#include <string>

namespace VpvGui
{
void DispatchVpCommand(VpvGuiInternal::DialogState& s,
	UINT commandId,
	const StateReportContext& reportCtx,
	const std::function<void(const char*)>& refreshProfiles)
{
	if (VpvShortcuts::DispatchExtendedCommand(commandId, [&s, &reportCtx]
	{
		std::string statusLine;
		bool overrideActive = false;
		std::string overrideValue;
		s.activityToast.CycleHotkey(reportCtx.liveRenderer,
			GetTickCount64(), statusLine, overrideActive, overrideValue);
		if (overrideActive)
			NoteKeyOverride(s, "activity toast", CString(overrideValue.c_str()));
		else
			s.keyOverrides.erase("activity toast");
		if (!statusLine.empty() && reportCtx.toastHost.showDetail)
			reportCtx.toastHost.showDetail(CString(statusLine.c_str()), reportCtx.rendererGeneration);
	}))
		return;
	CommandHost host;
	host.roomLights = [&s, &refreshProfiles]
	{
		OnCommandRoomLights(s, refreshProfiles);
	};
	host.stateReport = [&s, &reportCtx]
	{
		SaveStateReport(s, "hotkey", reportCtx);
	};
	host.showDetail = [&reportCtx](const CString& status)
	{
		if (reportCtx.toastHost.showDetail)
			reportCtx.toastHost.showDetail(status, reportCtx.rendererGeneration);
	};
	host.renderer = reportCtx.renderer;
	DispatchCommand(commandId, host);
}

void ShowStateReportToast(const std::string& value,
	const FallbackNoticeHost& host)
{
	DebugLog::Log("Problem report: %s", value.c_str());
	if (host.profileChangeDisplaySeconds == 0)
	{
		if (host.showDetail)
		{
			host.showDetail(
				CString(CStringA(("Problem report: " + value).c_str())),
				host.rendererGeneration);
		}
		return;
	}
	if (host.showOverlay)
	{
		ProfileChangeOverlay::Item item;
		item.group = "report";
		item.label = "Problem report";
		item.value = value;
		host.showOverlay({ item }, false, "state-report");
	}
}

void MaybeAutoReport(VpvGuiInternal::DialogState& s,
	const char* reason,
	const StateReportContext& reportCtx)
{
	if (s.reportRun.AllowAutomatic(
		s.stateReportSettings.autoReport, reason, GetTickCount64()))
	{
		SaveStateReport(s, (std::string("auto:") + reason).c_str(), reportCtx);
	}
}

void RecordDiagnosticStats(VpvGuiInternal::DialogState& s,
	IVideoRenderer* renderer,
	const VideoState* captureVideoState,
	uint32_t rendererGeneration,
	double processCpuPercent,
	double sourceHz,
	double displayHz)
{
	const ULONGLONG now = GetTickCount64();
	if (s.diagnosticLastStatsTick != 0 && now - s.diagnosticLastStatsTick < 900)
		return;
	const double seconds = s.diagnosticLastStatsTick != 0
		? static_cast<double>(now - s.diagnosticLastStatsTick) / 1000.0
		: 0.0;
	s.diagnosticLastStatsTick = now;
	DiagnosticHistory::StatsRecord record;
	record.values[0] = sourceHz;
	record.values[1] = displayHz;
	if (renderer)
	{
		record.values[2] = static_cast<double>(renderer->GetFrameQueueSize());
		record.values[3] = renderer->EntryLatencyMs();
		record.values[4] = renderer->ExitLatencyMs();
		record.values[5] = static_cast<double>(renderer->DroppedFrameCount());
		record.values[6] = static_cast<double>(renderer->SceneAwareCorrectionRepeatCount());
		RendererRenderLoad load;
		if (renderer->GetRenderLoad(load) && load.gpuValid && load.framePeriodMs > 0.0)
			record.values[8] = load.gpu.average * 100.0 / load.framePeriodMs;
	}
	record.values[7] = processCpuPercent;
	const uint64_t captured =
		s.diagnosticCapturedFrames.load(std::memory_order_relaxed);
	if (seconds > 0.0)
	{
		record.values[10] =
			static_cast<double>(captured - s.diagnosticLastCapturedFrames) / seconds;
	}
	s.diagnosticLastCapturedFrames = captured;
	record.values[11] = static_cast<double>(
		s.diagnosticRejectedFrames.load(std::memory_order_relaxed));
	record.values[12] = static_cast<double>(rendererGeneration);
	record.values[13] =
		captureVideoState && captureVideoState->valid ? 1.0 : 0.0;
	DiagnosticHistory::Global().RecordStats(record);
}

void SaveStateReport(VpvGuiInternal::DialogState& s,
	const char* trigger,
	const StateReportContext& reportCtx)
{
	if (!s.reportRun.TryBegin(GetTickCount64()))
	{
		ShowStateReportToast("already saving", reportCtx.toastHost);
		return;
	}
	auto inputs = s.reportRun.NewInputs(trigger, reportCtx.renderer);
	inputs->buildId = VpBuildIdentity::Id();
	inputs->commit = VpBuildIdentity::Commit();
	inputs->version = std::string(CStringA(VERSION_DESCRIBE).GetString()) + " (" +
		std::string(CStringA(VERSION_BRANCH).GetString()) +
		(VERSION_DIRTY ? ", dirty)" : ")");
	inputs->pluginApi = VP_LIBPLACEBO_PLUGIN_API_VERSION;
	inputs->rendererName = !reportCtx.renderer
		? "none"
		: (reportCtx.activeRendererIsDirectShow ? "DirectShow" : "VP Renderer");

	auto& settings = inputs->liveSettings;
	settings.emplace_back("renderer", inputs->rendererName);
	settings.emplace_back("renderer_generation",
		std::to_string(reportCtx.rendererGeneration));
	settings.emplace_back("renderer_state",
		std::to_string(static_cast<int>(reportCtx.rendererState)));
	settings.emplace_back("window",
		reportCtx.fullscreenWindowActive ? "fullscreen" : "windowed");
	settings.emplace_back("video_only_ui", reportCtx.hideUi ? "true" : "false");
	settings.emplace_back("stats_overlay",
		reportCtx.statsOverlayVisible ? "true" : "false");
	const VpvActivityToast::Config toastCfg = s.activityToast.EffectiveConfig();
	settings.emplace_back("vpv.activity_toast", VpvActivityToast::ModeName(toastCfg.mode));
	settings.emplace_back("vpv.activity_toast_corner", VpvActivityToast::CornerName(toastCfg.corner));
	settings.emplace_back("vpv.activity_toast_seconds", std::to_string(toastCfg.displaySeconds));
	settings.emplace_back("profile_change_display_seconds",
		std::to_string(reportCtx.profileChangeDisplaySeconds));
	settings.emplace_back("shortcuts.foreground_only",
		reportCtx.shortcutsForegroundOnly ? "true" : "false");
	settings.emplace_back("shortcuts.global_hotkeys",
		s.shortcutsGlobalHotkeys ? "true" : "false");
	settings.emplace_back("logging.auto_report",
		s.stateReportSettings.autoReport ? "true" : "false");
	settings.emplace_back("logging.report_thumbnail",
		s.stateReportSettings.thumbnail ? "true" : "false");
	settings.emplace_back("logging.enhanced",
		DebugLog::IsEnhancedLoggingEnabled() ? "true" : "false");
	if (reportCtx.captureVideoState &&
		reportCtx.captureVideoState->valid &&
		reportCtx.captureVideoState->displayMode)
	{
		const auto& mode = *reportCtx.captureVideoState->displayMode;
		char source[160];
		snprintf(source, sizeof(source), "%ux%u%s %.3f Hz, %s, %s",
			mode.FrameWidth(), mode.FrameHeight(),
			mode.IsInterlaced() ? "i" : "p", mode.RefreshRateHz(),
			CStringA(ToString(reportCtx.captureVideoState->eotf)).GetString(),
			CStringA(ToString(reportCtx.captureVideoState->colorspace)).GetString());
		settings.emplace_back("source", source);
	}
	else
		settings.emplace_back("source", "no signal");
	if (reportCtx.profileSnapshot)
	{
		for (const auto& selection :
			RendererProfileConfig::FormatSelections(
				reportCtx.profileSnapshot->effectiveSelections))
		{
			settings.emplace_back("profile." + selection.first, selection.second);
		}
	}
	AppendBundleSettings(settings, reportCtx.renderer);
	// P-LOST A12: shown only once a vp.log size rollover has happened this session.
	const uint64_t logRollovers = Vpv::Diagnostics::GlobalLogSizeGuard().Rollovers();
	if (logRollovers > 0)
		settings.emplace_back("log_rollovers", std::to_string(logRollovers));

	s.reportRun.RequestThumbnail(*inputs,
		s.stateReportSettings.thumbnail, reportCtx.renderer);

	ShowStateReportToast("saving...", reportCtx.toastHost);
	if (!s.reportRun.Start(inputs, reportCtx.notifyHwnd, kWmStateReportDone))
		ShowStateReportToast("failed", reportCtx.toastHost);
}

LRESULT HandleStateReportDoneMessage(VpvGuiInternal::DialogState& s,
	LPARAM lParam,
	const FallbackNoticeHost& host)
{
	const std::string toast = s.reportRun.Finish(lParam);
	if (!toast.empty())
		ShowStateReportToast(toast, host);
	return 0;
}

void OnCommandDvCompareCapture(IVideoRenderer* renderer,
	uint32_t rendererGeneration,
	const std::function<void(const CString&, uint32_t)>& showDetail)
{
	CString status;
	if (!renderer || !VpvCalls::ToggleDvCompareCapture(renderer, status))
		status = _T("DV comparison capture: needs the VP Renderer");
	if (showDetail)
		showDetail(status, rendererGeneration);
}
} // namespace VpvGui
