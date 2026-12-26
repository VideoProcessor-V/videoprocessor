// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// HDR inference, SDR picture veto, and Dolby Vision tunnel hand-off helpers
// in namespace VpvGui (zero out-of-line Bill methods).
// Respects Bill v2.0.11-beta VideoState::exactSignal and Original pathway:
// whenever exactSignal == true or Original pathway is active, LLDV inference,
// SDR veto, and DV tunnel hand-off are skipped so Bill's signal is untouched.
#include "pch.h"

#include "VpvGuiController.h"

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelGate.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelHandoff.h>
#include <DolbyVisionTunnelInput.h>
#include <VP-V/core/lib/DolbyVisionTunnelSourceState.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/HdrInferenceSignalBuilder.h>
#include <VP-V/modules/input/signal/HdrVetoCaptureGate.h>
#include <VP-V/core/lib/LldvStaticMetadata.h>
#include <VP-V/modules/control/diagnostics/RawCaptureRecorder.h>
#include <VP-V/abi/VpvHdrVetoSceneInterface.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/input/signal/VpvVideoStateMeta.h>
#include <VP-V/gui/HostFallbacks.h>

#include <chrono>
#include <memory>
#include <string>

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

namespace VpvGui
{
bool HdrModesPermitInference(const VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx)
{
	return HdrInferenceChoice::ModesPermit(
		s.hdrInference.Options().originalHeuristic,
		ctx.lldvModesSelected,
		HdrSettingsPermitInference(ctx.hdrColorspaceRec709, ctx.containerOverride));
}

int RefreshNewLldvCandidateEvent(VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx,
	bool* effectiveChangedOut)
{
	const VideoState* state = ctx.captureState;
	const bool exactSignal = state != nullptr && state->exactSignal;
	const bool originalPath = ctx.originalPathway || s.dvTunnelOriginalPathway.load(std::memory_order_acquire);

	const bool enableDolbyVisionTunnel = ctx.profileDolbyVisionTunnelOverride >= 0
		? ctx.profileDolbyVisionTunnelOverride != 0
		: ctx.enableDolbyVisionTunnel;
	DolbyVisionTunnelGateInput tunnelGate;
	tunnelGate.tunnelSwitch = enableDolbyVisionTunnel;
	tunnelGate.profileForcesTunnel = ctx.profileDolbyVisionTunnelOverride == 1;
	tunnelGate.libplaceboRenderer = ctx.isLibplaceboRenderer;
	tunnelGate.handedOff = DvTunnelHandedOff(s);
	tunnelGate.declineYCbCr = DvTunnelHandoffActive(s);

	// Catch #3c: when Bill's VideoState::exactSignal is true or Original pathway
	// is active, skip VP-V LLDV inference so exact test-pattern signals and
	// Bill's native Original path are never overridden.
	const bool allowVpInference =
		ctx.useNewLldvHeuristic && !exactSignal && !originalPath;
	const HdrInferenceSignal signal = BuildHdrInferenceSignalFromState(
		state, allowVpInference, ctx.captureInputBitDepth, tunnelGate,
		state && state->valid ? !HdrModesPermitInference(s, ctx) : false);

	const HdrInferenceUpdate update =
		s.hdrInference.OnSignal(signal, GetTickCount64());
	switch (update.event)
	{
	case HdrInferenceEvent::CandidateSeen:
		if (s.hdrInference.Options().originalHeuristic)
		{
			DebugLog::Log(
				"newlldv (original): BT.2020 / SDR / no HDR InfoFrame candidate seen; waiting %ums before treating it as PQ",
				s.hdrInference.Options().confirmMs);
		}
		else
		{
			DebugLog::Log(
				"newlldv: BT.2020 / %d-bit / no HDR InfoFrame candidate seen (epoch %llu); waiting %ums before treating it as PQ",
				signal.bitDepth,
				static_cast<unsigned long long>(s.hdrInference.Epoch()),
				s.hdrInference.Options().confirmMs);
		}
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
	if (ctx.useNewLldvHeuristic && exactSignal)
	{
		const std::string eligibility = "the source states its signal exactly";
		if (eligibility != s.lastHdrInferenceEligibilityLog)
		{
			DebugLog::Log("newlldv: not inferring HDR: %s", eligibility.c_str());
			s.lastHdrInferenceEligibilityLog = eligibility;
		}
	}
	else if (signal.enabled && !s.hdrInference.IsCandidate())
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
	s.newLldvCandidateActive = s.hdrInference.IsCandidate();
	s.newLldvCandidateConfirmed = s.hdrInference.IsInferredPq();
	UpdateHdrVetoMeasurement(s, ctx);
	if (effectiveChangedOut)
		*effectiveChangedOut = update.effectiveChanged;
	return static_cast<int>(update.event);
}

bool RefreshNewLldvCandidateInferred(VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx)
{
	return RefreshNewLldvCandidateEvent(s, ctx, nullptr) ==
		static_cast<int>(HdrInferenceEvent::Inferred);
}

bool PollHdrInferenceCandidateOnTimer(VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx,
	const HdrVetoUiCallbacks& callbacks)
{
	bool effectiveChanged = false;
	const int eventCode = RefreshNewLldvCandidateEvent(s, ctx, &effectiveChanged);
	if (eventCode == static_cast<int>(HdrInferenceEvent::VetoWithoutCut))
	{
		ApplyHdrInferenceVetoEvent(s, eventCode, effectiveChanged, "timer", ctx, callbacks);
		return false;
	}
	const bool inferredNow = IsNewlyInferredPqEvent(
		static_cast<HdrInferenceEvent>(eventCode), effectiveChanged, s.hdrInference.IsInferredPq());
	return inferredNow && HdrModesPermitInference(s, ctx);
}

const TCHAR* InferredEotfDisplayText(const VpvGuiInternal::DialogState& s)
{
	if (s.hdrInference.Options().originalHeuristic)
	{
		return s.hdrInferenceProblem.empty()
			? _T("PQ (inferred, original)")
			: _T("PQ (inferred, original; hdr_inference invalid)");
	}
	return s.hdrInferenceProblem.empty()
		? _T("PQ (inferred)")
		: _T("PQ (inferred; hdr_inference invalid)");
}

void UpdateHdrVetoMeasurement(VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx)
{
	const bool exactSignal = ctx.captureState != nullptr && ctx.captureState->exactSignal;
	const bool originalPath = ctx.originalPathway || s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	const bool measure = !exactSignal && !originalPath &&
		s.hdrInference.WantsPictureStatistics() &&
		!ProfileTunnelClaimsSignal(s, ctx.profileDolbyVisionTunnelOverride, ctx.captureState) &&
		HdrModesPermitInference(s, ctx);
	// U7 demand-driven (owner 2026-12-05 10:18): while the veto measures on the VP-V pathway it raises the renderer's store so its
	// shot boundaries read U7. Route across the renderer DLL ABI seam (IVpvHdrVetoScene) so the raise hits the DLL's SkeletonModule
	// rather than the EXE's separate static-lib copy.
	const std::shared_ptr<IVideoRenderer> prevDemandRenderer = s.hdrVetoDemandRenderer.lock();
	IVideoRenderer* const liveRenderer = ctx.liveRenderer.get();
	if (prevDemandRenderer && prevDemandRenderer.get() != liveRenderer)
		VpvCalls::SyncHdrVetoSceneDemand(prevDemandRenderer.get(), false);
	if (liveRenderer)
	{
		VpvCalls::SyncHdrVetoSceneDemand(liveRenderer, measure);
		s.hdrVetoDemandRenderer = measure ? ctx.liveRenderer : std::weak_ptr<IVideoRenderer>();
	}
	else
	{
		s.hdrVetoDemandRenderer.reset();
		const std::vector<const void*> storeOwners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
		HdrInference::SyncSceneDemand(storeOwners.size() == 1 ? storeOwners[0] : nullptr, measure);
	}
	const bool previous = s.hdrVetoMeasure.load(std::memory_order_acquire);
	if (!measure || !s.hdrInference.VetoArmed())
	{
		s.hdrVetoGate.Disarm();
		HostFallbacks::Sync(FallbackCatalog::HdrVetoCutLaw(false, 0, ""));
	}
	if (!measure)
	{
		HostFallbacks::Sync(FallbackCatalog::HdrVetoUnsupported(false, ""));
		HostFallbacks::Sync(FallbackCatalog::HdrVetoDiffuse(false, 0, 0));
	}
	if (measure == previous)
		return;
	if (measure)
		s.hdrVetoGeneration.fetch_add(1, std::memory_order_acq_rel);
	s.hdrVetoMeasure.store(measure, std::memory_order_release);
	DebugLog::Log("newlldv SDR veto: picture statistics %s (epoch %llu)",
		measure ? "started" : "stopped",
		static_cast<unsigned long long>(s.hdrInference.Epoch()));
}

VideoStateComPtr MeasureHdrVetoPicture(VpvGuiInternal::DialogState& s,
	HWND notifyHwnd,
	const VideoStateComPtr& state,
	const VideoFrame& frame,
	uint64_t generation,
	IVideoRenderer* renderer,
	bool beforeIngress)
{
	// Catch #3c: never run SDR veto on Original pathway or Bill exactSignal.
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire) || !state || !state->valid ||
		state->exactSignal || !state->displayMode || !frame.GetData())
		return nullptr;

	// WARNING: capture thread, only while the veto is measuring.
	const ULONGLONG now = GetTickCount64();
	if (!s.hdrVetoGate.WantsSample(generation, now))
		return nullptr;
	VideoStateComPtr switchState;

	const auto start = std::chrono::steady_clock::now();
	std::unique_ptr<HdrVetoPictureMessage> message(new HdrVetoPictureMessage());
	message->generation = generation;
	message->tickMs = now;
	message->encoding = state->videoFrameEncoding;
	VpvAnalysisFrameInput input;
	input.nativeData = reinterpret_cast<const uint8_t*>(frame.GetData());
	input.nativeBytes = static_cast<size_t>(state->BytesPerFrame());
	input.nativeRowBytes = static_cast<size_t>(state->BytesPerRow());
	// The frame stays valid for the duration of this callback.
	input.nativeOwner = std::shared_ptr<const void>(
		frame.GetData(), [](const void*) {});
	input.width = static_cast<int>(state->displayMode->FrameWidth());
	input.height = static_cast<int>(state->displayMode->FrameHeight());
	input.encoding = state->videoFrameEncoding;
	input.colorspace = state->colorspace;
	input.transferKey = static_cast<uint32_t>(state->eotf);
	input.vpLimitedDomain = true;
	input.sourceGeneration = generation;
	const VpvPreparedAnalysisFrame prepared = VpvPrepareAnalysisFrame(input);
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
		message->observation.diffuseWhite = stats.diffuseWhite;
		message->observation.diffuseNeeded = stats.diffuseNeeded;
		message->observation.diffuseBlocked = stats.diffuseBlocked;
		// BLOCKER-2: NEVER pass raw capture driver frame.GetCounter() as
		// renderer sourceSequence. Translate (counter, timestamp) to the
		// renderer-local sourceSequence recorded at Ingress inside the renderer DLL.
		// D2 #7: when beforeIngress is true (armed pre-render seam), this frame has not entered
		// Ingress yet, so ResolveCaptureSequence is guaranteed to miss — go straight to explicit
		// pre-Ingress local cut evaluation so the cut frame switches cleanly before render.
		// Otherwise (post-render), clamp the U7 query sequence to the renderer's latest sealed
		// scene sequence (<= rendererSequence) so we never burn futile misses against unsealed frames.
		HdrVetoCaptureGate::Observation observed;
		if (beforeIngress)
		{
			observed = s.hdrVetoGate.Observe(
				generation, stats, 0, nullptr, nullptr, 0,
				"armed before renderer ingress (u7 not yet sealed)");
		}
		else
		{
			Vpv::IVpvHdrVetoScene* const sceneAbi = Vpv::Query<Vpv::IVpvHdrVetoScene>(renderer);
			uint64_t rendererSequence = 0;
			if (sceneAbi)
			{
				sceneAbi->ResolveCaptureSequence(
					frame.GetCounter(),
					static_cast<int64_t>(frame.GetTimingTimestamp()),
					rendererSequence);
			}
			else if (!renderer)
			{
				VpSkeleton::SceneRecordReader::ResolveCaptureSequence(
					frame.GetCounter(),
					static_cast<int64_t>(frame.GetTimingTimestamp()),
					rendererSequence);
			}
			if (sceneAbi)
			{
				struct AbiSceneReaderCtx
				{
					Vpv::IVpvHdrVetoScene* abi = nullptr;
					uint64_t latestSealed = 0;
				};
				uint64_t storeDepth = 0;
				const uint64_t latestSealed = sceneAbi->LatestSealedSceneSequence(&storeDepth);
				uint64_t querySequence = 0;
				const char* unsealedWhy = nullptr;
				if (rendererSequence > 0)
				{
					if (latestSealed > 0)
						querySequence = latestSealed < rendererSequence ? latestSealed : rendererSequence;
					else
						unsealedWhy = "u7 scene not yet sealed";
				}
				AbiSceneReaderCtx readerCtx{ sceneAbi, latestSealed };
				const auto abiReader = [](void* rawCtx, uint64_t seq, bool& cutOut, const char** whyOut) -> bool
				{
					const auto* c = static_cast<const AbiSceneReaderCtx*>(rawCtx);
					if (!c || !c->abi)
					{
						if (whyOut) *whyOut = "no frame analysis store";
						return false;
					}
					if (c->latestSealed == 0 || seq > c->latestSealed)
					{
						if (whyOut) *whyOut = "u7 scene not sealed for frame";
						return false;
					}
					if (!c->abi->PeekSceneCut(seq, cutOut))
					{
						if (whyOut) *whyOut = "u7 scene not sealed for frame";
						return false;
					}
					return true;
				};
				observed = s.hdrVetoGate.Observe(
					generation, stats, querySequence, abiReader, &readerCtx, storeDepth, unsealedWhy);
			}
			else
			{
				observed = s.hdrVetoGate.Observe(generation, stats, rendererSequence);
			}
		}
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
	if (notifyHwnd && ::PostMessageW(notifyHwnd, kWmHdrInferencePicture,
		reinterpret_cast<WPARAM>(message.get()), 0))
	{
		message.release();
	}
	return switchState;
}

void RefreshHdrVetoGate(VpvGuiInternal::DialogState& s,
	const std::function<VideoStateComPtr()>& buildSdrState)
{
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire) ||
		!s.hdrVetoMeasure.load(std::memory_order_acquire) ||
		!s.hdrInference.VetoArmed() ||
		!s.hdrInference.IsInferredPq())
	{
		s.hdrVetoGate.Disarm();
		return;
	}
	VideoStateComPtr sdrState = buildSdrState ? buildSdrState() : nullptr;
	s.hdrVetoGate.Arm(
		s.hdrVetoGeneration.load(std::memory_order_acquire), sdrState);
}

LRESULT HandleHdrInferencePictureMessage(VpvGuiInternal::DialogState& s,
	WPARAM wParam,
	const HdrInferenceContext& ctx,
	const HdrVetoUiCallbacks& callbacks)
{
	std::unique_ptr<HdrVetoPictureMessage> message(
		reinterpret_cast<HdrVetoPictureMessage*>(wParam));
	const bool exactSignal = ctx.captureState != nullptr && ctx.captureState->exactSignal;
	const bool originalPath = ctx.originalPathway || s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	if (!message || exactSignal || originalPath ||
		message->generation != s.hdrVetoGeneration.load(std::memory_order_acquire) ||
		!s.hdrVetoMeasure.load(std::memory_order_acquire))
	{
		if (message && message->switchedAtCut && callbacks.buildPushVideoState)
			callbacks.buildPushVideoState();
		return 0;
	}
	// HI-1: the veto that cannot act is a visible fallback (raised while unsupported, released by a supported generation).
	const std::string encodingText = CStringA(ToString(message->encoding)).GetString();
	if (!message->supported)
	{
		HostFallbacks::Sync(FallbackCatalog::HdrVetoUnsupported(true, encodingText));
		if (s.hdrVetoUnsupportedLoggedGeneration != message->generation)
		{
			DebugLog::Log("newlldv SDR veto: picture statistics unavailable for capture format %s; the veto cannot act",
				encodingText.c_str());
			s.hdrVetoUnsupportedLoggedGeneration = message->generation;
		}
		return 0;
	}
	HostFallbacks::Sync(FallbackCatalog::HdrVetoUnsupported(false, encodingText));
	// HI-3: the local cut law used in the armed episode is shown (raised by a fallback frame, released when disarmed).
	const bool armedNow = s.hdrVetoGate.Armed(message->generation);
	const bool cutLawShown = armedNow && (message->cutUsedFallback || HostFallbacks::Registry().Engaged("input.hdr_veto_cut_law"));
	const char* const cutLawWhy = s.hdrVetoGate.LastFallbackReason();
	HostFallbacks::Sync(FallbackCatalog::HdrVetoCutLaw(cutLawShown, s.hdrVetoGate.FallbackCutCount(), cutLawWhy ? cutLawWhy : ""));
	const HdrPictureObservation& picture = message->observation;
	// HI-4: the diffuse-white check keeping the veto disarmed is shown (Ctrl+I / Fallbacks), released when not blocked.
	// Latch initial diffuseWhite code across contiguous blocked frames in the same generation so 1-code PQ p95 jitter
	// does not churn fallbacksSignature at 60 Hz.
	const unsigned curDiffuseWhite = static_cast<unsigned>(picture.diffuseWhite);
	const unsigned curDiffuseCut = static_cast<unsigned>(picture.diffuseNeeded);
	if (!picture.diffuseBlocked)
	{
		s.latchedDiffuseActive = false;
	}
	else if (!s.latchedDiffuseActive || s.latchedDiffuseGen != message->generation || s.latchedDiffuseCut != curDiffuseCut || picture.cut)
	{
		s.latchedDiffuseActive = true;
		s.latchedDiffuseGen = message->generation;
		s.latchedDiffuseWhite = curDiffuseWhite;
		s.latchedDiffuseCut = curDiffuseCut;
	}
	HostFallbacks::Sync(FallbackCatalog::HdrVetoDiffuse(picture.diffuseBlocked,
		s.latchedDiffuseWhite, curDiffuseCut));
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
			"newlldv SDR veto: SDR evidence in shot %u of %u (codes>=880 %.3f%%, p99.9=%u, diffuse white p95 %u (SDR needs >= %u), measure_us=%u)",
			s.hdrInference.ShotsWithEvidence(),
			s.hdrInference.Options().shotsRequired,
			picture.fractionAt880 * 100.0,
			static_cast<unsigned>(picture.p999),
			static_cast<unsigned>(picture.diffuseWhite),
			static_cast<unsigned>(picture.diffuseNeeded),
			message->measureUs);
		break;
	case HdrInferenceEvent::VetoArmed:
		DebugLog::Log(
			"newlldv SDR veto: armed after SDR evidence in %u shots (codes>=880 %.3f%%, p99.9=%u, diffuse white p95 %u (SDR needs >= %u)); "
			"returning to SDR at the next cut (or in %u s without one)",
			s.hdrInference.ShotsWithEvidence(),
			picture.fractionAt880 * 100.0,
			static_cast<unsigned>(picture.p999),
			static_cast<unsigned>(picture.diffuseWhite),
			static_cast<unsigned>(picture.diffuseNeeded),
			s.hdrInference.Options().noCutFallbackMs / 1000);
		RefreshHdrVetoGate(s, callbacks.buildHdrVetoSdrState);
		break;
	case HdrInferenceEvent::VetoAtCut:
	case HdrInferenceEvent::VetoWithoutCut:
		ApplyHdrInferenceVetoEvent(s, static_cast<int>(update.event),
			update.effectiveChanged, "picture", ctx, callbacks);
		break;
	case HdrInferenceEvent::NewEpoch:
		// F94: sustained HDR shots cleared VetoedSdr back to InferredPq; push live renderer state.
		if (update.effectiveChanged)
		{
			ApplyHdrInferenceVetoEvent(s, static_cast<int>(update.event),
				update.effectiveChanged, "picture", ctx, callbacks);
		}
		break;
	default:
		if (message->switchedAtCut)
		{
			DebugLog::Log(
				"newlldv SDR veto: capture-side switch not confirmed; renderer state rebuilt");
			if (callbacks.buildPushVideoState)
				callbacks.buildPushVideoState();
		}
		break;
	}
	return 0;
}

bool ProbeDvTunnelHandoffTakeBack(VpvGuiInternal::DialogState& s,
	HWND notifyHwnd,
	const VideoStateComPtr& state,
	const VideoFrame& frame,
	uint64_t generation)
{
	// Catch #3c: skip DV tunnel hand-off probing on Original or exactSignal.
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire) || !state || !state->valid ||
		state->exactSignal || !state->displayMode || !frame.GetData())
		return false;
	const uint64_t captureSignalKey = BuildDolbyVisionTunnelHandoffSignalKey(state.p);
	if (!s.dvTunnelHandoffCaptureActive ||
		generation != s.dvTunnelHandoffCaptureGeneration ||
		captureSignalKey != s.dvTunnelHandoffCaptureSignalKey)
	{
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		DolbyVisionTunnelHandoffSignal signal;
		signal.colorspace = state->colorspace;
		signal.hdrInfoFrame = state->hdrData != nullptr;
		signal.vsif = Vpv::VideoStateMeta::GetVsif(state.p);
		signal.frameRate = state->displayMode->RefreshRateHz();
		s.dvTunnelHandoffCaptureProbe.Reset(signal);
		s.dvTunnelHandoffCaptureGeneration = generation;
		s.dvTunnelHandoffCaptureSignalKey = captureSignalKey;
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
	if (notifyHwnd && ::PostMessageW(notifyHwnd, kWmDvTunnelHandoff,
		reinterpret_cast<WPARAM>(message.get()), 0))
	{
		message.release();
	}
	else
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
	return event == DolbyVisionTunnelHandoffEvent::TakeBack;
}

LRESULT HandleDvTunnelHandoffMessage(VpvGuiInternal::DialogState& s,
	WPARAM wParam,
	const HdrInferenceContext& ctx,
	const HdrVetoUiCallbacks& callbacks)
{
	std::unique_ptr<DvTunnelHandoffMessage> message(
		reinterpret_cast<DvTunnelHandoffMessage*>(wParam));
	const bool takeBack =
		message && message->event == DolbyVisionTunnelHandoffEvent::TakeBack;
	const bool exactSignal = ctx.captureState != nullptr && ctx.captureState->exactSignal;
	const bool originalPath = ctx.originalPathway || s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	if (!message || exactSignal || originalPath || !DvTunnelHandoffActive(s) ||
		message->generation != s.dvTunnelHandoffGeneration.load(std::memory_order_acquire))
	{
		if (takeBack)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		return 0;
	}
	const bool handOff = message->event == DolbyVisionTunnelHandoffEvent::HandOff;
	if (handOff == DvTunnelHandedOff(s))
	{
		if (takeBack)
			s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
		return 0;
	}
	s.dvTunnelHandedOff = handOff;
	s.dvTunnelHandedOffGeneration = message->generation;
	s.dvTunnelHandoffReason = message->reason + " (content " + message->content + ")";
	DebugLog::Log(handOff
		? "Dolby Vision RGB tunnel hand-off: picture %llu: %s; no tunnel evidence for %llu pictures; the normal path takes the signal (newlldv may infer PQ)"
		: "Dolby Vision RGB tunnel hand-off: picture %llu: %s; the tunnel takes the signal back (%llu-picture window)",
		static_cast<unsigned long long>(message->counter),
		s.dvTunnelHandoffReason.c_str(),
		static_cast<unsigned long long>(message->windowPictures));
	RefreshNewLldvCandidateEvent(s, ctx, nullptr);
	const bool rendererAcceptedState =
		callbacks.buildPushVideoState ? callbacks.buildPushVideoState() : false;
	if (callbacks.renderer &&
		callbacks.rendererState == RendererState::RENDERSTATE_RENDERING &&
		(!callbacks.renderer->SupportsDynamicVideoState() || !rendererAcceptedState))
	{
		DebugLog::Log(
			"Dolby Vision RGB tunnel hand-off: renderer cannot change the tunnel path in place; restarting renderer");
		if (callbacks.requestRendererRestart)
			callbacks.requestRendererRestart();
	}
	else if (takeBack)
		s.dvTunnelTakeBackPending.store(false, std::memory_order_release);
	return 0;
}

void ApplyHdrInferenceVetoEvent(VpvGuiInternal::DialogState& s,
	int eventCode,
	bool effectiveChanged,
	const char* source,
	const HdrInferenceContext& ctx,
	const HdrVetoUiCallbacks& callbacks)
{
	const bool restoredPq = eventCode == static_cast<int>(HdrInferenceEvent::NewEpoch) &&
		s.hdrInference.IsInferredPq();
	if (restoredPq)
	{
		DebugLog::Log(
			"newlldv SDR veto: HDR evidence restored in epoch %llu (source=%s); returning to inferred PQ",
			static_cast<unsigned long long>(s.hdrInference.Epoch()),
			source ? source : "");
	}
	else
	{
		DebugLog::Log(
			"newlldv SDR veto: returning epoch %llu to SDR %s (source=%s); it stays SDR until sustained HDR evidence or signal change",
			static_cast<unsigned long long>(s.hdrInference.Epoch()),
			eventCode == static_cast<int>(HdrInferenceEvent::VetoAtCut)
				? "at a cut"
				: "without a cut (none within the fallback interval; switched in place, no crossfade)",
			source ? source : "");
	}
	s.newLldvCandidateConfirmed = s.hdrInference.IsInferredPq();
	s.newLldvCandidateActive = s.hdrInference.IsCandidate();
	UpdateHdrVetoMeasurement(s, ctx);
	const std::string rawEotf = ctx.captureState && ctx.captureState->valid
		? std::string(CStringA(ToString(ctx.captureState->eotf)).GetString())
		: std::string("unknown");
	const std::string rawColorspace = ctx.captureState && ctx.captureState->valid
		? std::string(CStringA(ToString(ctx.captureState->colorspace)).GetString())
		: std::string("unknown");
	UpdateHdrInferredTransitionState(
		s, nullptr, false, rawEotf, rawColorspace, callbacks.showOverlay);
	if (!effectiveChanged)
		return;
	if (callbacks.cancelLldvRestartTimer)
		callbacks.cancelLldvRestartTimer();
	const bool rendererAcceptedState =
		callbacks.buildPushVideoState ? callbacks.buildPushVideoState() : false;
	if (callbacks.renderer &&
		callbacks.rendererState == RendererState::RENDERSTATE_RENDERING &&
		(!callbacks.renderer->SupportsDynamicVideoState() || !rendererAcceptedState))
	{
		DebugLog::Log(
			"newlldv SDR veto: renderer cannot take %s in place; restarting renderer",
			restoredPq ? "SDR -> PQ" : "PQ -> SDR");
		if (callbacks.requestRendererRestart)
			callbacks.requestRendererRestart();
	}
}

void LogLldvDecisionAndRecordNote(VpvGuiInternal::DialogState& s,
	const HdrInferenceContext& ctx,
	bool isLldv,
	bool isLegacyLldv,
	bool hasVertex2Hdr,
	bool hasRawHdr,
	bool tunnelSwitchOn,
	const std::string& rawEotf,
	const std::string& rawColorspace)
{
	const VideoState* capture = ctx.captureState;
	std::string lldvDecisionReason;
	if (!capture || !capture->valid)
		lldvDecisionReason = "rejected: capture state is invalid";
	else if (capture->exactSignal)
		lldvDecisionReason = "rejected: the source states its signal exactly";
	else if (ctx.useNewLldvHeuristic)
	{
		if (isLldv)
		{
			lldvDecisionReason = s.hdrInference.Options().originalHeuristic
				? "new-match (original): stabilized BT.2020 / SDR / no HDR InfoFrame, both modes Follow input (LLDV)"
				: "new-match: stabilized BT.2020 / 10-12-bit / no HDR InfoFrame (LLDV or HDR10)";
		}
		else if (s.hdrInference.State() == HdrInferenceState::Waiting)
			lldvDecisionReason = "new-candidate-waiting: stabilization not complete";
		else if (s.hdrInference.State() == HdrInferenceState::VetoedSdr)
			lldvDecisionReason = "new-vetoed: picture statistics say SDR for this epoch";
		else
			lldvDecisionReason = std::string("rejected: ") + s.hdrInference.Reason();
	}
	else if (isLegacyLldv)
	{
		lldvDecisionReason = hasVertex2Hdr
			? "classic-match: Vertex2 custom HDR signature"
			: "classic-match: BT.2020 + PQ without static HDR metadata";
	}
	else if (capture->colorspace != ColorSpace::BT_2020)
		lldvDecisionReason = "rejected: colorspace is not BT.2020";
	else if (capture->eotf != EOTF::PQ)
		lldvDecisionReason = "rejected: EOTF is not PQ";
	else
		lldvDecisionReason = "rejected: static HDR metadata is not the Vertex2 LLDV signature";

	const std::string lldvDecisionDiagnostic =
		"LLDV decision: " + lldvDecisionReason +
		" raw_eotf=" + rawEotf +
		" raw_colorspace=" + rawColorspace +
		" raw_hdr=" + (hasRawHdr ? "1" : "0") +
		" newlldv=" + (ctx.useNewLldvHeuristic ? "1" : "0") +
		" hdr_modes_permit=" + (HdrModesPermitInference(s, ctx) ? "1" : "0") +
		" inference=" + ToString(s.hdrInference.State()) +
		" hdr_inference=" + (s.hdrInference.Options().originalHeuristic ? "original" : "vp") +
		(s.hdrInferenceProblem.empty()
			? std::string()
			: " hdr_inference_problem=" + s.hdrInferenceProblem);
	if (!s.hdrVetoPreviewing)
	{
		RawCaptureRecorder::Instance().SetProcessingNote(
			lldvDecisionDiagnostic +
			" dolby_vision_tunnel_switch=" + (tunnelSwitchOn ? "1" : "0"));
		if (lldvDecisionDiagnostic != s.lastLldvDecisionDiagnostic)
		{
			DebugLog::Log("%s", lldvDecisionDiagnostic.c_str());
			s.lastLldvDecisionDiagnostic = lldvDecisionDiagnostic;
		}
		if (!isLldv && s.lldvDiagnosticWasApplied)
		{
			DebugLog::Log("LLDV ended: reason=%s raw_eotf=%s raw_colorspace=%s",
				lldvDecisionReason.c_str(), rawEotf.c_str(), rawColorspace.c_str());
		}
		s.lldvDiagnosticWasApplied = isLldv;
	}
}

void ApplyLldvStaticMetadataToState(const LldvMetadataContext& ctx,
	HDRData& hdrData)
{
	const RendererProfileConfig::LldvMetadata lldvDefaults =
		RendererProfileConfig::DefaultLldvMetadata(ctx.useNewLldvHeuristic);
	const auto* activeLldv = ctx.profileSnapshot
		? &ctx.profileSnapshot->lldv
		: nullptr;
	const double profileMaxCll =
		activeLldv && activeLldv->hasMaxCll ? activeLldv->maxCll : -1.0;
	const double profileMaxFall =
		activeLldv && activeLldv->hasMaxFall ? activeLldv->maxFall : -1.0;
	const double profileMasteringMin =
		activeLldv && activeLldv->hasMasteringMinLuminance
			? activeLldv->masteringMinLuminance
			: -1.0;
	const double profileMasteringMax =
		activeLldv && activeLldv->hasMasteringMaxLuminance
			? activeLldv->masteringMaxLuminance
			: -1.0;
	LldvCommandLineMetadata lldvCommandLine;
	lldvCommandLine.maxCll = ctx.cliMaxCll;
	lldvCommandLine.maxFall = ctx.cliMaxFall;
	lldvCommandLine.masteringMinLuminance = ctx.cliMasteringMin;
	lldvCommandLine.masteringMaxLuminance = ctx.cliMasteringMax;
	const RendererProfileConfig::LldvMetadata lldvEffective =
		ResolveLldvStaticMetadata(activeLldv, ctx.useNewLldvHeuristic, lldvCommandLine);
	hdrData.maxCll = lldvEffective.maxCll;
	hdrData.maxFall = lldvEffective.maxFall;
	hdrData.masteringDisplayMinLuminance = lldvEffective.masteringMinLuminance;
	hdrData.masteringDisplayMaxLuminance = lldvEffective.masteringMaxLuminance;
	DebugLog::Log(
		"LLDV effective metadata: profile=%s command_line=%g/%g/%g/%g "
		"profile_values=%g/%g/%g/%g defaults=%g/%g/%g/%g effective=%g/%g/%g/%g",
		!activeLldv || activeLldv->profile.empty()
			? "(none)"
			: activeLldv->profile.c_str(),
		ctx.cliMaxCll, ctx.cliMaxFall,
		ctx.cliMasteringMin, ctx.cliMasteringMax,
		profileMaxCll, profileMaxFall, profileMasteringMin, profileMasteringMax,
		lldvDefaults.maxCll, lldvDefaults.maxFall,
		lldvDefaults.masteringMinLuminance, lldvDefaults.masteringMaxLuminance,
		hdrData.maxCll, hdrData.maxFall,
		hdrData.masteringDisplayMinLuminance,
		hdrData.masteringDisplayMaxLuminance);
}

void EvaluateAndApplyDolbyVisionTunnel(VpvGuiInternal::DialogState& s,
	const VideoState* captureState,
	VideoState& videoState,
	bool tunnelSwitchOn,
	bool isLibplacebo)
{
	// Catch #3c: Bill v2.0.11-beta exactSignal never enters Dolby Vision tunnel
	// or VP-V tunnel hand-off probing.
	if (!captureState || !captureState->valid || captureState->exactSignal)
	{
		videoState.dolbyVisionTunnel = false;
		if (!s.hdrVetoPreviewing)
		{
			if (s.dvTunnelHandoffProbe.load(std::memory_order_acquire) || s.dvTunnelHandedOff)
			{
				s.dvTunnelHandedOff = false;
				s.dvTunnelHandoffGeneration.fetch_add(1, std::memory_order_acq_rel);
			}
			s.dvTunnelHandoffSignalKey = 0;
			s.dvTunnelHandoffProbe.store(false, std::memory_order_release);
			s.lastDvTunnelDiagnostic.clear();
		}
		return;
	}

	// Catch #3c: Original pathway uses Bill's tunnel gate verbatim with zero
	// VP-V hand-off probing or override.
	if (s.dvTunnelOriginalPathway.load(std::memory_order_acquire))
	{
		videoState.dolbyVisionTunnel = DolbyVisionTunnelCanEnable(
			tunnelSwitchOn, isLibplacebo, *captureState);
		if (!s.hdrVetoPreviewing)
		{
			s.dvTunnelHandedOff = false;
			s.dvTunnelHandoffSignalKey = 0;
			s.dvTunnelHandoffProbe.store(false, std::memory_order_release);
			s.lastDvTunnelDiagnostic.clear();
		}
		return;
	}

	const uint64_t signalKey = BuildDolbyVisionTunnelHandoffSignalKey(captureState);
	const DolbyVisionVsif vsif = Vpv::VideoStateMeta::GetVsif(captureState);
	if (!s.hdrVetoPreviewing &&
		ShouldResetDolbyVisionTunnelHandoff(s.dvTunnelHandoffSignalKey, signalKey, vsif))
	{
		if (s.dvTunnelHandedOff ||
			(vsif != DolbyVisionVsif::TvLed && s.dvTunnelHandoffProbe.load(std::memory_order_acquire)))
		{
			s.dvTunnelHandedOff = false;
			s.dvTunnelHandoffGeneration.fetch_add(1, std::memory_order_acq_rel);
		}
	}
	if (!s.hdrVetoPreviewing)
		s.dvTunnelHandoffSignalKey = signalKey;

	DolbyVisionTunnelGateInput tunnelGate;
	tunnelGate.tunnelSwitch = tunnelSwitchOn;
	tunnelGate.libplaceboRenderer = isLibplacebo;
	tunnelGate.captureStateValid = captureState->valid;
	tunnelGate.encoding = captureState->videoFrameEncoding;
	tunnelGate.eotf = captureState->eotf;
	tunnelGate.bytesPreserved = captureState->rgbTunnelBytesPreserved;
	tunnelGate.handedOff = DvTunnelHandedOff(s);
	videoState.dolbyVisionTunnel = DolbyVisionTunnelCanEnable(
		tunnelSwitchOn, isLibplacebo, *captureState) && !tunnelGate.handedOff;
	const bool probeHandoff = (vsif != DolbyVisionVsif::TvLed) &&
		DvTunnelHandoffActive(s) &&
		DolbyVisionTunnelGateWouldOpen(tunnelGate);
	if (!s.hdrVetoPreviewing)
	{
		if (!probeHandoff && (s.dvTunnelHandoffProbe.load(std::memory_order_acquire) || s.dvTunnelHandedOff))
		{
			s.dvTunnelHandedOff = false;
			s.dvTunnelHandoffGeneration.fetch_add(1, std::memory_order_acq_rel);
		}
		if (!probeHandoff)
			s.dvTunnelHandoffSignalKey = 0;
		s.dvTunnelHandoffProbe.store(probeHandoff, std::memory_order_release);
	}
	std::string dvTunnelDiagnostic;
	if (videoState.dolbyVisionTunnel)
	{
		ApplyDolbyVisionTunnelSourceState(videoState);
		dvTunnelDiagnostic =
			std::string("Dolby Vision RGB tunnel: effective source ") +
			CStringA(ToString(videoState.videoFrameEncoding)).GetString() +
			"/12-bit 4:2:2 PQ BT.2020";
	}
	else if (tunnelGate.handedOff && DolbyVisionTunnelGateWouldOpen(tunnelGate))
	{
		dvTunnelDiagnostic =
			"Dolby Vision RGB tunnel: signal handed to the normal path (not a tunnel; dv_tunnel_handoff): " +
			s.dvTunnelHandoffReason;
	}
	else if (tunnelSwitchOn && !tunnelGate.handedOff)
	{
		dvTunnelDiagnostic =
			std::string("Dolby Vision RGB tunnel: requires VP Renderer and byte-preserving ARGB/BGRA/R210 SDR capture (bytes_preserved=") +
			(captureState->rgbTunnelBytesPreserved ? "1" : "0") + ")";
	}
	if (!s.hdrVetoPreviewing)
	{
		if (dvTunnelDiagnostic != s.lastDvTunnelDiagnostic)
		{
			if (!dvTunnelDiagnostic.empty())
				DebugLog::Log("%s", dvTunnelDiagnostic.c_str());
			s.lastDvTunnelDiagnostic = dvTunnelDiagnostic;
		}
	}
}

void UpdateHdrInferredTransitionState(VpvGuiInternal::DialogState& s,
	const VideoState* builtVideoState,
	bool inferred,
	const std::string& rawEotf,
	const std::string& rawColorspace,
	const std::function<void(const std::vector<ProfileChangeOverlay::Item>&,
		bool, const char*)>& showOverlay)
{
	if (inferred == s.hdrInferredApplied)
		return;
	const HDRData* inferredHdr =
		builtVideoState ? builtVideoState->hdrData.get() : nullptr;
	if (inferred)
	{
		DebugLog::Log(
			"HDR10 inferred (no HDR flag from source; newlldv): raw=%s/%s effective=PQ/%s epoch=%llu metadata MaxCLL=%g MaxFALL=%g mastering=%g..%g sdr_veto=%s",
			rawColorspace.c_str(), rawEotf.c_str(),
			builtVideoState
				? CStringA(ToString(builtVideoState->colorspace)).GetString()
				: "unknown",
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
	if ((s.hdrInference.State() == HdrInferenceState::VetoedSdr || inferred) &&
		showOverlay)
	{
		const char* label = inferred
			? (s.hdrInference.Options().originalHeuristic
				? "PQ inferred (no HDR flag; original heuristic)"
				: "PQ inferred (no HDR flag)")
			: "SDR (picture veto; no HDR flag)";
		showOverlay({ { "hdr", "HDR", label,
			ProfileChangeOverlay::Item::Indicator::None } },
			false, "hdr-inference");
	}
	s.hdrInferredApplied = inferred;
}
} // namespace VpvGui
