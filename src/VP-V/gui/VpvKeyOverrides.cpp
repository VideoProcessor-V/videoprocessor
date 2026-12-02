// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <DebugLog.h>
#include <DolbyVisionTunnelGate.h>
#include <RendererProfileConfig.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <magewell/MagewellBackend.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

void CVideoProcessorDlg::EnableNewLldvHeuristic(bool enabled)
{
	m_useNewLldvHeuristic = enabled;
	DebugLog::Log(
		"newlldv: %s (an unflagged BT.2020 signal may be treated as PQ; hdr_inference selects VP's or Bill's decision)",
		enabled ? "on" : "off");
}

void CVideoProcessorDlg::EnableHdrInferenceSdrVeto(bool enabled)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	s.hdrInferenceSdrVeto = enabled;
	HdrInferenceOptions options = s.hdrInference.Options();
	options.sdrVeto = enabled;
	s.hdrInference.SetOptions(options);
	DebugLog::Log("newlldv_sdr_veto: %s", enabled ? "on" : "off");
}

// F-8 (owner rule vp-either-or-overlaps): Bill's original newlldv heuristic or VP's inference,
// one tracker option (HdrInferenceOptions::originalHeuristic).
void CVideoProcessorDlg::ApplyNewLldvHeuristicChoice(
	bool useOriginal, bool isOriginalPath, const std::string& issueText,
	const std::string& logWhenOriginal, const std::string& logWhenVp, bool isCli)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (isCli) { s.hdrInferenceCliOverride = true; s.hdrInferenceCliOriginal = useOriginal; }
	const bool eff = (s.hdrInferenceCliOverride && !isOriginalPath) ? s.hdrInferenceCliOriginal : useOriginal;
	HdrInferenceOptions options = s.hdrInference.Options(); options.originalHeuristic = eff; s.hdrInference.SetOptions(options);
	s.hdrInferenceProblem = issueText;
	s.dvTunnelOriginalPathway = isOriginalPath; if (s.dvTunnelOriginalPathway) MagewellBackend::SetRecoverFaults(false);
	if (isOriginalPath)
		m_keyOverrides.erase("activity toast");
	s.activityToast.SetOriginalPathway(isOriginalPath, std::atomic_load_explicit(&m_videoRenderer, std::memory_order_acquire));
	if (s.dvTunnelOriginalPathway)
		DebugLog::Log("dv_tunnel_handoff: not used (the Original pathway keeps Bill's tunnel gate)");
	DebugLog::Log("hdr_inference: %s", (eff ? logWhenOriginal : logWhenVp).c_str());
}

// F-8: Bill's IsNewLldvModeSelected, restored for the USE of his candidate (original mode only).
bool CVideoProcessorDlg::LldvModesSelected()
{
	if (m_hdrColorspaceCombo.GetCurSel() < 0 || m_hdrLuminanceCombo.GetCurSel() < 0)
		return false;
	return
		static_cast<HdrColorspaceOptions>(m_hdrColorspaceCombo.GetItemData(m_hdrColorspaceCombo.GetCurSel())) ==
			HdrColorspaceOptions::HDR_COLORSPACE_FOLLOW_INPUT_LLDV &&
		static_cast<HdrLuminanceOptions>(m_hdrLuminanceCombo.GetItemData(m_hdrLuminanceCombo.GetCurSel())) ==
			HdrLuminanceOptions::HDR_LUMINANCE_FOLLOW_INPUT_LLDV;
}

void CVideoProcessorDlg::EnableDolbyVisionTunnel(bool enabled)
{
	m_enableDolbyVisionTunnel = enabled;
	DebugLog::Log("Dolby Vision RGB tunnel: enabled=%d", enabled ? 1 : 0);
}

// [general] dv_tunnel_handoff (DV input fixes 2026-10-18, default on).
void CVideoProcessorDlg::EnableDolbyVisionTunnelHandoff(bool enabled)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	s.dvTunnelHandoffEnabled = enabled;
	DebugLog::Log("dv_tunnel_handoff: %s", enabled ? "on" : "off");
}

bool CVideoProcessorDlg::DvTunnelHandoffActive() const
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	return s.dvTunnelHandoffEnabled && !s.dvTunnelOriginalPathway;
}

// A profile whose DV mode is DV Tunneling owns the capture for the LLDV /
// newlldv decisions - except a signal the hand-off proved is not a tunnel and,
// with dv_tunnel_handoff on, a YCbCr capture (the tunnel is only ever RGB
// 4:4:4; DV input fixes 2026-10-18).
bool CVideoProcessorDlg::ProfileTunnelClaimsSignal() const
{
	if (m_profileDolbyVisionTunnelOverride != 1 || DvTunnelHandedOff())
		return false;
	const VideoState* state = m_captureDeviceVideoState;
	return !(DvTunnelHandoffActive() && state &&
		DolbyVisionTunnelImpossibleEncoding(state->videoFrameEncoding));
}

bool CVideoProcessorDlg::DvTunnelHandedOff() const
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	return DvTunnelHandoffActive() && s.dvTunnelHandedOff &&
		s.dvTunnelHandedOffGeneration ==
			m_dvTunnelHandoffGeneration.load(std::memory_order_acquire);
}

void CVideoProcessorDlg::SetLldvMaxCll(double value)
{
	m_lldvMaxCllOverride = value;
}

void CVideoProcessorDlg::SetLldvMaxFall(double value)
{
	m_lldvMaxFallOverride = value;
}

void CVideoProcessorDlg::NoteKeyOverride(const char* what, const CString& value)
{
	m_keyOverrides[what] = value;
}

// A two-state toggle: the second press restores the state before the first,
// so it ends the override instead of recording it again (audit delta6).
void CVideoProcessorDlg::ToggleKeyOverride(const char* what, const CString& value)
{
	const auto found = m_keyOverrides.find(what);
	if (found != m_keyOverrides.end())
		m_keyOverrides.erase(found);
	else
		m_keyOverrides[what] = value;
}

// Delta 6: the overlay's "Key override" line: what a key changed this session
// (until restart, a profile change or Config applying that setting), and the
// profile groups a key holds against their rules.
CString CVideoProcessorDlg::KeyOverrideSummary() const
{
	std::vector<CString> items;   // joined by VpvGui::KeyOverrideSummary (WP-11)
	auto add = [&items](const CString& item) { items.push_back(item); };
	if (m_profileRuntime.IsInitialized())
	{
		const auto snapshot = m_profileRuntime.GetSnapshot();
		for (const std::string& group : m_profileRuntime.SessionOverrideGroups())
		{
			CString item(group.c_str());
			if (snapshot)
			{
				const auto selected = snapshot->manualSelections.find(group);
				if (selected != snapshot->manualSelections.end() && !selected->second.empty())
					item += CString(TEXT(" ")) + CString(selected->second.front().c_str());
			}
			add(item);
		}
	}
	for (const auto& entry : m_keyOverrides)
		add(CString(entry.first.c_str()) + TEXT(" ") + entry.second);
	return VpvGui::KeyOverrideSummary(items);
}

bool CVideoProcessorDlg::FullscreenOutputHasFocus() const
{
	// Fullscreen is on and VP itself has the keyboard: its fullscreen host, a
	// renderer window in it, or VP's own window (Windows may raise the
	// topmost host without moving the foreground to it). Never another
	// application.
	if (!m_rendererFullscreenCheck.GetSafeHwnd() || !m_rendererFullscreenCheck.GetCheck() ||
		!m_fullScreenVideoWindow)
		return false;
	const HWND host = m_fullScreenVideoWindow->GetHWND();
	const HWND foreground = ::GetForegroundWindow();
	if (!host || !::IsWindow(host) || !foreground)
		return false;
	DWORD foregroundProcessId = 0;
	::GetWindowThreadProcessId(foreground, &foregroundProcessId);
	return foregroundProcessId == ::GetCurrentProcessId();
}

std::shared_ptr<void> CVideoProcessorDlg::PollDialogStatusAndRecordCrashState(double refreshRateHz)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// VP-V (WP-11): one poll of the renderer's VP lines for the crash state and the overlay.
	auto snapshot = std::make_shared<VpvGui::Snapshot>(VpvGui::Poll(m_videoRenderer.get()));
	// Crash state (owner 2026-10-15): the key facts of this moment, kept in
	// the rolling state file whether or not the overlay is shown.
	CrashState::Recorder& crashState = CrashState::Global();
	if (m_captureDeviceVideoState && m_captureDeviceVideoState->displayMode)
	{
		const auto& mode = *m_captureDeviceVideoState->displayMode;
		char source[256];
		snprintf(source, sizeof(source), "%ux%u%s %.3f Hz, %s, %s, %s", mode.FrameWidth(), mode.FrameHeight(),
			mode.IsInterlaced() ? "i" : "p", mode.RefreshRateHz(),
			CStringA(ToString(m_captureDeviceVideoState->videoFrameEncoding)).GetString(),
			CStringA(ToString(m_captureDeviceVideoState->eotf)).GetString(),
			CStringA(ToString(m_captureDeviceVideoState->colorspace)).GetString());
		crashState.SetValue("source", source);
	}
	else
		crashState.SetValue("source", "no signal");
	char display[64];
	snprintf(display, sizeof(display), "%.3f Hz", refreshRateHz);
	crashState.SetValue("display refresh", display);
	RecordDiagnosticStats(m_captureDeviceVideoState && m_captureDeviceVideoState->displayMode ?
		m_captureDeviceVideoState->displayMode->RefreshRateHz() : 0.0, refreshRateHz);
	crashState.SetValue("renderer", !m_videoRenderer ? "none" :
		(m_activeRendererIsDirectShow ? "DirectShow" : "VP Renderer"));
	if (const auto profileSnapshot = m_profileRuntime.GetSnapshot())
	{
		std::string profiles;
		for (const auto& selection : RendererProfileConfig::FormatSelections(profileSnapshot->effectiveSelections))
			profiles += (profiles.empty() ? "" : ", ") + selection.first + "=" + selection.second;
		crashState.SetValue("profiles", profiles.empty() ? std::string("(none)") : profiles);
	}
	// VP-V (WP-11): the renderer-owned keys ("-" for each without a renderer).
	VpvGui::RecordCrashState(crashState, m_videoRenderer.get(), *snapshot,
		m_videoRenderer ? ContentIntentLine() : CString(), s.intentStatus);
	const std::string fallbacksHeading = VpvGui::FallbacksHeading(*snapshot);
	UpdateFallbacksStatus(fallbacksHeading);   // r6 fix 7
	s.activityToast.Poll(std::atomic_load_explicit(&m_videoRenderer, std::memory_order_acquire),
		s.hdrInferredApplied, DvTunnelHandedOff(), fallbacksHeading, GetTickCount64());
	return snapshot;
}

void CVideoProcessorDlg::FillDialogCtrlIRows(
	std::vector<StatsExtraRow>& beforeShaders,
	std::vector<StatsExtraRow>& afterList,
	const std::shared_ptr<void>& statusToken,
	bool alphaRenderer)
{
	if (!statusToken)
		return;
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	const auto* snapshot = static_cast<const VpvGui::Snapshot*>(statusToken.get());
	VpvGui::DialogLines lines;
	lines.keyOverrides = KeyOverrideSummary();
	lines.room = AmbientOverlayLine();
	lines.content = ContentIntentLine();
	lines.intent = s.intentStatus;
	VpvGui::FillCtrlIRows(beforeShaders, afterList, *snapshot, lines, alphaRenderer);
}
