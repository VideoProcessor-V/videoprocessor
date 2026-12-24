// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VpvGuiController.h"

#include <DebugLog.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelHandoff.h>
#include <VP-V/modules/control/diagnostics/RawCaptureRecorder.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/control/config/VpvLiveFallbacksShm.h>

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

namespace VpvGui
{
bool HandleCapturePreRenderGuards(
	VpvGuiInternal::DialogState& s,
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
	VideoFrame& frame)
{
	probedOut = false;
	vetoGenOut = 0;
	vetoBeforeOut = false;

	// Catch #3c: on Original pathway, never run VP-V DV handoff or SDR veto.
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire))
		return true;

	// Catch #3c: Bill v2.0.11-beta exactSignal (test-pattern generator) must
	// never be overridden by DV tunnel handoff or LLDV/SDR veto.
	if (tunnelState && tunnelState->exactSignal)
		probeTunnel = false;
	if (vetoState && vetoState->exactSignal)
		measureVeto = false;

	// DV tunnel hand-off: while a signal is handed off, the probe runs before
	// the renderer so the first tunnel picture (CRC-valid header) never
	// reaches the normal path; it and its successors are held back until the
	// UI has given the signal back to the tunnel formatter.
	if (probeTunnel && s.dvTunnelHandoffCaptureActive &&
		tunnelGen == s.dvTunnelHandoffCaptureGeneration &&
		s.dvTunnelHandoffCaptureProbe.HandedOff())
	{
		probedOut = true;
		if (ProbeDvTunnelHandoffTakeBack(s, notifyHwnd, tunnelState, frame, tunnelGen))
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
		const double rate = tunnelState && tunnelState->displayMode
			? tunnelState->displayMode->RefreshRateHz()
			: 0.0;
		const uint64_t limit = static_cast<uint64_t>(
			(std::max)(2.0, std::ceil((rate > 0 ? rate : 24.0) * 2.0))); // GENERAL-REF: 2-second safety cap uses measured RefreshRateHz(); 24.0 Hz fallback when absent/0
		if (renderer != s.dvTunnelTakeBackRenderer)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		else if (++s.dvTunnelTakeBackHeldFrames > limit)
		{
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
			DebugLog::Log(
				"Dolby Vision RGB tunnel hand-off: %llu pictures held back after the take-back without a renderer change; releasing",
				static_cast<unsigned long long>(s.dvTunnelTakeBackHeldFrames));
		}
		else
			return false;
	}
	// newlldv SDR veto. Bug hunt 3 (C2): while the veto is armed (waiting for a
	// cut) every frame is measured before the renderer has it, and the cut
	// frame is the first queued with the SDR state.
	vetoGenOut = measureVeto
		? s.hdrVetoGeneration.load(std::memory_order_acquire)
		: 0;
	vetoBeforeOut = measureVeto && s.hdrVetoGate.Armed(vetoGenOut);
	if (vetoBeforeOut && renderer)
	{
		VideoStateComPtr sdrState = MeasureHdrVetoPicture(
			s, notifyHwnd, vetoState, frame, vetoGenOut, renderer, /*beforeIngress=*/true);
		if (sdrState)
		{
			const bool accepted = renderer->OnVideoState(sdrState);
			DebugLog::Log(
				"newlldv SDR veto: cut on frame %llu; it and every later frame are queued as SDR%s",
				static_cast<unsigned long long>(frame.GetCounter()),
				accepted ? "" : " (refused in place: the UI restarts the renderer)");
		}
	}
	return true;
}

void HandleCapturePostRenderHooks(
	VpvGuiInternal::DialogState& s,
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
	IVideoRenderer* renderer)
{
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire))
	{
		s.dvTunnelHandoffCaptureActive = false;
		return;
	}
	if (tunnelState && tunnelState->exactSignal)
		probeTunnel = false;
	if (vetoState && vetoState->exactSignal)
		measureVeto = false;

	if (measureVeto && !vetoBefore)
		MeasureHdrVetoPicture(s, notifyHwnd, vetoState, frame, vetoGen, renderer);
	// DV tunnel hand-off probe: after the renderer has the frame too.
	if (probeTunnel)
	{
		if (!probedOut)
			ProbeDvTunnelHandoffTakeBack(s, notifyHwnd, tunnelState, frame, tunnelGen);
	}
	else
		s.dvTunnelHandoffCaptureActive = false;
}

// r6 fix 7 (vp-no-silent-fallbacks): the renderer's "Fallbacks engaged" heading,
// polled with the crash-state lines. A change re-publishes the Config status;
// each fallback id engaged for the first time this session gets a brief notice.
void UpdateFallbacksStatus(VpvGuiInternal::DialogState& s,
	const std::string& heading,
	const FallbackNoticeHost& host)
{
	if (heading == s.lastFallbacksHeading)
		return;
	s.lastFallbacksHeading = heading;
	Vpv::LiveFallbacksShm::Write(heading);
	DiagnosticHistory::Global().RecordDecision(
		"fallbacks", heading.empty() ? "-" : heading.c_str());
	for (const std::string& id : s.fallbackNotices.Take(heading))
		ShowFallbackNotice(id, heading, host);
	if (host.publishProfileStatus)
		host.publishProfileStatus();
}

void ShowFallbackNotice(const std::string& id,
	const std::string& heading,
	const FallbackNoticeHost& host)
{
	const std::string notice = FallbackPlainText::FormatHeadingNotice(id, heading);
	// VPV-FALLBACK gui-notice-presenter: GUI presenter displaying FallbackStatus::Notices on OSD toast or status line
	DebugLog::Log("Fallback notice: %s (%s)", id.c_str(), heading.c_str());
	if (host.profileChangeDisplaySeconds == 0)
	{
		// The overlay is switched off: say it on the status line instead.
		if (host.showDetail)
		{
			host.showDetail(
				CString(CStringA(("Fallback engaged: " + notice).c_str())),
				host.rendererGeneration);
		}
		return;
	}
	if (host.showOverlay)
	{
		ProfileChangeOverlay::Item item;
		item.group = "fallback";
		item.label = "Fallback engaged";
		item.value = notice;
		host.showOverlay({ item }, false, "fallback");
	}
}
} // namespace VpvGui
