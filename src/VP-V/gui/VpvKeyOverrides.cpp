// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V HDR inference switches, key override tracking, and dialog status
// polling in namespace VpvGui. Bill's four LLDV/tunnel setters
// (EnableNewLldvHeuristic, EnableDolbyVisionTunnel, SetLldvMaxCll,
// SetLldvMaxFall) live natively in Bill's untouched v2.0.11-beta
// VideoProcessorDlg.cpp.

#include <pch.h>

#include "VpvGuiController.h"

#include <DebugLog.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelGate.h>
#include <RendererProfileConfig.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace VpvGui
{
void EnableHdrInferenceSdrVeto(VpvGuiInternal::DialogState& s, bool enabled)
{
	s.hdrInferenceSdrVeto = enabled;
	HdrInferenceOptions options = s.hdrInference.Options();
	options.sdrVeto = enabled;
	s.hdrInference.SetOptions(options);
	DebugLog::Log("newlldv_sdr_veto: %s", enabled ? "on" : "off");
}

// F-8 (owner rule vp-either-or-overlaps): Bill's original newlldv heuristic
// or VP's inference, one tracker option (HdrInferenceOptions::originalHeuristic).
void ApplyNewLldvHeuristicChoice(VpvGuiInternal::DialogState& s,
	bool useOriginal,
	bool isOriginalPath,
	const std::string& issueText,
	const std::string& logWhenOriginal,
	const std::string& logWhenVp,
	bool isCli,
	const std::shared_ptr<IVideoRenderer>& liveRenderer)
{
	if (isCli)
	{
		s.hdrInferenceCliOverride = true;
		s.hdrInferenceCliOriginal = useOriginal;
	}
	const bool eff = (s.hdrInferenceCliOverride && !isOriginalPath)
		? s.hdrInferenceCliOriginal
		: useOriginal;
	HdrInferenceOptions options = s.hdrInference.Options();
	options.originalHeuristic = eff;
	s.hdrInference.SetOptions(options);
	s.hdrInferenceProblem = issueText;
	Vpv::RunningPathway::Store(isOriginalPath);
	if (liveRenderer)
		VpvCalls::SyncRunningPathway(liveRenderer.get(), isOriginalPath);
	s.dvTunnelOriginalPathway.store(isOriginalPath, std::memory_order_release);
	ConfigureAmbientSensor(s);
	if (isOriginalPath)
		s.keyOverrides.erase("activity toast");
	s.activityToast.SetOriginalPathway(isOriginalPath, liveRenderer);
	Vpv::Diagnostics::GlobalLogSizeGuard().SetOriginalPathway(isOriginalPath);
	if (isOriginalPath)
	{
		DebugLog::Log(
			"dv_tunnel_handoff: not used (the Original pathway keeps Bill's tunnel gate)");
	}
	DebugLog::Log("hdr_inference: %s",
		(eff ? logWhenOriginal : logWhenVp).c_str());
}

// [general] dv_tunnel_handoff (DV input fixes 2026-10-18, default on).
void EnableDolbyVisionTunnelHandoff(VpvGuiInternal::DialogState& s, bool enabled)
{
	s.dvTunnelHandoffEnabled = enabled;
	DebugLog::Log("dv_tunnel_handoff: %s", enabled ? "on" : "off");
}

bool DvTunnelHandoffActive(const VpvGuiInternal::DialogState& s)
{
	return s.dvTunnelHandoffEnabled &&
		!s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
}

// A profile whose DV mode is DV Tunneling owns the capture for the LLDV /
// newlldv decisions - except a signal the hand-off proved is not a tunnel and,
// with dv_tunnel_handoff on, a YCbCr capture.
bool ProfileTunnelClaimsSignal(const VpvGuiInternal::DialogState& s,
	int profileDolbyVisionTunnelOverride,
	const VideoState* captureState)
{
	if (profileDolbyVisionTunnelOverride != 1 || DvTunnelHandedOff(s))
		return false;
	return !(DvTunnelHandoffActive(s) && captureState &&
		DolbyVisionTunnelImpossibleEncoding(captureState->videoFrameEncoding));
}

bool DvTunnelHandedOff(const VpvGuiInternal::DialogState& s)
{
	return DvTunnelHandoffActive(s) && s.dvTunnelHandedOff &&
		s.dvTunnelHandedOffGeneration ==
			s.dvTunnelHandoffGeneration.load(std::memory_order_acquire);
}

void NoteKeyOverride(VpvGuiInternal::DialogState& s,
	const char* what,
	const CString& value)
{
	if (what)
		s.keyOverrides[what] = value;
}

// A two-state toggle: the second press restores the state before the first,
// so it ends the override instead of recording it again (audit delta6).
void ToggleKeyOverride(VpvGuiInternal::DialogState& s,
	const char* what,
	const CString& value)
{
	if (!what)
		return;
	const auto found = s.keyOverrides.find(what);
	if (found != s.keyOverrides.end())
		s.keyOverrides.erase(found);
	else
		s.keyOverrides[what] = value;
}

// Delta 6: the overlay's "Key override" line.
CString KeyOverrideSummary(const VpvGuiInternal::DialogState& s,
	const UnifiedProfileRuntime::Snapshot* snapshot,
	const std::vector<std::string>& sessionOverrideGroups)
{
	std::vector<CString> items;
	for (const std::string& group : sessionOverrideGroups)
	{
		CString item(group.c_str());
		if (snapshot)
		{
			const auto selected = snapshot->manualSelections.find(group);
			if (selected != snapshot->manualSelections.end() &&
				!selected->second.empty())
			{
				item += CString(TEXT(" ")) +
					CString(selected->second.front().c_str());
			}
		}
		items.push_back(item);
	}
	for (const auto& entry : s.keyOverrides)
		items.push_back(CString(entry.first.c_str()) + TEXT(" ") + entry.second);
	return KeyOverrideSummary(items);
}

bool FullscreenOutputHasFocus(bool fullscreenChecked, HWND fullscreenHostHwnd)
{
	if (!fullscreenChecked || !fullscreenHostHwnd || !::IsWindow(fullscreenHostHwnd))
		return false;
	const HWND foreground = ::GetForegroundWindow();
	if (!foreground)
		return false;
	DWORD foregroundProcessId = 0;
	::GetWindowThreadProcessId(foreground, &foregroundProcessId);
	return foregroundProcessId == ::GetCurrentProcessId();
}

std::shared_ptr<void> PollDialogStatusAndRecordCrashState(
	VpvGuiInternal::DialogState& s,
	const StatusPollContext& ctx)
{
	auto snapshot = std::make_shared<Snapshot>(Poll(ctx.renderer));
	CrashState::Recorder& crashState = CrashState::Global();
	if (ctx.captureState && ctx.captureState->displayMode)
	{
		const auto& mode = *ctx.captureState->displayMode;
		char source[256];
		snprintf(source, sizeof(source), "%ux%u%s %.3f Hz, %s, %s, %s",
			mode.FrameWidth(), mode.FrameHeight(),
			mode.IsInterlaced() ? "i" : "p", mode.RefreshRateHz(),
			CStringA(ToString(ctx.captureState->videoFrameEncoding)).GetString(),
			CStringA(ToString(ctx.captureState->eotf)).GetString(),
			CStringA(ToString(ctx.captureState->colorspace)).GetString());
		crashState.SetValue("source", source);
	}
	else
		crashState.SetValue("source", "no signal");
	char display[64];
	snprintf(display, sizeof(display), "%.3f Hz", ctx.refreshRateHz);
	crashState.SetValue("display refresh", display);
	const double sourceHz = ctx.captureState && ctx.captureState->displayMode
		? ctx.captureState->displayMode->RefreshRateHz()
		: 0.0;
	RecordDiagnosticStats(s, ctx.renderer, ctx.captureState,
		ctx.rendererGeneration, ctx.processCpuPercent,
		sourceHz, ctx.refreshRateHz);
	crashState.SetValue("renderer", !ctx.renderer
		? "none"
		: (ctx.activeRendererIsDirectShow ? "DirectShow" : "VP Renderer"));
	if (ctx.profileSnapshot)
	{
		std::string profiles;
		for (const auto& selection :
			RendererProfileConfig::FormatSelections(ctx.profileSnapshot->effectiveSelections))
		{
			profiles += (profiles.empty() ? "" : ", ") +
				selection.first + "=" + selection.second;
		}
		crashState.SetValue("profiles",
			profiles.empty() ? std::string("(none)") : profiles);
	}
	RecordCrashState(crashState, ctx.renderer, *snapshot,
		ctx.renderer ? ContentIntentLine(s) : CString(), s.intentStatus);
	const std::string fallbacksHeading = FallbacksHeading(*snapshot);
	UpdateFallbacksStatus(s, fallbacksHeading, ctx.fallbackHost);
	s.activityToast.Poll(ctx.liveRenderer, s.hdrInferredApplied,
		DvTunnelHandedOff(s), fallbacksHeading, GetTickCount64());
	return snapshot;
}

void FillDialogCtrlIRows(const VpvGuiInternal::DialogState& s,
	std::vector<StatsExtraRow>& beforeShaders,
	std::vector<StatsExtraRow>& afterList,
	const std::shared_ptr<void>& statusToken,
	bool alphaRenderer,
	const UnifiedProfileRuntime::Snapshot* snapshot,
	const std::vector<std::string>& sessionOverrideGroups)
{
	if (!statusToken)
		return;
	const auto* polled = static_cast<const Snapshot*>(statusToken.get());
	DialogLines lines;
	lines.keyOverrides = KeyOverrideSummary(s, snapshot, sessionOverrideGroups);
	lines.room = AmbientOverlayLine(s);
	lines.content = ContentIntentLine(s);
	lines.intent = s.intentStatus;
	FillCtrlIRows(beforeShaders, afterList, *polled, lines, alphaRenderer);
}
} // namespace VpvGui
