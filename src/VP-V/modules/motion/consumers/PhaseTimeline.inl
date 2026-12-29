// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P5b-4 (doc 59 section 2.1 items b, c, g): the phase picture, the per-vsync timeline helpers, the de-judder
// status line and the de-judder release. Out-of-line member definitions of the renderer's Impl, included ONCE by
// LibplaceboVideoRenderer.cpp right after the Impl struct. Moved VERBATIM; the Impl keeps one declaration each
// (same names, same default arguments). New: VpStageBFrame (item g: Stage B's no-refresh frames and the phase
// picture, one call at today's position in RenderLocked) and DrawVpPhasePicture (the draw piece inside the render
// callback; it stays IN PLACE as one call until P4 moves the hook block - module README open item).
// Render thread (RenderLocked, renderMutex held); ReleaseDejudder also from RetireOutput (stop path, renderMutex).
#pragma once

#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/consumers/TimelinePlanner.h>
#include <VP-V/modules/motion/estimation/DitherVectorSource.h>

bool VpvHostAccess::ImplFn::RunVpPhaseInterpolation(VpvHostAccess::ImplState& self)
{
	if (self.fastObjectsHost.Active())
	{
		const double dtSec = VpMotion::SanitizedFrameDtSec(self.dejudderSourceHz);
		self.fastObjectsHost.DrainReadyForFrame(
			&self.vpvSettings,
			self.d3d11 ? self.d3d11->device : nullptr,
			self.dejudderExtras.vpPhaseSeqA,
			dtSec);
	}
	FastObjects::FastObjectTrackSet foTracks;
	const FastObjects::FastObjectTrackSet* foPtr =
		(self.fastObjectsHost.Active() && self.fastObjectsHost.TrackSetForFrame(self.dejudderExtras.vpPhaseSeqA, foTracks))
		? &foTracks : nullptr;
	if (!self.d3d11 || !self.d3d11->gpu)
		return false;
	return Vpv::MotionHost::RunVpPhaseInterpolationHost(
		&self, self.frameInterpolator, self.log, self.d3d11->gpu, self.vpvSettings,
		self.vpPhaseA, self.vpPhaseB, self.vpPhaseMotion, self.vpPhaseT, self.vpPhasePlanes,
		self.vectorEngine, self.dejudderExtras, GetTickCount64(),
		[&self](const FallbackCatalog::Decision& d) {
			self.SyncFallback(d);
		},
		foPtr);
}

double VpvHostAccess::ImplState::TimelineDisplayHz() const
{
	return dejudderPolicy.timelineDisplayRateHold.Update(
		presentationTelemetry.Snapshot().measuredDisplayHz,
		renderLoadDisplayRefreshHz.load(std::memory_order_acquire),
		vpvSettings.timingContinuityFixes);
}

bool VpvHostAccess::ImplFn::VpTimelineWanted(const VpvHostAccess::ImplState& self)
{
	// A queue momentarily without B keeps the schedule (A is held, never waited for), so a
	// shallow queue does not restart the phases.
	const bool keep = self.dejudderPolicy.interpolationDecision.reason == InterpolationPolicy::Reason::NoNextFrame &&
		self.dejudderPolicy.vpTimeline.Initialized();
	if (self.vpGapFillStandalone && !self.lowLatencyQueueActive.load(std::memory_order_acquire))
		return true;
	return self.vpvSettings.interpolation != InterpolationPolicy::Mode::Off &&
		(self.interpolating || keep) &&
		!self.lowLatencyQueueActive.load(std::memory_order_acquire);
}

void VpvHostAccess::ImplState::PrepareVpPhasePicture(
	uint64_t sourceSequence,
	uint64_t nextSourceSequence,
	bool lossless422,
	bool fullRange)
{
	vpPhasePlanesValid = false;
	if (!interpolating || !(vpOutputPhase > 0.0) || !textures[0] || !textures[1])
		return;
	if (nextSourceSequence == 0 || dejudderNextUploadedSequence != nextSourceSequence || !dejudderNextTextures[0] ||
		!dejudderNextTextures[1])
	{
		++vpHeldPictures;   // no B: A, never waiting
		return;
	}
	Dejudder::Planes a;
	a.luma = textures[0];
	a.chroma = textures[1];
	a.chromaShiftX = 1;
	a.chromaShiftY = lossless422 ? 0 : 1;
	a.fullRange = fullRange;
	Dejudder::Planes b = a;
	b.luma = dejudderNextTextures[0];
	b.chroma = dejudderNextTextures[1];
	Interpolator::Motion motion;
	motion.softOcclusion = true;
	if (a.luma)
		Interpolator::ApplyActivePictureRect(motion, dejudderPicture.available, dejudderPicture.rasterWidth, dejudderPicture.rasterHeight,
			dejudderPicture.left, dejudderPicture.top, dejudderPicture.right, dejudderPicture.bottom, a.luma->params.w, a.luma->params.h);
	// B3 (i): after B's field was estimated ahead, A's (A, B) inputs are the snapshot.
	const bool snapshot = !DejudderLiveFieldFor(sourceSequence) && EntranceOnce() && EntranceOnceSnapshotFor(sourceSequence);
	// WIP DEBUG (near-black residual, 2026-10-24): VP_DEBUG_PHASE_NOVECTORS=1 forces the no-vector path.
	const bool forceNoVectors = debugPhaseNoVectors;   // C10: read once at construction
	const bool vectors = (DejudderLiveFieldFor(sourceSequence) || snapshot) && !forceNoVectors;
	// VPV-HOOK
	vectorEngine.MotionShadowCheck(pipelineSlots.Runs(PipelineSlots::Id::MotionVectorDelivery), sourceSequence, nextSourceSequence,
		DejudderLiveFieldFor(sourceSequence));
	// VPV-HOOK-END
	vpPhaseVectors = vectors;
	if (vectors)
	{
		// P5c: the P3 field view (R4 snapshot handle, else R0 live; the validity is decided above).
		if (snapshot)
		{
			const auto snapSet = vectorEstimate.Snapshot();
			motion.field = snapSet.Field();
			motion.frameTrust = snapSet.FrameTrust();
			motion.subField = snapSet.SubField();
		}
		else
		{
			const VpMotion::P3FieldSet liveSet = vectorEstimate.Live();
			motion.field = liveSet.field;
			motion.frameTrust = liveSet.frameTrust;
			motion.subField = liveSet.subField;
		}
		motion.minTrustedShare = vectorEstimate.MinTrustedShare();
		for (int slot = 0; slot < 2; ++slot)
			if (dejudderExtras.dejudderMaskSequence[slot] == nextSourceSequence && motionValidity.Current(dejudderExtras.dejudderMaskEpoch[slot]))
				motion.occlusionB = vectorEstimate.Occlusion(slot);
	}
	// WIP DEBUG (near-black residual, 2026-10-24; VP_DEBUG_PHASE_AB=1 only): are A's and B's raw
	// planes bit-identical when the source repeats a frame bit-exactly? Logs the differing luma
	// samples and the field's first vector for the first 40 pictures between frames.
	{
		static int debugCount = 0;
		if (debugCount < 40 && debugPhaseAb && a.luma && b.luma && a.luma->params.w == b.luma->params.w && a.luma->params.h == b.luma->params.h)
		{
			++debugCount;
			EnsureRebaseDispatch();
			if (d3d11 && d3d11->gpu)
				Vpv::MotionHost::LogDebugPhaseAb(d3d11->gpu, rebaseDispatch, a.luma, b.luma, motion.field, sourceSequence, nextSourceSequence, vpOutputPhase, vectors);
		}
	}
	// Bug hunt 3 F5: a standalone gap pair on an active de-judder at its strength.
	vpPhaseA = a;
	vpPhaseB = b;
	dejudderExtras.vpPhaseSeqA = sourceSequence;
	dejudderExtras.vpPhaseSeqB = nextSourceSequence;
	vpPhaseMotion = motion;
	if (vpGapFillStandalone && dejudderPolicy.vpGapPhaseScale < 1.0f && vpFillGapFrames >= 1)
	{
		// W23-IR-M3: multi-period standalone gap fill traverses whole missed periods at unit rate and applies
		// partial de-judder strength only to the sub-period fractional phase (eliminating end-of-gap snap).
		const double k = static_cast<double>(vpFillGapFrames) + 1.0;
		const double u = vpOutputPhase * k;
		const double whole = std::floor(u);
		const double frac = u - whole;
		vpPhaseT = static_cast<float>((whole + frac * static_cast<double>(dejudderPolicy.vpGapPhaseScale)) / k);
	}
	else
		vpPhaseT = static_cast<float>(vpOutputPhase) * (vpGapFillStandalone ? dejudderPolicy.vpGapPhaseScale : 1.0f);
	Vpv::MotionHost::PrepareDejudderCamera(dejudderPolicy.cameraBindings, this, sourceSequence, vpPhaseT);
	// B3: made in the draw from the processed planes (the same inputs).
	vpPhaseDeferred = EntranceOnce();
	if (!vpPhaseDeferred && !VpvImpl::RunVpPhaseInterpolation(*this))
		return;
	vpPhasePlanesValid = true;
	++vpPhasePictures;
	if (!vectors)
		++vpHeldPictures;
	static GeneralRate::LogInterval picturesLog = GeneralRate::LogInterval::ForFrames(2400);   // fixed-constant batch B7 2026-10-18: seconds, not frames
	if (picturesLog.DueOr(vpPhasePictures == 1))
		VpvImpl::LogVpTimeline(*this, "pictures");
}

bool VpvHostAccess::ImplFn::VpPhaseDrawn(const VpvHostAccess::ImplState& self, const pl_frame& image)
{
	return self.vpPhasePlanesValid && image.num_planes == 2 && image.planes[0].texture == self.textures[0] &&
		image.planes[1].texture == self.textures[1];
}

void VpvHostAccess::ImplFn::LogVpTimeline(VpvHostAccess::ImplState& self, const char* what)
{
	// M2 P5b-5: the format and arguments are VpMotion::VpTimelineLine's (TimelinePlanner.h, CPU-tested).
	VpMotion::VpTimelineCounters counters;
	counters.phasePictures = self.vpPhasePictures;
	counters.heldPictures = self.vpHeldPictures;
	counters.skippedFrames = self.vpSkippedFrames;
	counters.filmUpdates = self.dejudderPolicy.vpFilmUpdates;
	counters.gapPairs = self.vpGapPairs;
	DebugLog::Log("%s", VpMotion::VpTimelineLine(what, self.vpOutputPhase, counters, self.dejudderPolicy.vpTimeline).c_str());
}

void VpvHostAccess::ImplState::PublishDejudderStatus(bool force)
{
	const ULONGLONG now = GetTickCount64();
	if (!force && dejudderStatusTick != 0 && now - dejudderStatusTick < 500)
		return;
	dejudderStatusTick = now;
	Vpv::MotionHost::DejudderStatusHost h{ vpvSettings, dejudderExtras, dejudderAhead, vectorEngine, vectorDemand,
		dejudderPolicy.cameraBindings, dejudderReason, dejudderPolicy.interpolationDecision.reason,
		dejudderPolicy.interpolationDecision.ratio, interpolating, vpTimelineActive, dejudderExtrasAllowed,
		RenderAheadActive(), MotionVectorsRun(), vpPhasePictures, vpHeldPictures, vpSkippedFrames, vpGapPairs,
		dejudderPolicy.vpTimeline.Restarts(), renderAheadPresenter.frames, renderAheadPresenter.late,
		renderAheadPresenter.dropped, renderAheadPresenter.lead, renderAheadPresenter.gate.Level(),
		static_cast<uint32_t>(pulldownCadence), pulldownFilmHz, static_cast<unsigned long long>(pulldownSkipped),
		static_cast<uint64_t>(dejudderMaskUsedTick), static_cast<uint64_t>(now), dejudderMaskState, motionSourceLogged };
	std::string text = Vpv::MotionHost::FormatDejudderStatus(h);
	// W2-C8: where the sigma-delta's vectors came from (DitherVectorSource.h); the held entries age out here too.
	if (VpMotion::DitherVectors::Tracker* ditherVectors = VpMotion::DitherVectors::Registry::Find(this))
	{
		const std::string segment = ditherVectors->StatusSegment();
		if (!segment.empty())
			text += (text.empty() ? std::string() : std::string("; ")) + segment;
		for (const FallbackCatalog::Decision& decision : ditherVectors->Decisions(now))
			SyncFallback(decision);
	}
	std::lock_guard<std::mutex> guard(dejudderStatusMutex);
	if (repeatReuse.Active())
		text += (text.empty() ? std::string() : std::string("; ")) + repeatReuse.StatusLine();
	dejudderStatus = std::move(text);
}

void VpvHostAccess::ImplState::ReleaseDejudder()
{
	dejudderExtras.dejudderMaskSequence[0] = dejudderExtras.dejudderMaskSequence[1] = 0;
	frameInterpolator.reset();
	dejudder.reset();
	Vpv::MotionHost::ResetCameraBlend(this);
	vectorEstimate.motionLifecycle.OnReleased(this);   // W2-C1 C1-3 / Vector Engine Phase 1: release kUserMotionMatcher + state
	VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserInterpolator);    // W23-IR-H5
	VpMotion::SyncPolicyMotionWarpRelease(VpMotion::DecisionOutcome::ReleaseBranch,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });
	SyncFallback(FallbackCatalog::Released("product.interpolator"));
	SyncFallback(FallbackCatalog::Released("camera_model"));
	UpdateSceneCameraStatus(std::string());
	Vpv::MotionHost::SyncDejudderCameraSettings(dejudderPolicy.cameraBindings, this, true);
	dejudderLiveFieldFrom = 0;
	motionSegment.Retract(VpMotion::Direction::Forward);
	vectorEstimate.dejudderMotionSourceKey = -1;
	// 6d: the cache and the rendered warp hold textures (and a dispatch)
	// of this device (audit stage10-6d blocker 1).
	dejudderExtras.dejudderCache.Release();
	repeatReuse.Release();   // WP-24: its probe hook while the GPU exists; its fallback entry
	repeatReuseWindowRemaining = 0;
	repeatReuseLastSourceSeq = 0;
	repeatReuseWindowGeneration = 0;
	dejudderExtras.dejudderRenderedWarp.reset();
	dejudderExtras.dejudderVectorField.reset();
	// The next-frame vector field owns a texture of this device too (the sigma-delta's vectors on B's first
	// present): released with the device, never left for ~Impl (access violation after the GPU was gone).
	dejudderExtras.dejudderNextVectorField.reset();
	dejudderExtras.dejudderNextVectors = nullptr;
	dejudderExtras.dejudderNextVectorsSequence = 0;
	dejudderExtras.ditherNextGate.Clear();
	VpMotion::DitherVectors::Registry::Forget(this);   // W2-C8: the chain's counters and entries go with the device
	for (const FallbackCatalog::Decision& decision : VpMotion::DitherVectors::Tracker::Released())
		SyncFallback(decision);
	for (pl_tex& tex : dejudderNextTextures)
		if (tex && d3d11 && d3d11->gpu) pl_tex_destroy(d3d11->gpu, &tex);
	dejudderNextUploadedSequence = 0;
	dejudderNextUpload.Clear();
	dejudderAheadUpload.Clear();
	for (pl_tex& tex : dejudderAheadTextures)
		if (tex && d3d11 && d3d11->gpu) pl_tex_destroy(d3d11->gpu, &tex);
	if (dejudderRgbScratch && d3d11 && d3d11->gpu) pl_tex_destroy(d3d11->gpu, &dejudderRgbScratch);
	dejudderRgbLuma = nullptr;
	dejudderAhead.Reset();
	dejudderAheadPayload.reset();
	dejudderAheadPayloadSequence = 0;
	dejudderLayout.valid = false;
}

// Item g (RenderLocked, before the target is acquired): Stage B's frame that no refresh shows (true: RenderLocked
// returns true, as before) and the phase picture of this draw. phaseUploadable = !nativeRgbUpload && !rgbRawUpload,
// fullRange = image.repr.levels == PL_COLOR_LEVELS_FULL (evaluated by the caller; both pure).
// PHASE 1 (refs/107 s2.4 item 1; owner E3): the five Impl bodies of this file that a Bill call site reaches (VpStageBFrame,
// DrawVpPhasePicture, PlanVpOutputs, RegisterDejudderCacheFrame, NoteTimelinePlanned) return at once in the Original
// pathway (`// VPV-GATED`; the settings seam, CoreSegments.inl UpdatePipelineSlots, released the timeline and the phase
// picture when the pathway was entered), so each call site does nothing there whatever its own guard says.
bool VpvHostAccess::ImplState::VpStageBFrame(
	uint64_t sourceSequence,
	uint64_t nextSourceSequence,
	bool phaseUploadable,
	bool lossless422Upload,
	bool fullRange)
{
	if (pipelineSlots.OriginalPathway()) return false;
	vpPhasePlanesValid = false;
	if (vpTimelineActive)
	{
		// Stage B: no refresh in this frame's interval (the source is faster): noted for
		// the motion run (contiguity), but not uploaded (the last planes are reused), not
		// estimated and not presented (as smooth motion skips).
		if (vpSkipOutput)
		{
			// VP deband's hold carries over the frame (unless the motion was invalidated,
			// which already forgot it).
			debander.CarryHold(sourceSequence);
			// Hunt 2 (06-interp L4): a pulldown film update (the same film time) is shown with
			// the next film frame; counted apart from the frames a faster source skips.
			if (dejudderPolicy.vpSkipIsUpdate)
			{
				if (++dejudderPolicy.vpFilmUpdates == 1)
					VpvImpl::LogVpTimeline(*this, "first pulldown film update (shown with the next film frame)");
			}
			else if (++vpSkippedFrames == 1)
				VpvImpl::LogVpTimeline(*this, "first source frame skipped (the source is faster than the display)");
			return true;
		}
		// #1131 #1: re-sync the CFA-3B post-present slot against remaining Stage B draws
		// (vpPlannedDrawIndex < vpPlannedPhases.size()) before AfterPresent runs.
		NoteLaneAheadHost();
		if (phaseUploadable)
			PrepareVpPhasePicture(sourceSequence, nextSourceSequence, lossless422Upload,
				fullRange);
	}
	return false;
}

// The draw piece: inside RenderLocked's render callback (re-entered on an NLS hook retry), after the temporal
// renderer's own draws; the picture at this refresh's phase in place of A's planes (a composed picture keeps A:
// hold), or B3's processed picture. entranceOnceDone / bAlreadyA / bAsADone are the callback's (P4).
template<class AsADone>
bool VpvHostAccess::ImplState::DrawVpPhasePicture(
	const pl_frame& source,
	const pl_frame& image,
	pl_frame& frame,
	uint64_t sourceSequence,
	uint64_t nextSourceSequence,
	bool& entranceOnceDone,
	bool& bAlreadyA,
	const AsADone& bAsADone)
{
    if (pipelineSlots.OriginalPathway()) return false;
    bool phasePicture = vpPhasePlanesValid && source.num_planes == 2 &&
        source.planes[0].texture == textures[0] && source.planes[1].texture == textures[1];
    if (phasePicture && vpPhaseDeferred)
    {
        const OwnedEntrance* heldA = nullptr;
        entranceOnceDone = VpvImpl::EntranceOncePhasePicture(*this, source, sourceSequence, nextSourceSequence, &image, frame, &heldA);
        const bool interpFailed = dejudderExtras.entranceOnceInterpFailed;
        bAlreadyA = bAsADone();
        // W23-IR-H4 / W23-REG-H3: if EntranceOncePhasePicture failed inside frameInterpolator->Run (explicit out-param,
        // not a decline for crossfade / identity / !pb), do not dispatch frameInterpolator->Run a second time on the same
        // draw; hold processed A or raw A cleanly.
        if (!entranceOnceDone && (bAlreadyA || interpFailed) && heldA && !(rebaseFade < 1.0 && !temporalRenderer.Active()))
        {
            frame = EntranceSegment::OwnedFrame(*heldA, source);   // the processed A, held (no stage runs)
            entranceOnceDone = true;
        }
        else if (!entranceOnceDone && !interpFailed && !VpvImpl::RunVpPhaseInterpolation(*this))
            phasePicture = false;   // A (never waiting)
        else if (interpFailed)
            phasePicture = false;
    }
    if (phasePicture && !entranceOnceDone)
    {
        frame.planes[0].texture = vpPhasePlanes.luma;
        frame.planes[1].texture = vpPhasePlanes.chroma;
    }
	return phasePicture;
}

namespace
{
	template<class S>
	auto VpvMotionEngineSettingImpl(const S& s, int) -> decltype(static_cast<const std::string&>(s.motionEngine))
	{
		return s.motionEngine;
	}

	template<class S>
	const std::string& VpvMotionEngineSettingImpl(const S&, long)
	{
		static const std::string kAuto = "auto";
		return kAuto;
	}
}

// M2 P5b-5 (item h): the motion-engine either/or (owner 2026-10-15, motion_engine): VP's motion handling or
// libplacebo's smooth motion, chosen by the profile rules (deinterlacing is independent of it), and no mixing for
// a file frame shown without motion (ABI 37).
MotionConfig::Settings VpvHostAccess::ImplState::ResolveMotionEngine(bool currentFileMotionOff)
{
	static_assert(MotionAhead::detail::HostsOnDemand<std::remove_pointer_t<decltype(this)>>::value,
		"ImplState must keep vectorEngine.NoteOnDemandWalkFrame, dejudderSourceHz and interpolating");
	MotionAhead::PostOnDemandIfHosted(this);
	vectorEngine.NoteHostOnDemandSetting(VpMotion::OnDemand::SettingOf(vpvSettings.opticalFlowOnDemand));
	NoteLaneAheadHost();   // CFA-3B: the post-present slot's P3 (binds the matcher + the ring once, then the per-frame decision)
	MotionConfig::Settings motionSettings = activeSettings.motion;
	{
		const std::string& motionEngineSetting = VpvMotionEngineSettingImpl(vpvSettings, 0);
		const bool vpConfigured =
			DejudderPolicy::Configured(vpvSettings.dejudderStrength, vpvSettings.dejudderStrengthEven) ||
			vpvSettings.interpolation != InterpolationPolicy::Mode::Off;
		const auto engine = DejudderPolicy::ResolveEngine(
			motionEngineSetting, vpConfigured, motionSettings.smoothMotion != "off");
		const bool smooth = engine == DejudderPolicy::MotionEngine::SmoothMotion;
		if (!smooth)
			motionSettings.smoothMotion = "off";
		if (smooth != smoothMotionEngine || !dejudderPolicy.motionEngineLogged)
		{
			if (smooth != smoothMotionEngine)
				RequestMotionInvalidate(MotionValidity::Cause::SmoothMotionMix);
			smoothMotionEngine = smooth;
			dejudderPolicy.motionEngineLogged = true;
			DebugLog::Log("Motion engine: %s (motion_engine=%s)",
				smooth ? "libplacebo smooth motion; VP's de-judder off" : "VP (de-judder); smooth motion off",
				motionEngineSetting.c_str());
			DiagnosticHistory::Global().RecordDecision("motion-engine",
				smooth ? "libplacebo smooth motion" : "VP de-judder", smooth ? 1 : 0);
		}
	}
	if (currentFileMotionOff)
		motionSettings.smoothMotion = "off";
	return motionSettings;
}

namespace
{
	// The renderer side of VpMotion::PlanVpTimeline (the old statements, at the old points).
	template<class ImplT>
	struct ImplTimelineHost
	{
		ImplT& impl;
		bool TakeReanchor()
		{
			return (VpResync::TakeIfDriving(impl.resync,impl.resyncDrive,VpResync::Reader::Timeline)&
				(VpIndicator::Bit(VpIndicator::kContinuity)|VpIndicator::Bit(VpIndicator::kTiming)))!=0;
		}
		bool TemporalActive() const { return impl.temporalRenderer.Active(); }
		bool VpTimelineWanted() const { return VpvImpl::VpTimelineWanted(impl); }
		double QpcFrequency() const
		{
			LARGE_INTEGER qpcFrequencyTimeline{};
			return QueryPerformanceFrequency(&qpcFrequencyTimeline) && qpcFrequencyTimeline.QuadPart > 0 ?
				static_cast<double>(qpcFrequencyTimeline.QuadPart) : 0.0;
		}
		uint64_t ReaderGeneration(uint64_t frameGeneration, uint64_t sourceSequence) const
		{
			return VpResync::ReaderGeneration(impl.resync,frameGeneration,sourceSequence);
		}
		double TimelineDisplayHz() const { return impl.TimelineDisplayHz(); }
		void LogVpTimeline(const char* what) { VpvImpl::LogVpTimeline(impl, what); }
	};
}

// M2 P5b-5 (item h, R10 PlanOutputs; DejudderExtension calls it through the binding).
bool VpvHostAccess::ImplState::PlanVpOutputs(RendererExtension::OutputPlan& plan)   // VPV-GATED
{
	if (pipelineSlots.OriginalPathway()) return false;
	if (!vpGapFillStandalone)
		interpolating = Vpv::Dejudder::RefreshPlanInterpolation(
			vpvSettings, dejudderPolicy, plan.filmHz, plan.captureHz,
			TimelineDisplayHz(), smoothMotionEngine, lowLatencyQueueActive.load(std::memory_order_acquire),
			dejudderExtras.vpPlanInterlaced, dejudderExtras.vpPlanNativeRgb, plan.ptsB > 0.0);
	if (temporalRenderer.Mixing() != dejudderPolicy.smoothMotionMixingLogged)
	{
		RequestMotionInvalidate(MotionValidity::Cause::SmoothMotionMix);
		dejudderPolicy.smoothMotionMixingLogged = temporalRenderer.Mixing();
		DebugLog::Log("Motion: smooth motion mixing %s (%s)",
			dejudderPolicy.smoothMotionMixingLogged ? "on" : "off",
			temporalRenderer.status.c_str());
	}
	ImplTimelineHost<ImplState> host{ *this };
	VpMotion::PlanVpTimeline(vpvSettings, dejudderPolicy, plan, host);
	return true;
}

// M2 P5b-6 (item i): the de-judder rendered-picture cache and the extras' geometry for this frame.
void VpvHostAccess::ImplState::RegisterDejudderCacheFrame(
	const pl_frame& target,
	const pl_frame& renderImage,
	const SubtitleCutPasteGeometry& relocatedSubtitle,
	bool subtitleCompositionSucceeded,
	bool nlsSubmitted,
	bool cadenceRepeat,
	uint64_t sourceSequence)   // VPV-GATED
{
    if (pipelineSlots.OriginalPathway()) return;
    dejudderExtras.dejudderSubtitleComposed = subtitleCompositionSucceeded;
    const pl_tex framebuffer = target.planes[0].texture;
    const SubtitleBoxRect subtitleHolds[] = {
        relocatedSubtitle.source,
        relocatedSubtitle.generatedCleanup,
        relocatedSubtitle.destination,
        relocatedSubtitle.layoutCoverage
    };
    DejudderCacheStage::Frame cacheFrame;
    cacheFrame.extrasMayFollow = dejudderReason == DejudderPolicy::Reason::Active &&
        dejudderExtrasAllowed && dejudder && !cadenceRepeat && sourceSequence != 0;
    cacheFrame.geometryForVectors = !cacheFrame.extrasMayFollow &&
        vectorDemand.Serves(VectorDemand::Consumer::SigmaDelta) && dejudder &&
        !cadenceRepeat && sourceSequence != 0 && !interpolating && !vpTimelineActive;
    cacheFrame.sourceSequence = sourceSequence;
    cacheFrame.pictureProcessingEpoch = pictureProcessingEpoch;
    cacheFrame.sourceCrop = renderImage.crop;
    cacheFrame.targetCrop = target.crop;
    cacheFrame.framebufferW = framebuffer ? static_cast<float>(framebuffer->params.w) : 0.0f;
    cacheFrame.framebufferH = framebuffer ? static_cast<float>(framebuffer->params.h) : 0.0f;
    cacheFrame.nlsSubmitted = nlsSubmitted;
    cacheFrame.warpRendered = vpvSettings.dejudderWarpRendered;
    cacheFrame.interpolating = interpolating;
    cacheFrame.subtitleHolds = subtitleCompositionSucceeded ? subtitleHolds : nullptr;
    cacheFrame.numSubtitleHolds = 4;
    auto nlsMapping = [this]() {
        return KnownNlsMapping();
    };
    dejudderCacheStage.Register(cacheFrame, nlsMapping, frameHooks);
    if (dejudderExtras.dejudderGeometryValid && dejudderPicture.available && dejudderPicture.right > dejudderPicture.left &&
        dejudderPicture.bottom > dejudderPicture.top && textures[0] && dejudderPicture.rasterWidth == textures[0]->params.w &&
        dejudderPicture.rasterHeight == textures[0]->params.h) {
        dejudderExtras.dejudderGeometry.activeSourceRect = { float(dejudderPicture.left), float(dejudderPicture.top), float(dejudderPicture.right), float(dejudderPicture.bottom) };
        dejudderExtras.dejudderGeometry.hasActiveSourceRect = true;
    }
}

// M2 P5b-5 (audit F1): after the R10 call.
void VpvHostAccess::ImplState::NoteTimelinePlanned(bool planned)   // VPV-GATED
{
	if (pipelineSlots.OriginalPathway()) return;
	if (VpMotion::TimelineNotPlanned(dejudderPolicy, planned))
		EngageFallback("timeline", "de-judder module did not plan");
	else
		ReleaseFallback("timeline");
}

// M2 P5b-5 (audit F5): the hold fraction alone under the hold's lock (no copy of the whole plan per frame).
double VpvHostAccess::RendererState::CurrentQueueHoldFraction() const
{
	std::lock_guard<std::mutex> guard(m_queueHoldMutex);
	return m_queueHold.fraction;
}

bool VpvHostAccess::RendererState::CurrentQueueHoldTarget(size_t& outTarget, double& outFraction) const
{
	std::lock_guard<std::mutex> guard(m_queueHoldMutex);
	if (!m_queueHold.active)
	{
		outTarget = 0;
		outFraction = 0.0;
		return false;
	}
	outTarget = m_queueHold.targetFrames;
	outFraction = m_queueHold.fraction;
	return true;
}

// W2-C8: BuildSigmaDeltaVectorsWithoutExtras (the dither vector chain, renderer side).
// BuildSigmaDeltaVectorsWithoutExtras now forwards to compiled MotionHostHelpers.cpp via LvrHostAccess.inl.
