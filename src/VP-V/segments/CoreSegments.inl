// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P4-2 (doc 52 section 4.1 item d): the pipeline-slot registry update and the frame slot-hook ordering, moved VERBATIM out of
// LibplaceboVideoRenderer.cpp (only the signatures gained the LibplaceboVideoRenderer::Impl:: qualification; default arguments stay on
// the declarations in Impl). These are out-of-line member definitions of the renderer's Impl: this file is included ONCE by
// LibplaceboVideoRenderer.cpp right after the Impl struct. It is not a stand-alone header and no other translation unit may include it.
// Render thread (renderMutex held; Initialize and ApplyProfileSettingsLiveLocked), as before.
#pragma once
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/scaling/chroma_upscale/CflHookOffsets.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/segments/CoreSegmentCaches.h>
static bool ReadHookListTraceEnv()
{
	char f[4] = {};
	return GetEnvironmentVariableA("VP_HOOK_LIST_TRACE", f, sizeof(f)) != 0 && f[0] == '1';
}

void VpvHostAccess::ImplState::UpdatePipelineSlots(const RendererSettingsExtension& settings)
{
	Vpv::RunningPathway::Store(settings.pipelineOriginalPathway);   // Owner Option A: keep process pathway in sync with active renderer settings
	// Wave B (T-A3 / T-A4 / T-A5 / T-A6 / T-A1): sync effective LatencyMode before building pipeline slots so
	// BuildPipelineSlotsPlan sees the same EffectiveLowLatency() promotion as the TD release guard below.
	const VpSkeleton::Admission::LatencyMode nextLatencyMode = settings.pipelineOriginalPathway
		? VpSkeleton::Admission::LatencyMode::Standard
		: settings.latencyMode;
	activeLatencyMode.store(static_cast<int>(nextLatencyMode), std::memory_order_release);
	SyncEffectiveLowLatency();
	OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(
		settings, EffectiveLowLatency(), queueAheadCapacity.load(std::memory_order_acquire));
	for (const FallbackCatalog::Decision& fb : plan.fallbacks)
		SyncFallback(fb);
	calibrationHost.NoteConfiguredStage(settings.calibrationLutStageConfigured == "auto");
	pipelineSlots = std::move(plan.next);
	// T-AR3-N2 (AUDIT-R 1fa78cdb9 N2): the ingress fix switches of THESE settings, published once here for the capture and
	// file threads (IngressHardwareArrival / OnTimedVideoFrame), instead of their reading activeSettings across threads.
	if (!Vpv::Hub::ExtensionHub::Instance().NoteFixSwitches(this, Vpv::Ingress::IngressState::FixSwitchBitsOf(Vpv::Ingress::IngressState::FixSwitchesOf(settings))))
		EngageFallback("ingress switches", "not published (host table full): capture-thread fix switches keep their built values and the Original-pathway gate was not recorded");   // counted: ExtensionHub::PathwayRefusals
	else
		ReleaseFallback("ingress switches");
	if (settings.pipelineOriginalPathway || !VpQueueTiming::IsLowLatencyMode(nextLatencyMode))
		ResetLowLatencyState(true);
	const VpSkeleton::Admission::LatencyMode tdCheckLatencyMode =
		(!settings.pipelineOriginalPathway && nextLatencyMode == VpSkeleton::Admission::LatencyMode::Standard && EffectiveLowLatency())
		? ((queueAheadCapacity.load(std::memory_order_acquire) <= 0)
			? VpSkeleton::Admission::LatencyMode::Competitive
			: VpSkeleton::Admission::LatencyMode::Games)
		: nextLatencyMode;
	const bool tdSlotOff = TdV2::TdHostConnection::HasTemporalDetailSlotOff(&settings);
	if (settings.pipelineOriginalPathway ||
		settings.temporalDetail == "off" ||
		tdSlotOff ||
		tdCheckLatencyMode == VpSkeleton::Admission::LatencyMode::Competitive ||
		(tdCheckLatencyMode == VpSkeleton::Admission::LatencyMode::Games && !settings.tdGamesMode))
	{
		tdHost.Release(d3d11 ? d3d11->gpu : nullptr);
		ReleaseFallback("scratch_arena");
		if (settings.pipelineOriginalPathway || settings.temporalDetail == "off" || tdSlotOff)
		{
			ReleaseFallback("product.temporal_detail");
		}
		else
		{
			TdV2::QueuePriorityInput qpi;
			qpi.tdEnabled = true;
			qpi.latencyMode = tdCheckLatencyMode;
			qpi.tdGamesMode = settings.tdGamesMode;
			qpi.queuedAheadFrames = queueAheadCapacity.load(std::memory_order_acquire);
			SyncFallback(TdV2::EvaluateQueuePriority(qpi).tdLatencyFallback);
		}
	}
	else if (!tdHost.Active())
	{
		ReleaseFallback("product.temporal_detail");
	}
	SyncGrainSeparationConfig(settings);
	if (settings.pipelineOriginalPathway)
	{
		if (Vpv::RendererHost::HasFailedVpNlsSignature(this))
		{
			Vpv::RendererHost::ClearVpNlsSafeFit(this, renderer, temporalRenderer.ProcessingRenderer(renderer));
		}
		else
		{
			Vpv::RendererHost::ClearVpNlsSafeFit(this, nullptr, nullptr);
		}
		Vpv::RendererHost::RestoreBillNlsShaderSource(this, nlsShaderSource);
		Vpv::RendererHost::ForgetVpNlsHostState(this);
		Vpv::RendererHost::ReleaseVpNlsHook(vpNlsHook, vpNlsHookKey, vpNlsMissingReason);
		OutputSegments::DestroyDebugOutputStampHook(
			debugOutputStampHook, debugOutputStampGpu, debugOutputStampWord, debugOutputStampWordValid);
		ReleaseFallback("vp_nls_shader");
		SyncFallback(FallbackCatalog::GeometrySafeFit(false));
		ReleaseOutputDepthState();
		linkDepthBackend.Shutdown();
		dvStage.ResetHdr10PlusState();
		drawHasHdr10Plus = false;
		drawHdr10Plus = Hdr10PlusMetadata{};
	}
	else if (settings.hdr10Plus != "auto")
	{
		dvStage.ResetHdr10PlusState();
		drawHasHdr10Plus = false;
		drawHdr10Plus = Hdr10PlusMetadata{};
	}
	// Settings seam (refs/107 s2.4): release VP-V state, GPU pools, demand, and fallbacks before NotifyLifecycle(SettingsApplied).
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
	pl_vpv_set_limited_range_btb_wtw(!settings.pipelineOriginalPathway && settings.preserveExtendedRange);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
	pl_vpv_set_dark_scene_peak_clamp(!settings.pipelineOriginalPathway);
#endif
	renderAheadPresenter.SetOriginalPathway(settings.pipelineOriginalPathway, RenderAheadNow());
	vpv.sourceAnalysis.sourceMonitor.SetOriginalPathway(settings.pipelineOriginalPathway);
	pl_gpu activeGpu = d3d11 ? d3d11->gpu : nullptr;
	if (settings.pipelineOriginalPathway) {
		outputFinish.ReleaseGpu(activeGpu);
		SyncFallback(FallbackCatalog::Released("dither need"));
	}
	else if (settings.ditherNeed != "auto") {
		outputFinish.ReleaseDitherNeedGpu(activeGpu);
		SyncFallback(FallbackCatalog::Released("dither need"));
	}
	if (outputMerger && (settings.pipelineOriginalPathway || !settings.outputSegmentsMerged))
	{
		if (outputMerger->Gpu() != activeGpu)
		{
			outputMerger->Release(activeGpu);
			outputMerger.reset();
		}
		else
		{
			outputMerger->Configure(pipelineSlots, false, 30, fallbacks);
		}
	}
	if (!settings.frameAnalysisStore || settings.pipelineOriginalPathway) ReleaseFallback(FrameAnalysis::kFallbackId);
	if (!pipelineSlots.Runs(PipelineSlots::Id::RepairDeband))
	{
		debandThreshold = 0.0;
		debandThresholdMeasured = false;
		vpDebandParams = VpDebander::Params();
		if (activeGpu && debander.HoldsTextures())
			debander.Release(activeGpu);
		else
			debander.ForgetHold();
		for (const char* id : { "product.debander", "product.debander.extra", "product.debander.crop",
			"deband", "deband.grain_products_missing", "vp deband", "VP deband" })
			ReleaseFallback(id);
	}
	if (!pipelineSlots.Runs(PipelineSlots::Id::RepairTextureRestore))
	{
		ResetDetailRestoreParams();
		if (activeGpu && detailPulse.HoldsTextures())
			detailPulse.Release(activeGpu);
		else
			detailPulse.Forget();
		if (activeGpu && textureRestore.HoldsTextures())
			textureRestore.Release(activeGpu);
		else
			textureRestore.Forget();
		for (const char* id : { "product.detail_pulse", "product.detail_pulse.crop",
			"detail pulse", "detail pulse scene judge",
			"product.texture_restore", "texture restore", "texture restore scene judge" })
			ReleaseFallback(id);
	}
	if (!pipelineSlots.Runs(PipelineSlots::Id::OutputCalibrationLut))
	{
		for (const char* id : { "calibration LUT", "calibration LUT BTB/WTW", "calibration LUT stage",
			"calibration LUT slope", "calibration LUT: display mapping" })
			ReleaseFallback(id);
	}
	if (settings.pipelineOriginalPathway || settings.upscaleRoute == "off" || !pipelineSlots.Runs(PipelineSlots::Id::ScalingRoute4k)) entrance.ResetRoute4k();
	if (settings.pipelineOriginalPathway)
	{
		// Phase 1b (SCO-S-3): unified pre-hub teardown on live VP-V -> Original (Stages 0, 1, 4).
		VpvHostTeardown::TeardownContext preCtx;
		preCtx.reason = VpvHostTeardown::TeardownReason::PathwaySwitchOriginal;
		preCtx.impl = this;
		preCtx.renderer = ownerRenderer;
		preCtx.keepSettingsProblem = !settings.pipelineSettingsProblems.empty();
		VpvHostTeardown::TeardownAll(preCtx);
		ResetEntrancePlan();
	}
	VpFrameAnalysis::Host::SetLimitedDomain(settings.sourceCodingFixes);   // DIV-AN-01 either/or (Original: off = Bill's codes)
	frameAnalysis.Owner(this).Configure(settings.frameAnalysisStore && !settings.pipelineOriginalPathway,
		VpFrameAnalysis::Host::FullLumaReaders(pipelineSlots, settings.opticalFlow, settings.motionAheadFrames, settings.sourceResolution == "auto"));
	if (vpv.sourceAnalysis.sourceMonitor.SetGeometryDetect(settings.sourceGeometryDetect)) SyncFallback(vpv.sourceAnalysis.sourceMonitor.GeometryDetectFallback());
	if (settings.sourceResolution != "auto") {
		SyncFallback(FallbackCatalog::SourceResolutionHeld(std::string()));
		SyncFallback(FallbackCatalog::SourceResolutionGpu(std::string()));
		vpv.sourceAnalysis.sourceMonitor.ForgetConventionHold();
		sourceAheadFailures = FallbackCatalog::SourceResolutionWorker();
		ReleaseFallback("source resolution look-ahead");
	}
	tdHost.OnSettingsApplied(&settings, settings.pipelineOriginalPathway, activeGpu);
	fastObjectsHost.OnSettingsApplied(&settings, settings.pipelineOriginalPathway,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });
	const RendererExtension::AppliedVpvSections appliedSections{ &settings.vpvSkeletonValues, &settings.vpvCameraValues };
	RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::SettingsApplied, this, nullptr, nullptr, settings.resyncEvent.c_str(), nullptr,
		settings.pipelineOriginalPathway ? 1 : 0, nullptr, static_cast<double>(settings.motionAheadFrames), &appliedSections); // VPV-HOOK
	// LOW-3 + Phase 1b teardown order: close EarlyUpload / capture GPU state, VectorEngine producer,
	// and all 16 post-worker host GPU subsystems strictly AFTER NotifyLifecycle(SettingsApplied, original=1)
	// so SkeletonModule and MotionAheadProducer workers have already stepped down on live VP-V -> Original.
	if (settings.pipelineOriginalPathway)
	{
		VpvHostTeardown::TeardownContext postCtx;
		postCtx.reason = VpvHostTeardown::TeardownReason::PathwaySwitchOriginalPostWorker;
		postCtx.impl = this;
		postCtx.renderer = ownerRenderer;
		VpvHostTeardown::TeardownAll(postCtx);
	}
	else
	{
		// Live Original -> VP-V return: re-arm warm-up controllers previously latched by CaptureReleaseGpu(),
		// and restore render-ahead GPU timers released by Stage1_PreHubHostResources on PathwaySwitchOriginal.
		rebaseWarmup.Resume();
		motionWarmup.Resume();
		contrastRecoveryWarmup.Resume();
		if (!gpuCreatedNotified && d3d11 && d3d11->gpu && d3d11->device)
		{
			// Live Original (at startup) -> VP-V switch: OnGpuCreated returned early under Original,
			// so deliver its sibling GPU-creation initialization and Lifecycle::GpuCreated now.
			InvalidateOutputDepthCache();
			delaySwapchainFrames.store(
				static_cast<int>(bill.appliedPresentationDepth),
				std::memory_order_release);
			renderAheadTimersReady = renderTimingContext &&
				renderAheadExtraTimer.Initialize(d3d11->device) &&
				renderAheadEstimateTimer.Initialize(d3d11->device);
			if (!renderAheadTimersReady)
			{
				renderAheadExtraTimer.ReleaseResources();
				renderAheadEstimateTimer.ReleaseResources();
			}
			RendererExtension::NotifyLifecycle(
				RendererExtension::Lifecycle::GpuCreated,
				this,
				d3d11->gpu,
				d3d11->device);
			gpuCreatedNotified = true;
		}
		else if (!renderAheadTimersReady && renderTimingContext && d3d11 && d3d11->device)
		{
			renderAheadTimersReady =
				renderAheadExtraTimer.Initialize(d3d11->device) &&
				renderAheadEstimateTimer.Initialize(d3d11->device);
			if (!renderAheadTimersReady)
			{
				renderAheadExtraTimer.ReleaseResources();
				renderAheadEstimateTimer.ReleaseResources();
			}
		}
	}
	Vpv::MotionHost::SyncDejudderCameraSettings(dejudderPolicy.cameraBindings, this, settings.pipelineOriginalPathway);
	Vpv::Segments::CoreSegmentCaches::Instance().RefreshTraceFlag(this, &ReadHookListTraceEnv);
	entrance.Invalidate();
	if (!settings.pipelineEntranceOnce || settings.pipelineOriginalPathway)
		this->entrance.OnceSwitchedOff();
	if (plan.logState != pipelineStateLogged)
	{
		pipelineStateLogged = plan.logState;
		DebugLog::Log("Pipeline: %s", plan.logState.c_str());
	}
}

void VpvHostAccess::ImplState::NoteEncodingRepairActive(const pl_color_repr& targetRepr)
{
	if (outputEncodingRepairLogged)
		return;
	outputEncodingRepairLogged = true;
	DebugLog::Log("libplacebo output encoding repair active (PRE_OUTPUT hook in the chain; target levels=%d); libplacebo's own "
		"\"Attempted to modify an immutable shader!\" error each frame is the 7.360.1 bug this repair compensates, not a failure",
		static_cast<int>(targetRepr.levels));
}

void VpvHostAccess::ImplState::OrderFrameSlotHooks()
{
	FallbackCatalog::Decision held;
	const bool autoActive = sourceAutoActive.load(std::memory_order_acquire);
	if (autoActive && vpv.sourceAnalysis.sourceMonitor.ConventionHoldChanged(held))
		SyncFallback(held);
	if (autoActive)   // IN-S17: engaged only while not reading with an error (as Describe)
	{
		const SourceResolutionMonitor::Snapshot gpuSnap = vpv.sourceAnalysis.sourceMonitor.Read();
		SyncFallback(FallbackCatalog::SourceResolutionGpu(gpuSnap.reading ? std::string() : gpuSnap.error));
	}
	OutputSegments::OrderSlotHooksInPlace(frameHooks, frameSlotHooks, pipelineSlots);
}

// M2 P4-4 (doc 52 section 4.1 item h): the reports after the render call - the merged output segments, the custom-hook failures,
// Dynamic Drive, extended range and the calibration LUT revert - moved VERBATIM out of RenderLocked (the block used no local of it:
// every name is an ImplState member). Render thread, renderMutex held, immediately after the render call, as before.
void VpvHostAccess::ImplState::ReportRenderErrors()
{
    s3Frame.nextVectorGuard.Release();
    outputFinish.EndFrameDraws();
    pl_render_errors hookErrors = pl_renderer_get_errors(renderer);
    // output_segments_merged (audit M4): a stage that failed inside a merged hook takes the
    // same path as a hook libplacebo disabled; a disabled merged hook falls back visibly.
    std::vector<uint64_t> mergedFailed;
    if (outputMerger)
    {
        mergedFailed = outputMerger->Report(&hookErrors);
        if (outputMerger->FallbacksChanged())
            DebugLog::Log("%s", fallbacks.Heading().c_str());
    }
    std::vector<uint64_t> allDisabled;
    if (!mergedFailed.empty())
    {
        if (hookErrors.disabled_hooks && hookErrors.num_disabled_hooks > 0)
            allDisabled.assign(hookErrors.disabled_hooks, hookErrors.disabled_hooks + hookErrors.num_disabled_hooks);
        allDisabled.insert(allDisabled.end(), mergedFailed.begin(), mergedFailed.end());
        hookErrors.disabled_hooks = allDisabled.data();
        hookErrors.num_disabled_hooks = static_cast<int>(allDisabled.size());
    }
    if (customHooks.MarkRuntimeFailures(hookErrors.disabled_hooks,
        hookErrors.num_disabled_hooks))
        PublishCustomShaderStatus();
    auto markChainRuntimeFailure = [&](CustomHookChain::Chain& chain, const char* fallbackId, const char* label)
    {
        if (!chain.MarkRuntimeFailures(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks))
            return;
        const std::vector<std::string> failed = chain.LoadFailures();
        std::string reason = std::string(label) + " disabled by libplacebo at runtime";
        if (!failed.empty())
            reason += ": " + failed.front();
        EngageFallback(fallbackId, reason);
    };
    markChainRuntimeFailure(sdrToneShape, "SDR tone shape", "SDR tone shape hook");
    markChainRuntimeFailure(dvStage.TrimsHook(), "Dolby Vision trims", "Dolby Vision trims hook");
    markChainRuntimeFailure(dvStage.AppearanceHook(), "Colour appearance", "Colour appearance hook");
    dynamicDrive.OnHookErrors(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks);
    extendedRange.NoteDisabledHooks(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks);
    // GEM-025(a): the occlusion mask hook disabled by libplacebo is latched (OutputFinishSegment) and reported visibly.
    // B1 (soak-shader): a disabled output-encoding repair leaves the picture unencoded after a texture-input PRE_OUTPUT hook
    // (libplacebo 7.360.1): the range / encoding of the output is wrong. Latched for the session and shown (never log-only).
    if (outputFinish.NoteRepairDisabled(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks))
    {
        DebugLog::Log("libplacebo output encoding repair was disabled by libplacebo (the hook failed); "
            "the output encoding is not applied");
    }
    // SCO-O-1: the latch stops Needed() re-inserting the repair; the entry is visible in every API build.
    outputFinish.RepairLatch().Note(hookErrors);
    SyncFallback(FallbackCatalog::OutputEncodingRepairDisabled(outputFinish.RepairLatch().Disabled()));
    outputFinish.NoteDisabledHooks(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks);
    SyncFallback(FallbackCatalog::OcclusionMaskDisabled(outputFinish.OcclusionMaskDisabled()));
    // output.calibration_lut (VP stage, R1): a disabled or failing hook reverts to libplacebo's
    // target LUT for the rest of the session, visibly (skeleton audit item 5).
    {
        const FallbackCatalog::Decision calibration = calibrationHost.AfterRender(hookErrors);
        if (calibration.engaged) EngageFallback(calibration.id.c_str(), calibration.reason);
        SyncFallback(calibrationHost.SlopeFallbackDecision());
    }
    PassTimers::Inbox::Motion().DrainInto(passTimerHook.acc);
    passTimerHook.CpuMark("render_cpu_recording", PassTimers::Kind::CpuWork);
    passTimerHook.CpuEnd();
    {
        const std::string readout = passTimerHook.DueReadout(PassTimerHook::Hook::NowMs() * 0.001);
        if (!readout.empty())
            DebugLog::Log("Pass timers (CPU recording vs GPU; log-only, not overload input):\n%s", readout.c_str());
    }
}

static void TraceFrameHookList(const void* renderer, const pl_render_params& frameParams,
    const std::vector<std::pair<const pl_hook*, PipelineSlots::Id>>& frameSlotHooks, const CustomHookChain::Chain& customHooks,
    const pl_hook* submittedNls)
{
    OutputSegments::TraceFrameHookListIfEnabled(renderer, frameParams, frameSlotHooks, customHooks, submittedNls, &ReadHookListTraceEnv);
}

namespace
{
	void ReleaseS3FrameState(void* ptr) noexcept
	{
		if (!ptr)
			return;
		auto* h = static_cast<VpvHostAccess::ImplState*>(ptr);
		h->s3Frame.nextVectorGuard.Release();
		h->outputFinish.EndFrameDraws();
		VpvHostInternal::RestoreS3RenderParams(h);
	}
}

// Section 9 Catch #2: unconditional top-of-function OriginalPathway() early return so Bill's
// v2.0.11-beta frameParams/frameHooks run untouched on Original. Saves/restores Bill's
// renderParams across the frame via VpvS3FrameGuard.
VpvS3FrameGuard VpvHostAccess::CollectFrameHooks(
	void* hostImpl,
	pl_frame& baseTarget,
	pl_frame& renderImage,
	pl_frame& target,
	int width,
	int height,
	bool cadenceRepeat,
	uint64_t frameGeneration,
	uint64_t sourceSequence,
	double captureRateHz,
	const VideoState& state,
	const VideoFrame& videoFrame,
	const void* convertedPayloadPtr,
	void* hdrTrustedPicturePtr,
	void* relocatedSubtitlePtr,
	bool subtitleCompositionSucceeded,
	const pl_hook*& submittedNls,
	pl_render_params& frameParams)
{
    VpvHostAccess::ImplState& h = VpvHostStore::ImplOf(hostImpl);
    if (OriginalPathwayOf(hostImpl))
    {
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
        pl_vpv_set_limited_range_btb_wtw(false);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
        pl_vpv_set_dark_scene_peak_clamp(false);
#endif
        if (!h.unattachedOriginalLock.load(std::memory_order_acquire))
            Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&h, true, { &h });
        return VpvS3FrameGuard{};
    }
    // F11/F141: normalize captureRateHz to locked pulldownFilmHz across all CollectFrameHooks consumers.
    captureRateHz = VpvHostAccess::ImplState::EffectiveCaptureRateHz(h, captureRateHz, h.SourceRateHz(state));

    const auto& convertedPayload =
        *static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
            convertedPayloadPtr);
    auto& hdrTrustedPicture =
        *static_cast<HdrPeakAnalysisCrop::TrustedPicture*>(hdrTrustedPicturePtr);
    auto& relocatedSubtitle =
        *static_cast<SubtitleCutPasteGeometry*>(relocatedSubtitlePtr);

    // Wave B (T-A5): Output-depth auto-match on VP-V pathway (strictly skipped on Original above).
    const OutputDepthPolicy::OutputDepthDecision outputDepthDecision =
        h.ResolveAndApplyOutputDepth(baseTarget, &target);
    // SWEEP2B-12: Re-apply EdgeBlanking if cold NLS fallback reset target.crop = linearFallbackCrop after OnEntrance.
    h.ApplyEdgeBlankingToTargetCrop(target);

    // Ambient adaptation & black/display intent (Interconnect HIGH-2, 0 Bill edits):
    // runs strictly on the VP-V pathway (after the OriginalPathway early return above)
    // and before colour/DV/Dynamic-Drive stages consume target.color.
    const bool hdr10PlusAutoWanted = (h.vpvSettings.hdr10Plus == "auto");
    const bool peakDetectionEnabled = h.renderParams.peak_detect_params != nullptr;
    SceneDescriptor hdr10PlusFrameScene;
    bool hdr10PlusEnabledThisFrame = false;
    {
        const VpvDolbyVisionMetadata intentDvMeta = convertedPayload
            ? Vpv::Capture::DvMetadataOf(*convertedPayload)
            : VpvDolbyVisionMetadata{};
        const bool intentTunnelRgbFallback = state.dolbyVisionTunnel && convertedPayload && (
            DolbyVisionTunnelSdrPassthrough(state.videoFrameEncoding, intentDvMeta) ||
            (h.vpvSettings.dvTunnelFixes &&
                DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, intentDvMeta)));
        const bool inputIsSdr = state.eotf == EOTF::SDR || intentTunnelRgbFallback;
        const double renderBlackNits = h.IntentTargetBlackNits(sourceSequence);
        h.calibrationHost.NoteVideoTarget(static_cast<int>(baseTarget.color.transfer));
        if (renderBlackNits != h.sdrBlackNits)
        {
            LibplaceboRenderParameters::ApplyTargetLuminance(
                inputIsSdr, static_cast<float>(h.sdrTargetNits),
                static_cast<float>(renderBlackNits), baseTarget.color);
            LibplaceboRenderParameters::ApplyTargetLuminance(
                inputIsSdr, static_cast<float>(h.sdrTargetNits),
                static_cast<float>(renderBlackNits), target.color);
        }
        SceneDescriptor frameScene = intentTunnelRgbFallback
            ? SceneDescriptor{}
            : SceneDescriptorParsers::FromStaticHdr(state.hdrData.get());
        if (state.dolbyVisionTunnel && !intentTunnelRgbFallback && convertedPayload)
            frameScene = SceneDescriptorParsers::FromDolbyVisionTunnel(intentDvMeta, frameScene);
        const bool pqNonDvPicture = !state.dolbyVisionTunnel && !inputIsSdr &&
            state.eotf == EOTF::PQ && renderImage.color.transfer == PL_COLOR_TRC_PQ;
        MappingPolicy shadowMappingPolicy = MappingPolicies::Default();
        if (hdr10PlusAutoWanted && pqNonDvPicture)
        {
            hdr10PlusEnabledThisFrame = true;
            const SceneDescriptor staticFrameScene = frameScene;
            if (h.drawHasHdr10Plus)
                frameScene = SceneDescriptorParsers::FromHdr10Plus(h.drawHdr10Plus, staticFrameScene);
            const bool hasValidDynamic = h.drawHasHdr10Plus && frameScene.valid;
            if (hasValidDynamic)
            {
                const DisplayProfile tmpDp;
                renderImage.color.hdr = MappingPolicies::ToLibplaceboHdrMetadata(
                    frameScene, tmpDp, shadowMappingPolicy);
            }
            // Feed measured scene luminance + shared U7 cut verdict into the fast-attack / slow-release DTM fallback.
            // Missing P4 passes 0.0 / 0.0 via ResolveFallbackMeasurement — NEVER static MaxCLL / mastering peak.
            Hdr10PlusDtmFallback::FallbackMeasurementInput dtmIn{};
            dtmIn.hasValidDynamic = hasValidDynamic;
            dtmIn.dynamicPeakPresent = frameScene.sceneMax.present;
            dtmIn.dynamicPeakNits = frameScene.sceneMax.present ? static_cast<double>(frameScene.sceneMax.nits) : 0.0;
            dtmIn.dynamicAvgPresent = frameScene.sceneAvg.present;
            dtmIn.dynamicAvgNits = frameScene.sceneAvg.present ? static_cast<double>(frameScene.sceneAvg.nits) : 0.0;
            dtmIn.upstreamMaxPqY = renderImage.color.hdr.max_pq_y;
            dtmIn.upstreamAvgPqY = renderImage.color.hdr.avg_pq_y;
            if (state.hdrData)
            {
                dtmIn.staticMaxCll = state.hdrData->maxCll;
                dtmIn.staticMasteringMaxNits = state.hdrData->masteringDisplayMaxLuminance;
                dtmIn.staticMaxFall = state.hdrData->maxFall;
            }
            if (!hasValidDynamic && !(renderImage.color.hdr.max_pq_y > 0.0f))
            {
                VpUnit::SourceStats::Record p4Stats{};
                if (VpSkeleton::SceneRecordReader::AcquireSourceStatsForOwner(&h, sourceSequence, p4Stats, nullptr) &&
                    p4Stats.pixelCount > 0u)
                {
                    dtmIn.haveP4 = true;
                    dtmIn.p4InStudioDomain =
                        (h.vpvSettings.sourceCodingFixes && !h.pipelineSlots.OriginalPathway()) ||
                        (pl_color_levels_guess(&renderImage.repr) != PL_COLOR_LEVELS_FULL);
                    uint32_t hiBin = 0;
                    bool hasNonZeroHist = false;
                    for (uint32_t b = 0; b < VpUnit::SourceStats::kHistBins; ++b)
                    {
                        if (p4Stats.hist[b] > 0u)
                        {
                            hiBin = b;
                            hasNonZeroHist = true;
                        }
                    }
                    dtmIn.p4MaxCodeQ6 = p4Stats.maxCode;
                    dtmIn.p4HiBin = hiBin;
                    dtmIn.p4HasNonZeroHist = hasNonZeroHist;
                    dtmIn.p4MeanNorm = VpUnit::SourceStats::NormalisedMean(p4Stats);
                }
            }
            double measuredPeakNits = 0.0;
            double measuredAvgNits = 0.0;
            Hdr10PlusDtmFallback::ResolveFallbackMeasurement(dtmIn, measuredPeakNits, measuredAvgNits);
            h.lastMeasuredPeakNits = measuredPeakNits;
            h.lastMeasuredAvgNits = measuredAvgNits;
            bool confirmedCut = false;
            (void)VpSkeleton::SceneRecordReader::CutOfForOwner(&h, sourceSequence, confirmedCut);
            const double dtmRateHz = captureRateHz > 0.0 ? captureRateHz : h.SourceRateHz(state);
            h.dvStage.PrepareHdr10PlusDtmFallback(
                true, hasValidDynamic, measuredPeakNits, measuredAvgNits,
                dtmRateHz, confirmedCut, peakDetectionEnabled, h.drawCadenceRepeat);
            if (!hasValidDynamic && h.dvStage.Hdr10PlusFallbackState().active)
            {
                const SceneDescriptor fallbackScene = h.dvStage.ActiveHdr10PlusFallbackScene(staticFrameScene);
                if (fallbackScene.valid)
                {
                    shadowMappingPolicy.useMeasuredDtmFallback = true;
                    const DisplayProfile tmpDp;
                    renderImage.color.hdr = MappingPolicies::ToLibplaceboHdrMetadata(
                        fallbackScene, tmpDp, shadowMappingPolicy);
                    if (!h.drawHasHdr10Plus)
                        frameScene = fallbackScene;
                }
            }
            hdr10PlusFrameScene = frameScene;
        }
        else
        {
            h.dvStage.PrepareHdr10PlusDtmFallback(false, false, 0.0, 0.0, 0.0, false, peakDetectionEnabled);
        }
        const DisplayProfile dp = EvaluateSceneDisplayProfileShadow(
            frameScene, renderImage.color.hdr, h.sdrTargetNits, renderBlackNits,
            baseTarget.color.transfer, baseTarget.color.primaries,
            h.activeSettings.displayBitDepth,
            h.sceneMappingMatchLoggedSources, h.sceneMappingMismatchLoggedSources,
            &outputDepthDecision, &shadowMappingPolicy);
        {
            std::lock_guard<std::mutex> guard(h.ingressStatusMutex);
            h.sceneDescriptor = frameScene;
            h.sceneDisplayProfile = dp;
            h.sceneDescriptorObserved = true;
        }
        if (h.vpvSettings.intentBlack != BlackIntentMode::Off ||
            h.vpvSettings.intentDisplay ||
            h.vpv.led.intent.ledIntentLimitsSent.shadowMinimumShare != 0.0 ||
            h.vpv.led.intent.ledIntentLimitsSent.ambientBlackNits != 0.0)
        {
            h.EvaluateIntentBlackDisplay(frameScene, dp);
        }
    }

    VpvHostInternal::SaveS3RenderParams(&h, &frameParams, frameParams);
    VpvS3FrameGuard guard(&h, &ReleaseS3FrameState);
    h.s3Frame.nextVectorGuard.Release();
    // h3-latch K3 ([RT-03]): evaluate active_picture_startup_hold BEFORE entrance.SetActivePicture,
    // SDR tone shape, AdaptiveDownscale, and occlusionMaskHook consume renderImage.crop / target.crop,
    // and refit linear target.crop when re-applying a remembered crop so aspect ratio is never stretched.
    bool startupRememberedCropApplied = false;
    {
        const bool holdEnabled = h.vpvSettings.activePictureStartupHold && !h.pipelineSlots.OriginalPathway();
        h.startupCropHold.SetEnabled(holdEnabled);
        const double nowSec = std::chrono::duration<double>(SteadyClock::now().time_since_epoch()).count();
        const uint64_t req = h.startupHoldRequests.load(std::memory_order_acquire);
        if (req != h.startupHoldSeen)
        {
            h.startupHoldSeen = req;
            h.startupCropHold.Begin(nowSec);
        }
        const bool autoCrop = h.bill.bridge.automaticSourceCrop && *h.bill.bridge.automaticSourceCrop;
        const bool fixedCrop = h.bill.bridge.fixedCropAspectConfigured && *h.bill.bridge.fixedCropAspectConfigured;
        const bool cropWanted = !fixedCrop && ((autoCrop && h.bill.configuredScreenTarget) || submittedNls != nullptr);
        const int rL = static_cast<int>(std::lround(renderImage.crop.x0));
        const int rT = static_cast<int>(std::lround(renderImage.crop.y0));
        const int rR = static_cast<int>(std::lround(renderImage.crop.x1));
        const int rB = static_cast<int>(std::lround(renderImage.crop.y1));
        const bool cropApplied = width > 0 && height > 0 && rR > rL && rB > rT &&
            (rL > 0 || rT > 0 || rR < width || rB < height);
        const bool decided = cropApplied ||
            (hdrTrustedPicture.available && hdrTrustedPicture.sourceGeneration == frameGeneration);
        StartupCropHold::Key holdKey{};
        holdKey.width = width;
        holdKey.height = height;
        holdKey.format = VpvHostInternal::AlphaSourceFormatKey(state);
        StartupCropHold::Rect holdRect{};
        if (cropApplied)
        {
            holdRect.left = rL;
            holdRect.top = rT;
            holdRect.right = rR;
            holdRect.bottom = rB;
        }
        const StartupCropHold::Action holdAction = h.startupCropHold.Frame(
            holdKey, nowSec, cropWanted, decided, cropApplied, holdRect);
        h.startupHoldBlack = (holdAction == StartupCropHold::Action::Black);
        if (holdAction == StartupCropHold::Action::Remembered)
        {
            const StartupCropHold::Rect& rem = h.startupCropHold.RememberedCrop();
            if (rem.Valid() && rem.left >= 0 && rem.top >= 0 && rem.right <= width && rem.bottom <= height)
            {
                renderImage.crop.x0 = static_cast<float>(rem.left);
                renderImage.crop.y0 = static_cast<float>(rem.top);
                renderImage.crop.x1 = static_cast<float>(rem.right);
                renderImage.crop.y1 = static_cast<float>(rem.bottom);
                startupRememberedCropApplied = true;
                if (submittedNls == nullptr)
                {
                    const double remW = static_cast<double>(rem.right - rem.left);
                    const double remH = static_cast<double>(rem.bottom - rem.top);
                    const double outW = static_cast<double>(baseTarget.crop.x1 - baseTarget.crop.x0);
                    const double outH = static_cast<double>(baseTarget.crop.y1 - baseTarget.crop.y0);
                    if (remW > 0.0 && remH > 0.0 && outW > 0.0 && outH > 0.0)
                    {
                        const bool cfgScreen = h.bill.bridge.configuredScreenTarget && *h.bill.bridge.configuredScreenTarget;
                        const double cfgAspect = (h.bill.bridge.configuredScreenAspect && *h.bill.bridge.configuredScreenAspect > 0.0)
                            ? *h.bill.bridge.configuredScreenAspect : (outW / outH);
                        const double anamorphic = (h.bill.bridge.anamorphicScale && *h.bill.bridge.anamorphicScale > 0.0)
                            ? *h.bill.bridge.anamorphicScale : 1.0;
                        const auto align = ResolveVerticalPictureAlignment(
                            h.bill.bridge.verticalAlignment ? *h.bill.bridge.verticalAlignment : std::string());
                        const int edgePad = h.bill.bridge.screenEdgePadding ? *h.bill.bridge.screenEdgePadding : 0;
                        const AlphaSourceCrop::PresentationRect avail = {
                            baseTarget.crop.x0, baseTarget.crop.y0, baseTarget.crop.x1, baseTarget.crop.y1 };
                        const auto screen = AnamorphicPresentation::FitScreen(
                            cfgScreen, cfgAspect, anamorphic, avail, align, edgePad);
                        const auto fit = AnamorphicPresentation::FitPicture(remW / remH, anamorphic, screen, align);
                        if (fit.valid)
                        {
                            target.crop.x0 = static_cast<float>(fit.picture.left);
                            target.crop.y0 = static_cast<float>(fit.picture.top);
                            target.crop.x1 = static_cast<float>(fit.picture.right);
                            target.crop.y1 = static_cast<float>(fit.picture.bottom);
                            h.ApplyEdgeBlankingToTargetCrop(target);
                        }
                    }
                }
            }
        }
        if (holdAction != h.startupHoldLogged)
        {
            h.startupHoldLogged = holdAction;
            DebugLog::Log("VP startup crop hold: action=%s source=%llu crop=%d,%d-%d,%d",
                StartupCropHold::Name(holdAction),
                static_cast<unsigned long long>(sourceSequence),
                rL, rT, rR, rB);
        }
    }
    // F172 / B16 / F89: resolve the active picture rectangle for VP-V consumers (matcher, re-base,
    // NVOF FlowGlobal, and LED light level) even when Bill's Ctrl+I detector is OFF or has not yet
    // settled at startup, using the shared P4 black-bar validator (SourceStats::IsValidBarRect).
    HdrPeakAnalysisCrop::TrustedPicture effectiveActivePicture = hdrTrustedPicture;
    bool p4ReadableNoBars = false;
    {
        const pl_tex lumaTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;
        const int lumaW = lumaTex ? lumaTex->params.w : 0;
        const int lumaH = lumaTex ? lumaTex->params.h : 0;
        const bool billTrustedValid = effectiveActivePicture.available &&
            effectiveActivePicture.sourceGeneration == frameGeneration &&
            effectiveActivePicture.rasterWidth == lumaW && effectiveActivePicture.rasterHeight == lumaH &&
            effectiveActivePicture.right > effectiveActivePicture.left &&
            effectiveActivePicture.bottom > effectiveActivePicture.top;
        if (!billTrustedValid && !h.pipelineSlots.OriginalPathway() && sourceSequence != 0 && lumaW > 0 && lumaH > 0)
        {
            VpSkeleton::SceneRecordReader::ActivePictureRect p4Pic{};
            if (VpSkeleton::SceneRecordReader::AcquireValidatedActivePictureForOwner(&h, sourceSequence, lumaW, lumaH, p4Pic))
            {
                effectiveActivePicture.available = true;
                effectiveActivePicture.sourceGeneration = frameGeneration;
                effectiveActivePicture.rasterWidth = lumaW;
                effectiveActivePicture.rasterHeight = lumaH;
                effectiveActivePicture.left = p4Pic.left;
                effectiveActivePicture.top = p4Pic.top;
                effectiveActivePicture.right = p4Pic.right;
                effectiveActivePicture.bottom = p4Pic.bottom;
            }
            else if (p4Pic.readableNoBars)
            {
                p4ReadableNoBars = true;
            }
        }
        h.dejudderPicture = effectiveActivePicture;
        pl_rect2df rebaseActivePx{};
        if (effectiveActivePicture.available &&
            effectiveActivePicture.sourceGeneration == frameGeneration &&
            effectiveActivePicture.rasterWidth == lumaW && effectiveActivePicture.rasterHeight == lumaH &&
            effectiveActivePicture.right > effectiveActivePicture.left &&
            effectiveActivePicture.bottom > effectiveActivePicture.top)
        {
            rebaseActivePx.x0 = static_cast<float>(effectiveActivePicture.left);
            rebaseActivePx.y0 = static_cast<float>(effectiveActivePicture.top);
            rebaseActivePx.x1 = static_cast<float>(effectiveActivePicture.right);
            rebaseActivePx.y1 = static_cast<float>(effectiveActivePicture.bottom);
            if (h.vectorEngine.motionProducer)
                h.vectorEngine.motionProducer->SetActivePicture(
                    sourceSequence,
                    effectiveActivePicture.left, effectiveActivePicture.top,
                    effectiveActivePicture.right, effectiveActivePicture.bottom,
                    lumaW, lumaH);
        }
        else if (startupRememberedCropApplied && lumaW == width && lumaH == height)
        {
            rebaseActivePx = renderImage.crop;
            if (h.vectorEngine.motionProducer)
                h.vectorEngine.motionProducer->SetActivePicture(
                    sourceSequence,
                    static_cast<int>(std::lround(renderImage.crop.x0)),
                    static_cast<int>(std::lround(renderImage.crop.y0)),
                    static_cast<int>(std::lround(renderImage.crop.x1)),
                    static_cast<int>(std::lround(renderImage.crop.y1)),
                    lumaW, lumaH);
        }
        else if (h.vectorEngine.motionProducer)
        {
            h.vectorEngine.motionProducer->SetActivePicture(sourceSequence, 0, 0, 0, 0, 0, 0);
        }
        h.entrance.SetActivePicture(rebaseActivePx);
    }
    const double nominalSourceRateHz = h.SourceRateHz(state);
    const bool lowLatencyQueue = h.lowLatencyQueueActive.load(std::memory_order_acquire);
    const SubtitleBoxPadding safeSubtitlePadding =
        (h.bill.subtitleSourcePreparation.valid &&
            h.bill.subtitleSourcePreparation.generation == frameGeneration &&
            h.bill.subtitleSourcePreparation.sequence == sourceSequence)
            ? h.bill.subtitleSourcePreparation.padding
            : h.activeSettings.subtitleBoxPadding;
    CustomHookChain::TemplateValues hookTemplates;
    hookTemplates.outputWidth = RampMath::ClampFiniteSpanToInt(baseTarget.crop.x0, baseTarget.crop.x1, false);
    hookTemplates.outputHeight = RampMath::ClampFiniteSpanToInt(baseTarget.crop.y0, baseTarget.crop.y1, false);
    hookTemplates.sigmaDeltaGrids = h.vpvSettings.efficiencyFixes;
    hookTemplates.sourceWidth = width;
    hookTemplates.sourceHeight = height;
    if (h.customHookRefreshTick == 0 || GetTickCount64() - h.customHookRefreshTick >= 2000)
    {
        h.customHookRefreshHz = MonitorRefreshHz(h.videoHwnd);
        h.customHookRefreshTick = GetTickCount64();
    }
    hookTemplates.refreshHz = h.customHookRefreshHz;
    hookTemplates.sourceFps = nominalSourceRateHz;
    // Owner 2026-12-05: auto is VP's sigma-delta too, so a fresh profile with no shader selection
    // configures the chain on its first frame (appliedTemporalDither starts empty).
    // A new user shader selection (Bill's SetConfiguredShaderSelection, recorded by the seam) reconfigures it too.
    static const std::string kTemporalDitherOff = "off";
    const std::string& effectiveTemporalDither =
        (h.vpvSettings.temporalDither == "auto" && h.activeSettings.dithering == "off")
            ? kTemporalDitherOff
            : h.vpvSettings.temporalDither;
    const auto customParams = std::atomic_load(&h.customShaderParams);
    const bool customParamsChanged =
        (customParams != h.appliedCustomShaderParams) &&
        !(customParams && h.appliedCustomShaderParams && *customParams == *h.appliedCustomShaderParams) &&
        !((!customParams || customParams->empty()) && (!h.appliedCustomShaderParams || h.appliedCustomShaderParams->empty()));
    if (Vpv::RendererHost::ChainNeedsConfigure(effectiveTemporalDither, h.appliedTemporalDither,
            h.shaderSelection.generation, h.appliedShaderGeneration, h.pipelineSlots.OriginalPathway(),
            customParamsChanged))
    {
        const bool temporalDitherChanged = (effectiveTemporalDither != h.appliedTemporalDither);
        h.appliedTemporalDither = effectiveTemporalDither;
        h.appliedShaderGeneration = h.shaderSelection.generation;
        h.appliedCustomShaderParams = customParams;
        if (customParamsChanged)
            ++h.pictureProcessingEpoch;
        std::vector<ConfiguredShaderRule> effective =
            VpvHostAccess::ImplState::TemporalDitherSelection(
                h.shaderSelection.requested, h.appliedTemporalDither);
        if (customParams)
            Vpv::TargetShaderPolicy::ApplyCustomShaderParameters(*customParams, effective);
        if (temporalDitherChanged)
        {
            const char* note =
                h.appliedTemporalDither == "sigma_delta" ? " (VP sigma-delta selected)" :
                (h.appliedTemporalDither == "libplacebo" || h.appliedTemporalDither == "off") ?
                    " (the shader list's sigma-delta left out)" : "";
            DebugLog::Log("Temporal dither: %s%s", h.appliedTemporalDither.c_str(), note);
        }
        for (const uint64_t sig : h.customHooks.Configure(effective))
            NlsHookRecovery::ResetFailedHook(h.renderer, sig);
        if (!effective.empty())
        {
            DebugLog::Log("Alpha shaders: selected \"%s\" (NLS %s, %zu custom hook(s))",
                h.shaderSelection.selectorRaw.c_str(),
                h.nlsRule.filename.empty() ? "off" : "on",
                effective.size());
        }
        h.PublishCustomShaderStatus();
    }
    if (h.customHooks.Ensure(hookTemplates) || lowLatencyQueue != h.customHooksPublishedLowLatency)
    {
        h.customHooksPublishedLowLatency = lowLatencyQueue;
        h.PublishCustomShaderStatus();
    }
    h.entrance.SetRoute4kCflDownstream(h.customHooks.SubmitsFile("CfL_Prediction.glsl", lowLatencyQueue));
    h.outputFinish.BeginFrameDraws(
        std::function<void()>([&h]() {
            h.s3Frame.nextVectorGuard.Release();
        }));
    h.frameHooks.clear();
    h.frameSlotHooks.clear();
    const VpvDolbyVisionMetadata dvMeta = convertedPayload ?
        Vpv::Capture::DvMetadataOf(*convertedPayload) : VpvDolbyVisionMetadata{};
    const VpvDolbyVisionMetadata* dvMetaPtr = convertedPayload ? &dvMeta : nullptr;
    // M2-03 / M2-02: evaluate current-frame calibration_lut_stage=auto step demand BEFORE SDR tone shape,
    // DvDisplayMapping, and Appearance inspect target.lut, eliminating the 1-frame startup / SDR->DV flash.
    if (!h.pipelineSlots.OriginalPathway() && h.displayLutParsed && h.displayLut != nullptr)
    {
        const bool dvPictureNow = renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION &&
            dvMetaPtr != nullptr && dvMetaPtr->valid && h.vpvSettings.dvDisplayMapping != "original";
        const bool dvWantsLutAfterNow = dvPictureNow &&
            ((h.vpvSettings.dvTrims && h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmTrims)) ||
             (h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve) &&
              DvDolbyStyle::ParseMode(h.vpvSettings.dvToneMapping) == DvDolbyStyle::Mode::DolbyStyle));
        const bool appWantsNow = h.vpvSettings.appearance && h.vpvSettings.appearanceStrength > 0.0 &&
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance);
        const bool ddMeasuresNow = CalibrationLutHost::DynamicDriveMeasures(
            h.dynamicDrive.Module() != nullptr, h.pipelineSlots.Runs(PipelineSlots::Id::DriveLedMeasure), false);
        h.calibrationHost.SetAutoNeed(
            h.vpvSettings.calibrationLutStageConfigured == "auto",
            CalibrationLutHost::AutoStepWants(appWantsNow, dvWantsLutAfterNow, ddMeasuresNow),
            ddMeasuresNow);
        const enum pl_lut_type curLutType = target.lut ? target.lut_type : PL_LUT_NORMALIZED;
        const CalibrationLutHost::StageFacts lutFacts = CalibrationLutHost::FrameStageFacts(
            h.vpvSettings.calibrationLutStageConfigured, h.vpvSettings.calibrationLutStage,
            false, h.pipelineSlots.Runs(PipelineSlots::Id::OutputCalibrationLut));
        const CalibrationLutHost::TakeResult lutTake = h.calibrationHost.TakeLut(
            h.displayLut, lutFacts, h.displayLutPath, h.displayLutStatus, curLutType);
        h.SyncFallback(h.calibrationHost.DomainFallbackDecision());
        if (lutTake.vpStage && target.lut == h.displayLut)
        {
            target.lut = nullptr;
            target.lut_type = PL_LUT_UNKNOWN;
        }
        else if (!lutTake.vpStage && target.lut == nullptr)
        {
            target.lut = h.displayLut;
            target.lut_type = curLutType;
        }
    }
    else if (!h.pipelineSlots.OriginalPathway() && !h.displayLutParsed &&
             h.displayLutStatus == "Rejected: render error")
    {
        h.SyncFallback(h.calibrationHost.LutDropped(h.displayLutPath));
    }
    // S2 (output colour + drive): the blocks below decide; outputColour.Collect adds the hooks.
    OutputSegments::ColourFrame colourFrame;
    int sdrToneShapeState = 0;
    // Delta 13: the SDR tone shape and headroom, first at PRE_OUTPUT
    // (before the LED measurement and compensation). SDR source and
    // output only; off installs nothing.
    {
        const bool sdr = !pl_color_space_is_hdr(&renderImage.color) && !pl_color_space_is_hdr(&target.color);
        const bool wanted = SdrToneShape::Active(h.vpvSettings.sdrTone) &&
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourSdrToneShape);
        // audit 2026-10-16: not after a calibration 3D LUT (PRE_OUTPUT runs after the LUT; the shape
        // would bend the calibrated response with the LUT's input gamma).
        int state = !wanted ? 0 : !sdr ? 2 : target.lut ? 4 : 1;
        if (state == 1)
        {
            if (!h.sdrToneShapeConfigured)
            {
                ConfiguredShaderRule rule;
                rule.name = "sdr_tone_shape";
                rule.filename = "SDR tone shape.glsl";
                h.sdrToneShape.Configure({ rule });
                h.sdrToneShapeConfigured = true;
            }
            h.sdrToneShape.Ensure(hookTemplates);
            const pl_color_map_params* colorMap = h.renderParams.color_map_params ?
                h.renderParams.color_map_params : &pl_color_map_default_params;
            colourFrame.toneShape = true;
            colourFrame.tone.headroom = h.vpvSettings.sdrTone.headroom;
            colourFrame.tone.kneeStart = h.vpvSettings.sdrTone.kneeStart;
            colourFrame.tone.strength = SdrToneShape::EffectiveStrength(h.vpvSettings.sdrTone);
            colourFrame.tone.eotf = h.LedDisplayGamma(target.color.transfer);
            colourFrame.tone.lumaKr = LumaCoeff::kBt709Kr;
            colourFrame.tone.lumaKb = LumaCoeff::kBt709Kb;
            if (const pl_raw_primaries* tonePrim = pl_raw_primaries_get(target.color.primaries))
            {
                const double r[2] = { tonePrim->red.x, tonePrim->red.y };
                const double g[2] = { tonePrim->green.x, tonePrim->green.y };
                const double b[2] = { tonePrim->blue.x, tonePrim->blue.y };
                const double w[2] = { tonePrim->white.x, tonePrim->white.y };
                double kr = LumaCoeff::kBt709Kr, kg = LumaCoeff::kBt709Kg, kb = LumaCoeff::kBt709Kb;
                DolbyVisionTrims::LuminanceWeights(r, g, b, w, kr, kg, kb);
                colourFrame.tone.lumaKr = kr;
                colourFrame.tone.lumaKb = kb;
            }
            colourFrame.tone.recovery =
                SdrToneShape::EffectiveRecovery(h.vpvSettings.sdrTone, colorMap->contrast_recovery);
            if (colourFrame.tone.strength > 0.0 && colourFrame.tone.recovery > 0.0)
            {
                const int depth = renderImage.repr.bits.color_depth > 0 ?
                    renderImage.repr.bits.color_depth : 10;
                const pl_tex srcTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;
                const int srcW = srcTex ? srcTex->params.w : 0;
                const int srcH = srcTex ? srcTex->params.h : 0;
                OutputSegments::OutputColourSegment::ResolveToneShapeGrainGate(
                    &h, sourceSequence, depth, colourFrame.tone,
                    &renderImage.crop, srcW, srcH, submittedNls != nullptr);
            }
            if (colourFrame.tone.p10gTex != h.lastSdrToneShapeTex)
            {
                h.lastSdrToneShapeTex = colourFrame.tone.p10gTex;
                ++h.sdrToneShapeTexGen;
            }
        }
        else if (h.lastSdrToneShapeTex != nullptr)
        {
            h.lastSdrToneShapeTex = nullptr;
            ++h.sdrToneShapeTexGen;
        }
        sdrToneShapeState = state;
    }
    auto logSdrToneShape = [&](int state, const std::string& grainFb = std::string())
    {
        const bool keepRuntimeFailure = (state == 3) && !h.sdrToneShape.LoadFailures().empty() &&
            h.fallbacks.Engaged("SDR tone shape");
        if (!keepRuntimeFailure)
            h.SyncFallback(SdrToneShape::StateFallback(state, grainFb));
        if (state != h.sdrToneShapeLogged)
        {
            h.sdrToneShapeLogged = state;
            static const char* const names[] = {
                "off",
                "active",
                "off for HDR",
                "NOT applied (shaders\\SDR tone shape.glsl did not load)",
                "off with a calibration LUT (it would act after the LUT)"
            };
            DebugLog::Log(
                "SDR tone shape: %s (shape %s, headroom %.2f, knee start %.2f, strength %.2f, "
                "recovery %s, grain_gate %.2f%s%s)",
                names[state],
                h.vpvSettings.sdrTone.knee ? "knee" : "off",
                h.vpvSettings.sdrTone.headroom,
                h.vpvSettings.sdrTone.kneeStart,
                h.vpvSettings.sdrTone.kneeStrength,
                h.vpvSettings.sdrTone.recovery < 0.0
                    ? "auto"
                    : std::to_string(h.vpvSettings.sdrTone.recovery).c_str(),
                colourFrame.tone.grainGate,
                colourFrame.tone.grainGateFallback.empty() ? "" : "; ",
                colourFrame.tone.grainGateFallback.c_str());
        }
    };
    // WP-14 (DvHostStage), phase 1: the Dolby-style curve hook (dv_tone_mapping), the L8 / L2 trims
    // decision and their parameters for the S2 segment (it collects, tags and parameterises the
    // trims hook - the one emitter), and the DV comparison capture.
    const bool dvNeedsView = h.vpvSettings.dvDisplayMapping != "original" &&
        h.vpvSettings.dvToneMapping == "dolby_style" &&
        h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve);
    SourceIdentity::QualityView dvQualityView;
    if (dvNeedsView)
        dvQualityView = h.vpv.sourceAnalysis.sourceMonitor.QualityView(FrameQuiet::Deferred::ForThisThread().Seconds());
    static const std::string dvOriginalTone = "libplacebo";
    const char* const dvContainer = state.videoFrameEncoding == VideoFrameEncoding::R12B ? "R12B" :
        state.videoFrameEncoding == VideoFrameEncoding::R12L ? "R12L" : "";
    const bool dvVpMapping = h.dvStage.SyncContainer(
        state.dolbyVisionTunnel, dvContainer, h.vpvSettings.dvDisplayMapping);
    h.dvStage.SyncProjectionEpoch(h.pictureProcessingEpoch);
    const DvFidelity::Switches dvSwitches =
        (!h.pipelineSlots.OriginalPathway() && dvVpMapping)
            ? h.vpvSettings.dvFidelity
            : DvFidelity::Switches();
    Vpv::Resync::ResyncExtension::SetDvRelatchWired(&h, dvSwitches.resyncRelatch);
    const VpDvResync::Reader::Pending dvPending = Vpv::Resync::ResyncExtension::TakeDvPending(&h);
    if (dvSwitches.resyncRelatch && dvPending.relatch)
    {
        const bool fullRelatch = (dvPending.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0;
        h.dvStage.OnDvResyncRelatch(
            fullRelatch ? h.temporalRenderer.ProcessingRenderer(h.renderer) : nullptr,
            &h.bill.colorMapParams);
        Vpv::Diagnostics::ActivityToastGpu::NoteDvRelatch(&h);
    }
    const DvFidelity::FrameExtension* dvFidelity =
        (dvSwitches.Any() && convertedPayload)
            ? DvFidelity::ExtensionFromPayloadSlot(convertedPayload->extension)
            : nullptr;
    const bool dolbyStyleWanted = dvNeedsView && !target.lut &&
        DvDolbyStyle::OutputSupported(target.color.transfer) &&
        !(h.vpvSettings.dvTrims && h.dvStage.TrimsShaderMissing());
    h.dvStage.PrepareDvFidelityFrame(
        renderImage,
        {
            (dvSwitches.Any() && convertedPayload) ? dvMetaPtr : nullptr,
            dvFidelity,
            dvSwitches,
            dolbyStyleWanted,
            !cadenceRepeat,
            h.temporalRenderer.Active(),
            sourceSequence,
            h.temporalRenderer.ProcessingRenderer(h.renderer)
        });
    colourFrame.dv.swap(h.dvStage.TrimsParameterBuffer());
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
    // A-H1: the patched libplacebo-388's identity-PQ pass-through (patch 0005) is default-off; only the VP-V
    // pathway opts in, so the Original pathway keeps upstream's linearize/delinearize round-trip bit for bit
    // (docs/design/upstream-divergence-register.md). Re-asserted every frame on the live colour-map parameters.
    h.bill.colorMapParams.vpv_identity_pq_passthrough = !h.pipelineSlots.OriginalPathway();
#endif
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
    // Batch 2A.3 (F77 Option B) + F53: limited-range footroom/headroom (40/980 preserved) is default-off so Original
    // matches Bill's libplacebo-388 bit-for-bit; VP-V turns it on live when preserve_extended_range is on.
    pl_vpv_set_limited_range_btb_wtw(!h.pipelineSlots.OriginalPathway() && h.vpvSettings.preserveExtendedRange);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
    // Batch 2A.3 (F125): dark-scene refined peak clamped <= frame_max is default-off so Original matches Bill's
    // libplacebo-388 bit-for-bit; VP-V turns it on live.
    pl_vpv_set_dark_scene_peak_clamp(!h.pipelineSlots.OriginalPathway());
#endif
    bool dvSceneCut = false;
    (void)VpSkeleton::SceneRecordReader::CutOfForOwner(&h, sourceSequence, dvSceneCut);
    h.dvStage.PrepareToneAndTrims(
        {
            dvVpMapping ? h.vpvSettings.dvToneMapping : dvOriginalTone,
            dvVpMapping && h.vpvSettings.dvTrims,
            h.activeSettings.toneMapping,
            h.vpvSettings.dvCompareCaptureFolder,
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve),
            renderImage,
            target,
            dvMetaPtr,
            h.LedDisplayGamma(target.color.transfer),
            state,
            convertedPayload ? Vpv::Capture::RawFrameOf(*convertedPayload) : nullptr,
            videoFrame.GetCounter(),
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmTrims),
            dvNeedsView ? &dvQualityView : nullptr,
            dvFidelity,
            hdr10PlusEnabledThisFrame ? &hdr10PlusFrameScene : nullptr,
            hdr10PlusEnabledThisFrame,
            peakDetectionEnabled,
            dvSceneCut
        },
        h.bill.colorMapParams,
        hookTemplates,
        colourFrame.dvTrims,
        colourFrame.dv);
    // CF-1 CAM-3 (colour.appearance, refs/125): the CAM16 room and screen adaptation.
    {
        AppearanceStage::Inputs appearance;
        appearance.on = h.vpvSettings.appearance &&
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance) &&
            !h.pipelineSlots.OriginalPathway();
        if (appearance.on)
        {
            appearance.strength = h.vpvSettings.appearanceStrength;
            // CO-22: populate target brightness, screen white, and room type from one ViewingSettings record.
            AppearanceStage::ViewingSettings viewing;
            viewing.targetBrightnessNits = h.activeSettings.sdrTargetNits;
            viewing.screenWhiteNits = h.vpvSettings.appearanceScreenWhiteNits;
            viewing.screenWhiteMeasured = h.vpvSettings.appearanceScreenWhiteMeasured;
            viewing.room = h.vpvSettings.appearanceRoom == "living_low" ? RoomLight::Room::LivingLow :
                h.vpvSettings.appearanceRoom == "living_lit" ? RoomLight::Room::LivingLit :
                h.vpvSettings.appearanceRoom == "auto" ? RoomLight::Room::Auto : RoomLight::Room::Cinema;
            AppearanceStage::ApplyViewingSettings(appearance, viewing);
            appearance.room.reflectNitsPerLux = h.vpvSettings.ambientScreenReflect;
            appearance.room.maxBlackNits = h.vpvSettings.ambientMaxBlackNits;
            appearance.room.anchors.luxDark = h.vpvSettings.ambientLuxDark;
            appearance.room.anchors.luxLit = h.vpvSettings.ambientLuxLit;
            appearance.recordAvailable = h.vpv.led.intent.roomLight.ReadLatest(appearance.record);
            appearance.now = static_cast<double>(GetTickCount64()) / 1000.0;
            appearance.trimApplied = h.dvStage.TrimsWillRun();
            appearance.trimTargetNits = h.dvStage.TrimAuthoredTargetNits();
            appearance.trimSaturationGain = h.dvStage.TrimsSaturationGain();
            // CO-16: forward DV mastering display and display-mapping curve from ReferenceConditions() to AppearanceStage.
            const DvDolbyStyle::ReferenceConditions& refCond = h.dvStage.ReferenceConditions();
            appearance.referenceConditionsValid = refCond.valid;
            if (refCond.valid)
            {
                appearance.masteringPeakNits = refCond.masteringPeakNits;
                appearance.masteringMinNits = refCond.masteringMinNits;
                appearance.masteringFromL6 = refCond.masteringFromL6;
                appearance.referenceDolbyStyleCurve = refCond.dolbyStyleCurve;
                appearance.referenceCurve = refCond.curve;
            }
            appearance.toeKnee = h.dynamicDrive.PublishedParams().boostKnee;
            const ExtendedRange::OutputTransfer appTrc = ExtendedRange::DescribeOutputTransfer(target.color);
            appearance.transferSupported = appTrc.supported;
            appearance.signalPq = appTrc.pq;
            appearance.transferKind = appTrc.kind;
            appearance.transferParam = appTrc.param;
            appearance.outputGamma = h.LedDisplayGamma(target.color.transfer);
            appearance.honourL11 = h.vpvSettings.appearanceHonourL11;
            appearance.calibrationLutBefore = target.lut != nullptr;
            const VpvDolbyVisionMetadata* dolbyMetadata = dvMetaPtr;
            appearance.l11ReferenceMode =
                dolbyMetadata && dolbyMetadata->valid &&
                dolbyMetadata->hasL11 && dolbyMetadata->l11ReferenceMode;
            appearance.l11Whitepoint =
                (dvSwitches.l11Whitepoint && dolbyMetadata &&
                    dolbyMetadata->valid && dolbyMetadata->hasL11)
                    ? dolbyMetadata->l11Whitepoint
                    : 0;
            pl_color_space display = target.color;
            pl_color_space_infer(&display);
            appearance.sourceSdr = !pl_color_space_is_hdr(&renderImage.color);
            if (const pl_raw_primaries* prim = pl_raw_primaries_get(display.primaries))
            {
                const double red[2] = { prim->red.x, prim->red.y };
                const double green[2] = { prim->green.x, prim->green.y };
                const double blue[2] = { prim->blue.x, prim->blue.y };
                const double white[2] = { prim->white.x, prim->white.y };
                DvMath::RgbToXyz(red, green, blue, white, appearance.rgbToXyz);
            }
        }
        const uint64_t displayedCuts = h.vpv.motion.intent.intentInterpreter ?
            h.vpv.motion.intent.intentInterpreter->DisplayedCuts() : 0;
        const AppearanceStage::Decision& decision = h.dvStage.PrepareAppearance(
            appearance,
            hookTemplates,
            displayedCuts,
            h.d3d11 ? h.d3d11->gpu : nullptr,
            dvSwitches.sceneRefreshReset && h.dvStage.LastFrameSceneRefresh(),
            target.repr.bits.color_depth > 0 ? target.repr.bits.color_depth : target.repr.bits.sample_depth);
        colourFrame.appearance = decision.active;
        colourFrame.appearanceParams = decision.parameters;
        colourFrame.appearanceChain = &h.dvStage.AppearanceHook();
        colourFrame.appearanceLut = &h.dvStage.AppearanceLut();
    }
    // Rendered-frame captures (DV comparison capture; the WP-17 diagnostics adapter is the one
    // caller). The context is built only while one is on (it consumes the trim selection).
    h.captures.Configure(DvCompareCapture::kCommand, h.vpvSettings.dvCompareCaptureFolder);
    if (h.captures.AnyEnabled())
    {
        const DvTrimSelection::Selection* trimsSelection = h.dvStage.TakeTrimsSelection();
        h.captures.OnFrameRendered({
            &state,
            convertedPayload ? Vpv::Capture::RawFrameOf(*convertedPayload) : nullptr,
            videoFrame.GetCounter(),
            convertedPayload && state.dolbyVisionTunnel ? dvMetaPtr : nullptr,
            h.vpvSettings.dvTrims,
            trimsSelection,
            h.dvStage.TrimsTargetNits()
        });
    }
    // Automatic calibration phase 2 (HDR verify): VP's own tone curve (PQ targets).
    h.calibrationHost.NoteToneCurve(renderImage.color, target.color, h.renderParams.color_map_params);
    // S2 Dynamic Drive (WP-15 host adapter): gain in and this frame's LED decisions for the S2
    // segment, the only emitter of the LED hooks (DynamicDriveFrame::DecideFrame; merge audit C1).
    LedDrive::DynamicDriveFrameInputs led;
    {
        led.image = &renderImage;
        led.target = &target;
        led.screen = &baseTarget;
        led.params = &h.renderParams;
        led.hookTemplates = &hookTemplates;
        led.sourceRange = &h.vpvSettings.sourceRange;
        led.displayGamma = h.LedDisplayGamma(target.color.transfer);
        led.appearanceActive = h.dvStage.AppearanceDecision().active;
        led.captureRateHz = captureRateHz;
        led.nominalSourceRateHz = nominalSourceRateHz;
        led.renderAheadActive = h.RenderAheadActive() && h.renderAheadSchedule.Active();
        led.renderAheadNextVsyncSeconds = led.renderAheadActive ? h.renderAheadSchedule.NextVsync() : 0.0;
        led.sourceSequence = sourceSequence;
        led.trustedPicture = &effectiveActivePicture;
        led.readableNoBars = p4ReadableNoBars;
        led.dvMetadata = DvHostFidelity::EffectiveDvMetadataForStage(
            h.pipelineSlots.OriginalPathway() || !dvSwitches.l5Bounds,
            dvVpMapping,
            dvMetaPtr);
        led.subtitle = &h.subtitleBoxResult;
        led.sourceWidth = width;
        led.sourceHeight = height;
        led.subtitlePadding = safeSubtitlePadding;
        led.subtitleComposed = subtitleCompositionSucceeded;
        led.relocatedSubtitle = &relocatedSubtitle;
        led.nlsSubmitted = submittedNls != nullptr;
        led.nlsMapping = [&h] { return h.KnownNlsMapping(); };
        led.grainMap = h.adaptiveDownscale.Active() && h.adaptiveDownscale.LastMapState() ==
            AdaptiveDownscale::MapState::Used ? h.adaptiveDownscale.GrainMap() : nullptr;
        led.grainFloor = static_cast<float>(h.vpvSettings.adaptive.grainFloor);
        // F55 / F74: forward resolved link/user output depth override to DynamicDriveFrame as well as SigmaDeltaDomain.
        led.resolvedOutputBitDepth = outputDepthDecision.quantizationBypassedForFloat
            ? 0
            : outputDepthDecision.effectiveColorDepth;
        led.measureSlotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::DriveLedMeasure);
        led.compensationSlotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::DriveLedCompensation);
        {
            const bool seekJump = h.ledSeekJumpPending.exchange(false, std::memory_order_acq_rel);
            const VpIndicator::CounterMask ledResync =
                VpResync::TakeIfDriving(h.resync, h.resyncDrive, VpResync::Reader::LedDrive);
            const bool fullResync = (ledResync & VpIndicator::Bit(VpIndicator::kFull)) != 0;
            const bool timingResync = (ledResync & VpIndicator::Bit(VpIndicator::kTiming)) != 0;
            if (fullResync || !seekJump)
            {
                h.dynamicDrive.OnResync(fullResync, timingResync, sourceSequence, captureRateHz);
            }
            else
            {
                // F140: restart Dynamic Drive on seek/discontinuity even when resync_event is off.
                h.dynamicDrive.OnSeekSceneJump(sourceSequence, captureRateHz);
                if (timingResync)
                    h.dynamicDrive.OnResync(false, true, sourceSequence, captureRateHz);
            }
        }
        // B5 S2 / S5 (F131): capture pre-compensation picture (gain == 1.0) right before LED
        // compensation runs ONLY when idle restore is enabled and a non-identity gain/boost/lift
        // is actually applied (OutputSegments enforces !identity; invalidate stale cache otherwise).
        const auto ledModule = h.dynamicDrive.Module();
        const bool idleRestoreOn = ledModule && ledModule->IdleRestoreEnabled();
        colourFrame.preCompCaptureHook = idleRestoreOn ? h.PreCompCaptureHook() : nullptr;
        h.dynamicDrive.DecideFrame(led, colourFrame);
        const auto& comp = colourFrame.compensation;
        const bool compIdentity = comp.gain == 1.0 && comp.boost == 1.0 && !(comp.shadowLift * comp.veil > 0.0);
        if (ledModule)
            ledModule->NoteLastFrameNeutral(!colourFrame.ledCompensation || compIdentity);
        if (idleRestoreOn && colourFrame.ledCompensation && !compIdentity)
        {
            h.lastPreCompTargetCrop = target.crop;
            h.lastPreCompTargetRepr = target.repr;
            h.lastPreCompTargetValid = (target.crop.x1 > target.crop.x0 && target.crop.y1 > target.crop.y0);
        }
        else
        {
            // Never repaint a stale dimmed frame when idle restore is off or the latest frame is already neutral.
            h.lastPreCompPictureValid = false;
            h.lastPreCompTargetValid = false;
        }
    }
    // The user's shaders (the S2 edge) and VP's calibration LUT stage; then S2 adds this
    // frame's hooks in the segment's order, exactly as the separate blocks did.
    h.userFrameHooks.clear();
    h.customHooks.Collect(lowLatencyQueue, h.userFrameHooks);
    colourFrame.userPreOutput = &h.userFrameHooks;
    colourFrame.calibrationLut = h.calibrationHost.HookForFrame() != nullptr;
    h.dvStage.SyncCalibrationLut(
        h.vpvSettings.calibrationLutStageConfigured,
        h.vpvSettings.calibrationLutStage,
        colourFrame.calibrationLut);
    const bool dynamicDriveMeasures = CalibrationLutHost::DynamicDriveMeasures(
        colourFrame.ledBlock, colourFrame.ledMeasure, h.pipelineSlots.OriginalPathway());
    h.calibrationHost.SetAutoNeed(
        h.vpvSettings.calibrationLutStageConfigured == "auto",
        CalibrationLutHost::AutoStepWants(
            h.vpvSettings.appearance && h.vpvSettings.appearanceStrength > 0.0 &&
                h.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance) &&
                !h.pipelineSlots.OriginalPathway(),
            h.dvStage.DisplayMappingWantsLutAfter(),
            dynamicDriveMeasures),
        dynamicDriveMeasures);
    const OutputSegments::ColourCounts colourCounts = h.outputColour.Collect(colourFrame, h.pipelineSlots, h.frameHooks,
        [&h](size_t start, PipelineSlots::Id slot) { h.TagSlotHooks(start, slot); });
    logSdrToneShape(sdrToneShapeState == 1 && colourCounts.toneShape == 0 ? 3 : sdrToneShapeState, colourCounts.toneGrainFallback);
    h.dvStage.FinishTrims(colourCounts.dvTrims);   // WP-14 phase 2: state, status, fallback, logs
    colourFrame.dv.swap(h.dvStage.TrimsParameterBuffer());   // GEM-016: the list back to its owner for the next frame
    h.dvStage.FinishAppearance(colourCounts.appearance);   // CF-1 CAM-3: shader-missing fallback and the status line
    h.SyncFallback(colourCounts.unhandled ? FallbackCatalog::Engaged("S2 placeholder stage",
        "a placeholder slot has a component but no output-segment stage yet (not run)") :
        FallbackCatalog::Released("S2 placeholder stage"));
    h.dynamicDrive.AfterCollect(led, colourCounts.ledCompensation, colourCounts.ledCompensationLoaded);
    // A cadence repeat shows the previous picture again: the sigma-delta skips its motion search (zero motion; owner 2026-10-13 efficiency).
    for (const pl_hook* hook : h.frameHooks)
        CustomHookChain::SetHookParameter(hook, "static_refresh", cadenceRepeat ? 1.0 : 0.0);
    // Wave-2 B-12: pre-entrance hook offset seed (overwritten with actual post-entrance `frame` siting after entrance.Run in DrawVpEntranceAndRender).
    ChromaUpscale::ApplyCflHookOffsets(renderImage, h.frameHooks, h.shaderSelection.requested,
    	h.pipelineSlots.OriginalPathway(), h.entrance.PostScalingFactorX(),
    	h.entrance.PostScalingFactorY());
    // Stage 8-2 / 8b (scaling.output): the adaptive blend's measure and blend hooks, its bitrate weighting,
    // residual motion and grain field (VP-V/modules/scaling/output/AdaptiveDownscaleStage.h; WP-13).
    {
        AdaptiveDownscaleStage::Frame adaptiveFrame;
        adaptiveFrame.adaptiveDownscale = h.vpvSettings.adaptiveDownscale;
        adaptiveFrame.adaptiveUpscale = h.vpvSettings.adaptiveUpscale;
        adaptiveFrame.upscaleWBase = h.vpvSettings.adaptiveUpscaleWBase;
        adaptiveFrame.upscaleSuperresScale = h.vpvSettings.adaptiveUpscaleSuperresScale;
        adaptiveFrame.adaptive = &h.vpvSettings.adaptive;
        adaptiveFrame.lowBitrateOff = h.vpvSettings.lowBitrateHandling == "off";
        adaptiveFrame.lowBitrateOn = h.vpvSettings.lowBitrateHandling == "on";
        adaptiveFrame.ssimBitrateAware = h.vpvSettings.ssimBitrateAware;
        adaptiveFrame.ssimBitrateFloor = h.vpvSettings.ssimBitrateFloor;
        adaptiveFrame.fboFloat32 = h.vpvSettings.fboFloat32;
        adaptiveFrame.sourceSequence = sourceSequence;
        adaptiveFrame.nominalSourceRateHz = nominalSourceRateHz;
        adaptiveFrame.sourceCrop = renderImage.crop;
        adaptiveFrame.targetCrop = target.crop;
        adaptiveFrame.rebaseFactor = h.entrance.PostScalingFactorY();
        adaptiveFrame.rebaseFactorX = h.entrance.PostScalingFactorX();
        adaptiveFrame.nlsSubmitted = submittedNls != nullptr;
        adaptiveFrame.nlsFile = h.nlsRule.filename.c_str();
        adaptiveFrame.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::ScalingOutput);
        adaptiveFrame.vectorsRun = h.MotionVectorsRun();
        // F121: interpolated phase pictures (non-main passes) must never advance residualSequence or overwrite rs_prev.
        adaptiveFrame.allowResidualStore = !VpvImpl::VpPhaseDrawn(h, renderImage);
        AdaptiveDownscaleStage::Host adaptiveHost;
        adaptiveHost.fallbackFramePeriod = [&h]() { return h.AdaptiveFallbackFramePeriod(); };
        adaptiveHost.bitrate = [&h](double& quality) {
            const SourceResolutionMonitor::Snapshot snap = h.vpv.sourceAnalysis.sourceMonitor.Read();
            quality = h.vpv.sourceAnalysis.sourceMonitor.SharedQuality(
                snap, SourceIdentity::QualityConsumer::AdaptiveScaling, FrameQuiet::Deferred::ForThisThread().Seconds());
            return snap.reading;
        };
        adaptiveHost.nlsMapping = [&h]() { return h.KnownNlsMapping(); };
        adaptiveHost.ssimInChain = [&]() { return h.customHooks.SubmitsFile("SSimDownscaler.glsl", lowLatencyQueue); };
        adaptiveHost.motion = [&]() {
            AdaptiveDownscaleStage::MotionSource m;
            const VpMotion::P3FieldSet live =
                h.vectorEstimate.LiveFor(sourceSequence, h.vpvSettings.motionHistoryFixes);
            m.live = live.valid && !VpvImpl::VpPhaseDrawn(h, renderImage);
            if (m.live)
            {
                m.field = live.field;
                m.frameTrust = live.frameTrust;
                m.grainError = live.grainError;
                m.minTrustedShare = h.vectorEstimate.MinTrustedShare();
                // F-23: forward P3 grid blockSize and scaleToSourcePx from VectorEngine::FieldOf / kP3AnalysisField.
                VpMotion::VerifiedField vf{};
                const uint64_t liveTo = h.vectorEngine.LatestVerifiedFieldSeq();
                bool haveVf = (liveTo != 0 && h.vectorEngine.FieldOf(liveTo, vf) && vf.pairFrom == sourceSequence) ||
                    (sourceSequence != 0 && h.vectorEngine.FieldOf(sourceSequence + 1u, vf) && vf.pairFrom == sourceSequence);
                if (!haveVf && sourceSequence != 0)
                {
                    const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(&h, sourceSequence);
                    if (fm.Valid())
                    {
                        const VpSkeleton::AcquireResult rField =
                            fm.memo->Acquire(VpSkeleton::kP3AnalysisField, sourceSequence, VpSkeleton::AcquireForm::Gpu);
                        if (const VpMotion::VerifiedField* p3 = VpMotion::P3FieldFactsOf(rField))
                        {
                            vf = *p3;
                            haveVf = true;
                        }
                    }
                }
                if (haveVf)
                {
                    if (vf.blockSize > 0)
                        m.fieldBlockPx = vf.blockSize;
                    if (vf.scaleToSourcePx > 0.0f && std::isfinite(vf.scaleToSourcePx))
                        m.fieldScaleToSourcePx = vf.scaleToSourcePx;
                }
            }
            return m;
        };
        adaptiveHost.publishStatus = [&h]() { h.PublishCustomShaderStatus(); };
        adaptiveHost.isPrescaler = [&h](const pl_hook* hook) { return h.customHooks.IsPrescalerHook(hook); };
        {
            SourceResolutionMonitor::ScopedRenderMonitor renderMonitorScope(&h.vpv.sourceAnalysis.sourceMonitor);
            h.adaptiveStage.Register(adaptiveFrame, adaptiveHost,
                { h.bitrateWeightScale, h.adaptiveGrainMapWanted, h.adaptiveNoSsimLogged }, h.frameHooks);
        }
        // ADR-0001 (findings 2026-10-25 #1): SSimDownscaler missing or a GPU failure is visible.
        const FallbackCatalog::Decision scalingFallback = h.adaptiveStage.Fallback();
        // CB-A-6: the kinds are exclusive per frame; the others are released so a stale one never lingers.
        for (int i = 0; i < FallbackCatalog::kOutputScalingIdCount; ++i)
            if (!scalingFallback.engaged || scalingFallback.id != FallbackCatalog::OutputScalingId(i))
                h.ReleaseFallback(FallbackCatalog::OutputScalingId(i));
        if (scalingFallback.engaged) h.EngageFallback(scalingFallback.id.c_str(), scalingFallback.reason);
    }
    // output.dither switched off (pipeline_slots_off): no quantiser hook, libplacebo's dither.
    if (!h.pipelineSlots.Runs(PipelineSlots::Id::OutputDither))
        DitherSlot::RemoveQuantisers(h.frameHooks, [&](const pl_hook* hook) { return h.customHooks.IsQuantizerHook(hook); });
    // Delta 5 (D5-1): the sigma-delta's code domain comes from this
    // frame's target, never from the shader rule: range, swapchain sample
    // depth and the colour depth it quantises to. A float or 16-bit
    // target is not an 8/10-bit code domain: the sigma-delta is left out
    // of that frame (audit delta5-beta.md).
    // Audit 2026-10-16 (bit depth): rgba32f output FBO support cached per (host, gpu, gpuEpoch) in CoreSegmentCaches.
    const int resolvedLinkDepth = outputDepthDecision.quantizationBypassedForFloat
        ? 0
        : outputDepthDecision.effectiveColorDepth;
    SigmaDeltaDomain::Domain ditherDomain = SigmaDeltaDomain::FromTarget(target.repr, resolvedLinkDepth);
    bool outputFloat32 = false;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
    const int targetColorBits = ditherDomain.color > 0 ? ditherDomain.color : ditherDomain.sample;
    h.renderParams.output_fbo_float32 =
        !h.pipelineSlots.OriginalPathway() && targetColorBits >= 10 &&
        PicturePrecision::FboFloat32(h.vpvSettings.fboFloat32);
    auto supportsFloat32 = [](const void* g) {
        const pl_fmt f = pl_find_fmt(static_cast<pl_gpu>(g), PL_FMT_FLOAT, 4, 32, 0,
            static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE));
        return f != nullptr && f->component_depth[0] >= 32;
    };
    outputFloat32 = h.renderParams.output_fbo_float32 && h.d3d11 &&
        Vpv::Segments::CoreSegmentCaches::Instance().GpuSupportsFloat32Fbo(&h, h.d3d11->gpu, supportsFloat32);
#endif
    OutputSegments::DitherPrep ditherPrep;
    bool ditherAny = false;
    {
        h.outputFinish.BeginFrame();   // S3 (output finish), step 1: the dither's code domain
        ditherPrep = h.outputFinish.PrepareDither(h.frameHooks, ditherDomain, outputFloat32, h.pipelineSlots);
        ditherAny = ditherPrep.found && !ditherPrep.slotOff;
        h.sigmaDeltaRanLast = ditherAny && ditherDomain.supported && !ditherPrep.domainDropped;   // vector engine: the output consumer's want
        const std::string domainLog = OutputSegments::OutputFinishSegment::DescribeDitherDomainChange(ditherDomain, ditherAny, h.sigmaDeltaDomainLogged);
        if (!domainLog.empty())
            DebugLog::Log("%s", domainLog.c_str());
        // Silent-fallbacks batch: the sigma-delta asked for but not running is visible (ADR-0001).
        h.SyncFallback(OutputSegments::OutputFinishSegment::DitherFallback(ditherPrep, ditherDomain, h.customHooks.QuantizerProblem()));
    }
    const pl_hook* effectiveNls = submittedNls;
    if (submittedNls)
    {
        // Wave B (T-A1) / F-03: substitute bundled vp_NLS.glsl / vp_NLSPlus.glsl strictly on the VP-V pathway
        // (Original pathway returns early above and runs Bill's untouched NLS.glsl bit-identically).
        const pl_hook* prevVpNlsHook = h.vpNlsHook;
        const std::map<std::string, std::string> nlsFixed = h.bill.FixedNlsParameters(h.nlsRule);
        effectiveNls = Vpv::RendererHost::RouteNlsHookForPathway(
            OriginalPathwayOf(hostImpl),
            submittedNls,
            [&]() {
                return Vpv::RendererHost::ResolveVpNlsHook(
                    submittedNls, h.nlsRule, nlsFixed, hookTemplates, h.d3d11,
                    &VpvHostInternal::ReadUserShader,
                    h.vpNlsHook, h.vpNlsHookKey, h.vpNlsMissingReason);
            });
        if (h.vpNlsHook != prevVpNlsHook)
        {
            if (Vpv::RendererHost::HasFailedVpNlsSignature(&h))
            {
                Vpv::RendererHost::ClearVpNlsSafeFit(
                    &h, h.renderer, h.temporalRenderer.ProcessingRenderer(h.renderer));
            }
            else
            {
                Vpv::RendererHost::ClearVpNlsSafeFit(&h, nullptr, nullptr);
            }
        }
        if (!h.vpNlsMissingReason.empty())
            h.EngageFallback("vp_nls_shader", h.vpNlsMissingReason);
        else
            h.ReleaseFallback("vp_nls_shader");
        float nlsActiveLo = 0.0f;
        float nlsActiveHi = 1.0f;
        float nlsActiveLoCross = 0.0f;
        float nlsActiveHiCross = 1.0f;
        const bool trustedNlsPicture = hdrTrustedPicture.available &&
            hdrTrustedPicture.sourceGeneration == frameGeneration;
        Vpv::RendererHost::ComputeNlsActiveRange(
            trustedNlsPicture,
            hdrTrustedPicture.left, hdrTrustedPicture.top,
            hdrTrustedPicture.right, hdrTrustedPicture.bottom,
            hdrTrustedPicture.rasterWidth, hdrTrustedPicture.rasterHeight,
            h.nlsDecision.verticalWarp,
            renderImage.crop.x0, renderImage.crop.y0,
            renderImage.crop.x1, renderImage.crop.y1,
            nlsActiveLo, nlsActiveHi);
        Vpv::RendererHost::ComputeNlsActiveRange(
            trustedNlsPicture,
            hdrTrustedPicture.left, hdrTrustedPicture.top,
            hdrTrustedPicture.right, hdrTrustedPicture.bottom,
            hdrTrustedPicture.rasterWidth, hdrTrustedPicture.rasterHeight,
            !h.nlsDecision.verticalWarp,
            renderImage.crop.x0, renderImage.crop.y0,
            renderImage.crop.x1, renderImage.crop.y1,
            nlsActiveLoCross, nlsActiveHiCross);
        Vpv::RendererHost::SetNlsActiveRange(effectiveNls, nlsActiveLo, nlsActiveHi, nlsActiveLoCross, nlsActiveHiCross);
        Vpv::RendererHost::SetNlsSampling(effectiveNls, h.vpvSettings.nlsSamplingCatmull);
        // Keep NLS before the output quantiser in h.frameHooks (pinned order: [..., nls, quantiser, ...]);
        // KeepDitherLast only reorders PL_HOOK_OUTPUT hooks, while NLS runs at an earlier stage.
        auto nlsInsertIt = h.frameHooks.end();
        for (auto it = h.frameHooks.begin(); it != h.frameHooks.end(); ++it)
        {
            if (h.customHooks.IsQuantizerHook(*it))
            {
                nlsInsertIt = it;
                break;
            }
        }
        h.frameHooks.insert(nlsInsertIt, effectiveNls);
        submittedNls = effectiveNls;
    }
    else
    {
        h.ReleaseFallback("vp_nls_shader");
    }
    // The dither is the last processing of every picture: run KeepDitherLast AFTER effectiveNls is
    // appended so NLS stays before the output quantiser (pinned order: [..., nls, quantiser, ...]).
    // The occlusion mask and the encoding repair are placed relative to it below.
    {
        // S3 step 2.
        if (h.outputFinish.KeepDitherLast(h.frameHooks, pl_color_levels_guess(&target.repr) == PL_COLOR_LEVELS_FULL))
        {
            if (!h.sigmaDeltaReorderLogged)
                DebugLog::Log("Sigma-delta: another OUTPUT-stage shader was configured after it; the sigma-delta now runs last");
            h.sigmaDeltaReorderLogged = true;
        }
    }
    h.SyncFallback(FallbackCatalog::GeometrySafeFit(Vpv::RendererHost::IsVpNlsSafeFitLatched(&h)));
    // Stage 6c: the occlusion mask for this source frame's first refresh,
    // into alpha just before the sigma-delta (which must take it: its
    // `occlusion_mask` parameter). Not on cadence repeats (the same
    // picture again) and not with NLS (a non-linear output mapping).
    // S1: the grain map (Stage 8, the previous source frame's: this
    // render's map pass writes the other buffer) for the sigma-delta's
    // tolerance, on every present while the map is in use.
    pl_tex grainMap = h.vpvSettings.ditherGrainToleranceScale > 1.0 && h.adaptiveDownscale.Active() &&
        h.adaptiveDownscale.LastMapState() == AdaptiveDownscale::MapState::Used ? h.adaptiveDownscale.GrainMap() : nullptr;
    if (h.vpvSettings.occlusionMask || h.dejudderMaskParamSet || grainMap || h.grainToleranceParamSet)
    {
        int maskSlot = -1;
        for (int slot = 0; slot < 2; ++slot)
            if (h.dejudderExtras.dejudderMaskSequence[slot] == sourceSequence && sourceSequence != 0 &&
                h.motionValidity.Current(h.dejudderExtras.dejudderMaskEpoch[slot]))
                maskSlot = slot;
        // Stage 12: both map through the native source crop by relative
        // position, so they hold at any re-base size (the vectors are the
        // native frame's; a factor change does not touch them).
        // (A picture between frames is not A: A's mask would sit t * v off.)
        bool install = h.vpvSettings.occlusionMask && maskSlot >= 0 && h.dejudder && !cadenceRepeat &&
            !VpvImpl::VpPhaseDrawn(h, renderImage) &&
            h.vectorEstimate.OcclusionOnVp(h.pipelineSlots.OriginalPathway(), maskSlot);
        bool grainInstall = grainMap != nullptr;
        // 6c-2: with NLS the mask follows the NLS shader's own map. Only
        // the bundled NLS / NLS+ maps are known; any other NLS shader, or
        // a rule missing a parameter, keeps the mask off (logged once).
        NlsMaskMapping::Mapping nlsMapping;
        if ((install || grainInstall) && submittedNls)
        {
            nlsMapping = h.KnownNlsMapping();
            if (!nlsMapping.valid)
            {
                if (install && !h.dejudderMaskNlsLogged)
                    DebugLog::Log("De-judder occlusion mask: not used with NLS shader '%s' (its map is not known)",
                        h.nlsRule.filename.c_str());
                if (install)
                    h.dejudderMaskNlsLogged = true;
                install = false;
                grainInstall = false;
            }
        }
        if (h.outputFinish.OcclusionMaskDisabled())
        {
            install = false;
            grainInstall = false;
        }
        // S3 step 3: the mask's parameters and its place just before the dither.
        const size_t sigmaIndex = h.outputFinish.MarkMask(
            h.frameHooks, install, grainInstall, h.vpvSettings.ditherGrainToleranceScale);
        if (sigmaIndex == h.frameHooks.size())
            grainInstall = false;
        h.grainToleranceParamSet = grainInstall;
        if (install && sigmaIndex == h.frameHooks.size())
        {
            install = false;
            if (!h.dejudderMaskNoSigmaLogged)
                DebugLog::Log("De-judder occlusion mask: on, but no sigma-delta in the shader chain takes it");
            h.dejudderMaskNoSigmaLogged = true;
            h.dejudderMaskState = "mask off (no sigma-delta)";
        }
        else if (h.vpvSettings.occlusionMask && maskSlot >= 0 && submittedNls && !nlsMapping.valid)
            h.dejudderMaskState = "mask off (NLS shader not known)";
        else if (!submittedNls && h.dejudderMaskState == "mask off (NLS shader not known)")
            h.dejudderMaskState.clear();
        // Set only when the parameter was really written as 1 (audit 6b-2b).
        h.dejudderMaskParamSet = install;
        if (install || grainInstall)
        {
            h.occlusionMaskHook.SetFrame(
                install ? h.vectorEstimate.OcclusionOnVp(h.pipelineSlots.OriginalPathway(), maskSlot) : nullptr,
                renderImage.crop,
                target.crop);
            h.occlusionMaskHook.SetGrain(
                grainInstall ? grainMap : nullptr,
                static_cast<float>(h.vpvSettings.adaptive.grainFloor));
            // NLS's coordinates span the source crop (measured: the
            // MAIN-stage texture libplacebo hooks is the cropped picture).
            if (submittedNls)
                h.occlusionMaskHook.SetNls(nlsMapping, renderImage.crop);
            h.outputFinish.InsertMask(h.frameHooks, sigmaIndex);
        }
        if (install)
        {
            h.dejudderExtras.dejudderMaskSequence[maskSlot] = 0;   // used: not again for a repeat
            h.dejudderMaskUsedTick = GetTickCount64();
            h.dejudderMaskState.clear();
            static GeneralRate::LogInterval maskLog = GeneralRate::LogInterval::ForFrames(2400);   // fixed-constant batch B7 2026-10-18: seconds, not frames
            if (maskLog.DueOr(++h.dejudderMaskFrames == 1))
                DebugLog::Log("De-judder occlusion mask: used on %llu source frames (hook applied %llu, failed %llu)",
                    h.dejudderMaskFrames, h.occlusionMaskHook.Applied(), h.occlusionMaskHook.Failed());
        }
        // W23-IR-M1 / W23-REG-M2: surface occlusionMaskHook GPU failures visibly via the registered
        // "motion consumers" windowed tracker, firing only when Failed() increments so healthy frames expire cleanly.
        const uint64_t occFailed = h.occlusionMaskHook.Failed();
        if (occFailed < h.dejudderExtras.lastOcclusionMaskFailed)
            h.dejudderExtras.lastOcclusionMaskFailed = 0;
        if (occFailed > h.dejudderExtras.lastOcclusionMaskFailed)
        {
            h.dejudderExtras.lastOcclusionMaskFailed = occFailed;
            h.SyncFallback(h.dejudderExtras.motionConsumerFailures.Note(GetTickCount64(), "occlusion / grain map hook failed"));
        }
        else if (install || grainInstall)
            h.SyncFallback(h.dejudderExtras.motionConsumerFailures.Note(GetTickCount64(), nullptr));
    }
    // Stage 10: BTB/WTW through libplacebo for SDR. Decided on this
    // frame's source and target; libplacebo is then told the source is in
    // the target's colour space and VP's hooks do the conversion.
    // Hunt 2 (08 #1): true when Prepare relabelled renderImage.color; the
    // temporal renderer's retained frames then get the same label, so no
    // frame is converted twice (TemporalRenderer::Render historyColor).
    // F54: capture pre-relabel source transfer BEFORE extendedRange.Prepare can relabel SDR -> HDR.
    const bool preRelabelHdrSource = Vpv::DebandYield::IsHdrTransfer(renderImage.color.transfer);
    h.lastSourceTransferIsHdr = preRelabelHdrSource;
    h.s3Frame.extendedRangeRelabelled = false;
    {
        const ExtendedRangeStage::Frame extendedFrame = ExtendedRangeStage::BuildHostFrame(
            h.vpvSettings.preserveExtendedRange,
            h.vpvSettings.extendedRangeMoreCases,
            h.renderParams.peak_detect_params != nullptr,
            h.temporalRenderer.Active(),
            h.temporalRenderer.Mixing(),
            renderImage,
            target,
            h.pipelineSlots.Runs(PipelineSlots::Id::ColourExtendedRange));
        h.s3Frame.extendedRangeRelabelled = h.extendedRange.Prepare(extendedFrame, renderImage.color, target.color, h.frameHooks);
        h.extendedRangeHooks.SetOnePassAllowed(h.vpvSettings.efficiencyFixes);
        if (h.vpvSettings.efficiencyFixes && h.extendedRangeIdle.Note(
                h.extendedRange.LastDecision().Active(),
                h.extendedRangeHooks.HoldsTextures(),
                std::chrono::duration<double>(SteadyClock::now().time_since_epoch()).count()))
            h.extendedRangeHooks.Release();
        if (h.extendedRangeHooks.CarryFallbackEngaged())
            h.EngageFallback("extended range one-pass carry",
                ExtendedRange::CarryPassReasonText(h.extendedRangeHooks.CarryPasses()));
        else
            h.ReleaseFallback("extended range one-pass carry");
        h.SyncFallback(h.extendedRange.Fallback(h.vpvSettings.preserveExtendedRange));
    }

    // Stage 6d (motion.consumers): the de-judder rendered-picture cache and the extras' geometry.
    h.RegisterDejudderCacheFrame(
        target, renderImage, relocatedSubtitle, subtitleCompositionSucceeded,
        submittedNls != nullptr, cadenceRepeat, sourceSequence);
    h.NoteLaneAheadHost();
    if (&frameParams != &h.renderParams)
        frameParams = h.renderParams;
    h.shaderCompile.Mark(h.cache, "frame hook collection");   // L2 stage A mark: what the host compiled before the render call
    h.passTimerHook.Install(frameParams);
    // R2-FIX-DVFID H1: dv_l1_authority removes peak detection while L1 drives the curve;
    // dv_l5_bounds seeds its crop from L5 at cold start.
    bool l5PeakUsed = false;
    if (dvSwitches.l1Authority && h.dvStage.HasAuthoritativeDvL1())
    {
        frameParams.peak_detect_params = nullptr;
    }
    else if (const VpvDolbyVisionMetadata* l5Dm = DvHostFidelity::EffectiveDvMetadataForStage(
        h.pipelineSlots.OriginalPathway() || !dvSwitches.l5Bounds, dvVpMapping,
        dvMetaPtr))
    {
        l5PeakUsed = h.dvStage.ApplyL5PeakDetectCrop(hdrTrustedPicture.available,
            hdrTrustedPicture.left, hdrTrustedPicture.top, hdrTrustedPicture.right, hdrTrustedPicture.bottom,
            l5Dm, width, height, frameParams, &renderImage.crop);
    }
    h.dvStage.NoteL5Used(h.dynamicDrive.LastFrameUsedL5() || l5PeakUsed);
    const bool saturationGivenBack =
        h.vpvSettings.saturationReplaced && !h.dvStage.AppearanceDecision().active;
    h.SyncFallback(FallbackCatalog::SaturationReplaced(
        h.vpvSettings.saturationReplaced && !saturationGivenBack,
        h.vpvSettings.saturationConfigured));
    const uint64_t retiredGeneration = RetiredChoice::SessionGeneration();
    if (retiredGeneration != h.retiredChoiceSynced)
    {
        h.retiredChoiceSynced = retiredGeneration;   // D11: a removed saved choice runs as its default
        h.SyncFallback(FallbackCatalog::RetiredSettingValues(RetiredChoice::SessionText()));
    }
    const uint64_t invalidGeneration = InvalidChoice::SessionGeneration();
    if (invalidGeneration != h.invalidChoiceSynced)
    {
        h.invalidChoiceSynced = invalidGeneration;   // SR-13: an unrecognised saved value keeps the base setting
        h.SyncFallback(FallbackCatalog::InvalidSettingValues(InvalidChoice::SessionText()));
    }
    h.SyncFallback(FallbackCatalog::LedShadowCapNoRoomLight(
        h.vpvSettings.intentBlack == BlackIntentMode::LedProtect &&
        h.vpv.led.intent.ledShadowCapNoRoomLight));
    if (saturationGivenBack)
    {
        h.frameColorAdjustment =
            h.renderParams.color_adjustment ? *h.renderParams.color_adjustment : pl_color_adjustment_neutral;
        h.frameColorAdjustment.saturation =
            1.0f + static_cast<float>(h.vpvSettings.saturationConfigured) / 100.0f;
        frameParams.color_adjustment = &h.frameColorAdjustment;
    }
    const bool debandHdrSource = preRelabelHdrSource;
    const bool billDebandExplicit = h.billDebandExplicit.load(std::memory_order_acquire);
    const bool vpDebandRequested = h.vpvSettings.debandVp != "off";
    const FallbackCatalog::DebandPlan debandPlan = FallbackCatalog::PlanDeband(
        h.debandYieldedToVp && !debandHdrSource,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband),
        h.debander.LastApplyFailed() && !debandHdrSource,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
        h.debander.LastFailureError());
    h.SyncFallback(debandPlan.fallback);
    h.SyncFallback(FallbackCatalog::VpDeband(
        vpDebandRequested,
        h.debandYieldedToVp,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband),
        h.debander.LastApplyFailed() && !debandHdrSource,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
        h.debander.LastFailureError(),
        debandHdrSource));
    // F54 / S5: surface HDR deband gating as status text (never as a permanent fallback failure).
    const std::string hdrDebandStatus = FallbackCatalog::HdrDebandStatusText(
        debandHdrSource, billDebandExplicit, vpDebandRequested);
    if (hdrDebandStatus != h.hdrDebandStatusLogged)
    {
        h.hdrDebandStatusLogged = hdrDebandStatus;
        if (!hdrDebandStatus.empty())
            DebugLog::Log("%s", hdrDebandStatus.c_str());
    }
    {
        static const std::string kHdrDebandPrefix("HDR deband: ");
        std::lock_guard<std::mutex> guard(h.shaderStatusMutex);
        auto& list = h.activeCustomShaders;
        auto it = std::find_if(list.begin(), list.end(), [&](const std::string& line) {
            return line.compare(0, kHdrDebandPrefix.size(), kHdrDebandPrefix) == 0;
        });
        if (hdrDebandStatus.empty())
        {
            if (it != list.end())
                list.erase(it);
        }
        else if (it == list.end())
        {
            list.push_back(hdrDebandStatus);
        }
        else if (*it != hdrDebandStatus)
        {
            *it = hdrDebandStatus;
        }
    }
    if (debandHdrSource && !billDebandExplicit)
    {
        // F54: on the VP-V pathway, disable libplacebo's automatic deband on HDR (PQ/HLG)
        // regardless of deband_vp, while preserving any explicit Bill HDR deband setting.
        frameParams.deband_params = nullptr;
        h.yieldedDebandLogged = false;
    }
    else if (h.debandYieldedToVp && h.yieldedDebandOn && (h.temporalRenderer.Active() || !debandPlan.libplaceboYields))
    {
        frameParams.deband_params = &h.yieldedDebandParams;
        if (!h.yieldedDebandLogged)
            DebugLog::Log("libplacebo deband: on for temporal frames (VP's debander does not run with smooth motion or deinterlacing)");
        h.yieldedDebandLogged = true;
    }
    else
        h.yieldedDebandLogged = false;
    // No libplacebo plane deband on the raw DV tunnel planes with dv_tunnel_fixes (DvHostStage, WP-14).
    if (h.dvStage.SkipPlaneDeband(
            h.vpvSettings.dvTunnelFixes,
            renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
            frameParams.deband_params != nullptr))
        frameParams.deband_params = nullptr;
    {
        DmPreDeband::Inputs dmIn;
        dmIn.dolbyVisionPicture = renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION;
        dmIn.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmPre);
        dmIn.originalPathway = h.pipelineSlots.OriginalPathway();
        dmIn.mode = h.vpvSettings.dvPostDecodeDeband;
        if (dmIn.dolbyVisionPicture && dmIn.slotRuns && !dmIn.originalPathway &&
            DmPreDeband::ParseMode(dmIn.mode) == DmPreDeband::Mode::Auto)
        {
            const SourceResolutionMonitor::Snapshot dmSnap = h.vpv.sourceAnalysis.sourceMonitor.Read();
            dmIn.tapAvailable =
                renderImage.num_planes > 0 &&
                renderImage.planes[0].texture != nullptr &&
                renderImage.repr.bits.color_depth >= 12;
            dmIn.qualityAvailable = dmSnap.reading && !dmSnap.codingUnavailable;
            dmIn.effectiveBits = 12.0;
            dmIn.bitrateQuality = dmSnap.reading
                ? h.vpv.sourceAnalysis.sourceMonitor.SharedQuality(dmSnap, SourceIdentity::QualityConsumer::Deband, FrameQuiet::Deferred::ForThisThread().Seconds(), &dmIn.effectiveBits)
                : 1.0;
            dmIn.snapLevels = h.vpvSettings.sourceCodingFixes;
            dmIn.grainGuard = h.vpvSettings.debandVpGrainGuard;
        }
        const DmPreDeband::Decision& dmDec = h.dvStage.PrepareDmPreDeband(dmIn, hookTemplates);
        size_t dmCollected = 0;
        if (dmDec.active)
        {
            const size_t start = h.frameHooks.size();
            h.dvStage.DmPreDebandHook().Collect(false, h.frameHooks);
            dmCollected = h.frameHooks.size() - start;
            if (dmCollected > 0)
            {
                h.TagSlotHooks(start, PipelineSlots::Id::ColourDmPre);
                const VpvDolbyVisionMetadata* dmPreL5 = DvHostFidelity::EffectiveDvMetadataForStage(
                    h.pipelineSlots.OriginalPathway() || !dvSwitches.l5Bounds, dvVpMapping, dvMetaPtr);
                const bool hasDmPreL5 = dmPreL5 != nullptr && dmPreL5->valid && dmPreL5->hasActiveArea;
                const bool trustedDmPrePicture = hdrTrustedPicture.available &&
                    hdrTrustedPicture.sourceGeneration == frameGeneration;
                const double dmHeightFactor = h.entrance.PostScalingFactorY() > 0.0
                    ? h.entrance.PostScalingFactorY()
                    : 1.0;
                const int dmFrameHeight = SourceRebase::Scaled(height, dmHeightFactor);
                const auto dmParams = DmPreDeband::ShaderParameters(
                    dmDec, dmFrameHeight, false,
                    DmPreDeband::IntersectNormalizedActiveRectInCrop(
                        renderImage.crop.x0, renderImage.crop.y0,
                        renderImage.crop.x1, renderImage.crop.y1,
                        hasDmPreL5,
                        hasDmPreL5 ? static_cast<int>(dmPreL5->activeAreaLeft) : 0,
                        hasDmPreL5 ? static_cast<int>(dmPreL5->activeAreaTop) : 0,
                        hasDmPreL5 ? static_cast<int>(dmPreL5->activeAreaRight) : 0,
                        hasDmPreL5 ? static_cast<int>(dmPreL5->activeAreaBottom) : 0,
                        trustedDmPrePicture,
                        hdrTrustedPicture.left, hdrTrustedPicture.top,
                        hdrTrustedPicture.right, hdrTrustedPicture.bottom,
                        hdrTrustedPicture.rasterWidth, hdrTrustedPicture.rasterHeight,
                        width, height));
                for (size_t i = start; i < h.frameHooks.size(); ++i)
                    for (const auto& kv : dmParams)
                        CustomHookChain::SetHookParameter(h.frameHooks[i], kv.first, kv.second);
            }
        }
        h.dvStage.FinishDmPreDeband(dmCollected);
    }
    // Stage 8-1 / 8b: both branches in one light domain.
    h.adaptiveStage.ApplyLight(
        frameParams,
        {
            h.vpvSettings.downscaleLight == "gamma",
            h.vpvSettings.upscaleLight == "gamma",
            renderImage.crop,
            target.crop,
            h.pipelineSlots.Runs(PipelineSlots::Id::ScalingOutput),
            h.entrance.PostScalingFactorY(),
            h.entrance.PostScalingFactorX(),
            AdaptiveDownscaleStage::UseVpvDefaultDownscaler(
                h.pipelineSlots.OriginalPathway(),
                h.activeSettings.downscaler,
                h.activeSettings.quality)
        });
    h.OrderFrameSlotHooks();
    // B13: attach debug output stamp at OutputHookOrder::Kind::DebugStamp (rank 500, after kQuantiser = 400).
    // Off by default (VP_DEBUG_OUTPUT_STAMP unset / != "1"): zero hooks, byte-identical output.
    if (!h.pipelineSlots.OriginalPathway() && h.d3d11 && h.d3d11->gpu)
    {
        OutputSegments::AppendDebugOutputStampHook(
            h.frameHooks,
            h.d3d11->gpu,
            h.debugOutputStampHook,
            h.debugOutputStampGpu,
            h.debugOutputStampWord,
            h.debugOutputStampWordValid,
            sourceSequence,
            h.debugOutputStampIndex++);
    }
    // SEAM-24 (WP-24 repeat reuse, call 1 of 3): run strictly after peak_detect_params, color_adjustment,
    // deband_params, ColourDmPre, adaptiveStage.ApplyLight, and OrderFrameSlotHooks() are finalized.
    h.repeatReuse.SetOptions({
        h.vpvSettings.repeatRenderReuse,
        h.pipelineSlots.OriginalPathway(),
        h.pipelineSlots.Runs(PipelineSlots::Id::OutputPresentation)
    });
    if (h.repeatReuse.Active())
    {
        const bool seenRecentRepeat = VpRepeatReuse::AdvanceRepeatObservationWindow(
            h.repeatReuseWindowRemaining,
            h.repeatReuseLastSourceSeq,
            h.repeatReuseWindowGeneration,
            frameGeneration,
            sourceSequence,
            cadenceRepeat,
            videoFrame.IsSourceDiscontinuity());
        h.repeatReuse.SetContext(h.RepeatReuseContext(renderImage, target));
        if (subtitleCompositionSucceeded)
            h.repeatReuse.NoteSubtitleComposition(relocatedSubtitle, 0, true);
        const uint64_t reuseSettingsGen =
            h.activeSettingsGeneration ^ (h.pictureProcessingEpoch * 0x9E3779B97F4A7C15ULL);
        const double reuseSrcHz = h.pulldownFilmHz > 0.0 ? h.pulldownFilmHz : captureRateHz;
        const double reuseLoadedDispHz = h.renderLoadDisplayRefreshHz.load(std::memory_order_acquire);
        const double reuseDispHz = reuseLoadedDispHz > 0.0
            ? reuseLoadedDispHz
            : (h.customHookRefreshHz > 0.0
                ? h.customHookRefreshHz
                : (state.displayMode ? state.displayMode->RefreshRateHz() : 0.0));
        const bool reuseNextIsRepeat = VpRepeatReuse::CadenceExpectsRepeats(
            h.repeatNextQueued,
            seenRecentRepeat,
            reuseSrcHz,
            reuseDispHz);
        // pl_render_default_params / pl_render_high_quality_params always populate frame_mixer
        // (&pl_filter_oversample), which single-frame pl_render_image ignores when frame mixing is off;
        // real mixing is already gated by h.smoothMotionEngine || h.temporalRenderer.Mixing() in RepeatReuseContext.
        pl_render_params reuseKeyParams = frameParams;
        if (!h.smoothMotionEngine && !h.temporalRenderer.Mixing())
            reuseKeyParams.frame_mixer = nullptr;
        h.repeatReuse.PrepareFirstPresent(
            RepeatRenderReuse::KeyFrom(
                sourceSequence, cadenceRepeat, reuseNextIsRepeat, frameGeneration,
                reuseSettingsGen, renderImage, target, reuseKeyParams,
                h.DisplayLutSignature()),
            h.frameHooks);
    }
    else
    {
        h.repeatReuseWindowRemaining = 0;
        h.repeatReuseLastSourceSeq = 0;
        h.repeatReuseWindowGeneration = 0;
    }
    // libplacebo 7.360.1 drops the output encoding (limited range) after
    // a texture-input PRE_OUTPUT hook (including rendered-picture cache hook);
    // the repair runs first at OUTPUT, before any OUTPUT-stage shader such as the sigma-delta.
    h.s3Frame.renderErrors = pl_renderer_get_errors(h.renderer);
    // S3 step 4.
    if (h.outputFinish.Repair(
            h.frameHooks, &h.s3Frame.renderErrors,
            target.lut ? target.lut_type : PL_LUT_UNKNOWN, target.repr))
    {
        h.NoteEncodingRepairActive(target.repr);
    }
    h.NoteLiveHooks(h.frameHooks, effectiveNls);   // D6 #3 / fix soak-shader: record final ordered chain including ColourDmPre
    frameParams.hooks = h.frameHooks.empty() ? nullptr : h.frameHooks.data();
    frameParams.num_hooks = static_cast<int>(h.frameHooks.size());
    h.nlsRetryHooks.Snapshot(frameParams, effectiveNls);
    if (h.dejudderExtras.dejudderGeometryValid &&
        h.dejudder && renderImage.num_planes > 0 && renderImage.planes[0].texture != nullptr)
    {
        int pL = 0, pT = 0, pR = 0, pB = 0;
        if (h.dejudder->GivenPictureArea(pL, pT, pR, pB) &&
            pR > pL && pB > pT &&
            h.dejudder->EstimateWidth() == renderImage.planes[0].texture->params.w &&
            h.dejudder->EstimateHeight() == renderImage.planes[0].texture->params.h)
        {
            h.dejudderExtras.dejudderGeometry.activeSourceRect = {
                static_cast<float>(pL), static_cast<float>(pT), static_cast<float>(pR), static_cast<float>(pB)
            };
            h.dejudderExtras.dejudderGeometry.hasActiveSourceRect = true;
        }
    }
    if (h.dejudderExtras.dejudderNextVectorsSequence != 0 &&
        h.dejudderExtras.dejudderNextVectorsSequence == sourceSequence && !cadenceRepeat &&
        h.dejudderExtras.dejudderNextVectors && h.dejudderExtras.dejudderGeometryValid &&
        h.SameGeometry(h.dejudderExtras.dejudderGeometry, h.dejudderExtras.dejudderNextVectorsGeometry) &&
        h.dejudderExtras.ditherNextGate.CheckAt(h.motionValidity, sourceSequence) &&
        VpResync::CarryValid(h.resync, h.dejudderExtras.dejudderNextVectorsFrom, sourceSequence))
    {
        if (h.s3Frame.nextVectorGuard.Apply(
                frameParams.hooks, frameParams.num_hooks, h.dejudderExtras.dejudderNextVectors))
        {
            ++h.dejudderExtras.ditherVectorsNextUsed;
            if (!h.dejudderExtras.ditherVectorsNextLogged)
            {
                h.dejudderExtras.ditherVectorsNextLogged = true;
                DebugLog::Log("Sigma-delta vectors on the new frame's present: the de-judder's (own search skipped)");
            }
        }
    }
    h.dejudderExtras.dejudderNextVectorsSequence = 0;
    h.dejudderExtras.dejudderNextVectorsFrom = 0;
    VpResync::TakeIfDriving(h.resync, h.resyncDrive, VpResync::Reader::SigmaDelta);
    h.dejudderExtras.ditherNextGate.Clear();
    // W23-4p (G-T1): live dither_need GPU block pass + HookGuard bind.
    {
        OutputSegments::DitherNeedGpuRequest dnReq;
        dnReq.gpu = h.d3d11 ? h.d3d11->gpu : nullptr;
        SourceIdentity::QualityView dnQuality;
        if (h.vpvSettings.ditherNeed == "auto" && !h.pipelineSlots.OriginalPathway())
        {
            dnQuality = h.vpv.sourceAnalysis.sourceMonitor.QualityView(FrameQuiet::Deferred::ForThisThread().Seconds());
            OutputSegments::OutputFinishSegment::PopulateDitherNeedRequest(
                h.d3d11 ? h.d3d11->gpu : nullptr,
                &h,
                sourceSequence,
                ditherAny,
                ditherPrep.slotOff,
                ditherDomain.supported,
                ditherDomain.color,
                submittedNls != nullptr,
                &dnQuality,
                h.activeSettings.sdrTargetNits,
                h.activeSettings.sdrBlackNits,
                h.activeSettings.hdrToneMapTargetGamma.c_str(),
                h.activeSettings.toneMapping.c_str(),
                h.activeSettings.quality.c_str(),
                h.activeSettings.toneTuning,
                h.vpvSettings.sdrTone,
                h.activeSettings.sdrInputTransfer.c_str(),
                h.activeSettings.outputGamma.c_str(),
                h.activeSettings.hasContrastRecovery,
                static_cast<double>(h.activeSettings.contrastRecovery),
                renderImage,
                target,
                captureRateHz,
                nominalSourceRateHz,
                h.customHooks,
                dnReq);
        }
        else
        {
            dnReq.originalPathway = h.pipelineSlots.OriginalPathway();
        }
        const DitherNeedSeam::Outcome need = h.outputFinish.RunDitherNeedGpu(
            dnReq,
            frameParams.hooks,
            frameParams.num_hooks,
            [&h](std::function<void()> fn) { h.s3Frame.nextVectorGuard.AttachRelease(std::move(fn)); });
        h.SyncFallback(need.fallback);
        if (h.outputFinish.DitherNeedStatusChanged(need.status) && !need.status.empty())
            DebugLog::Log("%s", h.outputFinish.FormatDitherNeedLog(need.status).c_str());
    }
    static_assert(
        LibplaceboErrors::kFbo == PL_RENDER_ERR_FBO &&
        LibplaceboErrors::kHooks == PL_RENDER_ERR_HOOKS &&
        LibplaceboErrors::kBlur == PL_RENDER_ERR_BLUR &&
        LibplaceboErrors::kContrastRecovery == PL_RENDER_ERR_CONTRAST_RECOVERY,
        "LibplaceboErrors bit values must mirror enum pl_render_error");
    h.SyncFallback(LibplaceboErrors::Latched(
        static_cast<int>(h.s3Frame.renderErrors.errors), h.pipelineSlots.OriginalPathway()));
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
    constexpr bool laneHasFloat32Fbo = true;
#else
    constexpr bool laneHasFloat32Fbo = false;
#endif
    h.SyncFallback(PicturePrecision::Precision(
        h.pipelineSlots.OriginalPathway(), laneHasFloat32Fbo, h.vpvSettings.fboFloat32));
    // SW-REPAIR TD-12(b) / Stage 4: release unwired fallback once Stage::TemporalDetail is wired in EntranceSegment.
    h.SyncFallback(FallbackCatalog::TemporalDetailNotWired(
        h.vpvSettings.temporalDetail != "off" && !EntranceSegment::Wired(EntranceSegment::Stage::TemporalDetail)));
    // Bill's output negotiation, observed from VP-V (no Bill edit): the composed fallback is a blit swapchain created with Limited suppressed;
    // a request that is not honoured leaves requestedEncodingActive false with a reason while rendering stays safe.
    const bool composedLimited = h.swapchainBlit && h.suppressLimitedNegotiation;
    h.SyncFallback(FallbackCatalog::OutputRangeComposed(composedLimited, h.actualOutput.reason));
    const bool requestRejected = !composedLimited && h.actualOutput.safeToRender && !h.actualOutput.requestedEncodingActive &&
        !h.actualOutput.reason.empty();
    h.SyncFallback(FallbackCatalog::OutputRequestRejected(requestRejected, std::string(), h.actualOutput.reason));
    const uint64_t rateGeneration = GeneralRate::AssumedRatesGeneration();
    if (rateGeneration != h.rateAssumedSynced)
    {
        h.rateAssumedSynced = rateGeneration;   // P6-RATE: the unmeasured-rate fallbacks in force (CB-A-3)
        h.SyncFallback(FallbackCatalog::RateAssumed(GeneralRate::AssumedRatesSnapshot()));
    }
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
    frameParams.fbo_float32 = PicturePrecision::FboFloat32(h.vpvSettings.fboFloat32);
#endif
    const bool quantiserInFrame = std::any_of(h.frameHooks.begin(), h.frameHooks.end(),
        [&](const pl_hook* hook) { return h.customHooks.IsQuantizerHook(hook); });
    if (DitherSlot::ClearsLibplaceboDither(
            quantiserInFrame,
            h.vpvSettings.temporalDither == "off",
            h.pipelineSlots.Runs(PipelineSlots::Id::OutputDither)))
    {
        frameParams.dither_params = nullptr;
        frameParams.error_diffusion = nullptr;
    }
    h.SyncFallback(VpWarmupReaper::RetireFallbackDecision(h.warmupReaperOwnerId));
    const pl_gpu currentGpu = h.d3d11 ? h.d3d11->gpu : nullptr;
    if (h.outputMerger && h.outputMerger->Gpu() != currentGpu)
    {
        h.outputMerger->Release(nullptr);
        h.outputMerger.reset();
    }
    if (!h.outputMerger && currentGpu)
        h.outputMerger = std::make_unique<OutputSegments::Merger>(currentGpu, h.outputColour, h.outputFinish);
    if (h.outputMerger)
    {
        h.outputMerger->Configure(h.pipelineSlots, h.vpvSettings.outputSegmentsMerged, 30, h.fallbacks);
        if (h.outputMerger->FallbacksChanged())
            DebugLog::Log("%s", h.fallbacks.Heading().c_str());
    }
    h.s3Frame.temporalEntrance = TemporalHistoryPolicy::Decide(
        h.temporalRenderer.Active(), !h.pipelineSlots.ActiveEntrance().empty());
    if (h.s3Frame.temporalEntrance.showPause)
        h.EngageFallback(TemporalHistoryPolicy::FallbackId(), TemporalHistoryPolicy::PauseText());
    else
        h.ReleaseFallback(TemporalHistoryPolicy::FallbackId());
    if (!h.pipelineSlots.OriginalPathway())
        TraceFrameHookList(&h, frameParams, h.frameSlotHooks, h.customHooks, effectiveNls);
    if (h.grainSeparationHost.Active())
        h.SyncGrainSeparationStatusAndFallbacks();
    {
        const float outW = baseTarget.planes[0].texture
            ? static_cast<float>(baseTarget.planes[0].texture->params.w)
            : (baseTarget.crop.x1 - baseTarget.crop.x0);
        const float outH = baseTarget.planes[0].texture
            ? static_cast<float>(baseTarget.planes[0].texture->params.h)
            : (baseTarget.crop.y1 - baseTarget.crop.y0);
        const AlphaSourceCrop::PresentationRect blankedOut = EdgeBlanking::Apply(
            { 0.0, 0.0, static_cast<double>(outW), static_cast<double>(outH) }, h.edgeBlanking).rect;
        const AnamorphicPresentation::Screen scr = AnamorphicPresentation::FitScreen(
            h.bill.configuredScreenTarget, h.bill.configuredScreenAspect, h.bill.anamorphicScale,
            blankedOut,
            ResolveVerticalPictureAlignment(h.bill.verticalAlignment), h.bill.screenEdgePadding);
        const std::shared_ptr<VpIndicator::Indicator> ind = h.resync.GetIndicator();
        const bool dvRgbFb = state.dolbyVisionTunnel && convertedPayload && (
            DolbyVisionTunnelSdrPassthrough(state.videoFrameEncoding, dvMeta) ||
            (h.vpvSettings.dvTunnelFixes && DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, dvMeta)));
        const double loadedDispHz = h.renderLoadDisplayRefreshHz.load(std::memory_order_acquire);
        const double dispHz = loadedDispHz > 0.0 ? loadedDispHz : h.customHookRefreshHz;
        const double fallbackAspect = h.bill.configuredScreenTarget
            ? h.bill.configuredScreenAspect
            : (outH > 0.0f ? (static_cast<double>(outW) / static_cast<double>(outH)) * h.bill.anamorphicScale : 0.0);
        const bool subRelocated = subtitleCompositionSucceeded && relocatedSubtitle.valid &&
            relocatedSubtitle.source.Valid() && relocatedSubtitle.destination.Valid();
        Vpv::Diagnostics::ActivityToastGpu::FrameInput toastIn{};
        toastIn.host = &h;
        toastIn.gpu = h.d3d11 ? h.d3d11->gpu : nullptr;
        toastIn.baseTarget = &baseTarget;
        toastIn.renderImage = &renderImage;
        toastIn.target = &target;
        toastIn.sourceSequence = sourceSequence;
        toastIn.sourceWidth = width;
        toastIn.sourceHeight = height;
        toastIn.configuredScreenTarget = h.bill.configuredScreenTarget;
        toastIn.scaleOsd = h.activeSettings.scaleOsd;
        toastIn.trustedActivePicture = hdrTrustedPicture.available;
        toastIn.configuredScreenAspect = h.bill.configuredScreenAspect;
        toastIn.anamorphicScale = h.bill.anamorphicScale;
        toastIn.scrL = scr.valid ? static_cast<float>(scr.rect.left) : 0.0f;
        toastIn.scrT = scr.valid ? static_cast<float>(scr.rect.top) : 0.0f;
        toastIn.scrR = scr.valid ? static_cast<float>(scr.rect.right) : outW;
        toastIn.scrB = scr.valid ? static_cast<float>(scr.rect.bottom) : outH;
        toastIn.screenHeight = scr.valid ? static_cast<float>(scr.rect.bottom - scr.rect.top) : outH;
        toastIn.screenPhysicalAspect = scr.valid ? scr.physicalAspect : fallbackAspect;
        toastIn.trustedL = hdrTrustedPicture.left;
        toastIn.trustedT = hdrTrustedPicture.top;
        toastIn.trustedR = hdrTrustedPicture.right;
        toastIn.trustedB = hdrTrustedPicture.bottom;
        toastIn.nlsMode = static_cast<uint8_t>(h.nlsDecision.mode);
        toastIn.nlsSubmitted = submittedNls != nullptr;
        toastIn.subtitleDetected = h.subtitleBoxResult.bounds.Valid();
        toastIn.subtitleMoved = subRelocated;
        toastIn.subtitleFromTopBar = relocatedSubtitle.fromTopBar;
        toastIn.subtitleDeltaY = static_cast<int32_t>(relocatedSubtitle.destination.top - relocatedSubtitle.source.top);
        toastIn.pulldownFilmHz = h.pulldownFilmHz;
        toastIn.pulldownAcquiring = h.pulldownAcquiring;
        toastIn.displayRefreshHz = dispHz;
        toastIn.captureRateHz = captureRateHz;
        toastIn.dejudderReason = static_cast<uint8_t>(h.dejudderReason);
        toastIn.rebaseFactorY = h.rebaseFactor;
        toastIn.rebaseFactorX = h.rebaseFactorX;
        toastIn.rebaseFade = h.rebaseFade;
        toastIn.rebaseWarmupPending = h.rebaseWarmup.Pending() || h.motionWarmup.Pending() ||
            h.contrastRecoveryWarmup.Pending();
        toastIn.resyncFlushes = static_cast<uint64_t>(h.resyncLibplaceboFlushes);
        toastIn.hasResyncIndicator = ind != nullptr;
        toastIn.resyncEra = ind ? ind->Era() : 0u;
        toastIn.resyncFullCount = ind ? ind->Total(VpIndicator::kFull) : 0u;
        toastIn.dvTunnelActive = state.dolbyVisionTunnel && !dvRgbFb;
        toastIn.dvTunnelRgbFallback = dvRgbFb;
        toastIn.dvVpMapping = dvVpMapping;
        toastIn.dvDolbyStyle = dvVpMapping && dolbyStyleWanted;
        toastIn.eotfCode = state.eotf == EOTF::PQ ? 1 : (state.eotf == EOTF::HLG ? 2 : 0);
        toastIn.ledModule = h.dynamicDrive.Module();
        const uint64_t fbRev = h.fallbacks.Revision();
        if (fbRev != h.lastToastFallbackRev)
        {
            h.lastToastFallbackHeading = h.fallbacks.Heading();
            h.lastToastFallbackRev = fbRev;
        }
        toastIn.fallbackHeading = h.lastToastFallbackHeading;
        Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&h, false, toastIn);
    }
    return guard;
}
