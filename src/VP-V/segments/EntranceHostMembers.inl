// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P4-5 (doc 52 section 4.1 items a, b): the entrance host's B3 helpers (entrance_once field ahead, the phase picture, the de-judder
// extra), the source-resolution crossfade mix and the entrance GPU drain call, moved VERBATIM out of LibplaceboVideoRenderer.cpp
// (only the signatures gained the LibplaceboVideoRenderer::Impl:: qualification; default arguments stay on the declarations in Impl).
// Out-of-line member definitions of the renderer's Impl: included ONCE by LibplaceboVideoRenderer.cpp right after the Impl struct; not a
// stand-alone header. Render thread (renderMutex held), as before.
#pragma once

void VpvHostAccess::ImplFn::DrainEntranceBeforeRender(VpvHostAccess::ImplState& self)
{
	EntranceGpuDrain::Mode mode = EntranceGpuDrain::Mode::Off;
	if (!self.pipelineSlots.OriginalPathway())
		EntranceGpuDrain::Parse(self.vpvSettings.entranceGpuDrain, mode);
	pl_gpu gpu = self.d3d11 ? self.d3d11->gpu : nullptr;
	std::string summary;
	self.entranceDrain.BeforeRender(
		gpu ? mode : EntranceGpuDrain::Mode::Off,
		self.pipelineSlots.Runs(PipelineSlots::Id::ScalingRebase),
		[gpu]() { pl_gpu_flush(gpu); },
		[gpu]() { pl_gpu_finish(gpu); },
		&summary);
	if (!summary.empty())
		DebugLog::Log("%s", summary.c_str());
}

bool VpvHostAccess::ImplState::EntranceOnceFieldAhead(uint64_t aSequence, uint64_t bSequence, std::string& why)
{
	if (!dejudder)
	{
		why = "no motion estimate";
		return false;
	}
	if (EntranceOnceSnapshotFor(aSequence) && dejudderLiveFieldFrom == bSequence)
		return true;   // already estimated ahead for this A
	if (entranceOnceAheadFailedFor == aSequence)
	{
		why = entranceOnceAheadFailure;   // tried once for this A (never every refresh)
		return false;
	}
	const bool snapshotInUse = VpvImpl::EstimateAhead(*this, aSequence, bSequence, true, nullptr, true);
	if (snapshotInUse)
	{
		entranceOnceSnapFor = aSequence;
		entranceOnceSnapEpoch = motionValidity.Epoch();
		entranceOnceAheadNow = true;
	}
	if (snapshotInUse && dejudderAhead.LastReason() == Dejudder::AheadSchedule::Reason::Ahead && dejudderLiveFieldFrom == bSequence)
		return true;
	why = Dejudder::AheadSchedule::Name(dejudderAhead.LastReason());
	// A failure after the snapshot (upload, estimate) is not retried for this A (it would redo
	// the copy every refresh); a skip before it (C not queued yet) is retried on the next picture.
	if (snapshotInUse)
	{
		entranceOnceAheadFailedFor = aSequence;
		entranceOnceAheadFailure = why;
	}
	return false;
}

bool VpvHostAccess::ImplFn::EntranceOncePhasePicture(
	VpvHostAccess::ImplState& self,
	const pl_frame& source,
	uint64_t sequence,
	uint64_t nextSequence,
	const pl_frame* image,
	pl_frame& frame,
	const EntranceSegment::OwnedEntrance** heldA)
{
	self.entrance.SetCurrentA(sequence);
	if (heldA) *heldA = nullptr;
	self.dejudderExtras.entranceOnceInterpFailed = false;
	if (self.EntranceOnceCrossfading())
	{
		self.entrance.OnceFallback("source-resolution crossfade");
		return false;
	}
	const EntranceSegment::OwnedEntrance* pa = self.entrance.ProcessedA(source, sequence, nextSequence, image);
	if (!pa)
		return false;
	pl_frame rawB = source;
	rawB.planes[0].texture = self.vpPhaseB.luma;
	rawB.planes[1].texture = self.vpPhaseB.chroma;
	EntranceSegment::OfferBPlanes(&self, nextSequence, self.pictureProcessingEpoch, rawB);
	const EntranceSegment::OwnedEntrance* pb = self.entrance.ProcessedB(rawB, nextSequence, sequence);
	// (i) the estimate ahead replaced the live (A, B) field: A's picture reads the snapshot.
	if (self.vpPhaseVectors && self.EntranceOnceSnapshotFor(sequence) && self.dejudderLiveFieldFrom != sequence)
	{
		const auto snapSet = self.vectorEstimate.Snapshot();   // P5c: R4 of the P3 field view
		self.vpPhaseMotion.field = snapSet.Field();
		self.vpPhaseMotion.frameTrust = snapSet.FrameTrust();
		self.vpPhaseMotion.subField = snapSet.SubField();
	}
	if (heldA && !pa->identity) *heldA = pa;
	if (!pb)
		return false;
	if (pa->identity && pb->identity)
		return false;   // no stage changes the picture: today's path draws the same picture
	const pl_frame drawnA = EntranceSegment::OwnedFrame(*pa, source), drawnB = EntranceSegment::OwnedFrame(*pb, rawB);
	if (drawnA.num_planes != 2 || drawnB.num_planes != 2)
	{
		self.entrance.OnceFallback("processed picture not in two planes");
		return false;
	}
	if (self.entrance.ForcedFallback())
	{
		self.entrance.OnceFallback("test: forced late fallback");
		return false;
	}
	::Dejudder::Planes a = self.vpPhaseA, b = self.vpPhaseA, out;
	a.luma = drawnA.planes[0].texture;
	a.chroma = drawnA.planes[1].texture;
	b.luma = drawnB.planes[0].texture;
	b.chroma = drawnB.planes[1].texture;
	// W23-IR-H4 + W6-CARBON HIGH-03: processed S1 planes with camera P7/P8/P9 homography & labels (gated on camera_use_dejudder).
	FastObjects::FastObjectTrackSet foTracks;
	const FastObjects::FastObjectTrackSet* foPtr =
		(self.fastObjectsHost.Active() && self.fastObjectsHost.TrackSetForFrame(sequence, foTracks))
		? &foTracks : nullptr;
	float foCropX = 0.0f, foCropY = 0.0f;
	Vpv::MotionHost::ProcessedPlaneCropOriginInSourcePx(
		source.crop, self.vpPhaseA.luma ? self.vpPhaseA.luma->params.w : 0, self.vpPhaseA.luma ? self.vpPhaseA.luma->params.h : 0,
		drawnA.crop, a.luma ? a.luma->params.w : 0, a.luma ? a.luma->params.h : 0,
		foCropX, foCropY);
	if (!self.d3d11 || !self.d3d11->gpu || !self.vpPhaseA.luma)
	{
		self.entrance.OnceFallback("interpolation on the processed planes skipped (missing GPU device or phase-A luma)");
		if (heldA) *heldA = pa;
		self.dejudderExtras.entranceOnceInterpFailed = true;
		return false;
	}
	const bool ran = Vpv::MotionHost::RunEntranceOncePhaseInterpolationHost(
		&self, self.frameInterpolator, self.log, self.d3d11->gpu,
		self.vpvSettings, a, b, self.vpPhaseMotion, self.vpPhaseT, out,
		self.vpPhaseA.luma->params.w, self.vpPhaseA.luma->params.h,
		self.vectorEngine, sequence, nextSequence, foPtr, foCropX, foCropY);
	self.SyncFallback(self.dejudderExtras.motionConsumerFailures.Note(GetTickCount64(), ran ? nullptr : "interpolation failed"));
	const std::string bmWhy = self.frameInterpolator ? self.frameInterpolator->LastBandMemoFallback() : std::string();
	self.SyncFallback(bmWhy.empty()
		? FallbackCatalog::Released("product.interpolator")
		: FallbackCatalog::ProductFallback("product.interpolator", bmWhy));
	if (!ran)
	{
		self.entrance.OnceFallback("interpolation on the processed planes failed (" + self.frameInterpolator->LastError() + ")");
		if (heldA) *heldA = pa;
		self.dejudderExtras.entranceOnceInterpFailed = true;
		return false;
	}
	frame = drawnA;
	frame.planes[0].texture = out.luma;
	frame.planes[1].texture = out.chroma;
	self.entrance.OnceWorking();
	return true;
}

bool VpvHostAccess::ImplFn::EntranceOnceExtra(
	VpvHostAccess::ImplState& self,
	const pl_frame& image,
	uint64_t sequence,
	uint64_t nextSequence,
	bool interpolating,
	const ::Dejudder::Planes& a,
	::Dejudder::Planes& processedA,
	::Dejudder::Planes& processedB,
	const pl_frame*& processedFrame)
{
	processedFrame = nullptr;
	self.entrance.SetCurrentA(sequence);
	self.ReleaseFallback("entrance once fill");   // engaged again below only when this extra warps processed planes
	if (self.EntranceOnceCrossfading())
	{
		self.entrance.OnceFallback("source-resolution crossfade");
		return false;
	}
	if (image.num_planes != 2 || image.planes[0].texture != a.luma || image.planes[1].texture != a.chroma)
	{
		self.entrance.OnceFallback("composed picture");
		return false;
	}
	const EntranceSegment::OwnedEntrance* pa = self.entrance.ProcessedA(image, sequence, nextSequence, &image);
	if (!pa)
		return false;
	const EntranceSegment::OwnedEntrance* pb = nullptr;
	if (interpolating)
	{
		if (!self.dejudderNextTextures[0] || !self.dejudderNextTextures[1])
		{
			self.entrance.OnceFallback("the next frame's planes are not uploaded");
			return false;
		}
		pl_frame rawB = image;
		rawB.planes[0].texture = self.dejudderNextTextures[0];
		rawB.planes[1].texture = self.dejudderNextTextures[1];
		EntranceSegment::OfferBPlanes(&self, nextSequence, self.pictureProcessingEpoch, rawB);
		pb = self.entrance.ProcessedB(rawB, nextSequence, sequence);
		if (!pb)
			return false;
	}
	if (pa->identity && (!pb || pb->identity))
		return false;   // no stage changes the picture: today's path draws the same picture
	self.entranceOnceExtraFrame = EntranceSegment::OwnedFrame(*pa, image);
	pl_frame drawnB{};
	if (pb)
	{
		pl_frame rawB = image;
		rawB.planes[0].texture = self.dejudderNextTextures[0];
		rawB.planes[1].texture = self.dejudderNextTextures[1];
		drawnB = EntranceSegment::OwnedFrame(*pb, rawB);
	}
	if (self.entranceOnceExtraFrame.num_planes != 2 || (pb && drawnB.num_planes != 2))
	{
		self.entrance.OnceFallback("processed picture not in two planes");
		return false;
	}
	processedA = a;
	processedA.luma = self.entranceOnceExtraFrame.planes[0].texture;
	processedA.chroma = self.entranceOnceExtraFrame.planes[1].texture;
	if (pb)
	{
		processedB = a;
		processedB.luma = drawnB.planes[0].texture;
		processedB.chroma = drawnB.planes[1].texture;
	}
	// Audit MED 5: the source warp's occlusion fill reads B at the estimate size; on processed
	// planes it is off - shown, never silent.
	if (!interpolating && self.dejudder && self.dejudder->GetSettings().occlusionFill)
		self.EngageFallback("entrance once fill", "the source warp's occlusion fill is off on processed planes");
	else
		self.ReleaseFallback("entrance once fill");
	processedFrame = &self.entranceOnceExtraFrame;
	return true;
}

bool VpvHostAccess::ImplFn::RenderCrossfadeMix(
	VpvHostAccess::ImplState& self,
	const pl_frame& from,
	const pl_frame& to,
	const pl_frame& destination,
	const pl_render_params& parameters,
	const pl_color_space* historyColor,
	double weight)
{
	if (self.d3d11 && self.d3d11->gpu)
	{
		const double nowSeconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		self.crossfadeMixer.TickIdle(self.d3d11->gpu, true, nowSeconds);
	}
	const pl_hook* late = self.extendedRangeHooks.LateRestore();
	const float fromW = std::fabs(from.crop.x1 - from.crop.x0);
	const float fromH = std::fabs(from.crop.y1 - from.crop.y0);
	const float toW = std::fabs(to.crop.x1 - to.crop.x0);
	const float toH = std::fabs(to.crop.y1 - to.crop.y0);
	const bool branchScalingDiffers =
		self.rebaseFromFactor != self.rebaseFactor ||
		self.rebaseFromFactorX != self.rebaseFactorX ||
		std::fabs(fromW - toW) > 0.5f ||
		std::fabs(fromH - toH) > 0.5f;
	bool ok = false;
	if (branchScalingDiffers)
	{
		std::vector<const pl_hook*> fromHooks(
			parameters.hooks,
			parameters.hooks + (parameters.hooks ? parameters.num_hooks : 0));
		const float dstW = std::fabs(destination.crop.x1 - destination.crop.x0);
		const float dstH = std::fabs(destination.crop.y1 - destination.crop.y0);
		const AdaptiveDownscale::UpscaleAxes fromAxes =
			AdaptiveDownscale::UpscaleAxesOf(fromW, fromH, dstW, dstH);
		// Stateful single-instance AdaptiveDownscale hooks belong to `to`'s registered geometry.
		const pl_hook* const adMeasure = self.adaptiveDownscale.Measure();
		const pl_hook* const adBlend = self.adaptiveDownscale.Blend();
		bool strippedBlend = false;
		fromHooks.erase(
			std::remove_if(fromHooks.begin(), fromHooks.end(),
				[&](const pl_hook* hk) {
					if (hk == adMeasure)
						return true;
					if (hk == adBlend)
					{
						strippedBlend = true;
						return true;
					}
					if ((!fromAxes.any || fromAxes.oneAxis) && self.customHooks.IsPrescalerHook(hk))
						return true;
					return false;
				}),
			fromHooks.end());
		if (fromAxes.any && !fromAxes.oneAxis && self.adaptiveStage.DroppedPrescalers() > 0)
		{
			std::vector<const pl_hook*> rebuilt;
			rebuilt.reserve(fromHooks.size() + self.userFrameHooks.size());
			bool insertedPrescalers = false;
			for (const pl_hook* hk : fromHooks)
			{
				if (!insertedPrescalers && hk &&
					(static_cast<unsigned>(hk->stages) &
						static_cast<unsigned>(PL_HOOK_POST_KERNEL | PL_HOOK_PRE_OUTPUT | PL_HOOK_OUTPUT)) != 0)
				{
					for (const pl_hook* uh : self.userFrameHooks)
						if (self.customHooks.IsPrescalerHook(uh) &&
							std::find(fromHooks.begin(), fromHooks.end(), uh) == fromHooks.end())
							rebuilt.push_back(uh);
					insertedPrescalers = true;
				}
				rebuilt.push_back(hk);
			}
			if (!insertedPrescalers)
			{
				for (const pl_hook* uh : self.userFrameHooks)
					if (self.customHooks.IsPrescalerHook(uh) &&
						std::find(fromHooks.begin(), fromHooks.end(), uh) == fromHooks.end())
						rebuilt.push_back(uh);
			}
			fromHooks.swap(rebuilt);
		}
		if (strippedBlend)
		{
			for (const pl_hook* hk : fromHooks)
				CustomHookChain::SetHookParameter(hk, "vp_grain_strength", 0.0);
		}
		ChromaUpscale::ApplyCflHookOffsets(from, fromHooks, self.shaderSelection.requested,
			self.pipelineSlots.OriginalPathway());
		pl_render_params fromParameters = parameters;
		fromParameters.disable_linear_scaling = self.renderParams.disable_linear_scaling;
		fromParameters.sigmoid_params = self.renderParams.sigmoid_params;
		fromParameters.upscaler = self.renderParams.upscaler;
		fromParameters.downscaler = self.renderParams.downscaler;
		const bool scalingSlotRuns = self.pipelineSlots.Runs(PipelineSlots::Id::ScalingOutput);
		if (scalingSlotRuns && self.vpvSettings.downscaleLight == "gamma" &&
			DownscaleLight::Downscales(from.crop, destination.crop))
		{
			fromParameters.disable_linear_scaling = true;
		}
		if (scalingSlotRuns && AdaptiveDownscaleStage::UseVpvDefaultDownscaler(
				self.pipelineSlots.OriginalPathway(),
				self.activeSettings.downscaler,
				self.activeSettings.quality))
		{
			fromParameters.downscaler = &pl_filter_lanczos;
		}
		if (scalingSlotRuns && self.vpvSettings.adaptiveUpscale && fromAxes.any)
		{
			if (parameters.upscaler != self.renderParams.upscaler)
				fromParameters.upscaler = parameters.upscaler;
			if (self.vpvSettings.upscaleLight == "gamma")
				fromParameters.disable_linear_scaling = true;
			else
				fromParameters.sigmoid_params = nullptr;
		}
		fromParameters.hooks = fromHooks.empty() ? nullptr : fromHooks.data();
		fromParameters.num_hooks = static_cast<int>(fromHooks.size());
		ok = (self.d3d11 && self.d3d11->gpu) &&
			self.crossfadeMixer.RenderFrom(self.renderer, self.d3d11->gpu, from, destination, fromParameters, late);
		if (strippedBlend)
		{
			const double toGrainStrength = (self.adaptiveStage.UpscaleThisFrame() &&
				(self.vpvSettings.adaptiveUpscaleSuperresScale || self.adaptiveStage.OneAxisThisFrame())) ? 1.0 : 0.0;
			for (const pl_hook* hk : self.frameHooks)
				CustomHookChain::SetHookParameter(hk, "vp_grain_strength", toGrainStrength);
		}
	}
	else
	{
		ChromaUpscale::ApplyCflHookOffsets(from, self.frameHooks, self.shaderSelection.requested,
			self.pipelineSlots.OriginalPathway());
		ok = (self.d3d11 && self.d3d11->gpu) &&
			self.crossfadeMixer.RenderFrom(self.renderer, self.d3d11->gpu, from, destination, parameters, late);
	}
	ChromaUpscale::ApplyCflHookOffsets(to, self.frameHooks, self.shaderSelection.requested,
		self.pipelineSlots.OriginalPathway());
	if (ok)
	{
		std::vector<const pl_hook*> mixed = self.crossfadeMixer.WithMix(parameters.hooks, parameters.num_hooks, late, weight);
		// The mix is a texture-input PRE_OUTPUT hook: libplacebo 7.360 then drops the output
		// encoding unless the repair runs first at OUTPUT (OutputEncodingRepair.h).
		// VPV-FALLBACK crossfade-output-repair: OutputEncodingRepair::Needed query; disabled/failed hooks surface via ReportRenderErrors() and crossfadeMixer.Failures()
		const pl_render_errors errors = pl_renderer_get_errors(self.renderer);
		if (std::find(mixed.begin(), mixed.end(), self.outputEncodingRepair.Get()) == mixed.end() &&
			OutputEncodingRepair::Needed(mixed, &errors, destination.lut ? destination.lut_type : PL_LUT_UNKNOWN,
				&self.outputFinish.RepairLatch()))
		{
			self.outputEncodingRepair.SetTarget(destination.repr);
			mixed.insert(mixed.begin(), self.outputEncodingRepair.Get());
			self.NoteEncodingRepairActive(destination.repr);
		}
		pl_render_params withMix = parameters;
		withMix.hooks = mixed.data();
		withMix.num_hooks = static_cast<int>(mixed.size());
		const unsigned long long before = self.crossfadeMixer.Mixed();
		++self.rebaseFadeRender;
		{
			// D6 #4: merge output segments strictly around the leaf render call after WithMix + OutputEncodingRepair dedup.
			OutputSegments::Merger::Scope mergedMix(self.outputMerger.get(), withMix, &errors);
			ok = Vpv::TemporalHistoryColor::RenderWithHistoryColor(
					self.temporalRenderer, self.renderer, to, destination, withMix, self.pictureProcessingEpoch, historyColor) &&
				self.crossfadeMixer.Mixed() > before;
		}
		if (!ok)
			self.crossfadeMixer.DiscardCaptured();
	}
	const int state = ok ? 1 : 0;
	if (state != self.crossfadeMixLogged)
	{
		self.crossfadeMixLogged = state;
		if (ok)
			DebugLog::Log("Source resolution crossfade: mixed in the output signal domain (VP hooks; BTB/WTW carried, "
				"the late restore per path)");
		else
			DebugLog::Log("Source resolution crossfade: VP's signal-domain mix failed (%llu failures); libplacebo's frame "
				"mixer instead (it clips BTB while the fade runs)", self.crossfadeMixer.Failures());
	}
	self.SyncFallback(FallbackCatalog::CrossfadeMix(!ok, false, self.crossfadeMixer.Failures()));
	return ok;
}

// S3 frame draw helper (called by NlsHookRecovery::Render on VP-V pathway, including NLS retry).
// Double-guarded against OriginalPathway() (Section 9 Catch #1).
bool VpvHostAccess::DrawFrame(
	void* h,
	const pl_frame& source,
	const pl_frame& destination,
	pl_render_params& parameters,
	const pl_frame& image,
	uint64_t sourceSequence,
	bool cadenceRepeat)
{
	VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(h);
	if (s.pipelineSlots.OriginalPathway())
		return s.temporalRenderer.Render(
			s.renderer, source, destination, parameters, s.pictureProcessingEpoch);
	const bool fadeActive = s.rebaseFade < 1.0;
	if (s.vpvSettings.efficiencyFixes && s.d3d11 && s.d3d11->gpu && (fadeActive || s.crossfadeMixer.HasTextures()))
	{
		const double nowSeconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		s.crossfadeMixer.TickIdle(s.d3d11->gpu, fadeActive, nowSeconds);
	}
	// NLS retry: Bill nulls the hook list; keep every hook except the failed NLS one (before OnDraw reads the list).
	s.nlsRetryHooks.WithdrawOnly(parameters);
	const uint64_t nextSourceSequence = s.dejudderNextSourceSequence;
	s.outputFinish.OnDraw(parameters, s.dejudderMaskParamSet);
	pl_frame blankedDest = destination;
	s.ApplyEdgeBlankingToTargetCrop(blankedDest);
	pl_frame destWithToast = blankedDest;
	Vpv::Diagnostics::ActivityToastGpu::ReattachOnRetry(&s, false, blankedDest, destWithToast);
	// D6 #4: keep hooks unmerged through TryDrawRepeat, contrast-recovery warmup contract inspection,
	// and RenderCrossfadeMix hook edits; apply OutputSegments::Merger::Scope strictly at leaf renders.
	// WP-24 repeat reuse, call 2 of 3 (upstreamable): a reusable repeat runs the OUTPUT stage only.
	if (!s.contrastRecoveryWarmupHeld && !s.contrastRecoveryWarmup.Pending() &&
		s.repeatReuse.TryDrawRepeat(s.repeatReuse.Key(), s.renderer, destWithToast, parameters))
		return true;
	// L2 Stage B: RAII guard restores parameters.color_map_params on every exit path from DrawFrame.
	struct ColorMapRestore
	{
		pl_render_params& params;
		const pl_color_map_params* saved;
		explicit ColorMapRestore(pl_render_params& p) : params(p), saved(p.color_map_params) {}
		~ColorMapRestore() { params.color_map_params = saved; }
	} colorMapRestore(parameters);
	auto applyContrastRecoveryWarmup = [&](const pl_frame& postEntranceFrame)
	{
		if (!parameters.color_map_params || !s.d3d11 || !s.d3d11->gpu || !s.d3d11->device)
			return;
		const float wantRecovery = parameters.color_map_params->contrast_recovery;
		const float smoothness = parameters.color_map_params->contrast_smoothness;
		const bool wantActive = VpContrastRecoveryWarmup::EffectiveContrastRecoveryActive(wantRecovery, smoothness);
		const VpContrastRecoveryWarmup::Context crCtx{
			postEntranceFrame, destWithToast, parameters, s.d3d11->device, s.cache,
			s.shaderCacheEnabled, s.nlsPreparationNoCompute
		};
		VpContrastRecoveryWarmup::SteadyHookFacts steadyHooks;
		steadyHooks.dejudderCacheHook = s.dejudderExtras.dejudderCache.Hook();
		steadyHooks.occlusionMaskHook = s.occlusionMaskHook.Get();
		const bool extrasConfigured = s.vpvSettings.dejudderStrength > 0.0 || s.vpvSettings.dejudderStrengthEven > 0.0;
		const bool interpOff = s.vpvSettings.interpolation == decltype(s.vpvSettings.interpolation)::Off;
		const bool nlsMapped = !s.vpNlsHook || s.KnownNlsMapping().valid;
		steadyHooks.steadyDejudderCache = extrasConfigured && s.vpvSettings.dejudderWarpRendered && interpOff && nlsMapped;
		steadyHooks.steadyOcclusionMask = extrasConfigured && s.vpvSettings.occlusionMask && !s.vpNlsHook;
		std::vector<const pl_hook*> steadyChain;
		for (int hi = 0; parameters.hooks && hi < parameters.num_hooks; ++hi)
		{
			const pl_hook* hk = parameters.hooks[hi];
			if (!hk || hk == s.outputEncodingRepair.Get() || hk == steadyHooks.dejudderCacheHook || hk == steadyHooks.occlusionMaskHook)
				continue;
			steadyChain.push_back(hk);
		}
		if (steadyHooks.steadyDejudderCache && steadyHooks.dejudderCacheHook)
			steadyChain.push_back(steadyHooks.dejudderCacheHook);
		if (steadyHooks.steadyOcclusionMask && steadyHooks.occlusionMaskHook)
			steadyChain.push_back(steadyHooks.occlusionMaskHook);
		steadyHooks.steadyEncodingRepair = OutputEncodingRepair::Needed(
			steadyChain, nullptr, destWithToast.lut ? destWithToast.lut_type : PL_LUT_UNKNOWN);
		const VpContrastRecoveryWarmup::Controller::Outcome crWarm = s.contrastRecoveryWarmup.Evaluate(
			s.nlsPreparationRevision, wantRecovery, crCtx, [&]() {
				return VpContrastRecoveryWarmup::BuildContract(
					s.nlsPreparationRevision, postEntranceFrame, destWithToast, parameters,
					parameters.hooks, parameters.num_hooks, s.outputEncodingRepair.Get(),
					wantActive, s.temporalRenderer.Active(), wantRecovery, &steadyHooks);
			});
		s.contrastRecoveryWarmupHeld = crWarm.hold;
		if (crWarm.hold)
		{
			s.contrastRecoveryHeldColorMap = *parameters.color_map_params;
			s.contrastRecoveryHeldColorMap.contrast_recovery = crWarm.heldRecovery;
#if defined(VP_LIBPLACEBO_BETA)
			if (crWarm.hasHeldFilmStrength)
				s.contrastRecoveryHeldColorMap.film_strength = crWarm.heldFilmStrength;
#endif
			parameters.color_map_params = &s.contrastRecoveryHeldColorMap;
		}
		if (crWarm.fallbackChanged)
			s.SyncFallback(crWarm.fallback);
	};
	// Stage 12 step A: the planes libplacebo samples, re-based.
	pl_frame frame = source;
	// Bill merge (owner decision 1, TemporalHistoryPolicy): Bill's temporal renderer
	// renders its own captured history; the entrance stages do not run on its draws and
	// it gets the captured picture's own crop (never a re-based one).
	auto applyStartupHoldBlack = [&](bool ok) -> bool
	{
		if (ok && s.startupHoldBlack && s.d3d11 && s.d3d11->gpu)
		{
			const float black[3] = { 0.0f, 0.0f, 0.0f };
			pl_frame_clear(s.d3d11->gpu, &destWithToast, black);
		}
		return ok;
	};
	if (!s.s3Frame.temporalEntrance.runEntrance)
	{
		applyContrastRecoveryWarmup(frame);
		OutputSegments::Merger::Scope mergedOutput(s.outputMerger.get(), parameters, &s.s3Frame.renderErrors);
		return applyStartupHoldBlack(Vpv::TemporalHistoryColor::RenderWithHistoryColor(
			s.temporalRenderer, s.renderer, frame, destWithToast, parameters, s.pictureProcessingEpoch,
			s.s3Frame.extendedRangeRelabelled ? &source.color : nullptr));
	}
	// Stage B: the picture at this refresh's phase in place of A's planes (a
	// composed picture keeps A: hold). Everything after runs on it unchanged.
	s.entrance.NoteSourceFrame(sourceSequence);
	// B3 (pipeline_entrance_once): the picture from the processed A and B, no stages after.
	bool entranceOnceDone = false;
	// Audit HIGH 1: B was processed as its own A - A's pictures must not advance the
	// stateful stages again (the per-picture path for any late fallback).
	auto bAsADone = [&]()
	{
		return s.EntranceOnce() && s.entrance.BAsAFor() == sourceSequence;
	};
	bool bAlreadyA = bAsADone();
	const bool phasePicture = s.DrawVpPhasePicture(
		source, image, frame, sourceSequence, nextSourceSequence,
		entranceOnceDone, bAlreadyA, bAsADone);
	// Latch review 2026-10-17: during a crossfade the path being left, drawn with the
	// other's weight (below); the frame before the entrance stages is kept for it.
	const pl_frame unrebased = frame;
	if (!entranceOnceDone)
	{
		EntranceSegment::Request rq;
		rq.sequence = sourceSequence;
		rq.source = &source;
		rq.image = &image;
		rq.nextSequence = nextSourceSequence;
		rq.phasePicture = phasePicture;
		rq.cadenceRepeat = cadenceRepeat;
		rq.perPicture = bAlreadyA && phasePicture;
		(void)s.entrance.Run(rq, frame);
	}
	// Evaluate L2 Stage B contrast-recovery warm-up and post-entrance CfL chroma siting offsets against the final post-entrance frame.
	applyContrastRecoveryWarmup(frame);
	// 2026-12-26 RELEASE: suppress libplacebo CfL subsampled chroma shift when slot 120 already delivered
	// full-size zero-shift chroma, and explicitly zero any stale chroma_offset_x/y on active hooks.
        if (s.bypassLibplaceboChromaShift && !s.pipelineSlots.OriginalPathway())
	{
                const bool skipX = ChromaUpscale::RuleSetsCflParam(s.shaderSelection.requested, "chroma_offset_x");
                const bool skipY = ChromaUpscale::RuleSetsCflParam(s.shaderSelection.requested, "chroma_offset_y");
                if (!skipX || !skipY)
		{
                        for (const pl_hook* hook : s.frameHooks)
                        {
                                if (!skipX)
                                        CustomHookChain::SetHookParameter(hook, "chroma_offset_x", 0.0);
                                if (!skipY)
                                        CustomHookChain::SetHookParameter(hook, "chroma_offset_y", 0.0);
                        }
		}
	}
	else
	{
		ChromaUpscale::ApplyCflHookOffsets(frame, s.frameHooks, s.shaderSelection.requested,
			s.pipelineSlots.OriginalPathway());
	}
	if (s.rebaseFade < 1.0 && !s.temporalRenderer.Active())
	{
		pl_frame from = unrebased;
		EntranceSegment::Request fromRq;
		fromRq.path = EntranceSegment::Path::CrossfadeFrom;
		fromRq.sequence = sourceSequence;
		if (s.rebaseFromKernelOverride)
		{
			fromRq.hasKernelOverride = true;
			fromRq.kernelOverride = s.rebaseFromKernel;
		}
		const bool fromReady = s.entrance.Run(fromRq, from);
		VpvImpl::DrainEntranceBeforeRender(s);
		if (fromReady)
		{
			if (VpvImpl::RenderCrossfadeMix(
					s, from, frame, destWithToast, parameters,
					s.s3Frame.extendedRangeRelabelled ? &source.color : nullptr,
					s.rebaseFade))
				return applyStartupHoldBlack(true);
			// The fallback: libplacebo's frame mixer (linear light: BTB clipped while it runs).
			float timestamps[2];
			SourceResolutionMonitor::Monitor::FadeMixTimestamps(s.rebaseFade, timestamps);
			const pl_frame* frames[2] = { &from, &frame };
			++s.rebaseFadeRender;
			const uint64_t signatures[2] = {
				(s.rebaseFadeRender << 1) | 0u,
				(s.rebaseFadeRender << 1) | 1u
			};
			pl_frame_mix mix{};
			mix.num_frames = 2;
			mix.frames = frames;
			mix.signatures = signatures;
			using MixTimestamp =
				std::remove_const_t<std::remove_pointer_t<decltype(pl_frame_mix{}.timestamps)>>;
			const MixTimestamp mixTimestamps[2] = {
				static_cast<MixTimestamp>(timestamps[0]),
				static_cast<MixTimestamp>(timestamps[1])
			};
			mix.timestamps = mixTimestamps;
			mix.vsync_duration = 1e-3f;
			pl_render_params fade = parameters;
			fade.frame_mixer = &pl_filter_triangle;
			fade.preserve_mixing_cache = false;
			bool mixRendered = false;
			{
				OutputSegments::Merger::Scope mergedFade(s.outputMerger.get(), fade, &s.s3Frame.renderErrors);
				mixRendered = pl_render_image_mix(s.renderer, &mix, &destWithToast, &fade);
			}
			if (mixRendered)
			{
				s.SyncFallback(FallbackCatalog::CrossfadeMix(true, false, s.crossfadeMixer.Failures()));
				return applyStartupHoldBlack(true);
			}
			s.SyncFallback(FallbackCatalog::CrossfadeMix(true, true, s.crossfadeMixer.Failures()));
			if (!s.rebaseFadeFailedLogged)
			{
				DebugLog::Log("Source resolution: the crossfade could not be rendered; the change is shown at once");
				s.rebaseFadeFailedLogged = true;
			}
		}
		else
		{
			s.SyncFallback(FallbackCatalog::CrossfadeMix(true, true, s.crossfadeMixer.Failures()));
			if (!s.rebaseFadeFailedLogged)
			{
				DebugLog::Log("Source resolution: the crossfade source frame was unavailable; the change is shown at once");
				s.rebaseFadeFailedLogged = true;
			}
		}
	}
	else
		s.ReleaseFallback("crossfade mix");
	VpvImpl::DrainEntranceBeforeRender(s);
	OutputSegments::Merger::Scope mergedOutput(s.outputMerger.get(), parameters, &s.s3Frame.renderErrors);
	return applyStartupHoldBlack(Vpv::TemporalHistoryColor::RenderWithHistoryColor(
		s.temporalRenderer, s.renderer, frame, destWithToast, parameters, s.pictureProcessingEpoch,
		s.s3Frame.extendedRangeRelabelled ? &source.color : nullptr));
}

// M2 P4 g: EntranceOnceSnapshotFor (R4 Snapshot) and DejudderLiveFieldFor (R1 LiveValidFor).
bool VpvHostAccess::ImplState::EntranceOnceSnapshotFor(uint64_t aSequence) const
{
	return dejudder && aSequence != 0 && entranceOnceSnapFor == aSequence &&
		motionValidity.Current(entranceOnceSnapEpoch) &&
		vectorEstimate.Snapshot().Usable();
}

// Whether the matcher's live outputs (field, trust, grain error) are this source
// frame's (sequence, sequence + 1) pair of the current motion epoch.
bool VpvHostAccess::ImplState::DejudderLiveFieldFor(uint64_t sequence) const
{
	return vectorEstimate.LiveValidFor(sequence, vpvSettings.motionHistoryFixes);
}
