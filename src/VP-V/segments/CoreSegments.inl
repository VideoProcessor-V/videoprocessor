// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P4-2 (doc 52 section 4.1 item d): the pipeline-slot registry update and the frame slot-hook ordering, moved VERBATIM out of
// LibplaceboVideoRenderer.cpp (only the signatures gained the LibplaceboVideoRenderer::Impl:: qualification; default arguments stay on
// the declarations in Impl). These are out-of-line member definitions of the renderer's Impl: this file is included ONCE by
// LibplaceboVideoRenderer.cpp right after the Impl struct. It is not a stand-alone header and no other translation unit may include it.
// Render thread (renderMutex held; Initialize and ApplyProfileSettingsLiveLocked), as before.
#pragma once
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>
#include <VP-V/modules/scaling/chroma_upscale/CflHookOffsets.h>
#include <VP-V/segments/CoreSegmentCaches.h>
static bool ReadHookListTraceEnv() { char f[4] = {}; return GetEnvironmentVariableA("VP_HOOK_LIST_TRACE", f, sizeof(f)) != 0 && f[0] == '1'; }

void LibplaceboVideoRenderer::Impl::UpdatePipelineSlots(const RendererSettings& settings)
{
	Vpv::RunningPathway::Store(settings.pipelineOriginalPathway);   // Owner Option A: keep process pathway in sync with active renderer settings
	OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(settings);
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
	// Settings seam (refs/107 s2.4): release VP-V state, GPU pools, demand, and fallbacks before NotifyLifecycle(SettingsApplied).
	renderAheadPresenter.SetOriginalPathway(settings.pipelineOriginalPathway, RenderAheadNow());
	if (settings.pipelineOriginalPathway || settings.ditherNeed != "auto") { outputFinish.ReleaseGpu(d3d11 ? d3d11->gpu : nullptr); SyncFallback(FallbackCatalog::Released("dither need")); }
	if (outputMerger && (settings.pipelineOriginalPathway || !settings.outputSegmentsMerged)) outputMerger->Configure(pipelineSlots, false, 30, fallbacks);
	if (!settings.frameAnalysisStore || settings.pipelineOriginalPathway) ReleaseFallback(FrameAnalysis::kFallbackId); if (!pipelineSlots.Runs(PipelineSlots::Id::RepairDeband)) ReleaseFallback("product.debander"); if (settings.pipelineOriginalPathway || settings.upscaleRoute == "off" || !pipelineSlots.Runs(PipelineSlots::Id::ScalingRoute4k)) entrance.ResetRoute4k();
	if (settings.pipelineOriginalPathway)
	{
		VpMotion::ReleaseVpTimeline(dejudderPolicy, [this](const char* what) { VpvImpl::LogVpTimeline(*this, what); });
		motionAheadFailures = FallbackCatalog::MotionAheadWorker();
		for (const char* id : { "timeline", "calibration LUT BTB/WTW", "delay budget", "look-ahead", "motion look-ahead worker", "occlusion mask", "calibration LUT stage", "calibration LUT slope", "temporal entrance", "libplacebo", "picture precision", "product.debander", "product.detail_pulse", "product.texture_restore", "queue analysis floor", "motion.u7_scene", "motion.pair_global_unavailable", "motion ahead P1" }) ReleaseFallback(id);
		vectorEngine.motionAheadP1BypassShown = false; vectorEngine.motionAheadP1WaitSeq = 0; vectorEngine.motionAheadP1WaitPasses = 0; vectorEngine.motionAheadLastBypassedSeq = 0; vectorEngine.motionAheadP1DeferStreak.store(0, std::memory_order_relaxed);
		vpPhasePlanesValid = false;
		const VpRebaseWarmup::Controller::Outcome warm = rebaseWarmup.EnterOriginalPathway();
		if (warm.fallbackChanged) SyncFallback(warm.fallback);
		Vpv::Diagnostics::ActivityToastGpu::ReleaseForOriginalPathway(this);
		ResetEntrancePlan();
	}
	VpFrameAnalysis::Host::SetLimitedDomain(settings.sourceCodingFixes);   // DIV-AN-01 either/or (Original: off = Bill's codes)
	frameAnalysis.Owner(this).Configure(settings.frameAnalysisStore && !settings.pipelineOriginalPathway,
		VpFrameAnalysis::Host::FullLumaReaders(pipelineSlots, settings.opticalFlow, settings.motionAheadFrames, settings.sourceResolution == "auto"));
	if (vpv.sourceAnalysis.sourceMonitor.SetGeometryDetect(settings.sourceGeometryDetect)) SyncFallback(vpv.sourceAnalysis.sourceMonitor.GeometryDetectFallback());
	if (settings.sourceResolution != "auto") { SyncFallback(FallbackCatalog::SourceResolutionHeld(std::string())); vpv.sourceAnalysis.sourceMonitor.ForgetConventionHold(); sourceAheadFailures = FallbackCatalog::SourceResolutionWorker(); ReleaseFallback("source-resolution worker"); }
	RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::SettingsApplied, this, nullptr, nullptr, settings.resyncEvent.c_str(), nullptr, settings.pipelineOriginalPathway ? 1 : 0, nullptr, static_cast<double>(settings.motionAheadFrames)); // VPV-HOOK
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

void LibplaceboVideoRenderer::Impl::OrderFrameSlotHooks()
{
	FallbackCatalog::Decision held;
	if (sourceAutoActive.load(std::memory_order_acquire) && vpv.sourceAnalysis.sourceMonitor.ConventionHoldChanged(held))
		SyncFallback(held);
	OutputSegments::OrderSlotHooksInPlace(frameHooks, frameSlotHooks, pipelineSlots);
}

// M2 P4-4 (doc 52 section 4.1 item h): the reports after the render call - the merged output segments, the custom-hook failures,
// Dynamic Drive, extended range and the calibration LUT revert - moved VERBATIM out of RenderLocked (the block used no local of it:
// every name is an Impl member). Render thread, renderMutex held, immediately after the render call, as before.
void LibplaceboVideoRenderer::Impl::ReportRenderErrors()
{
    s3Frame.nextVectorGuard.Release(); outputFinish.EndFrameDraws();   // P-05 / GEM-025(b): release Impl-owned guard & drop draw callback
    pl_render_errors hookErrors = pl_renderer_get_errors(renderer);
    // output_segments_merged (audit M4): a stage that failed inside a merged hook takes the
    // same path as a hook libplacebo disabled; a disabled merged hook falls back visibly.
    const std::vector<uint64_t> mergedFailed = outputMerger->Report(&hookErrors);
    if (outputMerger->FallbacksChanged())
        DebugLog::Log("%s", fallbacks.Heading().c_str());
    std::vector<uint64_t> allDisabled;
    if (!mergedFailed.empty())
    {
        allDisabled.assign(hookErrors.disabled_hooks, hookErrors.disabled_hooks + hookErrors.num_disabled_hooks);
        allDisabled.insert(allDisabled.end(), mergedFailed.begin(), mergedFailed.end());
        hookErrors.disabled_hooks = allDisabled.data();
        hookErrors.num_disabled_hooks = static_cast<int>(allDisabled.size());
    }
    if (customHooks.MarkRuntimeFailures(hookErrors.disabled_hooks,
        hookErrors.num_disabled_hooks))
        PublishCustomShaderStatus();
    dynamicDrive.OnHookErrors(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks);
    extendedRange.NoteDisabledHooks(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks);
    // GEM-025(a): the occlusion mask hook disabled by libplacebo is latched (OutputFinishSegment) and reported visibly.
    if (outputFinish.NoteDisabledHooks(hookErrors.disabled_hooks, hookErrors.num_disabled_hooks))
        SyncFallback(FallbackCatalog::OcclusionMaskDisabled(true));
    // output.calibration_lut (VP stage, R1): a disabled or failing hook reverts to libplacebo's
    // target LUT for the rest of the session, visibly (skeleton audit item 5).
    {
        const FallbackCatalog::Decision calibration = calibrationHost.AfterRender(hookErrors);
        if (calibration.engaged) EngageFallback(calibration.id.c_str(), calibration.reason);
        SyncFallback(calibrationHost.SlopeFallbackDecision());
    }
    PassTimers::Inbox::Motion().DrainInto(passTimerHook.acc);
}

static void TraceFrameHookList(const void* renderer, const pl_render_params& frameParams,
    const std::vector<std::pair<const pl_hook*, PipelineSlots::Id>>& frameSlotHooks, const CustomHookChain::Chain& customHooks,
    const pl_hook* submittedNls)
{
    OutputSegments::TraceFrameHookListIfEnabled(renderer, frameParams, frameSlotHooks, customHooks, submittedNls, &ReadHookListTraceEnv);
}

// M2 P4 f (refs/110 s1.3): the frame's hook collection - output colour and Dynamic Drive, the adaptive downscale, the
// sigma-delta and its vectors, the deband and dither plans and the temporal-history decision - moved VERBATIM out of RenderLocked
// (dedent only). The four results the render call needs (frameParams, renderErrors, extendedRangeRelabelled, temporalEntrance) are
// out-parameters: their declarations became assignments. nextVectorGuard stays declared in RenderLocked (its restore runs after the
// render) and comes in by reference. Render thread, renderMutex held, immediately before the render call, as before.
template<class HostImpl, class ConvertedPayloadPtr, class TrustedPicture, class RelocatedSub, class SubPadding, class HookTemplates>
Vpv::S3FrameGuard<HostImpl> Vpv::HostAccess::CollectFrameHooks(HostImpl& h, pl_frame& baseTarget, pl_frame& renderImage, pl_frame& target, int width, int height, bool cadenceRepeat, uint64_t frameGeneration, uint64_t sourceSequence, double captureRateHz, double nominalSourceRateHz, const VideoState& state, const VideoFrame& videoFrame, const ConvertedPayloadPtr& convertedPayload, TrustedPicture& hdrTrustedPicture, RelocatedSub& relocatedSubtitle, SubPadding& safeSubtitlePadding, bool subtitleCompositionSucceeded, const pl_hook* submittedNls, bool lowLatencyQueue, HookTemplates& hookTemplates, pl_render_params& frameParams)
{
    h.s3Frame.nextVectorGuard.Release();
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
    if (h.pipelineSlots.OriginalPathway()) h.renderParams.output_fbo_float32 = false;   // CC W4 MUST-6: Original = Bill's output pass (libplacebo's default FBO), not rgba32f
#endif
    h.outputFinish.BeginFrameDraws(h.pipelineSlots.OriginalPathway() ? std::function<void()>() : std::function<void()>([&h] { h.s3Frame.nextVectorGuard.Release(); }));   // GEM-025(b)
    h.frameHooks.clear();
    h.frameSlotHooks.clear();
    // S2 (output colour + drive): the blocks below decide; outputColour.Collect adds the hooks.
    OutputSegments::ColourFrame colourFrame;
    int sdrToneShapeState = 0;
    // Delta 13: the SDR tone shape and headroom, first at PRE_OUTPUT
    // (before the LED measurement and compensation). SDR source and
    // output only; off installs nothing.
    {
        const bool sdr = !pl_color_space_is_hdr(&renderImage.color) && !pl_color_space_is_hdr(&target.color);
        const bool wanted = SdrToneShape::Active(h.activeSettings.sdrTone) &&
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
            colourFrame.tone.headroom = h.activeSettings.sdrTone.headroom;
            colourFrame.tone.kneeStart = h.activeSettings.sdrTone.kneeStart;
            colourFrame.tone.strength = SdrToneShape::EffectiveStrength(h.activeSettings.sdrTone);
            colourFrame.tone.eotf = h.LedDisplayGamma(target.color.transfer);
            colourFrame.tone.recovery = SdrToneShape::EffectiveRecovery(h.activeSettings.sdrTone, colorMap->contrast_recovery);
            if (colourFrame.tone.strength > 0.0 && colourFrame.tone.recovery > 0.0) OutputSegments::OutputColourSegment::ResolveToneShapeGrainGate(&h, sourceSequence, renderImage.repr.bits.color_depth > 0 ? renderImage.repr.bits.color_depth : 10, colourFrame.tone);
        }
        sdrToneShapeState = state;
    }
    auto logSdrToneShape = [&](int state, const std::string& grainFb = std::string())
    {
        h.SyncFallback(SdrToneShape::StateFallback(state, grainFb));   // GEM-004 + W4-6.7: state 4 (cal LUT) & P10g bind fallback listed
        if (state != h.sdrToneShapeLogged)
        {
            h.sdrToneShapeLogged = state;
            static const char* const names[] = { "off", "active", "off for HDR", "NOT applied (shaders\\SDR tone shape.glsl did not load)", "off with a calibration LUT (it would act after the LUT)" };
            DebugLog::Log("SDR tone shape: %s (shape %s, headroom %.2f, knee start %.2f, strength %.2f, recovery %s, grain_gate %.2f%s%s)",
                names[state], h.activeSettings.sdrTone.knee ? "knee" : "off", h.activeSettings.sdrTone.headroom,
                h.activeSettings.sdrTone.kneeStart, h.activeSettings.sdrTone.kneeStrength,
                h.activeSettings.sdrTone.recovery < 0.0 ? "auto" : std::to_string(h.activeSettings.sdrTone.recovery).c_str(),
                colourFrame.tone.grainGate, colourFrame.tone.grainGateFallback.empty() ? "" : "; ", colourFrame.tone.grainGateFallback.c_str());
        }
    };
    // WP-14 (DvHostStage), phase 1: the Dolby-style curve hook (dv_tone_mapping), the L8 / L2 trims
    // decision and their parameters for the S2 segment (it collects, tags and parameterises the
    // trims hook - the one emitter), and the DV comparison capture.
    // CF-1 P3 (either/or): dv_display_mapping=original is Bill's libplacebo DV mapping, byte-identical to
    // dv_tone_mapping=libplacebo with dv_trims off; the stored dv_* values are kept, only the effective ones change.
    // CF-1 P4: the contrast-recovery need for Dolby-style DV pictures is the P14 view (never a private estimate).
    const bool dvNeedsView = h.activeSettings.dvDisplayMapping != "original" && h.activeSettings.dvToneMapping == "dolby_style" &&
        h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve);
    SourceIdentity::QualityView dvQualityView;
    if (dvNeedsView) dvQualityView = h.vpv.sourceAnalysis.sourceMonitor.QualityView();
    static const std::string dvOriginalTone = "libplacebo";
    // CF-1 FIX1 MUST 3: an R12B / R12L tunnel picture cannot carry VP's mapping: libplacebo's runs, listed (DmContainer.h).
    const char* const dvContainer = state.videoFrameEncoding == VideoFrameEncoding::R12B ? "R12B" :
        state.videoFrameEncoding == VideoFrameEncoding::R12L ? "R12L" : "";
    const bool dvVpMapping = h.dvStage.SyncContainer(state.dolbyVisionTunnel, dvContainer, h.activeSettings.dvDisplayMapping);
    h.dvStage.SyncProjectionEpoch(h.pictureProcessingEpoch);
    // R2-FIX-DVFID H1: the DV metadata switches (DvFidelitySwitches.h), each off until the owner judges it; all off on Original / dv_display_mapping original.
    const DvFidelity::Switches dvSwitches = (!h.pipelineSlots.OriginalPathway() && dvVpMapping) ? h.activeSettings.dvFidelity : DvFidelity::Switches();
    Vpv::Resync::ResyncExtension::SetDvRelatchWired(&h, dvSwitches.resyncRelatch);   // L4: the DV relatch on a resync FULL only with dv_resync_relatch (discards only stale seq < lastSealedSeq, preserving same-frame transition events)
    // Always drain TakeDvPending per frame on the render thread so stale pending masks never accumulate while
    // dv_resync_relatch is off or during non-DV playback; conversion-thread VpvDvTunnelSession resets on queue
    // generation changes in CaptureConvert (never from the lagging render thread mid-prefill).
    const VpDvResync::Reader::Pending dvPending = Vpv::Resync::ResyncExtension::TakeDvPending(&h);
    if (dvSwitches.resyncRelatch && dvPending.relatch)
    {
        const bool fullRelatch = (dvPending.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0;
        h.dvStage.OnDvResyncRelatch(fullRelatch ? h.temporalRenderer.ProcessingRenderer(h.renderer) : nullptr);
        Vpv::Diagnostics::ActivityToastGpu::NoteDvRelatch(&h);
    }
    const DvFidelity::FrameExtension* dvFidelity = (dvSwitches.Any() && convertedPayload) ? DvFidelity::ExtensionFromPayloadSlot(convertedPayload->extension) : nullptr;
    const bool dolbyStyleWanted = dvNeedsView && !target.lut &&
        DvDolbyStyle::OutputSupported(target.color.transfer) && !(h.activeSettings.dvTrims && h.dvStage.TrimsShaderMissing());
    h.dvStage.PrepareDvFidelityFrame(renderImage, { (dvSwitches.Any() && convertedPayload) ? &convertedPayload->dolby : nullptr,
        dvFidelity, dvSwitches, dolbyStyleWanted, !cadenceRepeat, h.temporalRenderer.Active(),
        sourceSequence, h.temporalRenderer.ProcessingRenderer(h.renderer) });   // M3: temporal = held
    colourFrame.dv.swap(h.dvStage.TrimsParameterBuffer());   // GEM-016: last frame's list capacity (PrepareToneAndTrims clears it)
    h.dvStage.PrepareToneAndTrims({ dvVpMapping ? h.activeSettings.dvToneMapping : dvOriginalTone, dvVpMapping && h.activeSettings.dvTrims, h.activeSettings.toneMapping,
        h.activeSettings.dvCompareCaptureFolder, h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve), renderImage, target,
        convertedPayload ? &convertedPayload->dolby : nullptr, h.LedDisplayGamma(target.color.transfer), state,
        convertedPayload ? Vpv::Capture::RawFrameOf(*convertedPayload) : nullptr, videoFrame.GetCounter(),
        h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmTrims),
        dvNeedsView ? &dvQualityView : nullptr, dvFidelity },   // VPV-HOOK (switches: latched by PrepareDvFidelityFrame)
        h.colorMapParams, hookTemplates, colourFrame.dvTrims, colourFrame.dv);
    // CF-1 CAM-3 (colour.appearance, refs/125): the CAM16 room and screen adaptation. Off by default; off on the Original pathway.
    // The decision, hook and status live in DvHostStage (VP-V); this is the one call site. The room is the room_light product
    // (the LED intent's one sensor filter); the picture's L11 reference-mode flag and the trim that ran come from the DV metadata.
    {
        AppearanceStage::Inputs appearance;
        appearance.on = h.activeSettings.appearance && h.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance) && !h.pipelineSlots.OriginalPathway();
        if (appearance.on)
        {
            appearance.strength = h.activeSettings.appearanceStrength;
            appearance.room.room = h.activeSettings.appearanceRoom == "living_low" ? RoomLight::Room::LivingLow :
                h.activeSettings.appearanceRoom == "living_lit" ? RoomLight::Room::LivingLit :
                h.activeSettings.appearanceRoom == "auto" ? RoomLight::Room::Auto : RoomLight::Room::Cinema;
            appearance.room.reflectNitsPerLux = h.activeSettings.ambientScreenReflect;
            appearance.room.maxBlackNits = h.activeSettings.ambientMaxBlackNits;
            appearance.room.anchors.luxDark = h.activeSettings.ambientLuxDark;   // FIX1 SHOULD 3: [ambient] lux_dark / lux_lit
            appearance.room.anchors.luxLit = h.activeSettings.ambientLuxLit;
            appearance.recordAvailable = h.vpv.led.intent.roomLight.ReadLatest(appearance.record);
            appearance.now = static_cast<double>(GetTickCount64()) / 1000.0;
            appearance.screenWhiteNits = h.activeSettings.appearanceScreenWhiteNits;
            appearance.screenWhiteMeasured = h.activeSettings.appearanceScreenWhiteMeasured;
            appearance.trimApplied = h.dvStage.TrimsWillRun();
            appearance.trimTargetNits = h.dvStage.TrimAuthoredTargetNits();
            appearance.trimSaturationGain = h.dvStage.TrimsSaturationGain();   // FIX1 SHOULD 2: the trim x Hunt cap
            appearance.toeKnee = h.dynamicDrive.PublishedParams().boostKnee;   // FIX1 SHOULD 3: gamma_boost_knee, not a fixed 0
            const ExtendedRange::OutputTransfer appTrc = ExtendedRange::DescribeOutputTransfer(target.color);
            appearance.transferSupported = appTrc.supported; appearance.signalPq = appTrc.pq;
            appearance.transferKind = appTrc.kind; appearance.transferParam = appTrc.param;
            appearance.outputGamma = h.LedDisplayGamma(target.color.transfer);
            appearance.honourL11 = h.activeSettings.appearanceHonourL11;
            appearance.calibrationLutBefore = target.lut != nullptr;   // FIX1 MUST 2 (null when VP's stage took the LUT)
            const DolbyVisionTunnelFrameMetadata* dolbyMetadata = convertedPayload ? &convertedPayload->dolby : nullptr;
            appearance.l11ReferenceMode = dolbyMetadata && dolbyMetadata->valid && dolbyMetadata->hasL11 && dolbyMetadata->l11ReferenceMode;   // M5: whitepoint only with dv_l11_whitepoint
            appearance.l11Whitepoint = (dvSwitches.l11Whitepoint && dolbyMetadata && dolbyMetadata->valid && dolbyMetadata->hasL11) ? dolbyMetadata->l11Whitepoint : 0;
            pl_color_space display = target.color;
            pl_color_space_infer(&display);
            // FIX1 SHOULD 1 (refs/125 s2): keyed by the SOURCE content: SDR content refers to 100 nits; HDR10, DV without a
            // trim and LLDV refer to the configured sdr_target_nits (the trim target comes first when a trim ran).
            appearance.sourceSdr = !pl_color_space_is_hdr(&renderImage.color);
            appearance.sdrTargetNits = h.activeSettings.sdrTargetNits;
            if (const pl_raw_primaries* prim = pl_raw_primaries_get(display.primaries))
            {
                const double red[2] = { prim->red.x, prim->red.y }, green[2] = { prim->green.x, prim->green.y };
                const double blue[2] = { prim->blue.x, prim->blue.y }, white[2] = { prim->white.x, prim->white.y };
                DvMath::RgbToXyz(red, green, blue, white, appearance.rgbToXyz);   // false: the BT.709 default stays
            }
        }
        const AppearanceStage::Decision& decision = h.dvStage.PrepareAppearance(appearance, hookTemplates,
            h.vpv.motion.intent.intentInterpreter ? h.vpv.motion.intent.intentInterpreter->DisplayedCuts() : 0, h.d3d11 ? h.d3d11->gpu : nullptr,
            dvSwitches.sceneRefreshReset && h.dvStage.LastFrameSceneRefresh());   // R2-FIX-DVFID: rate-guarded (M2)
        colourFrame.appearance = decision.active;
        colourFrame.appearanceParams = decision.parameters;
        colourFrame.appearanceChain = &h.dvStage.AppearanceHook(); colourFrame.appearanceLut = &h.dvStage.AppearanceLut();
    }
    // Rendered-frame captures (DV comparison capture; the WP-17 diagnostics adapter is the one
    // caller). The context is built only while one is on (it consumes the trim selection).
    h.captures.Configure(DvCompareCapture::kCommand, h.activeSettings.dvCompareCaptureFolder);
    if (h.captures.AnyEnabled())
    {
        const DvTrimSelection::Selection* trimsSelection = h.dvStage.TakeTrimsSelection();
        h.captures.OnFrameRendered({ &state, convertedPayload ? Vpv::Capture::RawFrameOf(*convertedPayload) : nullptr, videoFrame.GetCounter(),   // VPV-HOOK
            convertedPayload && state.dolbyVisionTunnel ? &convertedPayload->dolby : nullptr, h.activeSettings.dvTrims,
            trimsSelection, h.dvStage.TrimsTargetNits() });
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
        led.sourceRange = &h.activeSettings.sourceRange;
        led.displayGamma = h.LedDisplayGamma(target.color.transfer);
        led.appearanceActive = h.dvStage.AppearanceDecision().active;   // FIX1 MUST 6: appearance replaces the gamma boost
        led.captureRateHz = captureRateHz;
        led.nominalSourceRateHz = nominalSourceRateHz;
        led.renderAheadActive = h.RenderAheadActive() && h.renderAheadSchedule.Active();
        led.renderAheadNextVsyncSeconds = led.renderAheadActive ? h.renderAheadSchedule.NextVsync() : 0.0;
        led.sourceSequence = sourceSequence;
        led.trustedPicture = &hdrTrustedPicture;   // R2-FIX-DVFID M1: L5 (dv_l5_bounds) seeds the LED measurement rectangle until trusted bounds settle
        led.dvMetadata = DvHostFidelity::EffectiveDvMetadataForStage(h.pipelineSlots.OriginalPathway() || !dvSwitches.l5Bounds, dvVpMapping, convertedPayload ? &convertedPayload->dolby : nullptr);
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
        led.grainFloor = static_cast<float>(h.activeSettings.adaptive.grainFloor);
        led.measureSlotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::DriveLedMeasure);
        led.compensationSlotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::DriveLedCompensation);
        {   // R3 (resync_event on): FULL = look-ahead restart, gain held, CNTR to baseline; timing = period smoothing
            const VpIndicator::CounterMask ledResync = VpResync::TakeIfDriving(h.resync, h.resyncDrive, VpResync::Reader::LedDrive);
            h.dynamicDrive.OnResync((ledResync & VpIndicator::Bit(VpIndicator::kFull)) != 0,
                (ledResync & VpIndicator::Bit(VpIndicator::kTiming)) != 0, sourceSequence, captureRateHz);
        }
        h.dynamicDrive.DecideFrame(led, colourFrame);
    }
    // The user's shaders (the S2 edge) and VP's calibration LUT stage; then S2 adds this
    // frame's hooks in the segment's order, exactly as the separate blocks did.
    h.userFrameHooks.clear();
    h.customHooks.Collect(lowLatencyQueue, h.userFrameHooks);
    colourFrame.userPreOutput = &h.userFrameHooks;
    colourFrame.calibrationLut = h.calibrationHost.HookForFrame() != nullptr;   // S2 pushes it (WP-12: the adapter never does)
    h.dvStage.SyncCalibrationLut(h.activeSettings.calibrationLutStageConfigured, h.activeSettings.calibrationLutStage, colourFrame.calibrationLut);   // FIX1 MUST 3
    // CF1-FIN SHOULD A: auto keeps the VP stage only while a step that must follow the LUT wants to act (appearance on with a
    // strength, or a DV picture for VP's display mapping); the next frame's TakeLut reads it (AutoKeepsVpStage).
    h.calibrationHost.SetAutoNeed(h.activeSettings.calibrationLutStageConfigured == "auto",
        (h.activeSettings.appearance && h.activeSettings.appearanceStrength > 0.0 && h.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance) &&
            !h.pipelineSlots.OriginalPathway()) || h.dvStage.DisplayMappingWantsLutAfter());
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
    ChromaUpscale::ApplyCflHookOffsets(renderImage, h.frameHooks, h.requestedShaderSelection, h.pipelineSlots.OriginalPathway(), h.entrance.PostScalingFactorX(), h.entrance.PostScalingFactorY());
    // Stage 8-2 / 8b (scaling.output): the adaptive blend's measure and blend hooks, its bitrate weighting,
    // residual motion and grain field (VP-V/modules/scaling/output/AdaptiveDownscaleStage.h; WP-13).
    {
        AdaptiveDownscaleStage::Frame adaptiveFrame;
        adaptiveFrame.adaptiveDownscale = h.activeSettings.adaptiveDownscale;
        adaptiveFrame.adaptiveUpscale = h.activeSettings.adaptiveUpscale;
        adaptiveFrame.upscaleWBase = h.activeSettings.adaptiveUpscaleWBase;
        adaptiveFrame.upscaleSuperresScale = h.activeSettings.adaptiveUpscaleSuperresScale;
        adaptiveFrame.adaptive = &h.activeSettings.adaptive;
        adaptiveFrame.lowBitrateOff = h.activeSettings.lowBitrateHandling == "off";
        adaptiveFrame.lowBitrateOn = h.activeSettings.lowBitrateHandling == "on";
        adaptiveFrame.ssimBitrateAware = h.activeSettings.ssimBitrateAware;
        adaptiveFrame.ssimBitrateFloor = h.activeSettings.ssimBitrateFloor;
        adaptiveFrame.fboFloat32 = h.activeSettings.fboFloat32;
        adaptiveFrame.sourceSequence = sourceSequence;
        adaptiveFrame.nominalSourceRateHz = nominalSourceRateHz;
        adaptiveFrame.sourceCrop = renderImage.crop;
        adaptiveFrame.targetCrop = target.crop;
        adaptiveFrame.rebaseFactor = h.entrance.PostScalingFactorY();
        adaptiveFrame.rebaseFactorX = h.entrance.PostScalingFactorX();
        adaptiveFrame.nlsSubmitted = submittedNls != nullptr;
        adaptiveFrame.nlsFile = h.nlsRule.filename.c_str();
        adaptiveFrame.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::ScalingOutput);
        adaptiveFrame.vectorsRun = h.MotionVectorsRun();   // motion.estimation / vector_delivery off: no grain-map estimate
        AdaptiveDownscaleStage::Host adaptiveHost;
        adaptiveHost.fallbackFramePeriod = [&h]() { return h.AdaptiveFallbackFramePeriod(); };
        adaptiveHost.bitrate = [&h](double& quality) {
            const SourceResolutionMonitor::Snapshot snap = h.vpv.sourceAnalysis.sourceMonitor.Read();
            quality = h.vpv.sourceAnalysis.sourceMonitor.SharedQuality(snap, SourceIdentity::QualityConsumer::AdaptiveScaling);   // U12: the shared view (consensus off: the classical value)
            return snap.reading;
        };
        adaptiveHost.nlsMapping = [&h]() { return h.KnownNlsMapping(); };
        adaptiveHost.ssimInChain = [&]() { return h.customHooks.SubmitsFile("SSimDownscaler.glsl", lowLatencyQueue); };
        adaptiveHost.motion = [&]() {
            AdaptiveDownscaleStage::MotionSource m;
            const VpMotion::P3FieldSet live = h.vectorEstimate.LiveFor(sourceSequence, h.activeSettings.motionHistoryFixes);   // P5c: R1   // VPV-HOOK
            m.live = live.valid && !VpvImpl::VpPhaseDrawn(h, renderImage);   // VPV-HOOK
            if (m.live) { m.field = live.field; m.frameTrust = live.frameTrust; m.grainError = live.grainError; m.minTrustedShare = h.vectorEstimate.MinTrustedShare(); }   // VPV-HOOK
            return m;
        };
        adaptiveHost.publishStatus = [&h]() { h.PublishCustomShaderStatus(); };
        adaptiveHost.isPrescaler = [&h](const pl_hook* hook) { return h.customHooks.IsPrescalerHook(hook); };
        h.adaptiveStage.Register(adaptiveFrame, adaptiveHost,
            { h.bitrateWeightScale, h.adaptiveGrainMapWanted, h.adaptiveNoSsimLogged }, h.frameHooks);
        // ADR-0001 (findings 2026-10-25 #1): SSimDownscaler missing or a GPU failure is visible.
        const FallbackCatalog::Decision scalingFallback = h.adaptiveStage.Fallback();
        if (scalingFallback.engaged) h.EngageFallback(scalingFallback.id.c_str(), scalingFallback.reason);
        else h.ReleaseFallback(scalingFallback.id.c_str());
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
    bool outputFloat32 = false;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
    outputFloat32 = h.renderParams.output_fbo_float32 && h.d3d11 && Vpv::Segments::CoreSegmentCaches::Instance().GpuSupportsFloat32Fbo(&h, h.d3d11->gpu, [](const void* g) { const pl_fmt f = pl_find_fmt(static_cast<pl_gpu>(g), PL_FMT_FLOAT, 4, 32, 0, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE)); return f != nullptr && f->component_depth[0] >= 32; });
#endif
    SigmaDeltaDomain::Domain ditherDomain; OutputSegments::DitherPrep ditherPrep; bool ditherAny = false;
    {
        ditherDomain = SigmaDeltaDomain::FromTarget(target.repr);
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
    // The dither is the last processing of every picture: if a configured
    // shader would run after the sigma-delta at the OUTPUT stage, the
    // sigma-delta is moved to the end (logged once). The occlusion mask
    // and the encoding repair are placed relative to it below.
    {
        // S3 step 2.
        if (h.outputFinish.KeepDitherLast(h.frameHooks, pl_color_levels_guess(&target.repr) == PL_COLOR_LEVELS_FULL))
        {
            if (!h.sigmaDeltaReorderLogged)
                DebugLog::Log("Sigma-delta: another OUTPUT-stage shader was configured after it; the sigma-delta now runs last");
            h.sigmaDeltaReorderLogged = true;
        }
    }
    if (submittedNls)
        h.frameHooks.push_back(submittedNls);
    // Stage 6c: the occlusion mask for this source frame's first refresh,
    // into alpha just before the sigma-delta (which must take it: its
    // `occlusion_mask` parameter). Not on cadence repeats (the same
    // picture again) and not with NLS (a non-linear output mapping).
    // S1: the grain map (Stage 8, the previous source frame's: this
    // render's map pass writes the other buffer) for the sigma-delta's
    // tolerance, on every present while the map is in use.
    pl_tex grainMap = h.activeSettings.ditherGrainToleranceScale > 1.0 && h.adaptiveDownscale.Active() &&
        h.adaptiveDownscale.LastMapState() == AdaptiveDownscale::MapState::Used ? h.adaptiveDownscale.GrainMap() : nullptr;
    if (h.activeSettings.occlusionMask || h.dejudderMaskParamSet || grainMap || h.grainToleranceParamSet)
    {
        int maskSlot = -1;
        for (int slot = 0; slot < 2; ++slot)
            if (h.dejudderExtras.dejudderMaskSequence[slot] == sourceSequence && sourceSequence != 0 && h.motionValidity.Current(h.dejudderExtras.dejudderMaskEpoch[slot]))
                maskSlot = slot;
        // Stage 12: both map through the native source crop by relative
        // position, so they hold at any re-base size (the vectors are the
        // native frame's; a factor change does not touch them).
        // (A picture between frames is not A: A's mask would sit t * v off.)
        bool install = h.activeSettings.occlusionMask && maskSlot >= 0 && h.dejudder && !cadenceRepeat && !VpvImpl::VpPhaseDrawn(h, renderImage) &&
            h.vectorEstimate.OcclusionOnVp(h.pipelineSlots.OriginalPathway(), maskSlot);   // VPV-HOOK (VPV-GATED)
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
        if (h.outputFinish.OcclusionMaskDisabled()) { install = false; grainInstall = false; }   // GEM-025(a): libplacebo disabled the mask hook
        // S3 step 3: the mask's parameters and its place just before the dither.
        const size_t sigmaIndex = h.outputFinish.MarkMask(h.frameHooks, install, grainInstall,
            h.activeSettings.ditherGrainToleranceScale);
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
        else if (h.activeSettings.occlusionMask && maskSlot >= 0 && submittedNls && !nlsMapping.valid)
            h.dejudderMaskState = "mask off (NLS shader not known)";
        else if (!submittedNls && h.dejudderMaskState == "mask off (NLS shader not known)")
            h.dejudderMaskState.clear();   // NLS is off again (audit 6c-2)
        // Set only when the parameter was really written as 1 (audit 6b-2b).
        h.dejudderMaskParamSet = install;
        if (install || grainInstall)
        {
            h.occlusionMaskHook.SetFrame(install ? h.vectorEstimate.OcclusionOnVp(h.pipelineSlots.OriginalPathway(), maskSlot) : nullptr, renderImage.crop, target.crop);   // VPV-HOOK (VPV-GATED)
            h.occlusionMaskHook.SetGrain(grainInstall ? grainMap : nullptr,
                static_cast<float>(h.activeSettings.adaptive.grainFloor));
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
    h.s3Frame.extendedRangeRelabelled = false;
    {
        ExtendedRangeStage::Frame extendedFrame;
        extendedFrame.preserve = h.activeSettings.preserveExtendedRange;
        extendedFrame.moreCases = h.activeSettings.extendedRangeMoreCases;
        extendedFrame.hdrDynamicToneMapping = h.renderParams.peak_detect_params != nullptr;   // audit 2026-10-16
        extendedFrame.temporalActive = h.temporalRenderer.Active();
        extendedFrame.temporalMixing = h.temporalRenderer.Mixing();
        extendedFrame.singlePlaneRgb = renderImage.num_planes == 1;
        extendedFrame.targetLut = target.lut;
        extendedFrame.targetLutType = target.lut ? target.lut_type : PL_LUT_UNKNOWN;
        extendedFrame.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::ColourExtendedRange);
        h.s3Frame.extendedRangeRelabelled = h.extendedRange.Prepare(extendedFrame, renderImage.color, target.color, h.frameHooks);
        // Efficiency audit 2026-10-24 #7 / #8b (WP-5), only with efficiency_fixes (off: the original two passes,
        // textures kept): one-pass carry; ER's textures freed after it has been idle. Through the stage's hooks
        // (CarryHooks); group D integration: to fold into ExtendedRangeStage::Prepare (m2-output doc).
        h.extendedRangeHooks.SetOnePassAllowed(h.activeSettings.efficiencyFixes);
        if (h.activeSettings.efficiencyFixes && h.extendedRangeIdle.Note(h.extendedRange.LastDecision().Active(),
            h.extendedRangeHooks.HoldsTextures(), std::chrono::duration<double>(SteadyClock::now().time_since_epoch()).count()))
            h.extendedRangeHooks.Release();
        // #7: one pass wanted but two passes run (same output, one extra pass): listed with its reason.
        if (h.extendedRangeHooks.CarryFallbackEngaged())
            h.EngageFallback("extended range one-pass carry", ExtendedRange::CarryPassReasonText(h.extendedRangeHooks.CarryPasses()));
        else
            h.ReleaseFallback("extended range one-pass carry");
        // Silent-fallbacks batch (WP-4): BTB/WTW clipping is visible; the stage's Fallback is the same mapping.
        h.SyncFallback(h.extendedRange.Fallback(h.activeSettings.preserveExtendedRange));
    }
    // Stage 6d (motion.consumers): the de-judder rendered-picture cache and the extras' geometry, at today's position
    // (DejudderCacheStage.h; WP-13). In place until P4 moves the hook block (module README open item).
    h.RegisterDejudderCacheFrame(target, renderImage, relocatedSubtitle, subtitleCompositionSucceeded, submittedNls != nullptr,   // VPV-HOOK M2 P5b-6
        cadenceRepeat, sourceSequence);
    // WP-24 repeat reuse, call 1 of 3: decide this refresh; arm the cache for a first present the
    // queue holds a repeat of (before the encoding-repair check, which looks at PRE_OUTPUT hooks).
    h.repeatReuse.SetOptions({ h.activeSettings.repeatRenderReuse, h.pipelineSlots.OriginalPathway(),
        h.pipelineSlots.Runs(PipelineSlots::Id::OutputPresentation) });
    if (h.repeatReuse.Active())
    {
        h.repeatReuse.SetContext(h.RepeatReuseContext(renderImage, target));
        h.repeatReuse.PrepareFirstPresent(RepeatRenderReuse::KeyFrom(sourceSequence, cadenceRepeat, h.repeatNextQueued,
            frameGeneration, h.activeSettingsGeneration, renderImage, target, h.renderParams, h.DisplayLutSignature()), h.frameHooks);
    }
    // libplacebo 7.360.1 drops the output encoding (limited range) after
    // a texture-input PRE_OUTPUT hook; the repair runs first at OUTPUT,
    // before any OUTPUT-stage shader such as the sigma-delta.
    h.s3Frame.renderErrors = pl_renderer_get_errors(h.renderer);
    // S3 step 4.
    if (h.outputFinish.Repair(h.frameHooks, &h.s3Frame.renderErrors, target.lut ? target.lut_type : PL_LUT_UNKNOWN, target.repr))
    {
        if (!h.outputEncodingRepairLogged)
            DebugLog::Log("libplacebo output encoding repair active (PRE_OUTPUT hook in the chain; target levels=%d)",
                static_cast<int>(target.repr.levels));
        h.outputEncodingRepairLogged = true;
    }
    frameParams = h.renderParams;
    // R2-FIX-DVFID H1: dv_l1_authority removes peak detection while L1 drives the curve; dv_l5_bounds seeds its crop from L5 at cold start.
    bool l5PeakUsed = false;
    if (dvSwitches.l1Authority && h.dvStage.HasAuthoritativeDvL1())
    {
        frameParams.peak_detect_params = nullptr;
    }
    else if (const DolbyVisionTunnelFrameMetadata* l5Dm = DvHostFidelity::EffectiveDvMetadataForStage(
        h.pipelineSlots.OriginalPathway() || !dvSwitches.l5Bounds, dvVpMapping,
        convertedPayload ? &convertedPayload->dolby : nullptr))
    {
        l5PeakUsed = h.dvStage.ApplyL5PeakDetectCrop(hdrTrustedPicture.available,
            hdrTrustedPicture.left, hdrTrustedPicture.top, hdrTrustedPicture.right, hdrTrustedPicture.bottom,
            l5Dm, width, height, frameParams, &renderImage.crop);
    }
    h.dvStage.NoteL5Used(h.dynamicDrive.LastFrameUsedL5() || l5PeakUsed);
    // CF1-FIN SHOULD B: saturation is replaced only while appearance is ACTIVE this frame. PostLoad forced the step off for a
    // configured appearance; a frame where the pass is not active (a calibration LUT before it) gets the user's saturation
    // back, and the Fallbacks row follows the frame. Never on the Original pathway (saturationReplaced is false there).
    const bool saturationGivenBack = h.activeSettings.saturationReplaced && !h.dvStage.AppearanceDecision().active;
    h.SyncFallback(FallbackCatalog::SaturationReplaced(h.activeSettings.saturationReplaced && !saturationGivenBack,
        h.activeSettings.saturationConfigured));   // VPV-FALLBACK saturation: replaced by appearance
    // CF1-G7b: ambient_adapt likewise, per frame: replaced only while appearance acts (the intent interpreter's
    // ConfigureIntentAmbient gives it back on the other frames, AppearanceStage::AmbientAdaptOn).
    h.SyncFallback(FallbackCatalog::AmbientAdaptReplaced(h.activeSettings.ambientAdaptReplaced &&
        !AppearanceStage::AmbientAdaptGivenBack(h.activeSettings.ambientAdaptReplaced, h.dvStage.AppearanceDecision().active)));   // VPV-FALLBACK ambient_adapt: replaced by appearance
    // Gate G1 MUST-5: ambient_adapt given back, but the LED intent evaluation follows the saved setting: listed (Ctrl+I,
    // Config status, problem report), never silent.
    h.SyncFallback(FallbackCatalog::AmbientAdaptLedShadowCapSaved(AppearanceStage::LedShadowCapUsesSavedAmbient(
        AppearanceStage::AmbientAdaptGivenBack(h.activeSettings.ambientAdaptReplaced, h.dvStage.AppearanceDecision().active),
        h.activeSettings.ambientAdapt, h.activeSettings.intentBlack != BlackIntentMode::Off, h.activeSettings.intentDisplay,
        h.vpv.led.intent.ledIntentLimitsSent.shadowMinimumShare, h.vpv.led.intent.ledIntentLimitsSent.ambientBlackNits)));   // VPV-FALLBACK room-light: LED shadow cap
    if (saturationGivenBack || h.vpv.led.sdrLift.ambientSdrLift)
    {
        h.frameColorAdjustment = h.renderParams.color_adjustment ? *h.renderParams.color_adjustment : pl_color_adjustment_neutral;
        if (saturationGivenBack)
            h.frameColorAdjustment.saturation = 1.0f + static_cast<float>(h.activeSettings.saturationConfigured) / 100.0f;
        frameParams.color_adjustment = &h.frameColorAdjustment;
    }
    // Hunt 3 F2: ambient adaptation's SDR black lift, on top of the configured adjustment
    // (saturation): libplacebo's colour decode, before anything else sees the picture.
    if (h.vpv.led.sdrLift.ambientSdrLift)
    {
        Vpv::LedSdrLift::ApplyAmbientSdrLift(h.vpv.led.sdrLift.ambientSdrContrast, h.vpv.led.sdrLift.ambientSdrBrightness, h.frameColorAdjustment);
        frameParams.color_adjustment = &h.frameColorAdjustment;
    }
    // Hunt 2 picture sweep: deband_vp_exclusive yields libplacebo's automatic deband to VP's
    // debander, which is idle while smooth motion or deinterlacing runs; those frames keep
    // libplacebo's deband as configured (otherwise nothing would deband them).
    // Silent-fallbacks batch: a FAILED VP debander is replaced by libplacebo's deband, visibly. The
    // slot switched off is a choice (no substitute); DV tunnel pictures are never substituted.
    const FallbackCatalog::DebandPlan debandPlan = FallbackCatalog::PlanDeband(h.debandYieldedToVp,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband), h.debander.Failures() > 0,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION, h.debander.LastFailureError());
    h.SyncFallback(debandPlan.fallback);
    h.SyncFallback(FallbackCatalog::VpDeband(h.activeSettings.debandVp != "off", h.debandYieldedToVp,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband), h.debander.Failures() > 0,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION, h.debander.LastFailureError()));
    if (h.debandYieldedToVp && h.yieldedDebandOn && (h.temporalRenderer.Active() || !debandPlan.libplaceboYields))
    {
        frameParams.deband_params = &h.yieldedDebandParams;
        if (!h.yieldedDebandLogged)
            DebugLog::Log("libplacebo deband: on for temporal frames (VP's debander does not run with smooth motion or deinterlacing)");
        h.yieldedDebandLogged = true;
    }
    else
        h.yieldedDebandLogged = false;
    // No libplacebo plane deband on the raw DV tunnel planes with dv_tunnel_fixes (DvHostStage, WP-14).
    if (h.dvStage.SkipPlaneDeband(h.activeSettings.dvTunnelFixes, renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
        frameParams.deband_params != nullptr))
        frameParams.deband_params = nullptr;
    {   // CF-DV P5 (colour.dm_pre): post-decode I-only DV debander (shaders/vp_dm_pre_deband.glsl at MAIN; zero hooks when off).
        DmPreDeband::Inputs dmIn;
        dmIn.dolbyVisionPicture = renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION;
        dmIn.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::ColourDmPre);
        dmIn.originalPathway = h.pipelineSlots.OriginalPathway();
        dmIn.mode = h.activeSettings.dvPostDecodeDeband;
        if (dmIn.dolbyVisionPicture && dmIn.slotRuns && !dmIn.originalPathway && DmPreDeband::ParseMode(dmIn.mode) == DmPreDeband::Mode::Auto)
        {
            const SourceResolutionMonitor::Snapshot dmSnap = h.vpv.sourceAnalysis.sourceMonitor.Read();
            dmIn.tapAvailable = renderImage.num_planes > 0 && renderImage.planes[0].texture != nullptr && renderImage.repr.bits.color_depth >= 12;
            dmIn.qualityAvailable = dmSnap.reading && !dmSnap.codingUnavailable;
            dmIn.effectiveBits = dmSnap.reading ? dmSnap.effectiveBits : 12.0;
            dmIn.bitrateQuality = dmSnap.reading ? h.vpv.sourceAnalysis.sourceMonitor.SharedQuality(dmSnap, SourceIdentity::QualityConsumer::Deband) : 1.0;   // U12
            dmIn.snapLevels = h.activeSettings.sourceCodingFixes;
            dmIn.grainGuard = h.activeSettings.debandVpGrainGuard;
        }
        const DmPreDeband::Decision& dmDec = h.dvStage.PrepareDmPreDeband(dmIn, hookTemplates);
        size_t dmCollected = 0;
        if (dmDec.active)
        {
            const size_t start = h.frameHooks.size();
            h.dvStage.DmPreDebandHook().Collect(false, h.frameHooks);
            dmCollected = h.frameHooks.size() - start;
            if (dmCollected > 0) {
                h.TagSlotHooks(start, PipelineSlots::Id::ColourDmPre);
                double dmCropX0 = renderImage.crop.x0, dmCropY0 = renderImage.crop.y0;
                double dmCropX1 = renderImage.crop.x1, dmCropY1 = renderImage.crop.y1;
                // W23-DV-L1: intersect authoritative per-frame DV L5 active area when present so letterbox/pillarbox
                // bars are excluded even before hdrTrustedPicture qualifies after an aspect-ratio cut.
                if (convertedPayload && convertedPayload->dolby.valid && convertedPayload->dolby.hasActiveArea) {
                    const double l5x0 = static_cast<double>(convertedPayload->dolby.activeAreaLeft);
                    const double l5y0 = static_cast<double>(convertedPayload->dolby.activeAreaTop);
                    const double l5x1 = static_cast<double>(width) - static_cast<double>(convertedPayload->dolby.activeAreaRight);
                    const double l5y1 = static_cast<double>(height) - static_cast<double>(convertedPayload->dolby.activeAreaBottom);
                    if (l5x1 > l5x0 && l5y1 > l5y0) {
                        if (!(dmCropX1 > dmCropX0) || !(dmCropY1 > dmCropY0)) {
                            dmCropX0 = l5x0; dmCropY0 = l5y0; dmCropX1 = l5x1; dmCropY1 = l5y1;
                        } else {
                            dmCropX0 = (std::max)(dmCropX0, l5x0); dmCropY0 = (std::max)(dmCropY0, l5y0);
                            dmCropX1 = (std::min)(dmCropX1, l5x1); dmCropY1 = (std::min)(dmCropY1, l5y1);
                        }
                    }
                }
                const auto dmParams = DmPreDeband::ShaderParameters(dmDec, height, false, DmPreDeband::IntersectNormalizedActiveRect(dmCropX0, dmCropY0, dmCropX1, dmCropY1, hdrTrustedPicture.available, hdrTrustedPicture.left, hdrTrustedPicture.top, hdrTrustedPicture.right, hdrTrustedPicture.bottom, hdrTrustedPicture.rasterWidth, hdrTrustedPicture.rasterHeight, width, height));
                for (size_t i = start; i < h.frameHooks.size(); ++i)
                    for (const auto& kv : dmParams) CustomHookChain::SetHookParameter(h.frameHooks[i], kv.first, kv.second);
            }
        }
        h.dvStage.FinishDmPreDeband(dmCollected);
    }
    // Stage 8-1: a downscaling frame in gamma light when chosen (the de-
    // judder extras reuse these parameters).
    // 8b: both branches in one light domain (AdaptiveDownscaleStage::ApplyLight; WP-13).
    h.adaptiveStage.ApplyLight(frameParams, { h.activeSettings.downscaleLight == "gamma",
        h.activeSettings.upscaleLight == "gamma", renderImage.crop, target.crop,
        h.pipelineSlots.Runs(PipelineSlots::Id::ScalingOutput), h.entrance.PostScalingFactorY(), h.entrance.PostScalingFactorX(), AdaptiveDownscaleStage::UseVpvDefaultDownscaler(h.pipelineSlots.OriginalPathway(), h.activeSettings.downscaler, h.activeSettings.quality) });
    h.OrderFrameSlotHooks();   // the registry's order for slot hooks (unchanged for the designed order)
    frameParams.hooks = h.frameHooks.empty() ? nullptr : h.frameHooks.data();
    frameParams.num_hooks = static_cast<int>(h.frameHooks.size());
    // Efficiency (owner 2026-10-14): B's own first present takes the
    // sigma-delta's vectors made from A's field at the end of A's extras
    // (same sequence and geometry only); restored after this render
    // (SigmaDeltaVectors::NextVectorGuard, output.dither; WP-13).
    if (h.dejudderExtras.dejudderNextVectorsSequence != 0 && h.dejudderExtras.dejudderNextVectorsSequence == sourceSequence && !cadenceRepeat &&
        h.dejudderExtras.dejudderNextVectors && h.dejudderExtras.dejudderGeometryValid && h.SameGeometry(h.dejudderExtras.dejudderGeometry, h.dejudderExtras.dejudderNextVectorsGeometry) &&
        h.dejudderExtras.ditherNextGate.CheckAt(h.motionValidity, sourceSequence) &&
        VpResync::CarryValid(h.resync, h.dejudderExtras.dejudderNextVectorsFrom, sourceSequence))   // R3: no carry across a FULL, slip or re-base change
    {
        if (h.s3Frame.nextVectorGuard.Apply(frameParams.hooks, frameParams.num_hooks, h.dejudderExtras.dejudderNextVectors))
        {
            ++h.dejudderExtras.ditherVectorsNextUsed;
            if (!h.dejudderExtras.ditherVectorsNextLogged)
            {
                h.dejudderExtras.ditherVectorsNextLogged = true;
                DebugLog::Log("Sigma-delta vectors on the new frame's present: the de-judder's (own search skipped)");
            }
        }
    }
    h.dejudderExtras.dejudderNextVectorsSequence = 0;   // used (or not) once
    h.dejudderExtras.dejudderNextVectorsFrom = 0;
    VpResync::TakeIfDriving(h.resync, h.resyncDrive, VpResync::Reader::SigmaDelta);   // R3: checked by stamps above
    h.dejudderExtras.ditherNextGate.Clear();
    // W23-4p (G-T1): live dither_need GPU block pass + HookGuard bind (default off; never Original; NLS guarded).
    {
        OutputSegments::DitherNeedGpuRequest dnReq;
        dnReq.gpu = h.d3d11 ? h.d3d11->gpu : nullptr;   // W23-NEON-B1: always pass live gpu so off/Original teardown never sees null on live device
        SourceIdentity::QualityView dnQuality;
        if (h.activeSettings.ditherNeed == "auto" && !h.pipelineSlots.OriginalPathway()) {
            dnQuality = h.vpv.sourceAnalysis.sourceMonitor.QualityView();
            OutputSegments::OutputFinishSegment::PopulateDitherNeedRequest(h.d3d11 ? h.d3d11->gpu : nullptr, &h, sourceSequence,
                ditherAny, ditherPrep.slotOff, ditherDomain.supported, ditherDomain.color, submittedNls != nullptr, &dnQuality,
                h.activeSettings.sdrTargetNits, h.activeSettings.sdrBlackNits, h.activeSettings.hdrToneMapTargetGamma.c_str(),
                h.activeSettings.toneMapping.c_str(), h.activeSettings.quality.c_str(), h.activeSettings.toneTuning, h.activeSettings.sdrTone,
                h.activeSettings.sdrInputTransfer.c_str(), h.activeSettings.outputGamma.c_str(), h.activeSettings.hasContrastRecovery,
                static_cast<double>(h.activeSettings.contrastRecovery), renderImage, target, captureRateHz, nominalSourceRateHz, h.customHooks, dnReq);
        } else dnReq.originalPathway = h.pipelineSlots.OriginalPathway();
        const DitherNeedSeam::Outcome need = h.outputFinish.RunDitherNeedGpu(dnReq, frameParams.hooks, frameParams.num_hooks,
            [&h](std::function<void()> fn) { h.s3Frame.nextVectorGuard.AttachRelease(std::move(fn)); });
        h.SyncFallback(need.fallback);
        if (h.outputFinish.DitherNeedStatusChanged(need.status) && !need.status.empty())
            DebugLog::Log("%s", h.outputFinish.FormatDitherNeedLog(need.status).c_str());
    }
    // S-12BIT (refs/119 #51, #30): libplacebo's latched error flags (FBO, sampling, debanding, ...) and the float16 picture precision
    // are visible, and released in the Original pathway (a stale entry is a silent state in reverse). Here, not in ReportRenderErrors:
    // that body is a pure move that never runs in Original. The flags are renderErrors (read above from the renderer: the previous frame's latch).
    static_assert(LibplaceboErrors::kFbo == PL_RENDER_ERR_FBO && LibplaceboErrors::kHooks == PL_RENDER_ERR_HOOKS &&
        LibplaceboErrors::kBlur == PL_RENDER_ERR_BLUR && LibplaceboErrors::kContrastRecovery == PL_RENDER_ERR_CONTRAST_RECOVERY,
        "LibplaceboErrors bit values must mirror enum pl_render_error");
    h.SyncFallback(LibplaceboErrors::Latched(static_cast<int>(h.s3Frame.renderErrors.errors), h.pipelineSlots.OriginalPathway()));
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
    constexpr bool laneHasFloat32Fbo = true;   // Beta lane (API 388)
#else
    constexpr bool laneHasFloat32Fbo = false;  // Stable 7.360: no float32 intermediate switch
#endif
    h.SyncFallback(PicturePrecision::Precision(h.pipelineSlots.OriginalPathway(), laneHasFloat32Fbo, h.activeSettings.fboFloat32));
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
    // S2: every FBO in rgba32f (exact highlights; +bandwidth). Auto: on everywhere, the
    // low-latency path too (owner 2026-10-16: higher precision is the default; half-float
    // there was never agreed). Off by hand only.
    frameParams.fbo_float32 = PicturePrecision::FboFloat32(h.activeSettings.fboFloat32);   // S-12BIT: the setting alone, not the scaling.output slot
#endif
    // Only a quantiser submitted with this frame replaces libplacebo's dither (audit 2026-10-16:
    // a sigma-delta left out of the frame for its domain still cleared the dither).
    const bool quantiserInFrame = std::any_of(h.frameHooks.begin(), h.frameHooks.end(),
        [&](const pl_hook* hook) { return h.customHooks.IsQuantizerHook(hook); });
    if (DitherSlot::ClearsLibplaceboDither(quantiserInFrame, h.activeSettings.temporalDither == "off",
        h.pipelineSlots.Runs(PipelineSlots::Id::OutputDither)))
    {
        frameParams.dither_params = nullptr;
        frameParams.error_diffusion = nullptr;
    }
    // Bug hunt 2026-10-17: the retry withdraws the failed NLS hook from
    // frameHooks itself (a member), so frameParams - read again by the
    // de-judder extras - never points at a list local to the recovery.
    // output_segments_merged: the segments' checks rerun only when the module order or switches
    // change (a cheap signature, no string building per frame).
    if (!h.outputMerger)
        h.outputMerger = std::make_unique<OutputSegments::Merger>(h.d3d11->gpu, h.outputColour, h.outputFinish);
    h.outputMerger->Configure(h.pipelineSlots, h.activeSettings.outputSegmentsMerged, 30, h.fallbacks);
    if (h.outputMerger->FallbacksChanged())
        DebugLog::Log("%s", h.fallbacks.Heading().c_str());
    h.s3Frame.temporalEntrance = TemporalHistoryPolicy::Decide(
        h.temporalRenderer.Active(), !h.pipelineSlots.ActiveEntrance().empty());
    if (h.s3Frame.temporalEntrance.showPause)
        h.EngageFallback(TemporalHistoryPolicy::FallbackId(), TemporalHistoryPolicy::PauseText());
    else
        h.ReleaseFallback(TemporalHistoryPolicy::FallbackId());
    if (!h.pipelineSlots.OriginalPathway())   // Original: no recorder, not even its environment read
        TraceFrameHookList(&h, frameParams, h.frameSlotHooks, h.customHooks, submittedNls);   // P4 f test recorder (VP_HOOK_LIST_TRACE), after the moved body
    if (h.pipelineSlots.OriginalPathway()) Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&h, true, { &h });
    else {
        const float outW = baseTarget.planes[0].texture ? static_cast<float>(baseTarget.planes[0].texture->params.w) : (baseTarget.crop.x1 - baseTarget.crop.x0);
        const float outH = baseTarget.planes[0].texture ? static_cast<float>(baseTarget.planes[0].texture->params.h) : (baseTarget.crop.y1 - baseTarget.crop.y0);
        const AnamorphicPresentation::Screen scr = AnamorphicPresentation::FitScreen(h.configuredScreenTarget, h.configuredScreenAspect, h.anamorphicScale, { 0.0, 0.0, static_cast<double>(outW), static_cast<double>(outH) }, ResolveVerticalPictureAlignment(h.verticalAlignment), h.screenEdgePadding);
        const std::shared_ptr<VpIndicator::Indicator> ind = h.resync.GetIndicator();
        const bool dvRgbFb = state.dolbyVisionTunnel && convertedPayload && (DolbyVisionTunnelSdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby) || (h.activeSettings.dvTunnelFixes && DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby)));
        const double loadedDispHz = h.renderLoadDisplayRefreshHz.load(std::memory_order_acquire), dispHz = loadedDispHz > 0.0 ? loadedDispHz : h.customHookRefreshHz;
        Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&h, false, { &h, h.d3d11 ? h.d3d11->gpu : nullptr, &baseTarget, &renderImage, &target, sourceSequence, width, height, h.configuredScreenTarget, h.activeSettings.scaleOsd, hdrTrustedPicture.available, h.configuredScreenAspect, h.anamorphicScale, scr.valid ? static_cast<float>(scr.rect.left) : 0.0f, scr.valid ? static_cast<float>(scr.rect.top) : 0.0f, scr.valid ? static_cast<float>(scr.rect.right) : outW, scr.valid ? static_cast<float>(scr.rect.bottom) : outH, scr.valid ? static_cast<float>(scr.rect.bottom - scr.rect.top) : outH, scr.valid ? scr.physicalAspect : (h.configuredScreenTarget ? h.configuredScreenAspect : (outH > 0.0f ? (static_cast<double>(outW) / static_cast<double>(outH)) * h.anamorphicScale : 0.0)), hdrTrustedPicture.left, hdrTrustedPicture.top, hdrTrustedPicture.right, hdrTrustedPicture.bottom, static_cast<uint8_t>(h.nlsDecision.mode), submittedNls != nullptr, h.subtitleBoxResult.bounds.Valid(), subtitleCompositionSucceeded && relocatedSubtitle.valid && relocatedSubtitle.source.Valid() && relocatedSubtitle.destination.Valid(), relocatedSubtitle.fromTopBar, static_cast<int32_t>(relocatedSubtitle.destination.top - relocatedSubtitle.source.top), h.pulldownFilmHz, h.pulldownAcquiring, dispHz, captureRateHz, static_cast<uint8_t>(h.dejudderReason), h.rebaseFactor, h.rebaseFactorX, h.rebaseFade, h.rebaseWarmup.Pending(), static_cast<uint64_t>(h.resyncLibplaceboFlushes), ind != nullptr, ind ? ind->Era() : 0u, ind ? ind->Total(VpIndicator::kFull) : 0u, state.dolbyVisionTunnel && !dvRgbFb, dvRgbFb, dvVpMapping, dvVpMapping && dolbyStyleWanted, state.eotf == EOTF::PQ ? 1 : (state.eotf == EOTF::HLG ? 2 : 0), h.dynamicDrive.Module(), h.fallbacks.Heading() });
    }
    return Vpv::S3FrameGuard<HostImpl>(&h);
}
