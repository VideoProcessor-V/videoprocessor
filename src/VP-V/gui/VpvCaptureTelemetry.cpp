// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <DebugLog.h>
#include <DiagnosticHistory.h>
#include <DolbyVisionTunnelHandoff.h>
#include <RawCaptureRecorder.h>
#include <VP-V/core/FallbackPlainText.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace DialogTelemetry
{
void RecordCaptureEvent(const char* kind, const char* detail, int64_t a, int64_t b)
{
	DiagnosticHistory::Global().RecordCapture(kind, detail, a, b);
}

void RecordDecisionEvent(const char* kind, const char* detail, int64_t a, int64_t b)
{
	DiagnosticHistory::Global().RecordDecision(kind, detail, a, b);
}

void RecordCaptureRejectedFrame(const VideoFrame& frame, uint64_t rejectedSinceRecovery,
	std::atomic<uint64_t>& rejectedCounter)
{
	DiagnosticHistory::FrameRecord record;
	record.counter = frame.GetCounter();
	record.sourceTimestamp = frame.GetTimingTimestamp();
	record.captureTimestamp = frame.GetCaptureTimingTimestamp();
	record.stage = DiagnosticHistory::StageCaptureRejected;
	record.repeatCount = static_cast<int32_t>(rejectedSinceRecovery);
	DiagnosticHistory::Global().RecordFrame(record);
	rejectedCounter.fetch_add(1, std::memory_order_relaxed);
}

void RecordCaptureIngressFrame(const VideoFrame& frame, uint32_t rendererGeneration,
	std::atomic<uint64_t>& capturedCounter)
{
	// Report-a-problem history: one record per accepted frame (tens of
	// nanoseconds, no lock, no allocation).
	DiagnosticHistory::FrameRecord record;
	record.counter = frame.GetCounter();
	record.sourceTimestamp = frame.GetTimingTimestamp();
	record.captureTimestamp = frame.GetCaptureTimingTimestamp();
	record.stage = DiagnosticHistory::StageCaptureIngress;
	record.rendererGeneration = rendererGeneration;
	DiagnosticHistory::Global().RecordFrame(record);
	capturedCounter.fetch_add(1, std::memory_order_relaxed);
}

void RecordRawCardState(const CaptureDeviceCardState& cardState)
{
	// Raw capture recording (opt-in): what the card reports, for the sidecar.
	if (!RawCaptureRecorder::Instance().Enabled())
		return;
	std::vector<std::string> other;
	for (const CString& line : cardState.other)
		other.emplace_back(CStringA(line).GetString());
	RawCaptureRecorder::Instance().OnCardState(std::string(),
		CStringA(ToString(cardState.inputEncoding)).GetString(),
		CStringA(ToString(cardState.inputBitDepth)).GetString(), other);
}

void RecordRawVideoState(const CString& sourceName, const VideoState& videoState)
{
	// Raw capture recording (opt-in, RawCaptureRecorder.h).
	if (!RawCaptureRecorder::Instance().Enabled())
		return;
	RawCaptureRecorder::Instance().OnCardState(CStringA(sourceName).GetString(),
		std::string("(unchanged)"), std::string("(unchanged)"), {});
	RawCaptureRecorder::Instance().OnVideoState(videoState);
}

void RecordRawFrame(const VideoFrame& frame)
{
	// Raw capture recording (opt-in, RawCaptureRecorder.h): the frame as the
	// card delivered it, outside the state-notification lock.
	RawCaptureRecorder::Instance().OnFrame(frame);
}
} // namespace DialogTelemetry

bool CVideoProcessorDlg::HandleCapturePreRenderGuards(
	IVideoRenderer* renderer,
	bool probeTunnel,
	const VideoStateComPtr& tunnelState,
	uint64_t tunnelGen,
	bool& probedOut,
	bool measureVeto,
	const VideoStateComPtr& vetoState,
	uint64_t& vetoGenOut,
	bool& vetoBeforeOut,
	VideoFrame& frame)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// DV tunnel hand-off: while a signal is handed off, the probe runs before
	// the renderer so the first tunnel picture (CRC-valid header) never
	// reaches the normal path; it and its successors are held back until the
	// UI has given the signal back to the tunnel formatter.
	probedOut = false;
	if (probeTunnel && s.dvTunnelHandoffCaptureActive &&
		tunnelGen == s.dvTunnelHandoffCaptureGeneration &&
		s.dvTunnelHandoffCaptureProbe.HandedOff())
	{
		probedOut = true;
		if (ProbeDvTunnelHandoffTakeBack(tunnelState, frame, tunnelGen))
		{
			s.dvTunnelTakeBackRenderer = renderer;
			s.dvTunnelTakeBackHeldFrames = 0;
		}
	}
	if (s.dvTunnelTakeBackPending.load(std::memory_order_acquire))
	{
		// Released by a renderer other than the one that had the normal-path
		// state (the restart), by the UI, or - as a last resort, should the
		// restart never come - after about two seconds of pictures.
		const double rate = tunnelState && tunnelState->displayMode ?
			tunnelState->displayMode->RefreshRateHz() : 0.0;
		const uint64_t limit = static_cast<uint64_t>((std::max)(2.0, std::ceil((rate > 0 ? rate : 24.0) * 2.0))); // GENERAL-REF: 2-second safety cap uses measured RefreshRateHz(); 24.0 Hz fallback only when displayMode is absent/0
		if (renderer != s.dvTunnelTakeBackRenderer)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		else if (++s.dvTunnelTakeBackHeldFrames > limit)
		{
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
			DebugLog::Log("Dolby Vision RGB tunnel hand-off: %llu pictures held back after the take-back without a renderer change; releasing",
				static_cast<unsigned long long>(s.dvTunnelTakeBackHeldFrames));
		}
		else
			return false;
	}
	// newlldv SDR veto. Bug hunt 3 (C2): while the veto is armed (waiting for a
	// cut) every frame is measured before the renderer has it, and the cut
	// frame is the first queued with the SDR state; otherwise the statistics
	// (shot evidence) are taken after the renderer has the frame, as before.
	vetoGenOut = measureVeto ?
		m_hdrVetoGeneration.load(std::memory_order_acquire) : 0;
	vetoBeforeOut = measureVeto && s.hdrVetoGate.Armed(vetoGenOut);
	if (vetoBeforeOut)
	{
		VideoStateComPtr sdrState = MeasureHdrVetoPicture(vetoState, frame, vetoGenOut);
		if (sdrState)
		{
			const bool accepted = renderer->OnVideoState(sdrState);
			DebugLog::Log("newlldv SDR veto: cut on frame %llu; it and every later frame are queued as SDR%s",
				static_cast<unsigned long long>(frame.GetCounter()),
				accepted ? "" : " (refused in place: the UI restarts the renderer)");
		}
	}
	return true;
}

void CVideoProcessorDlg::HandleCapturePostRenderHooks(
	bool probeTunnel,
	bool probedOut,
	const VideoStateComPtr& tunnelState,
	uint64_t tunnelGen,
	bool measureVeto,
	bool vetoBefore,
	const VideoStateComPtr& vetoState,
	uint64_t vetoGen,
	VideoFrame& frame)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (measureVeto && !vetoBefore)
		MeasureHdrVetoPicture(vetoState, frame, vetoGen);
	// DV tunnel hand-off probe: after the renderer has the frame too.
	if (probeTunnel)
	{
		if (!probedOut)
			ProbeDvTunnelHandoffTakeBack(tunnelState, frame, tunnelGen);
	}
	else
		s.dvTunnelHandoffCaptureActive = false;
}

// r6 fix 7 (vp-no-silent-fallbacks): the renderer's "Fallbacks engaged" heading, polled with the
// crash-state lines. A change re-publishes the Config status; each fallback id engaged for the
// first time this session gets a brief transient notice (never an always-on OSD).
void CVideoProcessorDlg::UpdateFallbacksStatus(const std::string& heading)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (heading == m_lastFallbacksHeading)
		return;
	m_lastFallbacksHeading = heading;
	DiagnosticHistory::Global().RecordDecision("fallbacks", heading.empty() ? "-" : heading.c_str());
	for (const std::string& id : s.fallbackNotices.Take(heading))
		ShowFallbackNotice(id, heading);
	PublishActiveProfileStatus();
}

void CVideoProcessorDlg::ShowFallbackNotice(const std::string& id, const std::string& heading)
{
	const std::string notice = FallbackPlainText::FormatHeadingNotice(id, heading);
	DebugLog::Log("Fallback notice: %s (%s)", id.c_str(), heading.c_str()); // VPV-FALLBACK gui-notice-presenter: this function is the GUI presenter that displays FallbackStatus::Notices on OSD toast or status line
	if (m_profileChangeDisplaySeconds == 0)
	{
		// The overlay is switched off: say it on the status line instead.
		OnRendererDetailString(CString(CStringA(("Fallback engaged: " + notice).c_str())),
			m_rendererGeneration.load(std::memory_order_acquire));
		return;
	}
	ProfileChangeOverlay::Item item;
	item.group = "fallback";
	item.label = "Fallback engaged";
	item.value = notice;
	ShowProfileOverlayItems({ item }, false, "fallback");
}
