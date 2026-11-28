// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// HDR inference, SDR picture veto, and Dolby Vision tunnel hand-off probing/handlers,
// moved out of Bill's VideoProcessorDlg.cpp into compiled VP-V GUI code.
#include "pch.h"

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <AnalysisFrame.h>
#include <DolbyVisionTunnelGate.h>
#include <DolbyVisionTunnelHandoff.h>
#include <DolbyVisionTunnelInput.h>
#include <DolbyVisionTunnelSourceState.h>
#include <HdrInference.h>
#include <HdrInferenceSignalBuilder.h>
#include <HdrVetoCaptureGate.h>
#include <LldvStaticMetadata.h>
#include <RawCaptureRecorder.h>
#include <RendererId.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>

bool CVideoProcessorDlg::HdrModesPermitInference()
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// Owner decision 2026-10-17: newlldv no longer requires both "Follow input
	// (LLDV)" modes. Every follow mode lets the inference supply what it
	// follows; explicit primaries/luminance still win for the fields they set.
	// An explicit Rec.709 hdr_colorspace contradicts a BT.2020 HDR reading, and
	// (bug hunt 3 C6) so does a container override to a non-BT.2020 colorspace.
	const bool hdrRec709 = m_hdrColorspaceCombo.GetCurSel() >= 0 &&
		static_cast<HdrColorspaceOptions>(m_hdrColorspaceCombo.GetItemData(
			m_hdrColorspaceCombo.GetCurSel())) == HdrColorspaceOptions::HDR_COLORSPACE_REC709;
	const ColorSpace container = m_colorspaceContainerCombo.GetCurSel() >= 0 ?
		static_cast<ColorSpace>(m_colorspaceContainerCombo.GetItemData(
			m_colorspaceContainerCombo.GetCurSel())) : ColorSpace::UNKNOWN;
	// F-8: the original heuristic uses its candidate only with both modes Follow input (LLDV), exactly
	// as upstream's isHDFuryLLDV (HdrInferenceChoice::ModesPermit).
	return HdrInferenceChoice::ModesPermit(s.hdrInference.Options().originalHeuristic, LldvModesSelected(),
		HdrSettingsPermitInference(hdrRec709, container));
}

int CVideoProcessorDlg::RefreshNewLldvCandidateEvent(bool* effectiveChangedOut)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// HdrInferenceSignalBuilder.h (2026-10-17: moved unchanged so the
	// incoming-HDR-mode tests build the same signal).
	const bool enableDolbyVisionTunnel = m_profileDolbyVisionTunnelOverride >= 0
		? m_profileDolbyVisionTunnelOverride != 0 : m_enableDolbyVisionTunnel;
	const int rendererIndex = m_rendererCombo.GetCurSel();
	const RendererId* rendererId = rendererIndex >= 0 ?
		reinterpret_cast<const RendererId*>(
			m_rendererCombo.GetItemData(rendererIndex)) : nullptr;
	DolbyVisionTunnelGateInput tunnelGate;
	tunnelGate.tunnelSwitch = enableDolbyVisionTunnel;
	tunnelGate.profileForcesTunnel = m_profileDolbyVisionTunnelOverride == 1;
	tunnelGate.libplaceboRenderer = rendererId &&
		rendererId->backend == RendererBackend::LIBPLACEBO;
	tunnelGate.handedOff = DvTunnelHandedOff();   // DV input fixes 2026-10-18
	tunnelGate.declineYCbCr = DvTunnelHandoffActive();
	const VideoState* state = m_captureDeviceVideoState;
	const HdrInferenceSignal signal = BuildHdrInferenceSignalFromState(
		state, m_useNewLldvHeuristic, m_captureInputBitDepth, tunnelGate,
		state && state->valid ? !HdrModesPermitInference() : false);

	const HdrInferenceUpdate update =
		s.hdrInference.OnSignal(signal, GetTickCount64());
	switch (update.event)
	{
	case HdrInferenceEvent::CandidateSeen:
		if (s.hdrInference.Options().originalHeuristic)   // F-8: no bit-depth gate in Bill's decision
			DebugLog::Log("newlldv (original): BT.2020 / SDR / no HDR InfoFrame candidate seen; waiting %ums before treating it as PQ",
				s.hdrInference.Options().confirmMs);
		else
			DebugLog::Log(
				"newlldv: BT.2020 / %d-bit / no HDR InfoFrame candidate seen (epoch %llu); waiting %ums before treating it as PQ",
				signal.bitDepth,
				static_cast<unsigned long long>(s.hdrInference.Epoch()),
				s.hdrInference.Options().confirmMs);
		break;
	case HdrInferenceEvent::Inferred:
		DebugLog::Log(
			"newlldv: candidate confirmed after stabilization (epoch %llu); treating it as PQ / BT.2020",
			static_cast<unsigned long long>(s.hdrInference.Epoch()));
		break;
	case HdrInferenceEvent::CandidateCleared:
		DebugLog::Log(
			"newlldv: candidate cleared before confirmation: %s",
			s.hdrInference.Reason());
		break;
	case HdrInferenceEvent::Ended:
		DebugLog::Log(
			"newlldv: inference epoch %llu ended: %s; capture state is now %s / %s",
			static_cast<unsigned long long>(s.hdrInference.Epoch()),
			s.hdrInference.Reason(),
			signal.valid ? CStringA(ToString(signal.eotf)).GetString() : "invalid",
			signal.valid ? CStringA(ToString(signal.colorspace)).GetString() : "invalid");
		break;
	case HdrInferenceEvent::NewEpoch:
		DebugLog::Log(
			"newlldv: signal changed while eligible; new epoch %llu state=%s",
			static_cast<unsigned long long>(s.hdrInference.Epoch()),
			ToString(s.hdrInference.State()));
		break;
	default:
		break;
	}
	if (signal.enabled && !s.hdrInference.IsCandidate())
	{
		const std::string eligibility = s.hdrInference.Reason();
		if (eligibility != s.lastHdrInferenceEligibilityLog)
		{
			DebugLog::Log("newlldv: not inferring HDR: %s", eligibility.c_str());
			s.lastHdrInferenceEligibilityLog = eligibility;
		}
	}
	else
		s.lastHdrInferenceEligibilityLog.clear();
	m_newLldvCandidateActive = s.hdrInference.IsCandidate();
	m_newLldvCandidateConfirmed = s.hdrInference.IsInferredPq();
	UpdateHdrVetoMeasurement();
	if (effectiveChangedOut)
		*effectiveChangedOut = update.effectiveChanged;
	return static_cast<int>(update.event);
}

bool CVideoProcessorDlg::RefreshNewLldvCandidateInferred()
{
	return RefreshNewLldvCandidateEvent(nullptr) == static_cast<int>(HdrInferenceEvent::Inferred);
}

bool CVideoProcessorDlg::PollHdrInferenceCandidateOnTimer()
{
	bool effectiveChanged = false;
	const int eventCode = RefreshNewLldvCandidateEvent(&effectiveChanged);
	if (eventCode == static_cast<int>(HdrInferenceEvent::VetoWithoutCut))
	{
		ApplyHdrInferenceVetoEvent(eventCode, effectiveChanged, "timer");
		return false;
	}
	return eventCode == static_cast<int>(HdrInferenceEvent::Inferred) && HdrModesPermitInference();
}

const TCHAR* CVideoProcessorDlg::InferredEotfDisplayText() const
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	return s.hdrInference.Options().originalHeuristic ?
		(s.hdrInferenceProblem.empty() ? _T("PQ (inferred, original)") : _T("PQ (inferred, original; hdr_inference invalid)")) :
		(s.hdrInferenceProblem.empty() ? _T("PQ (inferred)") : _T("PQ (inferred; hdr_inference invalid)"));
}

void CVideoProcessorDlg::UpdateHdrVetoMeasurement()
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	const bool measure = s.hdrInference.WantsPictureStatistics() &&
		!ProfileTunnelClaimsSignal() && HdrModesPermitInference();
	const bool previous = m_hdrVetoMeasure.load(std::memory_order_acquire);
	if (!measure || !s.hdrInference.VetoArmed())
		s.hdrVetoGate.Disarm();   // bug hunt 3 C2: no switch outside an armed veto
	if (measure == previous)
		return;
	if (measure)
		m_hdrVetoGeneration.fetch_add(1, std::memory_order_acq_rel);
	m_hdrVetoMeasure.store(measure, std::memory_order_release);
	DebugLog::Log("newlldv SDR veto: picture statistics %s (epoch %llu)",
		measure ? "started" : "stopped",
		static_cast<unsigned long long>(s.hdrInference.Epoch()));
}

namespace
{
	// Capture thread -> UI thread: one analysed picture for the SDR veto.
	struct HdrVetoPictureMessage
	{
		uint64_t generation = 0;
		uint64_t tickMs = 0;
		bool supported = false;
		VideoFrameEncoding encoding = VideoFrameEncoding::UNKNOWN;
		HdrPictureObservation observation;
		float gridDifference = 0.0f;
		float histogramDistance = 0.0f;
		uint32_t measureUs = 0;
		// Bug hunt 3 (C2): the capture thread queued this (cut) frame as SDR.
		bool switchedAtCut = false;
		bool cutUsedFallback = false;
		const char* cutFallbackReason = nullptr;
	};
}

VideoStateComPtr CVideoProcessorDlg::MeasureHdrVetoPicture(const VideoStateComPtr& state,
	const VideoFrame& frame, uint64_t generation)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// WARNING: capture thread, only while the veto is measuring. 160 x 90
	// samples per picture. Not armed: after the frame was handed to the
	// renderer (no added latency to it), at most every 50 ms. Armed (bug hunt 3
	// C2): every frame, before the renderer has it, so the cut frame itself
	// can be queued as SDR.
	const ULONGLONG now = GetTickCount64();
	if (!s.hdrVetoGate.WantsSample(generation, now))
		return nullptr;
	if (!state || !state->valid || !state->displayMode || !frame.GetData())
		return nullptr;
	VideoStateComPtr switchState;

	const auto start = std::chrono::steady_clock::now();
	std::unique_ptr<HdrVetoPictureMessage> message(new HdrVetoPictureMessage());
	message->generation = generation;
	message->tickMs = now;
	message->encoding = state->videoFrameEncoding;
	AnalysisFrameInput input;
	input.nativeData = reinterpret_cast<const uint8_t*>(frame.GetData());
	input.nativeBytes = static_cast<size_t>(state->BytesPerFrame());
	input.nativeRowBytes = static_cast<size_t>(state->BytesPerRow());
	// The frame stays valid for the duration of this callback.
	input.nativeOwner = std::shared_ptr<const void>(frame.GetData(), [](const void*) {});
	input.width = static_cast<int>(state->displayMode->FrameWidth());
	input.height = static_cast<int>(state->displayMode->FrameHeight());
	input.encoding = state->videoFrameEncoding;
	input.colorspace = state->colorspace;
	input.transferKey = static_cast<uint32_t>(state->eotf);
	input.vpLimitedDomain = true;   // VP-only HDR veto grid: its thresholds are in the VP-V (limited) domain
	input.sourceGeneration = generation;
	const PreparedAnalysisFrame prepared = PrepareAnalysisFrame(input);
	if (prepared.IsValid() &&
		SampleHdrVetoGrid(prepared.source, 160, 90, s.hdrVetoGrid))
	{
		const HdrVetoFrameStats stats =
			MeasureHdrVetoGrid(s.hdrVetoGrid.data(), 160, 90);
		message->supported = true;
		message->observation.measured = stats.measured;
		message->observation.activePicture = stats.activePicture;
		message->observation.sdrEvidence = stats.sdrEvidence;
		message->observation.fractionAt880 = stats.fractionAtHigh;
		message->observation.p999 = stats.p999;
		// BLOCKER-2: NEVER pass raw capture driver frame.GetCounter() as renderer sourceSequence.
		// When armed, MeasureHdrVetoPicture runs BEFORE renderer->OnVideoFrame(), so U7 cannot be
		// sealed yet (pass 0 -> visible GridHistCut fallback). When unarmed (after OnVideoFrame),
		// translate (counter, timestamp) to the renderer-local sourceSequence recorded at Ingress.
		uint64_t rendererSequence = 0;
		if (!s.hdrVetoGate.Armed(generation))
			VpSkeleton::SceneRecordReader::ResolveCaptureSequence(
				frame.GetCounter(), static_cast<int64_t>(frame.GetTimingTimestamp()), rendererSequence);
		const HdrVetoCaptureGate::Observation observed = s.hdrVetoGate.Observe(generation, stats, rendererSequence);
		message->observation.cut = observed.cut;
		message->gridDifference = observed.gridDifference;
		message->histogramDistance = s.hdrVetoGate.LastHistogramDistance();
		message->cutUsedFallback = observed.usedFallback;
		message->cutFallbackReason = observed.fallbackReason;
		switchState = observed.switchState;
		message->switchedAtCut = switchState != nullptr;
	}
	message->measureUs = static_cast<uint32_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - start).count());
	if (PostMessage(WM_MESSAGE_HDR_INFERENCE_PICTURE,
		reinterpret_cast<WPARAM>(message.get()), 0))
		message.release();
	return switchState;
}

VideoStateComPtr CVideoProcessorDlg::BuildHdrVetoSdrState()
{
	if (!m_captureDeviceVideoState || !m_captureDeviceVideoState->valid)
		return nullptr;
	// The state BuildPushVideoState builds once the veto ends the inference:
	// the same alterations with the inferred PQ taken away. Nothing is pushed,
	// published or logged as applied.
	const bool confirmed = m_newLldvCandidateConfirmed;
	m_newLldvCandidateConfirmed = false;
	m_hdrVetoPreviewing = true;
	m_hdrVetoPreview = nullptr;
	try
	{
		BuildPushVideoStateCore();
	}
	catch (const std::exception& e)
	{
		DebugLog::Log("newlldv SDR veto: the SDR state could not be prepared: %s", e.what());
		m_hdrVetoPreview = nullptr;
	}
	m_hdrVetoPreviewing = false;
	m_newLldvCandidateConfirmed = confirmed;
	VideoStateComPtr result = m_hdrVetoPreview;
	m_hdrVetoPreview = nullptr;
	return result;
}

void CVideoProcessorDlg::RefreshHdrVetoGate()
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (!m_hdrVetoMeasure.load(std::memory_order_acquire) || !s.hdrInference.VetoArmed() ||
		!s.hdrInference.IsInferredPq())
	{
		s.hdrVetoGate.Disarm();
		return;
	}
	s.hdrVetoGate.Arm(m_hdrVetoGeneration.load(std::memory_order_acquire), BuildHdrVetoSdrState());
}

LRESULT CVideoProcessorDlg::OnMessageHdrInferencePicture(WPARAM wParam, LPARAM)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	std::unique_ptr<HdrVetoPictureMessage> message(
		reinterpret_cast<HdrVetoPictureMessage*>(wParam));
	if (!message ||
		message->generation != m_hdrVetoGeneration.load(std::memory_order_acquire) ||
		!m_hdrVetoMeasure.load(std::memory_order_acquire))
	{
		// Bug hunt 3 (C2): the capture thread queued SDR for a veto this thread
		// no longer commits (the measuring period ended meanwhile): the renderer
		// gets the effective state again.
		if (message && message->switchedAtCut)
			BuildPushVideoState();
		return 0;
	}
	if (!message->supported)
	{
		if (s.hdrVetoUnsupportedLoggedGeneration != message->generation)
		{
			DebugLog::Log( // VPV-FALLBACK gui-hdr-veto: MFC dialog unsupported capture format diagnostic, no renderer FallbackStatus
				"newlldv SDR veto: picture statistics unavailable for capture format %s; the veto cannot act",
				CStringA(ToString(message->encoding)).GetString());
			s.hdrVetoUnsupportedLoggedGeneration = message->generation;
		}
		return 0;
	}
	const HdrPictureObservation& picture = message->observation;
	if (picture.cut && DebugLog::IsEnhancedLoggingEnabled())
	{
		const char* src = message->cutUsedFallback
			? (message->cutFallbackReason ? message->cutFallbackReason : "fallback")
			: "shared U7";
		DebugLog::Log(
			"newlldv SDR veto: cut grid=%.1f histogram=%.3f measure_us=%u source=%s",
			message->gridDifference, message->histogramDistance,
			message->measureUs, src);
	}
	const HdrInferenceUpdate update =
		s.hdrInference.OnPicture(picture, message->tickMs);
	switch (update.event)
	{
	case HdrInferenceEvent::ShotEvidence:
		DebugLog::Log(
			"newlldv SDR veto: SDR evidence in shot %u of %u (codes>=880 %.3f%%, p99.9=%u, measure_us=%u)",
			s.hdrInference.ShotsWithEvidence(), s.hdrInference.Options().shotsRequired,
			picture.fractionAt880 * 100.0, static_cast<unsigned>(picture.p999),
			message->measureUs);
		break;
	case HdrInferenceEvent::VetoArmed:
		DebugLog::Log(
			"newlldv SDR veto: armed after SDR evidence in %u shots (codes>=880 %.3f%%, p99.9=%u); returning to SDR at the next cut (or in %u s without one)",
			s.hdrInference.ShotsWithEvidence(), picture.fractionAt880 * 100.0,
			static_cast<unsigned>(picture.p999),
			s.hdrInference.Options().noCutFallbackMs / 1000);
		// Bug hunt 3 (C2): from now on the capture thread switches on the cut frame.
		RefreshHdrVetoGate();
		break;
	case HdrInferenceEvent::VetoAtCut:
	case HdrInferenceEvent::VetoWithoutCut:
		ApplyHdrInferenceVetoEvent(static_cast<int>(update.event), update.effectiveChanged, "picture");
		break;
	default:
		if (message->switchedAtCut)
		{
			// The capture thread switched but the tracker did not flip (it can
			// only disagree if the veto was disarmed meanwhile): resynchronise.
			DebugLog::Log("newlldv SDR veto: capture-side switch not confirmed; renderer state rebuilt");
			BuildPushVideoState();
		}
		break;
	}
	return 0;
}

namespace
{
	// Capture thread -> UI thread: the DV tunnel hand-off probe's decision.
	struct DvTunnelHandoffMessage
	{
		uint64_t generation = 0;
		DolbyVisionTunnelHandoffEvent event = DolbyVisionTunnelHandoffEvent::None;
		uint64_t counter = 0;
		uint64_t windowPictures = 0;
		std::string reason;
		std::string content;
	};
}

bool CVideoProcessorDlg::ProbeDvTunnelHandoffTakeBack(const VideoStateComPtr& state,
	const VideoFrame& frame, uint64_t generation)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// WARNING: capture thread. DolbyVisionTunnelHandoff.h: a CRC check of the
	// first packet and two sparse grids per picture (well under a millisecond
	// at 2160p), after the renderer has the frame.
	if (!state || !state->valid || !state->displayMode || !frame.GetData())
		return false;
	if (!s.dvTunnelHandoffCaptureActive || generation != s.dvTunnelHandoffCaptureGeneration)
	{
		// A new signal: the UI pushes its state through the ordinary path.
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		DolbyVisionTunnelHandoffSignal signal;
		signal.colorspace = state->colorspace;
		signal.hdrInfoFrame = state->hdrData != nullptr;
		signal.vsif = state->dolbyVisionVsif;
		signal.frameRate = state->displayMode->RefreshRateHz();
		s.dvTunnelHandoffCaptureProbe.Reset(signal);
		s.dvTunnelHandoffCaptureGeneration = generation;
		s.dvTunnelHandoffCaptureActive = true;
	}
	VpvDolbyVisionTunnelFormatter::RasterView raster;
	raster.data = frame.GetData();
	raster.width = static_cast<uint32_t>(state->displayMode->FrameWidth());
	raster.height = static_cast<uint32_t>(state->displayMode->FrameHeight());
	raster.stride = state->BytesPerRow();
	raster.encoding = state->videoFrameEncoding;
	const DolbyVisionTunnelHandoffEvent event =
		s.dvTunnelHandoffCaptureProbe.OnFrame(raster, frame.GetCounter());
	if (event == DolbyVisionTunnelHandoffEvent::None)
		return false;
	if (event == DolbyVisionTunnelHandoffEvent::TakeBack)
		s.dvTunnelTakeBackPending.store(true, std::memory_order_release);
	std::unique_ptr<DvTunnelHandoffMessage> message(new DvTunnelHandoffMessage());
	message->generation = generation;
	message->event = event;
	message->counter = frame.GetCounter();
	message->windowPictures = s.dvTunnelHandoffCaptureProbe.WindowPictures();
	message->reason = s.dvTunnelHandoffCaptureProbe.Reason();
	message->content = ToString(s.dvTunnelHandoffCaptureProbe.LastContent());
	if (PostMessage(WM_MESSAGE_DV_TUNNEL_HANDOFF,
		reinterpret_cast<WPARAM>(message.get()), 0))
		message.release();
	else
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
	return event == DolbyVisionTunnelHandoffEvent::TakeBack;
}

LRESULT CVideoProcessorDlg::OnMessageDvTunnelHandoff(WPARAM wParam, LPARAM)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	std::unique_ptr<DvTunnelHandoffMessage> message(
		reinterpret_cast<DvTunnelHandoffMessage*>(wParam));
	// A take-back holds frames back on the capture thread until a renderer
	// with the tunnel state takes them (a restarted renderer, or this one if
	// it accepts the state in place). A take-back that changes nothing here
	// releases them at once.
	const bool takeBack = message && message->event == DolbyVisionTunnelHandoffEvent::TakeBack;
	if (!message || !DvTunnelHandoffActive() ||
		message->generation != m_dvTunnelHandoffGeneration.load(std::memory_order_acquire))
	{
		if (takeBack)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		return 0;
	}
	const bool handOff = message->event == DolbyVisionTunnelHandoffEvent::HandOff;
	if (handOff == DvTunnelHandedOff())
	{
		if (takeBack)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		return 0;
	}
	s.dvTunnelHandedOff = handOff;
	s.dvTunnelHandedOffGeneration = message->generation;
	s.dvTunnelHandoffReason = message->reason + " (content " + message->content + ")";
	DebugLog::Log(handOff ?
		"Dolby Vision RGB tunnel hand-off: picture %llu: %s; no tunnel evidence for %llu pictures; the normal path takes the signal (newlldv may infer PQ)" :
		"Dolby Vision RGB tunnel hand-off: picture %llu: %s; the tunnel takes the signal back (%llu-picture window)",
		static_cast<unsigned long long>(message->counter), s.dvTunnelHandoffReason.c_str(),
		static_cast<unsigned long long>(message->windowPictures));
	RefreshNewLldvCandidateEvent(nullptr);
	const bool rendererAcceptedState = BuildPushVideoState();
	if (m_videoRenderer && m_rendererState == RendererState::RENDERSTATE_RENDERING &&
		(!m_videoRenderer->SupportsDynamicVideoState() || !rendererAcceptedState))
	{
		DebugLog::Log("Dolby Vision RGB tunnel hand-off: renderer cannot change the tunnel path in place; restarting renderer");
		m_wantToRestartRenderer = true;
	}
	else if (takeBack)
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
	UpdateState();
	return 0;
}

void CVideoProcessorDlg::ApplyHdrInferenceVetoEvent(int eventCode, bool effectiveChanged,
	const char* source)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	DebugLog::Log(
		"newlldv SDR veto: returning epoch %llu to SDR %s (source=%s); it stays SDR until the signal changes",
		static_cast<unsigned long long>(s.hdrInference.Epoch()),
		eventCode == static_cast<int>(HdrInferenceEvent::VetoAtCut) ? "at a cut" :
			"without a cut (none within the fallback interval; switched in place, no crossfade)",
		source);
	m_newLldvCandidateConfirmed = s.hdrInference.IsInferredPq();
	m_newLldvCandidateActive = s.hdrInference.IsCandidate();
	UpdateHdrVetoMeasurement();
	if (!effectiveChanged)
		return;
	KillTimer(LLDV_CHANGE_RESTART_TIMER_ID);
	m_lldvChangeRestartDelaySeconds = -1;
	m_lldvRestartPending = false;
	const bool rendererAcceptedState = BuildPushVideoState();
	if (m_videoRenderer && m_rendererState == RendererState::RENDERSTATE_RENDERING &&
		(!m_videoRenderer->SupportsDynamicVideoState() || !rendererAcceptedState))
	{
		DebugLog::Log(
			"newlldv SDR veto: renderer cannot take PQ -> SDR in place; restarting renderer");
		m_wantToRestartRenderer = true;
		UpdateState();
	}
}

void CVideoProcessorDlg::LogLldvDecisionAndRecordNote(
	bool isLldv,
	bool isLegacyLldv,
	bool hasVertex2Hdr,
	bool hasRawHdr,
	bool tunnelSwitchOn,
	const std::string& rawEotf,
	const std::string& rawColorspace)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	std::string lldvDecisionReason;
	if (!m_captureDeviceVideoState->valid)
	{
		lldvDecisionReason = "rejected: capture state is invalid";
	}
	else if (m_useNewLldvHeuristic)
	{
		if (isLldv)
			lldvDecisionReason = s.hdrInference.Options().originalHeuristic ?
				"new-match (original): stabilized BT.2020 / SDR / no HDR InfoFrame, both modes Follow input (LLDV)" :
				"new-match: stabilized BT.2020 / 10-12-bit / no HDR InfoFrame (LLDV or HDR10)";
		else if (s.hdrInference.State() == HdrInferenceState::Waiting)
			lldvDecisionReason = "new-candidate-waiting: stabilization not complete";
		else if (s.hdrInference.State() == HdrInferenceState::VetoedSdr)
			lldvDecisionReason = "new-vetoed: picture statistics say SDR for this epoch";
		else
			lldvDecisionReason = std::string("rejected: ") +
				s.hdrInference.Reason();
	}
	else if (isLegacyLldv)
	{
		lldvDecisionReason = hasVertex2Hdr
			? "classic-match: Vertex2 custom HDR signature"
			: "classic-match: BT.2020 + PQ without static HDR metadata";
	}
	else if (m_captureDeviceVideoState->colorspace != ColorSpace::BT_2020)
	{
		lldvDecisionReason = "rejected: colorspace is not BT.2020";
	}
	else if (m_captureDeviceVideoState->eotf != EOTF::PQ)
	{
		lldvDecisionReason = "rejected: EOTF is not PQ";
	}
	else
	{
		lldvDecisionReason =
			"rejected: static HDR metadata is not the Vertex2 LLDV signature";
	}

	const std::string lldvDecisionDiagnostic =
		"LLDV decision: " + lldvDecisionReason +
		" raw_eotf=" + rawEotf +
		" raw_colorspace=" + rawColorspace +
		" raw_hdr=" + (hasRawHdr ? "1" : "0") +
		" newlldv=" + (m_useNewLldvHeuristic ? "1" : "0") +
		" hdr_modes_permit=" + (HdrModesPermitInference() ? "1" : "0") +
		" inference=" + ToString(s.hdrInference.State()) +
		" hdr_inference=" + (s.hdrInference.Options().originalHeuristic ? "original" : "vp") +
		(s.hdrInferenceProblem.empty() ? std::string() : " hdr_inference_problem=" + s.hdrInferenceProblem);
	// A veto preview (BuildHdrVetoSdrState) logs and records nothing.
	if (!m_hdrVetoPreviewing)
	{
		RawCaptureRecorder::Instance().SetProcessingNote(lldvDecisionDiagnostic +
			" dolby_vision_tunnel_switch=" + (tunnelSwitchOn ? "1" : "0"));
		if (lldvDecisionDiagnostic != m_lastLldvDecisionDiagnostic)
		{
			DebugLog::Log("%s", lldvDecisionDiagnostic.c_str());
			m_lastLldvDecisionDiagnostic = lldvDecisionDiagnostic;
		}
		if (!isLldv && m_lldvDiagnosticWasApplied)
		{
			DebugLog::Log("LLDV ended: reason=%s raw_eotf=%s raw_colorspace=%s",
				lldvDecisionReason.c_str(), rawEotf.c_str(), rawColorspace.c_str());
		}
		m_lldvDiagnosticWasApplied = isLldv;
	}
}

void CVideoProcessorDlg::ApplyLldvStaticMetadataToState(HDRData& hdrData)
{
	const RendererProfileConfig::LldvMetadata lldvDefaults =
		RendererProfileConfig::DefaultLldvMetadata(m_useNewLldvHeuristic);
	// Resolve against the runtime snapshot used for this effective state.
	// The cached members are retained for change detection/restart
	// scheduling, but renderer lifecycle publication can replace the
	// profile snapshot before another capture notification arrives. Reading
	// the authoritative snapshot here prevents a newly saved singleton
	// [lldv] section from falling back to the legacy hard-coded values.
	const auto activeProfileSnapshot = m_profileRuntime.GetSnapshot();
	const auto* activeLldv = activeProfileSnapshot ?
		&activeProfileSnapshot->lldv : nullptr;
	const double profileMaxCll =
		activeLldv && activeLldv->hasMaxCll ? activeLldv->maxCll : -1.0;
	const double profileMaxFall =
		activeLldv && activeLldv->hasMaxFall ? activeLldv->maxFall : -1.0;
	const double profileMasteringMin =
		activeLldv && activeLldv->hasMasteringMinLuminance ?
			activeLldv->masteringMinLuminance : -1.0;
	const double profileMasteringMax =
		activeLldv && activeLldv->hasMasteringMaxLuminance ?
			activeLldv->masteringMaxLuminance : -1.0;
	// LldvStaticMetadata.h (2026-10-17: moved unchanged so the
	// incoming-HDR-mode tests check the same resolution).
	LldvCommandLineMetadata lldvCommandLine;
	lldvCommandLine.maxCll = m_lldvMaxCllOverride;
	lldvCommandLine.maxFall = m_lldvMaxFallOverride;
	lldvCommandLine.masteringMinLuminance = m_lldvMasteringMinLuminanceOverride;
	lldvCommandLine.masteringMaxLuminance = m_lldvMasteringMaxLuminanceOverride;
	const RendererProfileConfig::LldvMetadata lldvEffective =
		ResolveLldvStaticMetadata(activeLldv, m_useNewLldvHeuristic, lldvCommandLine);
	hdrData.maxCll = lldvEffective.maxCll;
	hdrData.maxFall = lldvEffective.maxFall;
	hdrData.masteringDisplayMinLuminance = lldvEffective.masteringMinLuminance;
	hdrData.masteringDisplayMaxLuminance = lldvEffective.masteringMaxLuminance;
	DebugLog::Log(
		"LLDV effective metadata: profile=%s command_line=%g/%g/%g/%g profile_values=%g/%g/%g/%g defaults=%g/%g/%g/%g effective=%g/%g/%g/%g",
		!activeLldv || activeLldv->profile.empty() ? "(none)" :
			activeLldv->profile.c_str(),
		m_lldvMaxCllOverride, m_lldvMaxFallOverride,
		m_lldvMasteringMinLuminanceOverride,
		m_lldvMasteringMaxLuminanceOverride,
		profileMaxCll, profileMaxFall, profileMasteringMin,
		profileMasteringMax, lldvDefaults.maxCll,
		lldvDefaults.maxFall, lldvDefaults.masteringMinLuminance,
		lldvDefaults.masteringMaxLuminance,
		hdrData.maxCll, hdrData.maxFall,
		hdrData.masteringDisplayMinLuminance,
		hdrData.masteringDisplayMaxLuminance);
}

void CVideoProcessorDlg::EvaluateAndApplyDolbyVisionTunnel(
	VideoState& videoState,
	bool tunnelSwitchOn,
	bool isLibplacebo)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// DolbyVisionTunnelGate.h (2026-10-17: the same predicate, shared with the
	// DV loopback harness and the HDR-mode tests).
	DolbyVisionTunnelGateInput tunnelGate;
	tunnelGate.tunnelSwitch = tunnelSwitchOn;
	tunnelGate.libplaceboRenderer = isLibplacebo;
	tunnelGate.captureStateValid = m_captureDeviceVideoState->valid;
	tunnelGate.encoding = m_captureDeviceVideoState->videoFrameEncoding;
	tunnelGate.eotf = m_captureDeviceVideoState->eotf;
	tunnelGate.bytesPreserved = m_captureDeviceVideoState->rgbTunnelBytesPreserved;
	tunnelGate.handedOff = DvTunnelHandedOff();   // DV input fixes 2026-10-18
	// (c) rehearsal 2026-10-31: Bill's gate (raw RGB8 layouts) AND VP-V's DV hand-off veto.
	videoState.dolbyVisionTunnel = DolbyVisionTunnelCanEnable(
		tunnelSwitchOn, isLibplacebo, *m_captureDeviceVideoState) && !tunnelGate.handedOff;
	// The capture thread probes the pictures while the gate would take them.
	// When probing stops (switch, profile, renderer or an invalid state), a
	// hand-off ends with it, and a new generation makes the capture thread's
	// probe start again from "not handed off" when probing resumes.
	// A veto preview (BuildHdrVetoSdrState, bug hunt 3 C2) leaves the hand-off probe alone.
	const bool probeHandoff = DvTunnelHandoffActive() &&
		DolbyVisionTunnelGateWouldOpen(tunnelGate);
	if (!m_hdrVetoPreviewing)
	{
		if (!probeHandoff && m_dvTunnelHandoffProbe.load(std::memory_order_acquire))
		{
			s.dvTunnelHandedOff = false;
			m_dvTunnelHandoffGeneration.fetch_add(1, std::memory_order_acq_rel);
		}
		m_dvTunnelHandoffProbe.store(probeHandoff, std::memory_order_release);
		if (tunnelGate.handedOff && DolbyVisionTunnelGateWouldOpen(tunnelGate))
			DebugLog::Log("Dolby Vision RGB tunnel: signal handed to the normal path (not a tunnel; dv_tunnel_handoff): %s",
				s.dvTunnelHandoffReason.c_str());
	}
	if (videoState.dolbyVisionTunnel)
	{
		// DolbyVisionTunnelSourceState.h (VP-V extraction of the same source-state rule Bill
		// has inline; shared with the renderer capture harness).
		ApplyDolbyVisionTunnelSourceState(videoState);
		DebugLog::Log("Dolby Vision RGB tunnel: effective source %s/12-bit 4:2:2 PQ BT.2020",
			CStringA(ToString(videoState.videoFrameEncoding)).GetString());
	}
	else if (tunnelSwitchOn && !tunnelGate.handedOff)
		DebugLog::Log("Dolby Vision RGB tunnel: requires VP Renderer and byte-preserving ARGB/BGRA/R210 SDR capture (bytes_preserved=%d)",
			m_captureDeviceVideoState->rgbTunnelBytesPreserved ? 1 : 0);
}

void CVideoProcessorDlg::UpdateHdrInferredTransitionState(
	bool inferred,
	const std::string& rawEotf,
	const std::string& rawColorspace)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (inferred == s.hdrInferredApplied)
		return;
	const HDRData* inferredHdr = m_builtVideoState->hdrData.get();
	if (inferred)
	{
		DebugLog::Log(
			"HDR10 inferred (no HDR flag from source; newlldv): raw=%s/%s effective=PQ/%s epoch=%llu metadata MaxCLL=%g MaxFALL=%g mastering=%g..%g sdr_veto=%s",
			rawColorspace.c_str(), rawEotf.c_str(),
			CStringA(ToString(m_builtVideoState->colorspace)).GetString(),
			static_cast<unsigned long long>(s.hdrInference.Epoch()),
			inferredHdr ? inferredHdr->maxCll : -1.0,
			inferredHdr ? inferredHdr->maxFall : -1.0,
			inferredHdr ? inferredHdr->masteringDisplayMinLuminance : -1.0,
			inferredHdr ? inferredHdr->masteringDisplayMaxLuminance : -1.0,
			s.hdrInferenceSdrVeto ? "on" : "off");
	}
	else
	{
		DebugLog::Log(
			"HDR10 inference ended (newlldv): state=%s reason=%s raw=%s/%s",
			ToString(s.hdrInference.State()), s.hdrInference.Reason(),
			rawColorspace.c_str(), rawEotf.c_str());
	}
	if (s.hdrInference.State() == HdrInferenceState::VetoedSdr || inferred)
	{
		ShowProfileOverlayItems({ { "hdr", "HDR",
			inferred ? (s.hdrInference.Options().originalHeuristic ? "PQ inferred (no HDR flag; original heuristic)" : "PQ inferred (no HDR flag)") :
				"SDR (picture veto; no HDR flag)",
			ProfileChangeOverlay::Item::Indicator::None } },
			false, "hdr-inference");
	}
	s.hdrInferredApplied = inferred;
}
