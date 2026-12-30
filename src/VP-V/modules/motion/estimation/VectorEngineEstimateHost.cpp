// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Vector Engine Reorganization Phase 2: compiled renderer host TU for motion estimation
// (UploadDejudderPlanes, TakeNextPlanes, RunDejudderEstimate, NoteLaneAheadHost, EstimateAhead).
// Moved out of VectorEngineEstimate.inl (formerly textually included by LvrHostSubsystemBridges.cpp) with BOTH reorganization
// phases applied (NOT verbatim): Phase 1 consolidated the matcher lifecycle (creation counter, kUserMotionMatcher VramUsers
// accounting, idle demotion / release, budget polling) into MotionEngineLifecycle.h's MatcherLifecycle, so the bodies call it
// instead of the former inline bookkeeping; Phase 2 extracted the result into this standalone compiled TU.
// Compiled strictly into renderer DLLs via VpvRendererCommon.items.props.
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/consumers/DejudderHistory.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceTimers.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>

#include <limits>

//
// M2 P5a-5 (doc 52 section 3.1 item f): the vector engine's estimate - the plane uploads for estimation
// (UploadDejudderPlanes, TakeNextPlanes), the matcher run (RunDejudderEstimate, the engine's Estimate) and the
// estimate ahead (EstimateAhead). Moved VERBATIM out of LibplaceboVideoRenderer.cpp; the only changes inside the
// bodies are the K4 pre-estimate hook (VectorEngine::Estimate wraps the matcher's Estimate call; with no hook
// registered it calls the matcher exactly as before and nothing else) and RunDejudderEstimate's `ahead` argument
// (default false at the declaration; true only from EstimateAhead's estimate step, for EstimateContext::ahead).
// These are out-of-line member definitions of the renderer's Impl: LibplaceboVideoRenderer.cpp includes this file
// ONCE, right after the Impl struct; no other translation unit may include it. Callers in the de-judder policy zone
// (UpdateDejudderEstimate, EntranceOnceFieldAhead, the extras) call the same Impl member names, unchanged.
// Render thread (renderMutex held), as before. The estimate state lives in VpMotion::EstimateState (EstimateState.h)
// and VpMotion::VectorEngineState, reached through the Impl aliases (HOOKS.md section 4).


// The next frames' planes (B, or C ahead) in B's layout.
// upload (efficiency_fixes): filled with how the planes were made, for the reuse when this
// frame is shown; cleared first (a failed or luma-only upload is never reused).
bool VpvHostAccess::ImplFn::UploadDejudderPlanes(
	VpvHostAccess::ImplState& self,
	const std::shared_ptr<const VpvHostAccess::ImplState::ConvertedPayload>& payloadPtr,
	pl_tex (&dst)[2],
	VpvHostAccess::ImplState::DejudderPlaneUpload* upload,
	uint64_t sequence)
{
	if (upload)
		upload->Clear();
	if (!payloadPtr)
		return false;
	const VpvHostAccess::ImplState::ConvertedPayload& payload = *payloadPtr;
	const VpvHostAccess::ImplState::DejudderUploadLayout& l = self.dejudderLayout;
	if (!l.valid || Vpv::Capture::BytesOf(payload) != l.pixelBytes)
		return false;
	auto record = [&](bool raw, const pl_plane* planes)
	{
		if (!upload)
			return;
		upload->record.valid = true;
		upload->record.payload = payloadPtr.get();
		// Gate r3 (2026-10-18, measured on the GeForce): the payload's source frame. It was never
		// recorded, so CanReuse (r.sequence == q.sequence) refused every reuse as "layout differs".
		upload->record.sequence = sequence;
		upload->record.width = l.width;
		upload->record.height = l.height;
		upload->record.chromaHeight = l.chromaHeight;
		upload->record.rowBytes = l.rowBytes;
		upload->record.raw = raw;
		upload->payload = payloadPtr;
		if (planes)
		{
			upload->planes[0] = planes[0];
			upload->planes[1] = planes[1];
		}
	};
	// native_rgb_ingest: an RGB raw frame gives the matcher its luma only
	// (dst[0]; dst[1] untouched), unpacked as the frame A was.
	const Vpv::Capture::PayloadExtension* const cap = Vpv::Capture::RawOf(payload);   // the raw capture frame's slot
	if (cap && !cap->dvTunnelRaw && GpuRgbUnpack::Supports(cap->rawEncoding))
	{
		if (!l.raw || !l.rgb || cap->rawEncoding != l.rawEncoding || !self.d3d11 || !self.d3d11->gpu)
			return false;
		if (!self.rgbUnpack)
			self.rgbUnpack = std::make_unique<GpuRgbUnpack>(self.log, self.d3d11->gpu);
		self.rgbUnpack->SetRangeAwareLuma(!self.pipelineSlots.OriginalPathway());
		EarlyUpload::Slot* slot = nullptr;
		const pl_tex early = VpvImpl::EarlyTexture(self, payload, slot);
		const GpuRgbUnpack::RangeOverride effectiveDrawRgbRange = self.EffectiveDrawRgbRange();
		const bool bt601 = !l.bt2020 && self.dejudderRgbBt601;
		bool unpacked = self.rgbUnpack->Unpack(cap->rawEncoding, l.bt2020, cap->rawFrame->GetData(), cap->rawRowBytes,
			l.width, l.height, self.dejudderRgbScratch, dst[0], true, early, effectiveDrawRgbRange, bt601);
		if (slot)
			self.earlyUpload->Used(*slot);
		if (!unpacked && early)
			unpacked = self.rgbUnpack->Unpack(cap->rawEncoding, l.bt2020, cap->rawFrame->GetData(), cap->rawRowBytes,
				l.width, l.height, self.dejudderRgbScratch, dst[0], true, nullptr, effectiveDrawRgbRange, bt601);
		self.NoteDejudderPairUnpack(!unpacked, unpacked ? std::string() : self.rgbUnpack->Error());
		if (unpacked)
			return true;
		DebugLog::Log("Native RGB ingest: a de-judder frame's GPU unpack failed (%s); that frame skipped",
			self.rgbUnpack->Error().c_str());
		return false;
	}
	if (cap)
	{
		// capture_path: gpu; the route and format must be B's (A's layout).
		if (!l.raw || cap->rawEncoding != l.rawEncoding || cap->dvTunnelRaw != l.dvTunnelRaw)
			return false;
		if (!self.UnpackRawPayload(payload, l.width, l.height, dst, false))
			return false;
		record(true, nullptr);
		return true;
	}
	if (l.height <= 0 || l.chromaHeight <= 0 || l.rowBytes == 0)
		return false;
	const size_t totalRows = static_cast<size_t>(l.height) + static_cast<size_t>(l.chromaHeight);
	if (totalRows > (std::numeric_limits<size_t>::max)() / l.rowBytes)
		return false;
	const size_t needBytes = l.rowBytes * totalRows;
	if (payload.pixels.size() < needBytes)
		return false;
	struct pl_plane_data planes[2]{};
	const BYTE* yPixels = payload.pixels.data();
	const BYTE* uvPixels = yPixels + l.rowBytes * static_cast<size_t>(l.height);
	planes[0].type = PL_FMT_UNORM;
	planes[0].width = l.width;
	planes[0].height = l.height;
	planes[0].component_size[0] = 16;
	planes[0].component_map[0] = PL_CHANNEL_Y;
	planes[0].pixel_stride = sizeof(uint16_t);
	planes[0].row_stride = l.rowBytes;
	planes[0].pixels = yPixels;
	planes[1] = planes[0];
	planes[1].width = (l.width + 1) / 2;
	planes[1].height = l.chromaHeight;
	planes[1].component_size[1] = 16;
	planes[1].component_map[0] = PL_CHANNEL_CB;
	planes[1].component_map[1] = PL_CHANNEL_CR;
	planes[1].pixel_stride = sizeof(uint16_t) * 2;
	planes[1].pixels = uvPixels;
	if (!self.d3d11 || !self.d3d11->gpu)
		return false;
	pl_plane uploaded[2]{};
	for (int plane = 0; plane < 2; ++plane)
		if (!pl_upload_plane(self.d3d11->gpu, &uploaded[plane], &dst[plane], &planes[plane]))
			return false;
	record(false, uploaded);
	return true;
}

// efficiency_fixes (UploadReuse.h): the frame about to be shown was the last frame's B,
// uploaded (or GPU-unpacked) for the motion estimate from this same payload in this same
// layout. Its planes are swapped in as the frame's own (bit-identical: the same bytes,
// route and formats) and `out` receives the planes the upload would have made. False:
// upload as before. YCbCr routes only (the RGB route uploads the matcher's luma alone).
bool VpvHostAccess::ImplState::TakeNextPlanes(
	const std::shared_ptr<const ConvertedPayload>& payload,
	uint64_t sourceSequence,
	int width,
	int height,
	int chromaHeight,
	size_t rowBytes,
	bool flipped,
	pl_plane* out)
{
	if (!payload)
		return false;
	UploadReuse::Record record = dejudderNextUpload.record;
	// The recorded payload's identity holds only while that payload is alive.
	const auto alive = dejudderNextUpload.payload.lock();
	record.payload = alive.get();
	UploadReuse::Request request;
	request.enabled = vpvSettings.efficiencyFixes;
	request.payload = payload.get();
	request.sequence = sourceSequence;
	request.width = width;
	request.height = height;
	request.chromaHeight = chromaHeight;
	request.rowBytes = rowBytes;
	request.raw = Vpv::Capture::IsRaw(*payload);
	request.texturesPresent = dejudderNextTextures[0] && dejudderNextTextures[1];
	request.uploadedSequenceMatches = sourceSequence != 0 && dejudderNextUploadedSequence == sourceSequence;
	if (!UploadReuse::CanReuse(record, request))
	{
		// The next frame's planes were there but could not be taken: counted (and the first
		// few logged), so an on-screen run shows whether the saving engages.
		if (request.enabled && request.uploadedSequenceMatches && ++uploadsReuseMissed <= 5)
			DebugLog::Log("Efficiency: the next frame's planes not reused for frame %llu (%s)",
				static_cast<unsigned long long>(sourceSequence),
				!record.valid ? "not recorded" : record.payload != request.payload ? "another payload" :
				!request.texturesPresent ? "no planes" : "layout differs");
		return false;
	}
	std::swap(textures[0], dejudderNextTextures[0]);
	std::swap(textures[1], dejudderNextTextures[1]);
	if (request.raw)
	{
		// As the GPU unpack's planes are described below (UnpackRawPayload).
		out[0] = pl_plane{};
		out[0].texture = textures[0];
		out[0].components = 1;
		out[0].component_mapping[0] = PL_CHANNEL_Y;
		out[1] = pl_plane{};
		out[1].texture = textures[1];
		out[1].components = 2;
		out[1].component_mapping[0] = PL_CHANNEL_CB;
		out[1].component_mapping[1] = PL_CHANNEL_CR;
	}
	else
		for (int plane = 0; plane < 2; ++plane)
		{
			// pl_upload_plane's description of the same upload, on the swapped-in texture.
			out[plane] = dejudderNextUpload.planes[plane];
			out[plane].texture = textures[plane];
			out[plane].shift_x = 0.0f;
			out[plane].shift_y = 0.0f;
		}
	for (int plane = 0; plane < 2; ++plane)
		out[plane].flipped = flipped;
	// dejudderNextTextures now hold the previous frame's planes: nothing valid there.
	dejudderNextUploadedSequence = 0;
	dejudderNextUpload.Clear();
	if (++uploadsReused == 1 || uploadsReused % 2400 == 0)
		DebugLog::Log("Efficiency: the frame shown took the planes uploaded for the motion estimate (%llu frames, "
			"no second upload; %llu not reused)", uploadsReused, uploadsReuseMissed);
	return true;
}

// The matcher on (a, b): its settings from the profile, b's occlusion mask
// into the slot not holding a's.
bool VpvHostAccess::ImplState::RunDejudderEstimate(
	const Dejudder::Planes& a,
	const Dejudder::Planes& b,
	uint64_t aSequence,
	uint64_t bSequence,
	bool ahead,
	uint64_t* outUsedEpoch)
{
	uint64_t motionShadowEpoch = motionValidity.Epoch();
	bool selfInvalidated = false;
	// The matcher's settings from the profile, refinements included.
	auto wanted = [&](Dejudder::Settings settings)
	{
		Dejudder::Settings result = MatcherSettingsFromProfile::MatcherSettings(vpvSettings, settings);
		result.sourceHz = dejudderSourceHz;
		result.generalRates = vpvSettings.generalRateFixes;
		return result;
	};
	if (vpvSettings.dejudderOcclusionFill && vpvSettings.dejudderWarpRendered && !dejudderFillIgnoredLogged)
	{
		DebugLog::Log("De-judder occlusion fill: source warp path only; ignored with dejudder_warp_stage: rendered");
		dejudderFillIgnoredLogged = true;
	}
	const int estW = a.luma ? a.luma->params.w : 0;
	const int estH = a.luma ? a.luma->params.h : 0;
	if (!dejudder)
	{
		if (!d3d11 || !d3d11->gpu)
			return false;
		dejudder = std::make_unique<Dejudder::MotionWarp>(log, d3d11->gpu, wanted(Dejudder::Settings()));
		++vectorEngine.WorkCounters().matcherCreates;
		vectorEngine.NoteVramRelease(false);
		const unsigned long long creates = vectorEstimate.motionLifecycle.OnCreated(this, estW, estH);
		if (creates <= 20 || creates % 100 == 0)
			DebugLog::Log("Motion engine: created (%llu times this renderer; hiccup repair %s)",
				creates,
				vpvSettings.interpolationFillGaps ? "on: kept loaded and idle between gaps" : "off");
	}
	else
	{
		// D3 #11 / Vector Engine Phase 1: refresh kUserMotionMatcher on dimension change or idle re-activation.
		vectorEstimate.motionLifecycle.EnsureActive(this, estW, estH);
		const Dejudder::Settings current = dejudder->GetSettings();
		const Dejudder::Settings next = wanted(current);
		const bool meaningChanged = current.matchTolerance != next.matchTolerance || current.minTrustedShare != next.minTrustedShare ||
			current.globalPrior != next.globalPrior || current.vectorSmooth != next.vectorSmooth ||
			current.motionScaleLo != next.motionScaleLo || current.motionScaleHi != next.motionScaleHi ||
			current.trustScaleFull != next.trustScaleFull || current.occlusionFill != next.occlusionFill ||
			current.estCandidates != next.estCandidates || current.estLambda != next.estLambda ||
			current.estQpel != next.estQpel || current.estStillZero != next.estStillZero || current.estGate != next.estGate ||
			current.estSplit != next.estSplit || current.estSplitSad != next.estSplitSad ||
			current.lowRes != next.lowRes || current.lowResAll != next.lowResAll ||
			current.holdFeatherPx != next.holdFeatherPx || current.holdHysteresis != next.holdHysteresis ||
			current.blockTaper != next.blockTaper || current.taperSad != next.taperSad ||
			current.motionRolloff != next.motionRolloff || current.rollLo != next.rollLo ||
			current.rollHi != next.rollHi || current.rollFloor != next.rollFloor ||
			current.objectStrength != next.objectStrength ||
			// The motion fixes (audit 2026-10-14: these never reached a live matcher).
			current.textureTolerance != next.textureTolerance || current.globalTwo != next.globalTwo ||
			current.regionalHold != next.regionalHold || current.cutHistogram != next.cutHistogram ||
			current.coarseRange != next.coarseRange || current.consistencyPixels != next.consistencyPixels ||
			current.fadeMatch != next.fadeMatch || current.fadeFloor != next.fadeFloor ||
			current.verifyPixels != next.verifyPixels || current.verifyShare != next.verifyShare ||
			current.pixelTrust != next.pixelTrust || current.pixelTrustLo != next.pixelTrustLo ||
			current.pixelTrustHi != next.pixelTrustHi || current.pixelTrustedVectors != next.pixelTrustedVectors ||
			current.landingCheck != next.landingCheck || current.pictureArea != next.pictureArea ||
			current.sourceWarpCatmull != next.sourceWarpCatmull ||
			current.referenceHeight != next.referenceHeight ||
			current.generalRates != next.generalRates ||   // fixed-constant batch B4 2026-10-18
			// The optical-flow engine and its camera estimate (audit 2026-10-16: never reached a live matcher).
			current.opticalFlow != next.opticalFlow || current.opticalFlowGlobal != next.opticalFlowGlobal ||
			current.opticalFlowGlobalFallback != next.opticalFlowGlobalFallback ||
			current.opticalFlowCostTrust != next.opticalFlowCostTrust || current.opticalFlowFbCheck != next.opticalFlowFbCheck ||
			current.sceneCamera != next.sceneCamera;
		// The measured content rate (it follows the source; converts the per-frame values) and
		// the switch itself change no vector's meaning.
		if (meaningChanged || current.sourceHz != next.sourceHz || current.referenceRateHz != next.referenceRateHz ||
			current.historyFixes != next.historyFixes)
			dejudder->SetSettings(next);
		// Hunt 2 04 L3 (motion_history_fixes): a matcher setting that changes what the vectors
		// mean invalidates them (the consumers fall back until a fresh pair) and this pair is
		// estimated without the old history.
		if (meaningChanged && vpvSettings.motionHistoryFixes)
		{
			RequestMotionInvalidate(MotionValidity::Cause::SettingsChange);
			selfInvalidated = true;
		}
	}
	// Hunt 2 04 L3 (motion_history_fixes): the motion source (the optical-flow engine on or
	// off, the producer ahead wanted or not) changed while the matcher kept its history.
	{
		const int sourceKey = !vpvSettings.opticalFlow ? 0 : vpvSettings.motionAheadFrames > 0 ? 2 : 1;
		if (vpvSettings.motionHistoryFixes && vectorEstimate.dejudderMotionSourceKey >= 0 &&
			sourceKey != vectorEstimate.dejudderMotionSourceKey)
		{
			RequestMotionInvalidate(MotionValidity::Cause::MotionSourceChange);
			selfInvalidated = true;
		}
		vectorEstimate.dejudderMotionSourceKey = sourceKey;
	}
	if (selfInvalidated)
	{
		const auto savedAheadPayload = dejudderAheadPayload;
		const uint64_t savedAheadSeq = dejudderAheadPayloadSequence;
		ApplyMotionInvalidate();
		const bool released = vectorEngine.motionResyncReaders.LastHistoryActionReleased();
		if (!dejudderAheadPayload && VpMotion::ShouldPreserveLiveAheadAfterInvalidate(
				released, savedAheadPayload != nullptr, savedAheadSeq, !ahead && b.luma != nullptr, bSequence))
		{
			dejudderAheadPayload = savedAheadPayload;
			dejudderAheadPayloadSequence = savedAheadSeq;
		}
		if (!dejudder)
			return false;
		dejudder->ForgetHistory();
		motionShadowEpoch = motionValidity.Epoch();
	}
	if (outUsedEpoch)
		*outUsedEpoch = motionShadowEpoch;
	// 6c: B's occlusion mask into the slot not holding the mask for the
	// frame A (now showing, or B itself ahead), so A's survives until it
	// is rendered.
	int maskSlot = -1;
	if (Interpolator::WantEstimateOcclusionMask(vpvSettings.occlusionMask, vpvSettings.interpolation,
		vpvSettings.interpolationFillGaps, vpGapFillStandalone))
		maskSlot = dejudderExtras.dejudderMaskSequence[0] == aSequence ? 1 : 0;
	// Black bars: the latest trusted active picture when it is this
	// raster's (else the matcher finds the bars itself).
	const int width = a.luma ? a.luma->params.w : 0, height = a.luma ? a.luma->params.h : 0;
	if (dejudderPicture.available && dejudderPicture.rasterWidth == width && dejudderPicture.rasterHeight == height &&
		dejudderPicture.right > dejudderPicture.left && dejudderPicture.bottom > dejudderPicture.top)
		dejudder->SetPictureArea(dejudderPicture.left, dejudderPicture.top, dejudderPicture.right, dejudderPicture.bottom);
	else
		dejudder->SetPictureArea(0, 0, 0, 0);
	// The frame numbers let a pair whose A is the last pair's B reuse its
	// planes (2026-10-15; a gap or resync forgets them).
	Dejudder::Planes sa = a, sb = b;
	sa.sequence = aSequence;
	sb.sequence = bSequence;
	// Audit D S10 (F166): frames dropped BEFORE the queue have consecutive sequence numbers (bSequence == aSequence + 1)
	// with known gap length recorded in vpFillGapFrames (from meta.gapFrames) for the render-time fill pair.
	const uint32_t knownGapFrames = (!ahead && vpFillNextSequence == bSequence)
		? vpFillGapFrames.load(std::memory_order_acquire)
		: 0u;
	const bool isGapPair = (bSequence > aSequence + 1) || (bSequence > aSequence && knownGapFrames > 0u);
	if (vectorEngine.motionProducer && vectorEngine.motionProducer->Running() && !vectorEstimate.motionEngineWarming)
	{
		int engineW = 0, engineH = 0, halvings = 0;
		if (width > 0 && height > 0)
		{
			VpMotion::VectorEngine::SizeFor(dejudder->GetSettings().lowRes, width, height, engineW, engineH, halvings);
			vectorEngine.NoteFlowSourceSize(width, height, engineW, engineH);
			vectorEngine.motionProducer->SetTargetSize(engineW, engineH);
		}
		else if (dejudder->EngineInputSize(engineW, engineH))
			vectorEngine.motionProducer->SetTargetSize(engineW, engineH);
		// MotionValidity step 1 D: a stored pair only for adjacent frames of the current
		// epoch (otherwise the matcher runs).
		// GF-P4 MUST-11: asked ONCE per estimate (PairValidAt counts confirmed-cut refusals and ConfirmedCutAt unjudged pairs),
		// and the on-demand gate below reuses the answer (via EvaluateEstimatePairGate, one consistent verdict per pair).
		const MotionValidity::EstimatePairGate pairGate = MotionValidity::EvaluateEstimatePairGate(
			motionValidity, aSequence, bSequence,
			isGapPair ? motionValidity.EpochBeforeLastBreak() : motionValidity.EpochOfLastKept(),   // MOA-3: a gap pair starts before the break
			motionValidity.Epoch());   // W1-C2a A1 / S2
		MotionAhead::FlowPtr flow = pairGate.pairServes
			? vectorEngine.FindCurrent(aSequence, bSequence) : nullptr;   // SK-MV: P2 read through the view; C2a-F 2: current stream generation only
		if (flow) ++vectorEngine.motionAheadHits;
		else ++vectorEngine.motionAheadMisses;
		// Latch review 2026-10-17: the engine's whole-frame motion (z < 0.9 usable) for
		// source_resolution auto's fast-pan switch. Bug hunt 3 F1: one cell is 8 source px
		// per halving of the search input (4K 16, 8K 32), not 8 at every size.
		const int searchHalvings = dejudder->SearchHalvings();
		// W2-C5b: a pair not computed ahead is filled from the request the dequeue issued (OnDemandIssue.h), within the frame
		// budget; adjacent pairs only where the vectors-valid state accepts them, gap pairs only across a plain gap.
		// GEM VE-GLOBAL (MUST-4): BEFORE the global and the record sample below, so a pair filled on demand feeds them too (one sample per pair).
		{
			FallbackCatalog::NoPairCause onDemandCause = FallbackCatalog::NoPairCause::None;
			flow = vectorEngine.OnDemandFill(std::move(flow), aSequence, bSequence, pairGate.onDemandAllowed, onDemandCause);
		}
		vectorEngine.NoteGlobalPair(flow != nullptr && !isGapPair && bSequence == aSequence + 1);   // VPV-HOOK; GEM-W1A S3: adjacent pairs only, as the sample below (a gap pair feeds no global)
		// W1-C4: the pair's ONE sample (MotionRecord::EstimatePair, audit MUST 1) is read by the engine's CPU record (K4:
		// IVectorEngine::EngineGlobal) and feeds the source monitor's fast-pan motion and the motion intent (the same whole-frame
		// motion for this valid pair, in picture heights per frame; read-only) through the one feed (MotionRecord::Feed). This path
		// never runs on a frame ServeStatistics fed (that requires !vectorDemand.estimate and no legacy estimate consumer); its gates
		// are the demand's Serves while vector_demand is on (MotionRecord::EstimateGate, audit MUST 2, WAIVER-C4-01).
		{
			const int pictureHeight = dejudderPicture.available && dejudderPicture.rasterHeight == height &&
				dejudderPicture.bottom > dejudderPicture.top ? dejudderPicture.bottom - dejudderPicture.top : height;
			auto statisticsHost = VpMotion::MakeVectorEngineHost(*this);
			VpMotion::MotionRecord::EstimatePair(vectorEngine, vectorDemand, aSequence, bSequence, (flow && !isGapPair && bSequence == aSequence + 1) ? flow->global[0] : nullptr,
				searchHalvings, pictureHeight, statisticsHost);
			if (flow && !isGapPair && bSequence == aSequence + 1 && OpticalFlowTrust::GlobalUsable(flow->global[0]))
			{
				char pairLogBuf[8] = {};
				if (GetEnvironmentVariableA("VP_TEST_LOG_PAIR_MOTION", pairLogBuf, sizeof(pairLogBuf)) > 0 && pairLogBuf[0] == '1')
				{
					const double cellPx = DejudderPolicy::EngineCellSourcePixels(searchHalvings);
					DebugLog::Log("VP_TEST_PAIR seq=%llu->%llu gx=%.2f gy=%.2f",
						static_cast<unsigned long long>(aSequence),
						static_cast<unsigned long long>(bSequence),
						cellPx * static_cast<double>(flow->global[0][0]),
						cellPx * static_cast<double>(flow->global[0][1]));
				}
			}
		}
		if (flow)
		{
			// Hiccup gap seed: remember this shared pair's whole-frame motion (a copy of 8 floats, no standing cost).
			for (int d = 0; d < 2; ++d)
				for (int k = 0; k < 4; ++k) vectorEngine.motionLastSharedGlobal[d][k] = flow->global[d][k];
			vectorEngine.motionLastSharedValid = true;
			vectorEngine.motionLastSharedTo = bSequence;
			vectorEngine.motionLastSharedEpoch = motionShadowEpoch;
		}
		// CAMERA-BUILD-SPEC-2 Step 2: the scene camera reads the matcher's own shared hinted NVIDIA pair
		// (no second NVOF request, no Flow::camera, no legacy camera seed).
		dejudder->SetCameraSeedWanted(false);
		dejudder->SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
		dejudder->SetExternalFlow(std::move(flow));
		if (!ahead)   // GEM VE-P2-LIFE: an ahead estimate's frame is past the render frame: it never prunes (the render path does)
			vectorEngine.PruneBehindRender(aSequence);
	}
	else if (dejudder)
	{
		// #1131 #3: when the producer stops (or is absent / warming), release any camera-seed textures and withdraw kUserNvofCamera.
		dejudder->SetCameraSeedWanted(false);
		dejudder->SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
	}
	bool gapSeedHanded = false;   // a valid seed was given to the matcher: counted "seeded" only if its D1 actually started from it (SearchSeedUsed)
	if (!vectorEstimate.motionEngineWarming && isGapPair && vectorEngine.OnDemandServed(aSequence, bSequence))
		vectorEngine.NoteOnDemandGapServed();   // W2-C5b: the gap pair itself was computed on demand (no seed needed)
	else if (!vectorEstimate.motionEngineWarming && isGapPair)
	{
		// A fill pair across a gap (hiccup repair): start D1 from the last valid shared pair when the state moved only for this gap; else the
		// estimate runs unseeded exactly as before (GapSeed::Make says why). Pass knownGapFrames (Audit D S10 / F166) so pre-queue drops work too.
		const VpMotion::GapSeed seed = VpMotion::GapSeed::Make(vectorEngine.motionLastSharedValid ? vectorEngine.motionLastSharedGlobal : nullptr,
			vectorEngine.motionLastSharedTo, aSequence, bSequence, vectorEngine.motionLastSharedEpoch, motionValidity.Epoch(),
			motionValidity.LastCause() == MotionValidity::Cause::Gap, knownGapFrames);
		if (seed.valid)
		{
			dejudder->SetSearchSeed(seed.global);   // forwarded to the lowRes inner by the matcher, like the pair computed ahead
			gapSeedHanded = true;
		}
		else
			++vectorEngine.motionGapUnseeded;
	}
	SyncFallback(vectorEstimate.SnapshotLeaseDecision(GetTickCount64()));   // SK-MV: a lost snapshot lease is shown while recent
	// L-B4 (BBP-B B3 + HIGH-1): the shared luma pyramid read seam. B's planes (B's and C's ahead) are the unpacked planes of those
	// queued frames: offered as P13 views before the estimate (VP-V code; no host line), so the P1 owner fill finds its source and
	// the seam its identity. A of a render-time pair is the render frame itself: never offered (its P13 stays the Entrance image);
	// its levels are the product made when it was B. The ahead pair's A is the next frame's B, offered. The named exceptions of
	// plan (b) are not offered and are shown as such.
	const char* const pyramidException = dejudderLayout.rgb ? "RGB source: the matcher's luma comes from the RGB unpack" :
		dejudderLayout.dvTunnelRaw ? "Dolby Vision tunnel: the matcher's luma is the DV unpack output" : nullptr;
	vectorEngine.NoteMatcherEpoch(motionValidity.Epoch());   // an epoch change forgets the offers: no A across a discontinuity
	if (pyramidException == nullptr)
	{
		if (ahead)
			vectorEngine.OfferMatcherPlanes(aSequence, a.luma, a.chroma, a.fullRange, true);
		vectorEngine.OfferMatcherPlanes(bSequence, b.luma, b.chroma, b.fullRange, ahead);
	}
	dejudder->SetPyramidSource(vectorEngine.MatcherPyramidSource(pyramidException));
	dejudder->SetFieldSource(&vectorEstimate);   // SK-MV pass-through (TEMPORARY until P5c): Field/FrameTrust/SubField read the shared view
	dejudderLiveFieldFrom = 0;   // the live outputs are being replaced
	motionSegment.Retract(VpMotion::Direction::Forward);
	dejudder->SetPassSampling(passTimerHook.Sampling());   // efficiency timers T3: polled, never drained
	// K4 (camera-guided matching): the pre-estimate hook binds the camera guidance right before the matcher's Estimate
	// and reads what it did right after. No hook registered (camera guidance off) = the matcher's Estimate only, as
	// before: nothing bound, no extra GPU work. Never for the warm-up's dummy A -> A estimate.
	dejudder->SetWarmUp(vectorEstimate.motionEngineWarming);
	// CAMERA-BUILD-SPEC-2 s7 (Entry #40 Should-Fix 5): resolve the scene camera's active picture area
	// from this pair's own frames A and B in FrameAnalysis (read-only, non-blocking), falling back to
	// dejudderPicture only when neither frame carries a valid Identity.picture (or A/B are disjoint).
	{
		bool hasA = false, hasB = false;
		int rectA[4] = { 0, 0, 0, 0 };
		int rectB[4] = { 0, 0, 0, 0 };
		int wA = 0, hA = 0, wB = 0, hB = 0;
		if (aSequence != 0)
		{
			FrameAnalysis::Record recA;
			if (frameAnalysis.Store().Read(aSequence, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, recA) == FrameAnalysis::ReadStatus::Ok &&
				!recA.id.picture.Empty())
			{
				hasA = true;
				rectA[0] = recA.id.picture.left;
				rectA[1] = recA.id.picture.top;
				rectA[2] = recA.id.picture.right;
				rectA[3] = recA.id.picture.bottom;
				wA = recA.id.width;
				hA = recA.id.height;
			}
		}
		if (bSequence != 0)
		{
			FrameAnalysis::Record recB;
			if (frameAnalysis.Store().Read(bSequence, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, recB) == FrameAnalysis::ReadStatus::Ok &&
				!recB.id.picture.Empty())
			{
				hasB = true;
				rectB[0] = recB.id.picture.left;
				rectB[1] = recB.id.picture.top;
				rectB[2] = recB.id.picture.right;
				rectB[3] = recB.id.picture.bottom;
				wB = recB.id.width;
				hB = recB.id.height;
			}
		}
		const bool hasFallback = dejudderPicture.available &&
			dejudderPicture.rasterWidth == width && dejudderPicture.rasterHeight == height &&
			dejudderPicture.right > dejudderPicture.left && dejudderPicture.bottom > dejudderPicture.top;
		const int fallbackRect[4] = {
			dejudderPicture.left, dejudderPicture.top, dejudderPicture.right, dejudderPicture.bottom
		};
		int pairPicture[4] = { 0, 0, 0, 0 };
		VpSceneCamera::ResolvePairPictureRect(
			hasA, rectA, wA, hA,
			hasB, rectB, wB, hB,
			width, height,
			hasFallback, fallbackRect,
			pairPicture);
		dejudder->SetSceneCameraPictureArea(pairPicture[0], pairPicture[1], pairPicture[2], pairPicture[3]);
	}
	// CAMERA-BUILD-SPEC-2 (Entry #40 Should-Fix 3): on the live player, adopt background-prebuilt
	// device resources or spread fallback creation across draw steps so first-frame draw never stalls.
	dejudder->SetSceneCameraDeferInit(true);
	dejudder->SetSceneCameraMeta(
		motionValidity.Epoch(),
		width,
		height,
		vpvSettings.dejudderLowRes == "all",
		aSequence != 0 && aSequence == bSequence);
	if (!vectorEstimate.motionEngineWarming && vpvSettings.sceneCameraModel)
		dejudder->SweepSceneCameraLateCuts(motionValidity.Epoch(), [this](uint64_t seq) { return motionValidity.IsConfirmedCut(seq); });
	VpMotion::MatcherSkeletonMemoScope<Dejudder::MotionWarp> memoScope(*dejudder,
		vectorEstimate.motionEngineWarming ? std::shared_ptr<VpSkeleton::SkeletonMemo>() : vectorEngine.SkeletonMemoFor(bSequence), bSequence);
	auto runEstimate = [&]() {
		return vectorEngine.Estimate(aSequence, bSequence, ahead, dejudderSourceHz, motionShadowEpoch,
			!vectorEstimate.motionEngineWarming, *dejudder,
			[&]() { return dejudder->Estimate(sa, sb, maskSlot, adaptiveGrainMapWanted && vpvSettings.vectorDemand); },
			[this](const FallbackCatalog::Decision& decision) { SyncFallback(decision); });
	};
	bool motionEstimated = false;
	if (!vectorEstimate.motionEngineWarming && aSequence != 0)
	{
		const ::ComputeOnce::FrameScope estScope(
			static_cast<int64_t>(aSequence), ahead ? "estimate_ahead" : "estimate", 0);
		motionEstimated = runEstimate();
	}
	else
	{
		motionEstimated = runEstimate();
	}
	memoScope.Release();
	if (!vectorEstimate.motionEngineWarming)
	{
		Vpv::MotionHost::SyncEstimatorFallbacks(*dejudder, [this](const FallbackCatalog::Decision& decision) { SyncFallback(decision); });
		if (vpvSettings.sceneCameraModel && dejudder->SceneCameraSessionDisabled())
			SyncFallback(FallbackCatalog::Engaged("camera_model", dejudder->SceneCameraSessionDisabledReason()));
		else
			SyncFallback(FallbackCatalog::Released("camera_model"));
		UpdateSceneCameraStatus(vpvSettings.sceneCameraModel ? dejudder->SceneCameraStatusText() : std::string());
	}
	dejudder->SetWarmUp(false);
	if (motionEstimated && !vectorEstimate.motionEngineWarming)
		++vectorEngine.WorkCounters().matcherEstimates;   // W2-C1 (B9): the warm-up's dummy estimate is counted as a warm-up
	dejudder->ClearSearchSeed();
	if (gapSeedHanded)
	{
		// Counted from what happened, not from what was handed over: an engine global (or the camera model) wins over the seed, and a failed estimate used none.
		if (motionEstimated && dejudder->SearchSeedUsed())
			++vectorEngine.motionGapSeeded;
		else if (motionEstimated && dejudder->SearchSeedRejected())
		{
			// Visible, never silent: a separate counter and a log line (the first, then each 10th) naming what happened.
			if (++vectorEngine.motionGapRejected == 1 || vectorEngine.motionGapRejected % 10 == 0)
				DebugLog::Log("De-judder: gap seed rejected (it did not beat the zero vector on this pair; the unseeded global search ran); %llu rejected, %llu seeded, %llu unseeded",
					vectorEngine.motionGapRejected, vectorEngine.motionGapSeeded, vectorEngine.motionGapUnseeded);
		}
		else
			++vectorEngine.motionGapUnseeded;
	}
	const auto passGpuMs = dejudder->TakePassGpuMs();
	passTimerHook.AddGpuGroups("motion: ", passGpuMs);
	if (!vectorEstimate.motionEngineWarming)
	{
		const double estGpuMs = CameraLink::EstimateGpuMs(CameraLink::MotionTimerRows(passGpuMs));
		const uint64_t estArea = (dejudder->EstimateWidth() > 0 && dejudder->EstimateHeight() > 0)
			? static_cast<uint64_t>(dejudder->EstimateWidth()) * static_cast<uint64_t>(dejudder->EstimateHeight())
			: 0ull;
		vectorEngine.NoteMatcherGpuPassMs(estGpuMs > 0.0 ? estGpuMs : 0.0, estArea, ahead);
	}
	if (!motionEstimated)
	{
		// Bug hunt 3 F4: a texture the engine could not create (low video memory).
		if (dejudder->LastError().find("cannot create") != std::string::npos)
			vectorEstimate.motionLifecycle.NoteAllocationFailure(static_cast<double>(GetTickCount64()) / 1000.0);
		if (++dejudderFailures == 1 || dejudderFailures % 2400 == 0)
			DebugLog::Log("De-judder: motion estimate failed (%s; %llu failures)",
				dejudder->LastError().c_str(), dejudderFailures);
		return false;
	}
	dejudderLiveFieldFrom = aSequence;
	// W2-C5b: an engine pair served on demand (the dequeue's request, computed at render time) is told apart from one computed
	// ahead everywhere it is shown: the segment's source, the motion-source line and the vector-delivery note (visible truth).
	const bool onDemandPair = dejudder->ExternalFlowUsed() && vectorEngine.OnDemandServed(aSequence, bSequence);
	vectorEstimate.dejudderLiveFieldTo = bSequence;   // T-AR3-N1: the pair the live outputs hold, for the P3 view's pair gate
	if (pipelineSlots.Runs(PipelineSlots::Id::MotionVectorDelivery))
	{
		VpMotion::Source motionSrc = VpMotion::Source::Matcher;
		if (onDemandPair)
			motionSrc = VpMotion::Source::EngineAtRender;
		else if (dejudder->ExternalFlowUsed())
			motionSrc = VpMotion::Source::EngineAhead;
		motionSegment.Publish(VpMotion::Direction::Forward, aSequence, bSequence,
			MotionShadowField{ aSequence, bSequence, dejudder->Field(), dejudder->FrameTrust(), dejudder->SubField(), dejudder->Camera(), dejudder->GrainError(), dejudder->SceneCameraAux(), dejudder->SceneCameraAuxCellSizePx() },   // SK-MV: P3 (+P2/P2m by the source) published with its textures
			motionSrc,   // W2-C5b: EngineAtRender = served on demand
			motionShadowEpoch, 0, isGapPair || bSequence != aSequence + 1);
	}
	if (vectorEstimate.motionEngineWarming)
		return true;   // r6 fix 1: warm-up only; nothing counted, logged or handed on
	if (maskSlot >= 0)
	{
		dejudderExtras.dejudderMaskSequence[maskSlot] = bSequence;
		dejudderExtras.dejudderMaskEpoch[maskSlot] = motionValidity.Epoch();
	}
	if (vectorEngine.motionRecoveryLogPending)
	{
		DebugLog::Log("De-judder: estimating again on a fresh contiguous pair");
		vectorEngine.motionRecoveryLogPending = false;
	}
	// The motion source: the optical-flow engine, or the block searches (logged on change).
	{
		const char* source = "block searches (no engine)";
		if (onDemandPair)
		{
			source = dejudder->GlobalFromEngine()
				? "optical-flow engine (computed on demand, camera from the engine)"
				: "optical-flow engine (computed on demand)";
		}
		else if (dejudder->ExternalFlowUsed())
		{
			source = dejudder->GlobalFromEngine()
				? "optical-flow engine (computed ahead, camera from the engine)"
				: "optical-flow engine (computed ahead)";
		}
		else if (dejudder->OpticalFlowUsed())
			source = "optical-flow engine";
		else if (!dejudder->GetSettings().opticalFlow)
			source = "block searches (optical_flow off)";
		else if (dejudder->NoPairAhead())
		{
			const bool deliberateNoAhead = !vectorEngine.motionProducer &&
				(vectorEngine.motionAheadSetting == 0 || vectorEngine.motionLowLatencyNoVectors);
			source = deliberateNoAhead
				? "block searches (no optical-flow look-ahead by setting: motion_ahead_frames 0 or the low-latency path)"
				: "block searches (no optical-flow pair computed ahead)";
		}
		if (motionSourceLogged != source)
		{
			motionSourceLogged = source;
			if (!dejudder->OpticalFlowUsed() && dejudder->GetSettings().opticalFlow && !dejudder->OpticalFlowError().empty())
				DebugLog::Log("De-judder motion: %s - %s", source, dejudder->OpticalFlowError().c_str());
			else
				DebugLog::Log("De-judder motion: %s", source);
		}
		// Silent-fallbacks batch: the matcher standing in for the optical-flow engine is visible.
		const bool flowFailed = !dejudder->OpticalFlowUsed() && !dejudder->ExternalFlowUsed() &&
			!dejudder->OpticalFlowError().empty();
		const bool producerStopped = vectorEngine.motionProducer && !vectorEngine.motionProducer->Running();
		// SK-MV (MV2): the P2m path is shown, with its SPECIFIC cause. A sustained run (longer than the look-ahead depth at the measured
		// rate, never fewer than NoPairTracker::kFloor) or a sustained partial miss ratio is the visible "motion" entry; a single miss (the
		// start-up fill, a refill) is a counter only. A deliberate choice (motion_ahead_frames 0, the low-latency path) is informational
		// (the source log line), never an engaged fallback.
		FallbackCatalog::NoPairCause noPairCause = FallbackCatalog::NoPairCause::None;
		std::string noPairDetail;
		const bool noPairNow = dejudder->GetSettings().opticalFlow && dejudder->NoPairAhead();
		const int noPairDepth = vectorEngine.motionAheadConfigured.load(std::memory_order_acquire);
		if (dejudder->GetSettings().opticalFlow)
			vectorEngine.motionNoPair.Note(noPairNow, noPairDepth);
		else
			vectorEngine.motionNoPair.Reset();
		if (noPairNow)
		{
			if (!vectorEngine.motionProducer && (vectorEngine.motionAheadSetting == 0 || vectorEngine.motionLowLatencyNoVectors))
				noPairCause = FallbackCatalog::NoPairCause::Deliberate;
			else if (!vectorEngine.motionProducer)
			{
				noPairCause = FallbackCatalog::NoPairCause::ProducerNotRunning;
				noPairDetail = vectorEngine.motionProducerStartError.empty() ? std::string("not started yet (waiting for frames ahead)") :
					vectorEngine.motionProducerStartError;
			}
			else if (!vectorEngine.motionProducer->Running())
			{
				noPairCause = FallbackCatalog::NoPairCause::ProducerNotRunning;
				noPairDetail = vectorEngine.motionProducer->Error();
			}
			else if (dejudder->PairSizeMismatch())
				noPairCause = FallbackCatalog::NoPairCause::SizeMismatch;
			else if (vectorEngine.OnDemandLastCause() != FallbackCatalog::NoPairCause::None)
				noPairCause = vectorEngine.OnDemandLastCause();   // W2-C5b: asked on demand; late / unavailable / no budget
			else
				noPairCause = FallbackCatalog::NoPairCause::Missing;
		}
		// The entry stays engaged for as long as the miss is SUSTAINED, with the cause of the last miss: a pair that does arrive in
		// between (a partial ratio) must not toggle it off and on.
		if (noPairCause != FallbackCatalog::NoPairCause::None && noPairCause != FallbackCatalog::NoPairCause::Deliberate)
		{
			vectorEngine.motionNoPairCause = static_cast<unsigned char>(noPairCause);
			vectorEngine.motionNoPairDetail = noPairDetail;
		}
		const bool noPairShown = vectorEngine.motionNoPairCause != 0 && vectorEngine.motionNoPair.Sustained(noPairDepth);
		if (!vectorEngine.motionNoPair.Sustained(noPairDepth) || noPairCause == FallbackCatalog::NoPairCause::Deliberate)
		{
			if (noPairCause == FallbackCatalog::NoPairCause::None || noPairCause == FallbackCatalog::NoPairCause::Deliberate)
				vectorEngine.motionNoPairCause = 0;
			vectorEngine.motionNoPairDetail.clear();
		}
		if (noPairShown)
		{
			noPairCause = static_cast<FallbackCatalog::NoPairCause>(vectorEngine.motionNoPairCause);
			const std::string how = vectorEngine.motionNoPair.Describe(noPairDepth);
			noPairDetail = vectorEngine.motionNoPairDetail.empty() ? how : vectorEngine.motionNoPairDetail + "; " + how;
		}
		std::string motionDetail;
		if (flowFailed)
			motionDetail = dejudder->OpticalFlowError();
		else if (producerStopped)
			motionDetail = vectorEngine.motionProducer->Error();
		else if (noPairShown)
			motionDetail = noPairDetail;
		SyncFallback(FallbackCatalog::Motion(dejudder->GetSettings().opticalFlow, flowFailed, producerStopped,
			motionDetail,
			noPairShown ? noPairCause : FallbackCatalog::NoPairCause::None));
		// SK-MV: the one-engine guard is visible (Ctrl+I / Fallbacks) while more than one Engine session is open on one GPU. Synced here,
		// not in VectorEngineFallbackSync (VectorEngineTests pins that group's exact sync counts, WAIVER-T1-01).
		// L-B4 (BBP-B B3): the matcher built its own luma pyramid because the shared one was not served (visible, never log-only).
		// The id is the catalog's matcher row 13 fallback (ProductCatalog.h, product.motion_warp): one row for one downgrade (LOW-2).
		// The lowRes inner's own decline is included (MED-1).
		const std::string pyramidWhy = dejudder->PyramidFallbackWhy();
		SyncFallback(pyramidWhy.empty() ? FallbackCatalog::Released("product.motion_warp") :
			FallbackCatalog::ProductFallback("product.motion_warp", pyramidWhy));
		SyncFallback(FallbackCatalog::NvofSessions(NvOpticalFlow::Sessions::MostOpenOnOneGpu(NvOpticalFlow::SessionKind::Engine),
			NvOpticalFlow::Sessions::Violations()));
	}
	if (vectorDemand.estimate)
	{
		++vectorEngine.vectorPairs;
		const char* delivered = "matcher";
		if (onDemandPair)
			delivered = "engine on demand";
		else if (dejudder->ExternalFlowUsed())
			delivered = "engine ahead";
		else if (dejudder->OpticalFlowUsed())
			delivered = "engine";
		vectorEngine.NoteVectorsDelivered(delivered);   // VPV-HOOK
	}
	static GeneralRate::LogInterval motionAheadStatsLog = GeneralRate::LogInterval::ForFrames(2400);   // fixed-constant batch B7 2026-10-18: seconds, not frames
	if (vectorEngine.motionProducer && dejudderEstimates + 1 >= 24 && motionAheadStatsLog.DueOr((dejudderEstimates + 1) == 24))   // as the other periodic logs (audit 2026-10-16)
	{
		std::string counts;
		for (size_t n = 0; n < queuedAheadCounts.size(); ++n)
		{
			const unsigned long long c = queuedAheadCounts[n].load(std::memory_order_relaxed);
			if (c) counts += (counts.empty() ? "" : " ") + std::to_string(n) + (n == 9 ? "+" : "") + ":" + std::to_string(c);
		}
		DebugLog::Log("Motion ahead: frames queued ahead when taken (count:frames) %s", counts.c_str());
		const auto ps = vectorEngine.motionProducer->GetStats();
		const unsigned long long handoffs = motionHandoffCount.load(std::memory_order_relaxed);
		const unsigned long long p1Deferred = vectorEngine.motionAheadP1Deferred.load(std::memory_order_relaxed);
		if (p1Deferred > 0)
			DebugLog::Log("Motion ahead: %llu frames, %llu pairs (last %.1f ms, luma %.1f ms, on the worker), %llu dropped; pairs taken %llu, missed %llu, P1 deferred %llu; render-loop hand-off mean %.3f ms, max %.3f ms",
				ps.frames, ps.pairs, ps.lastPairMs, ps.lumaMs, ps.dropped, vectorEngine.motionAheadHits, vectorEngine.motionAheadMisses, p1Deferred,
				handoffs ? motionHandoffTotalMs.load(std::memory_order_relaxed) / handoffs : 0.0, motionHandoffMaxMs.load(std::memory_order_relaxed));
		else
			DebugLog::Log("Motion ahead: %llu frames, %llu pairs (last %.1f ms, luma %.1f ms, on the worker), %llu dropped; pairs taken %llu, missed %llu; render-loop hand-off mean %.3f ms, max %.3f ms",
				ps.frames, ps.pairs, ps.lastPairMs, ps.lumaMs, ps.dropped, vectorEngine.motionAheadHits, vectorEngine.motionAheadMisses,
				handoffs ? motionHandoffTotalMs.load(std::memory_order_relaxed) / handoffs : 0.0, motionHandoffMaxMs.load(std::memory_order_relaxed));
		DebugLog::Log("Motion ahead extras: %.2f ms per pair on the worker; engine trust weights %s; camera from the search when unclear %llu times",
			ps.extrasMs, dejudder->EngineWeightsUsed() ? "applied" : "not applied", dejudder->GlobalFallbacks());
	}
	static GeneralRate::LogInterval estimatesLog = GeneralRate::LogInterval::ForFrames(2400);   // fixed-constant batch B7 2026-10-18: seconds, not frames
	if (estimatesLog.DueOr(++dejudderEstimates == 1))
		DebugLog::Log("De-judder: motion estimated for %llu source frames (%dx%d, %s)",
			dejudderEstimates, dejudderLayout.width, dejudderLayout.height,
			dejudderLayout.rgb ? "RGB, luma from the unpack" : dejudderLayout.lossless422 ? "4:2:2" : "4:2:0");
	return true;
}

// CFA-3B (P3 once per queued pair in the post-present slot; VectorEngineLaneAhead.h): binds the renderer's matcher and its one ahead ring to the
// engine once, then notes the key and the pathway every frame (the engine decides, registers or withdraws the job, holds the lane raise).
// The slot's estimate is the same RunDejudderEstimate on the pair's P13 LUMA views (the P3 matcher reads luma only). With the source warp the
// matcher's own planes are read again later (chroma, the occlusion fill): that needs the render-side upload, so the slot declines there
// (the estimate fails, counted on the P3 ahead status line, and the render estimates as without the slot).
void VpvHostAccess::ImplState::NoteLaneAheadHost()
{
	// Nothing is made, bound or declared while the key resolves off or on the Original pathway;
	// an engine that already holds the job still hears every frame, so it can withdraw it.
	Dejudder::LaneAheadHostGateInput gateIn;
	gateIn.keyText = vpvSettings.motionEstimateAheadSpare.c_str();
	gateIn.autoAccepted = VpMotion::LaneAhead::kAutoAccepted;
	gateIn.dejudderWarpRendered = vpvSettings.dejudderWarpRendered;
	gateIn.interpolating = dejudderPolicy.interpolating;
	gateIn.dejudderExtrasAllowed = dejudderExtrasAllowed;
	gateIn.dejudderGeometryValid = dejudderExtras.dejudderGeometryValid;
	gateIn.dejudderActiveWithMatcher = dejudder != nullptr && dejudderReason == DejudderPolicy::Reason::Active;
	gateIn.originalPathway = pipelineSlots.OriginalPathway();
	gateIn.motionEstimateHeld = MotionEstimateHeld();
	gateIn.vpTimelineActive = vpTimelineActive;
	gateIn.vpPlannedDrawIndex = vpPlannedDrawIndex;
	gateIn.vpPlannedPhaseCount = vpPlannedPhases.size();
	gateIn.repeatNextQueued = repeatNextQueued;
	const Dejudder::LaneAheadHostGateVerdict gate = Dejudder::EvaluateLaneAheadHostGate(gateIn);
	if (gate.wanted && !vectorEngine.LaneAheadEstimateBound())
	{
		vectorEngine.BindLaneAheadRing(&dejudderAhead.MutableRing());
		vectorEngine.BindLaneAheadEstimate([this](const VpMotion::LaneAhead::EntryKey& pair, int, const VpSkeleton::AcquireResult& from,
			const VpSkeleton::AcquireResult& to)
		{
			const pl_tex lumaA = static_cast<pl_tex>(from.gpu.resource);
			const pl_tex lumaB = static_cast<pl_tex>(to.gpu.resource);
			if (!dejudder || !d3d11 || !dejudderLayout.valid || !lumaA || !lumaB)
				return -1.0;
			Dejudder::LaneAheadHostGateInput cbGate;
			cbGate.dejudderWarpRendered = vpvSettings.dejudderWarpRendered;
			cbGate.interpolating = dejudderPolicy.interpolating;
			cbGate.dejudderExtrasAllowed = dejudderExtrasAllowed;
			cbGate.dejudderGeometryValid = dejudderExtras.dejudderGeometryValid;
			cbGate.dejudderActiveWithMatcher = dejudderReason == DejudderPolicy::Reason::Active;
			cbGate.originalPathway = pipelineSlots.OriginalPathway();
			cbGate.vpTimelineActive = vpTimelineActive;
			cbGate.vpPlannedDrawIndex = vpPlannedDrawIndex;
			cbGate.vpPlannedPhaseCount = vpPlannedPhases.size();
			cbGate.repeatNextQueued = repeatNextQueued;
			if (!Dejudder::EvaluateLaneAheadHostGate(cbGate).callbackMayEstimate)
				return -1.0;
			cbGate.motionEstimateHeld = MotionEstimateHeld();
			if (!Dejudder::EvaluateLaneAheadHostGate(cbGate).callbackMayEstimate)
				return -1.0;
			// #1131 #1: preserve the current live (A, B) pair in the matcher snapshot and engine snapshot slot
			// before overwriting the matcher's single live field with (B, C).
			if (dejudderLiveFieldFrom != 0 && dejudderLiveFieldFrom < pair.from)
			{
				if (!dejudder->SnapshotForWarp())
					return -1.0;
				vectorEngine.NoteSnapshotTaken(dejudderLiveFieldFrom);
			}
			const Vpv::Capture::SourcePlaneSet* const factsA = Vpv::Capture::SourcePlanes::FactsOf(from);
			const Vpv::Capture::SourcePlaneSet* const factsB = Vpv::Capture::SourcePlanes::FactsOf(to);
			Dejudder::Planes a;
			a.luma = lumaA;
			a.fullRange = factsA ? factsA->fullRange : dejudderLayout.fullRange;
			Dejudder::Planes b = a;
			b.luma = lumaB;
			b.fullRange = factsB ? factsB->fullRange : dejudderLayout.fullRange;
			const uint64_t slotArea = (lumaA->params.w > 0 && lumaA->params.h > 0)
				? static_cast<uint64_t>(lumaA->params.w) * static_cast<uint64_t>(lumaA->params.h)
				: 0ull;
			vectorEngine.NoteMatcherGpuPassMs(0.0, slotArea, true);
			const auto started = std::chrono::steady_clock::now();
			const bool done = RunDejudderEstimate(a, b, pair.from, pair.to, true);
			if (done && vectorEngine.motionProducer && vectorEngine.motionProducer->Running())
				vectorEngine.PruneBehindRender(pair.from > 1 ? pair.from - 1 : 0);   // the render frame is the pair's A - 1 (adjacent frames)
			const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			return done ? (vectorEngine.LastMatcherGpuPassMs() > 0.0 ? vectorEngine.LastMatcherGpuPassMs() : cpuMs) : -1.0;
		});
	}
	if (gateIn.originalPathway || !d3d11 || !d3d11->gpu)
	{
		// F44 / B4-MED-01: clear board and drop all MO-03 leases immediately on Original pathway, stop, or GPU device loss.
		vectorEngine.SetQueueWindowBoard(nullptr);
	}
	else if (Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand())
	{
		vectorEngine.SetQueueWindowBoard(demand->WindowBoardOf(this));
	}
	else
	{
		// F44 / MO-03: clear board when Demand() is absent so no stale QueueWindowBoard pointer survives.
		vectorEngine.SetQueueWindowBoard(nullptr);
	}
	if (gate.wanted || vectorEngine.LaneAheadEstimateBound())
		vectorEngine.NoteHostLaneAhead(gate.effectiveKey, gateIn.originalPathway, gate.liveOutputsHeld);
}

// Owner 2026-10-13 (estimate ahead): after an extra of A, with C (the
// frame after B) already queued, the next pair (B, C) is estimated in
// that extra's spare refresh, so B's own refresh holds only its render.
// The extras still to come read a copy of (A, B)'s field. Without C, or
// with anything not matching, B is estimated before its render as before.
// renderedPath: the extras of this frame really use the rendered warp (the
// cache exists). With the source warp they read the matcher's live field,
// which an ahead estimate would replace (audit 2026-10-14).
// timing (render-ahead gate, E): the estimate's GPU stages - the snapshot and the
// estimate. The next frame's upload is left out: its CPU copy runs between the
// timestamps with the GPU idle and was measured as GPU time (p95 20-37 ms on a
// 3050 Ti for an estimate of a few ms; render-ahead follow-up 2026-10-17).
// forEntranceOnce: B3's B ahead (any path: its consumers read the snapshot; ProcessedB).
bool VpvHostAccess::ImplFn::EstimateAhead(
	VpvHostAccess::ImplState& self,
	uint64_t sourceSequence,
	uint64_t nextSourceSequence,
	bool renderedPath,
	Vpv::Dejudder::FrameGpuTimingScope* timing,
	bool forEntranceOnce)
{
	// CFA-3B: while the post-present slot owns the pairs the render-side ahead is held back (counted on the P3 ahead line); it runs again as
	// the visible fallback the moment the slot stops producing. B3's entrance ahead is another use of the schedule and is left alone.
	if (!forEntranceOnce && self.vectorEngine.LaneAheadSupersedesPrivate())
		return false;
	::Dejudder::AheadSchedule::Conditions c;
	c.enabled = self.vpvSettings.dejudderEstimateAhead && !self.MotionEstimateHeld();   // fix soak-shader: no compile on demand while held
	c.renderedWarp = forEntranceOnce || (self.vpvSettings.dejudderWarpRendered && renderedPath);
	c.active = self.dejudder && self.dejudderReason == DejudderPolicy::Reason::Active &&
		self.dejudderNextTextures[0] && (self.dejudderNextTextures[1] || self.dejudderLayout.rgb);
	c.source = sourceSequence;
	c.next = nextSourceSequence;
	c.after = self.dejudderAheadPayload ? self.dejudderAheadPayloadSequence : 0;
	c.estimated = self.dejudderEstimatedSequence;
	c.layoutMatches = self.dejudderAheadPayload && self.dejudderLayout.valid &&
		Vpv::Capture::BytesOf(*self.dejudderAheadPayload) == self.dejudderLayout.pixelBytes &&
		Vpv::Capture::IsRaw(*self.dejudderAheadPayload) == self.dejudderLayout.raw &&
		(!self.dejudderLayout.raw || Vpv::Capture::RawEncodingOf(*self.dejudderAheadPayload) == self.dejudderLayout.rawEncoding) &&
		Vpv::Capture::DvTunnelRawOf(*self.dejudderAheadPayload) == self.dejudderLayout.dvTunnelRaw &&
		self.dejudderAheadPayload->contract.sampleRange == self.dejudderLayout.contract.sampleRange &&
		self.dejudderAheadPayload->contract.colorDepth == self.dejudderLayout.contract.colorDepth &&
		self.dejudderAheadPayload->contract.bitShift == self.dejudderLayout.contract.bitShift;
	::Dejudder::AheadSchedule::Steps steps;
	steps.snapshot = [&self, timing]()
	{
		if (timing) timing->BeginStage(AlphaD3D11FrameGpuTimer::Stage::CoreRender);
		const bool done = self.dejudder->SnapshotForWarp();
		if (done) self.vectorEngine.NoteSnapshotTaken(self.dejudderLiveFieldFrom);
		if (timing) timing->EndStage();
		return done;
	};
	steps.uploadAfter = [&self]() { return VpvImpl::UploadDejudderPlanes(self, self.dejudderAheadPayload, self.dejudderAheadTextures, &self.dejudderAheadUpload,
		self.dejudderAheadPayloadSequence); };
	steps.estimate = [&self, timing, sourceSequence](uint64_t bSequence, uint64_t cSequence)
	{
		::Dejudder::Planes b, c;
		b.luma = self.dejudderNextTextures[0];
		b.chroma = self.dejudderLayout.rgb ? nullptr : self.dejudderNextTextures[1];
		b.chromaShiftX = 1;
		b.chromaShiftY = self.dejudderLayout.lossless422 ? 0 : 1;
		b.fullRange = self.dejudderLayout.fullRange;
		c = b;
		c.luma = self.dejudderAheadTextures[0];
		c.chroma = self.dejudderLayout.rgb ? nullptr : self.dejudderAheadTextures[1];
		if (timing) timing->BeginStage(AlphaD3D11FrameGpuTimer::Stage::CoreRender);
		const bool done = self.RunDejudderEstimate(b, c, bSequence, cSequence, true);   // ahead: EstimateContext::ahead for the K4 hook
		if (timing) timing->EndStage();
		// GEM-W1A N1: doc 91's 3-behind rule in estimate-ahead mode too (the regular estimate, which prunes, is skipped for a pair
		// estimated ahead). Pruned at the RENDER frame (c.source), never at b: that would drop the render frame's pair.
		if (self.vectorEngine.motionProducer && self.vectorEngine.motionProducer->Running())
			self.vectorEngine.PruneBehindRender(sourceSequence);
		return done;
	};
	return self.dejudderAhead.TryAhead(c, steps);
}
