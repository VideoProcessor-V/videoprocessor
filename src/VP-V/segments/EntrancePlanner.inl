// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P4 e-i (refs/110 s1.2): the entrance planner, moved VERBATIM out of LibplaceboVideoRenderer.cpp (RenderLocked): the re-base factor
// for this frame (Stage 12 step A, with the native source monitor of step B, the kernel match, the failure pause, the FX-RB warm-up
// hold, the crossfade and the R4a decision product P0), VP's debander parameters (Stage 12 2b/2d) and the detail pulse /
// texture restore parameters. One out-of-line member of the renderer's Impl; the body keeps its own brace block (its local
// std::string state shadows the state parameter after the P0 lines, exactly as in the original). Inputs are the same-name
// references; the outputs are Impl members only (rebaseFactor/X, rebaseFade, rebaseFrom*, debandThreshold, vpDebandParams,
// detailPulseParams, textureRestoreParams, the *Runs / *Inactive / *Logged strings, rebaseP0Status, detailPulseAheadSequence).
// Included ONCE by LibplaceboVideoRenderer.cpp right after the Impl struct; not a stand-alone header. Render thread (renderMutex
// held), once per picture, directly after RendererExtension::NotifyEntrance, as before.
//
// Entrance stage order (named positions; a declaration only, no behaviour): re-base -> repair stack (deband, detail pulse,
// texture restore) -> TdApply. TdApply is the reserved position where the temporal-detail stage applies td.delta (Products.h
// kTdDelta / kTdMaps): every TD method writes td.delta, this slot applies it, and the slot never moves.
#pragma once

#include <VP-V/modules/input/source_analysis/FrameQuiet.h>   // fx/dv-frame-quiet

void VpvHostAccess::ImplState::PlanEntrance(
	pl_frame& renderImage,
	pl_frame& target,
	const pl_frame& image,
	uint64_t sourceSequence,
	double captureRateHz,
	double nominalSourceRateHz,
	const VideoState& state)
{
	NoteFastObjectsHost(renderImage, sourceSequence, captureRateHz, nominalSourceRateHz, state);   // Wave B: fast objects (returns at once while off / Original)
	// fx/dv-frame-quiet (refs/121): VP issues no native D3D11 work inside libplacebo's frame. Arm here (VP pathways only); the R12 AfterPresent
	// seam ends the frame (the monitor's tile pass + copy, the hooks' deferred copies, one flush only if that work ran).
	FrameQuiet::Deferred& frameQuiet = FrameQuiet::Deferred::ForThisThread();
	if (pipelineSlots.OriginalPathway())
	{
		NoteTemporalDetailHost(renderImage, sourceSequence);   // FP4: release tdHost & temporal-detail fallbacks on Original switch
		// Owner Ruling G2 (2026-11-24, supersedes 2026-11-12 revert): Original pathway MUST NOT
		// create rebaseDispatch, dispatch SRM GPU tiles, perform 4.2 MB readbacks, or queue CPU FFTs.
		frameQuiet.OriginalFrame(d3d11 ? d3d11->gpu : nullptr);
		SyncFallback(FallbackCatalog::NativeReadback(0, 0));
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
		renderParams.output_fbo_float32 = false;
#endif
		// A-H1 (#1258): CollectFrameHooks returns before CoreSegments.inl re-asserts the identity-PQ pass-through on Original, so
		// clear it here explicitly (mirroring OUTFBO32 above): the Original pathway keeps upstream's PQ round-trip bit for bit
		// even right after a VP-V-pathway frame left the field set (docs/design/upstream-divergence-register.md DR-M-PQIDENT).
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
		bill.colorMapParams.vpv_identity_pq_passthrough = false;
#elif defined(VP_LIBPLACEBO_BETA)
#error VP_LIBPLACEBO_BETA builds must see the VP-V patched libplacebo-388 colorspace.h (PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH): src/VP-V/third_party/libplacebo-vpv/include
#endif
		ResetEntrancePlan();
		return;
	}
	frameQuiet.Arm(d3d11 ? d3d11->gpu : nullptr);
	const FallbackCatalog::Decision quietDecision = frameQuiet.TakeDecision();
	if (!quietDecision.id.empty()) SyncFallback(quietDecision);   // visible: native readback without fences / late copies
// Stage 12 step A: the re-base factor for this frame. Geometry above
// stays in native pixels; the factor applies where libplacebo samples
// the source (the render call, the de-judder's source-warp extras) and
// where the scaling gates compare source and destination heights.
{
	const pl_tex luma = renderImage.num_planes > 0 ? renderImage.planes[0].texture : nullptr;
	const int nativeHeight = luma ? luma->params.h : 0;
	// Step B: the native, unwarped, not re-based frame, once per new source frame.
	if (sourceSequence != vpv.sourceAnalysis.sourceMonitorSequence && d3d11 && d3d11->gpu)
	{
		vpv.sourceAnalysis.sourceMonitorSequence = sourceSequence;
		if (!vpv.sourceAnalysis.sourceMonitorHistorySet)
		{
			// The auto history beside the log, one file per session, newest 5 kept (logs\ when the log path is not known here).
			std::string logPath = DebugLog::GetLogFilePath();
			if (logPath.empty()) logPath = "logs\\vp.log";
			const size_t slash = logPath.find_last_of("\\/");
			const std::string folder = slash == std::string::npos ? std::string(".") : logPath.substr(0, slash);
			CreateDirectoryA(folder.c_str(), nullptr);
			vpv.sourceAnalysis.sourceMonitor.SetHistoryFolder(folder);
			vpv.sourceAnalysis.sourceMonitorHistorySet = true;
		}
		if (!rebaseDispatch) rebaseDispatch = pl_dispatch_create(log, d3d11->gpu);
		GpuAttribution::Watch(rebaseDispatch, "rebase");
		const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		// R3 (resync_event on): the worker's copies carry the frame's stream key (copies from
		// before a FULL are dropped), and a FULL resets the evidence on the frame that carries it.
		if (resync.Driving())
		{
			const std::shared_ptr<VpIndicator::Indicator> indicator = resync.GetIndicator();
			vpv.sourceAnalysis.sourceMonitor.SetStreamKey(indicator ? VpResync::Drive::FullKey(*indicator, sourceSequence) : 0);
			if ((resyncDrive.Take(VpResync::Reader::SourceMonitor) & VpIndicator::Bit(VpIndicator::kFull)) != 0)
				vpv.sourceAnalysis.sourceMonitor.Discontinuity("resync (FULL)");
		}
		else if (vpv.sourceAnalysis.sourceMonitor.StreamKey() != 0)
			vpv.sourceAnalysis.sourceMonitor.SetStreamKey(0);
		frameQuiet.Begin(vpv.sourceAnalysis.sourceMonitor, rebaseDispatch, renderImage, sourceSequence,
			SourceRateHz(state) > 0.0 ? SourceRateHz(state) : captureRateHz, vpvSettings.sourceResolutionFrameBound, now);
		if (renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && !vpv.sourceAnalysis.sourceMonitorDvLogged)
		{
			// 2026-10-17: no longer skipped as a packed signal.
			DebugLog::Log("Source resolution on Dolby Vision: measured on the decoded intensity (I) plane; a re-base "
				"resamples the IPT planes before libplacebo's Dolby Vision decode (as YCbCr planes before their matrix)");
			vpv.sourceAnalysis.sourceMonitorDvLogged = true;
		}
	}
	// U7 demand-driven (owner 2026-12-05 10:18): only "auto" latches (native / fixed factors never do): then the latch reads U7.
	vpv.sourceAnalysis.sourceMonitor.SyncSceneDemand(this,
		SourceResolutionMonitor::LatchUsesU7(vpvSettings.sourceResolution) && vpv.sourceAnalysis.sourceMonitorSequence != 0);
	double wanted = 1.0, wantedX = 1.0;
	vpv.sourceAnalysis.sourceMonitor.SetSelection(vpvSettings.sourceResolution);
	vpv.sourceAnalysis.sourceMonitor.SetTextGuard(vpvSettings.sourceResolutionTextGuard);
	vpv.sourceAnalysis.sourceMonitor.SetMixedGuard(vpvSettings.sourceResolutionMixedGuard);
	vpv.sourceAnalysis.sourceMonitor.SetCodingFixes(vpvSettings.sourceCodingFixes);
	vpv.sourceAnalysis.sourceMonitor.SetLatchFixes(vpvSettings.sourceResolutionLatchFixes);
	vpv.sourceAnalysis.sourceMonitor.SetCutFixes(vpvSettings.sourceResolutionCutFixes);
	vpv.sourceAnalysis.sourceMonitor.SetKernelMatch(vpvSettings.rebaseKernelMatch);
	vpv.sourceAnalysis.sourceMonitor.SetSaveSuspiciousClips(vpvSettings.sourceIdSaveSuspiciousClips);
	vpv.sourceAnalysis.sourceMonitor.SetEngageTiming(
		vpvSettings.sourceResolutionEngageMaxWait,
		vpvSettings.sourceResolutionCrossfade,
		vpvSettings.sourceResolutionReleaseFade);
	vpv.sourceAnalysis.sourceMonitor.SetEvidence(
		vpvSettings.sourceResolutionEvidenceShots,
		vpvSettings.sourceResolutionEvidenceSeconds);
	const bool autoMode = SourceResolution::IsAutoMode(vpvSettings.sourceResolution);
	sourceAutoActive.store(autoMode, std::memory_order_release);
	if (autoMode)
	{
		std::string why;
		// Per axis (owner 2026-10-16): the uniform factor when engaged, else the width
		// and height factors of a source upscaled in one direction.
		vpv.sourceAnalysis.sourceMonitor.AutoFactors(
			luma ? luma->params.w : 0,
			nativeHeight,
			vpvSettings.sourceResolutionAutoMinConfidence,
			why, wantedX, wanted, frameQuiet.Seconds(), sourceSequence);
		if (!why.empty())
		{
			const SourceResolutionMonitor::Snapshot snap = vpv.sourceAnalysis.sourceMonitor.Read();
			DebugLog::Log("Source resolution auto: %s; %s", why.c_str(),
				SourceResolutionMonitor::Describe(snap, vpv.sourceAnalysis.sourceMonitor.AutoRatio(), true).c_str());
		}
	}
	else
	{
		wanted = SourceRebase::Factor(vpvSettings.sourceResolution, nativeHeight);
		wantedX = SourceRebase::FactorX(vpvSettings.sourceResolution, luma ? luma->params.w : 0, nativeHeight);
	}
	// The identified player kernel for an exact 2:1 luma re-base (logged on change).
	// S5 (F96): while native, adopt immediately; while re-based, adopt a newly identified kernel on
	// the next cut, and when rebase_kernel_match is turned OFF, transition out at once by crossfade
	// from the active kernel -> polar (-1) at the current factors without snapping to native (1.0).
	const int previousRebaseKernel = sourceRebase.Kernel();
	bool rebaseKernelChanged = false;
	bool rebaseKernelCrossfadeOut = false;
	{
		const bool rebaseActiveNow = rebaseFactor < 1.0 || rebaseFactorX < 1.0;
		const SourceResolutionMonitor::Snapshot kernelSnap = vpv.sourceAnalysis.sourceMonitor.Read();
		const int identified = vpvSettings.rebaseKernelMatch ? kernelSnap.kernel : -1;
		FrameAnalysis::Scene kernelScene{};
		const bool u7CutNow = sourceSequence != 0 &&
			Vpv::Skeleton::SceneGroupOf(this, sourceSequence, kernelScene) && kernelScene.cut;
		const bool exactMonitorCut = kernelSnap.moments != rebaseKernelLastMoments &&
			(sourceSequence == 0 || kernelSnap.analysedSequence == sourceSequence);
		if (exactMonitorCut)
			rebaseKernelLastMoments = kernelSnap.moments;
		const VpRebaseWarmup::KernelSwitchDecision ks = VpRebaseWarmup::EvaluateKernelSwitch(
			rebaseActiveNow, vpvSettings.rebaseKernelMatch, previousRebaseKernel, identified,
			u7CutNow || exactMonitorCut);
		if (ks.adopt)
		{
			sourceRebase.SetKernel(ks.targetKernel);
			rebaseKernelChanged = true;
			rebaseKernelCrossfadeOut = ks.crossfadeOut;
		}
	}
	// Owner Ruling G2 (2026-11-24): OriginalPathway() returned above before SRM GPU/CPU work.
	const bool temporal = temporalRenderer.Active();
	// Audit 2026-10-16: a failed re-base renders the native frame while the blend, the SSIM gate
	// and the debander were set up for the re-based one; after a failure the re-base pauses for
	// 5 s (then retries), so a persistent failure costs one frame, not every frame.
	if (sourceRebase.Failures() != rebaseFailuresSeen)
	{
		// 5 s, doubling to 60 s while it keeps failing (one native frame per retry).
		const bool recent = SteadyClock::now() < rebasePausedUntil + std::chrono::seconds(rebasePauseSeconds * 2);
		rebasePauseSeconds = recent ? (std::min)(60, rebasePauseSeconds * 2) : 5;
		rebaseFailuresSeen = sourceRebase.Failures();
		rebasePausedUntil = SteadyClock::now() + std::chrono::seconds(rebasePauseSeconds);
	}
	const bool rebasePaused = SteadyClock::now() < rebasePausedUntil;
	const double previousRebase = rebaseFactor, previousRebaseX = rebaseFactorX;
	rebaseFactor = wanted < 1.0 && !temporal && !rebasePaused ? wanted : 1.0;
	rebaseFactorX = wantedX < 1.0 && !temporal && !rebasePaused ? wantedX : 1.0;
	bool rebaseHeldByWarmup = false;
	if (!pipelineSlots.OriginalPathway()) // VPV-HOOK
	{ // VPV-HOOK
		// FX-RB: hold a re-base on the current path until a worker has its shaders // VPV-HOOK
		if (d3d11 && d3d11->device) // VPV-HOOK
		{ // VPV-HOOK
			const VpRebaseWarmup::Context warmContext{ renderImage, target, renderParams, d3d11->device, cache, // VPV-HOOK
				shaderCacheEnabled, nlsPreparationRevision, nlsPreparationNoCompute, sourceRebase.Kernel() }; // VPV-HOOK
			const VpRebaseWarmup::Controller::Outcome warm = rebaseWarmup.Frame(luma && // VPV-HOOK
				!pipelineSlots.OriginalPathway() && pipelineSlots.Runs(PipelineSlots::Id::ScalingRebase), // VPV-HOOK
				warmContext, rebaseFactorX, rebaseFactor, previousRebaseX, previousRebase); // VPV-HOOK
			if (warm.hold) { // VPV-HOOK
				if (rebaseKernelChanged && (previousRebase < 1.0 || previousRebaseX < 1.0)) {
					// S5 (F96): keep rendering the already-warmed previous kernel at the current factors
					// while the new kernel compiles in the background instead of snapping to native (1.0).
					sourceRebase.SetKernel(previousRebaseKernel);
					rebaseFactorX = previousRebaseX;
					rebaseFactor = previousRebase;
					rebaseKernelChanged = false;
					rebaseKernelCrossfadeOut = false;
				} else {
					rebaseFactorX = warm.x;
					rebaseFactor = warm.y;
				}
				rebaseHeldByWarmup = true;
			}
			if (warm.fallbackChanged) SyncFallback(warm.fallback); // VPV-HOOK
		} // VPV-HOOK
		PlanMotionWarmup(renderImage, target); // VPV-HOOK
	} // VPV-HOOK
	if (rebaseKernelChanged)
	{
		const int adoptedKernel = sourceRebase.Kernel();
		std::string kernelMsg;
		if (adoptedKernel >= 0)
			kernelMsg = KernelInverse::Candidates()[static_cast<size_t>(adoptedKernel)].name + " identified: its inverse for 2:1 luma";
		else
			kernelMsg = vpvSettings.rebaseKernelMatch ? "none identified (the polar filter)" : "off (rebase_kernel_match off)";
		DebugLog::Log("Re-base kernel: %s", kernelMsg.c_str());
	}
	// Silent-fallbacks batch: with scaling.rebase switched off the planes stay native, so every
	// downstream stage (debander, detail pulse, texture restore, adaptive upscale) uses factor 1.
	{
		const FallbackCatalog::RebaseFactors effective = FallbackCatalog::EffectiveRebaseFactors(
			pipelineSlots.Runs(PipelineSlots::Id::ScalingRebase), rebaseFactorX, rebaseFactor);
		rebaseFactorX = effective.x;
		rebaseFactor = effective.y;
	}
	// F-08 + F35 (Routes 1, 6, 7, 8) + S5 (F96):
	// - While warm-up holds the active factors, defer & upgrade any fade=0 cut-armed switch to crossfade.
	// - Otherwise, whenever the factor in force changes off an exact event frame (warm-up release,
	//   temporal/pause/slot exit, etc.), crossfade instead of hard-switching mid-shot.
	// - When rebase_kernel_match was just turned OFF while re-based, crossfade out immediately.
	if (vpvSettings.sourceResolution == "auto" && vpvSettings.sourceResolutionLatchFixes)
	{
		if (rebaseHeldByWarmup)
			vpv.sourceAnalysis.sourceMonitor.DeferTransitionWhileHeld(rebaseFactorX, rebaseFactor, frameQuiet.Seconds());
		else if (!temporal && !rebasePaused)
		{
			if (rebaseKernelCrossfadeOut && (previousRebase < 1.0 || previousRebaseX < 1.0))
			{
				rebaseFromKernelOverride = true;
				rebaseFromKernel = previousRebaseKernel;
			}
			if (std::fabs(rebaseFactorX - previousRebaseX) > 1e-9 || std::fabs(rebaseFactor - previousRebase) > 1e-9)
				vpv.sourceAnalysis.sourceMonitor.EnsureCrossfadeOnFactorChange(
					previousRebaseX, previousRebase, rebaseFactorX, rebaseFactor, frameQuiet.Seconds(), sourceSequence);
			else if (rebaseKernelCrossfadeOut && (rebaseFactor < 1.0 || rebaseFactorX < 1.0))
				vpv.sourceAnalysis.sourceMonitor.StartCrossfade(
					previousRebaseX, previousRebase, rebaseFactorX, rebaseFactor, frameQuiet.Seconds());
		}
	}
	SyncFallback(FallbackCatalog::RebasePaused((wanted < 1.0 || wantedX < 1.0) && rebasePaused,
		rebasePauseSeconds, sourceRebase.LastError()));
	// Latch review 2026-10-17: a crossfade between the path being left and this one (auto
	// only; never while smooth motion / deinterlacing runs or the re-base is paused).
	rebaseFade = 1.0;
	if (vpvSettings.sourceResolution == "auto" && vpvSettings.sourceResolutionLatchFixes && !temporal && !rebasePaused)
	{
		const SourceResolutionMonitor::Monitor::Transition tr = vpv.sourceAnalysis.sourceMonitor.AutoTransition(frameQuiet.Seconds());
		if (tr.Active() && std::fabs(tr.toX - rebaseFactorX) < 1e-9 && std::fabs(tr.toY - rebaseFactor) < 1e-9)
		{
			rebaseFade = tr.weight;
			rebaseFromFactor = tr.fromY;
			rebaseFromFactorX = tr.fromX;
		}
	}
	// R4a (resync_event on): the re-base decision product P0. The factors are decided as above;
	// P0 times each axis's crossfade in SOURCE time (frames x the source period: the same frames
	// give the same weights), re-latches only the axis that changed, goes native without a fade
	// on a FULL, and writes the per-axis re-base stamps through the Indicator (from the next
	// frame: never retroactive). Off/shadow: the monitor's wall-clock fade above, unchanged.
	if (resync.Driving())
	{
		if ((resyncDrive.Take(VpResync::Reader::RebaseDecision) & VpIndicator::Bit(VpIndicator::kFull)) != 0)
			rebaseDecision.Reset();
		const bool fadeAllowed = vpvSettings.sourceResolution == "auto" && vpvSettings.sourceResolutionLatchFixes &&
			!temporal && !rebasePaused;
		double fadeUs = 0.0;
		if (fadeAllowed)
		{
			const SourceResolutionMonitor::Monitor::Transition tr = vpv.sourceAnalysis.sourceMonitor.AutoTransition(frameQuiet.Seconds());
			if (tr.Active() && std::fabs(tr.toX - rebaseFactorX) < 1e-9 && std::fabs(tr.toY - rebaseFactor) < 1e-9)
				fadeUs = tr.duration * 1.0e6;
		}
		const double p0RateHz = SourceRateHz(state) > 0.0 ? SourceRateHz(state) : captureRateHz;
		const VpRebase::Decision p0 = rebaseDecision.Update(sourceSequence, p0RateHz > 0.0 ? 1.0e6 / p0RateHz : 0.0,
			rebaseFactorX, rebaseFactor, sourceRebase.Kernel(), fadeUs, fadeUs);
		resync.OnRebaseDecision(p0.StampH(), p0.StampV(), sourceSequence + 1);
		const VpRebase::Decision::Blend blend = p0.TwoPicture();
		const double monitorFadeWeight = rebaseFade;
		const double monitorFromY = rebaseFromFactor;
		const double monitorFromX = rebaseFromFactorX;
		rebaseFade = 1.0;
		if (fadeAllowed && blend.Active())
		{
			rebaseFade = blend.weight;
			rebaseFromFactor = blend.fromY;
			rebaseFromFactorX = blend.fromX;
		}
		else if (fadeAllowed && rebaseFromKernelOverride && monitorFadeWeight < 1.0)
		{
			rebaseFade = monitorFadeWeight;
			rebaseFromFactor = monitorFromY;
			rebaseFromFactorX = monitorFromX;
		}
		rebaseP0Status.Publish(p0);
		EntranceSegment::PublishP0Decision(this, p0, fadeUs, fadeUs, p0RateHz > 0.0 ? 1.0e6 / p0RateHz : 0.0);
		entrance.BindHost(this);
	}
	else
	{
		rebaseP0Status.Clear();
		EntranceSegment::PublishSteadyP0Decision(this, sourceSequence, rebaseFactorX, rebaseFactor, sourceRebase.Kernel());
		entrance.BindHost(this);
	}
	if (!(rebaseFade < 1.0))
	{
		rebaseFromKernelOverride = false;
		rebaseFromKernel = -1;
	}
	// MotionValidity step 1 (RebaseChange): the motion field belongs to the native
	// frame and survives a factor change, but VP deband's hold weights are
	// plane-sized: they start over (no motion invalidation, so this frame's
	// estimate and its consumers are unchanged).
	if (previousRebase != rebaseFactor || previousRebaseX != rebaseFactorX)
	{
		debander.ForgetHold();
		detailPulse.Forget();
		textureRestore.Forget();
		tdHost.ForgetHistory();
		detailPulseAheadSequence = 0;
		entrance.StatefulHistoriesRestarted(sourceSequence);
		DiagnosticHistory::Global().RecordDecision("srcres-factor", vpvSettings.sourceResolution.c_str(),
			nativeHeight, static_cast<int64_t>(sourceSequence), rebaseFactorX, rebaseFactor);
	}
	NoteTemporalDetailHost(renderImage, sourceSequence);   // SEAM-12: after SourceRebase planning & history reset finalize rebaseFactorX/Y
	// CB-B-8: visible, not only logged (motion-engine exclusivity is unchanged).
	SyncFallback(FallbackCatalog::RebaseForcedToOne(wanted < 1.0 || wantedX < 1.0, temporal,
		temporalRenderer.Mixing() ? "smooth motion" : "deinterlace"));
	std::string state;
	if ((wanted < 1.0 || wantedX < 1.0) && rebasePaused)
		state = "Re-base: paused " + std::to_string(rebasePauseSeconds) + " s after a failure (" + sourceRebase.LastError() +
			", " + std::to_string(rebaseFailuresSeen) + " so far)";
	else if ((wanted < 1.0 || wantedX < 1.0) && temporal)
		state = "Re-base: not applied while smooth motion or deinterlacing runs (source_resolution " +
			vpvSettings.sourceResolution + ")";
	else if ((rebaseFactor < 1.0 || rebaseFactorX < 1.0) && luma)
		state = "Re-base: " + std::to_string(luma->params.w) + "x" + std::to_string(nativeHeight) + " -> " +
			std::to_string(SourceRebase::Scaled(luma->params.w, rebaseFactorX)) + "x" +
			std::to_string(SourceRebase::Scaled(nativeHeight, rebaseFactor)) + " (source_resolution " +
			vpvSettings.sourceResolution + ")";
	else if (!rebaseLogged.empty())
		state = "Re-base: off (source_resolution " + vpvSettings.sourceResolution + ")";
	if (!state.empty() && state != rebaseLogged)
	{
		rebaseLogged = state;
		DebugLog::Log("%s", state.c_str());
	}
	// Stage 12 §2b/§2d: VP's debander for this frame - strength from
	// the readings (the content's level step; the bitrate quality),
	// held along the de-judder's vectors when they exist for it.
	debandThreshold = 0.0;
	debandThresholdMeasured = false;
	vpDebandParams = VpDebander::Params();
	std::string debandState;
	const bool debandSlotRuns = pipelineSlots.Runs(PipelineSlots::Id::RepairDeband);
	// F54: gate VP debanding off on HDR10 (PQ) / HLG sources via the single DebandYield helper.
	const bool debandHdrSource = Vpv::DebandYield::IsHdrTransfer(renderImage.color.transfer);
	lastSourceTransferIsHdr = debandHdrSource;
	const bool dvVpDebandSkipped = dvStage.SkipVpDeband(renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
		vpvSettings.debandVp != "off" && debandSlotRuns, debandState);
	if (vpvSettings.debandVp != "off" && debandSlotRuns && luma && !dvVpDebandSkipped && !debandHdrSource)
	{
		const SourceResolutionMonitor::Snapshot snap = vpv.sourceAnalysis.sourceMonitor.Read();
		const int depth = renderImage.repr.bits.color_depth > 0 ? renderImage.repr.bits.color_depth : 10;
		const bool useQuality = vpvSettings.lowBitrateHandling != "off";
		double bits = 0.0;
		double quality = snap.reading
			? vpv.sourceAnalysis.sourceMonitor.SharedQuality(snap, SourceIdentity::QualityConsumer::Deband, frameQuiet.Seconds(), &bits)
			: 1.0;
		if (vpvSettings.lowBitrateHandling == "on")
			quality = (std::min)(quality, 0.4);
		debandThreshold = VpDebander::Strength(bits, depth, quality, useQuality, vpvSettings.sourceCodingFixes);
		if (vpvSettings.debandVp == "on")
			debandThreshold = (std::max)(debandThreshold, 1.5 * std::pow(2.0, (std::max)(0, depth - 8)));
		if (temporal)
			debandThreshold = 0.0;
		debandThresholdMeasured = !temporal;
		vpDebandParams.thresholdCodes = debandThreshold;
		vpDebandParams.colorDepth = depth;
		vpDebandParams.radiusScale = nativeHeight * rebaseFactor / 1080.0;
		vpDebandParams.holdAlpha = GeneralRate::PerFrameWeight(
			vpDebandParams.holdAlpha, dejudderSourceHz, vpvSettings.generalRateFixes);
		vectorEstimate.LiveFieldInto(
			pipelineSlots.OriginalPathway(), sourceSequence, vpvSettings.motionHistoryFixes,
			vpDebandParams.field, vpDebandParams.grainError);
		vpDebandParams.fieldScale = rebaseFactor > 0.0 ? 1.0 / rebaseFactor : 1.0;
		vpDebandParams.fieldScaleX = rebaseFactorX > 0.0 ? 1.0 / rebaseFactorX : 1.0;
		vpDebandParams.sequence = sourceSequence;
		vpDebandParams.grainGuard = vpvSettings.debandVpGrainGuard;
		vpDebandParams.grainSplit = vpvSettings.debandVpGrainSplit;
		vpDebandParams.memo = Vpv::Skeleton::CurrentFrameMemo().memo.get();
		char text[200];
		if (temporal)
			snprintf(text, sizeof(text),
				"VP deband: not applied while smooth motion or deinterlacing runs (deband_vp %s)",
				vpvSettings.debandVp.c_str());
		else if (debandThreshold <= 0.0)
			snprintf(text, sizeof(text),
				"VP deband: idle (deband_vp %s; %.1f-bit content, bitrate quality %.1f)",
				vpvSettings.debandVp.c_str(), bits, quality);
		else
			snprintf(text, sizeof(text),
				"VP deband: threshold %.0f codes (deband_vp %s; %.1f-bit content, bitrate quality %.1f)",
				debandThreshold, vpvSettings.debandVp.c_str(), bits, quality);
		debandState = text;
	}
	else if (!dvVpDebandSkipped && !debandLogged.empty())
		debandState = "VP deband: off";
	// F115: refresh libplacebo deband yield from this frame's measured VP deband threshold (e.g., 0.0 on clean 8-bit).
	RefreshDebandYield(pipelineSlots.OriginalPathway());
	if (!pipelineSlots.OriginalPathway())
	{
		if (!debandYieldedToVp && renderParams.deband_params == &debandParams && !vpvSettings.debandGrain)
			debandParams.grain = 0.0f;
		ApplyYieldedDebandGrainPolicy();
	}
	if (!debandState.empty() && debandState != debandLogged)
	{
		debandLogged = debandState;
		DebugLog::Log("%s", debandState.c_str());
	}
	// detail_pulse_stabilise / texture_restore (docs/VP-detail-restore.md): the parameters
	// for this frame, after the re-base factor is known.
	{
		const bool wasPulse = detailPulseRuns;
		const bool wasRestore = textureRestoreRuns;
		detailPulseRuns = textureRestoreRuns = false;
		detailPulseParams = DetailPulse::Params();
		textureRestoreParams = TextureRestore::Params();
		std::string pulseState, restoreState;
		const bool textureRestoreSlotRuns = pipelineSlots.Runs(PipelineSlots::Id::RepairTextureRestore);
		if ((vpvSettings.detailPulseStabilise || vpvSettings.textureRestore) && textureRestoreSlotRuns && luma && !temporal)
		{
			const SourceResolutionMonitor::Snapshot snap = vpv.sourceAnalysis.sourceMonitor.Read();
			const int depth = renderImage.repr.bits.color_depth > 0 ? renderImage.repr.bits.color_depth : 10;
			double contentHz = pulldownFilmHz > 0.0 ? pulldownFilmHz :
				dejudderPolicy.vpCaptureRateHz > 0.0 ? dejudderPolicy.vpCaptureRateHz : nominalSourceRateHz;
			if (!std::isfinite(contentHz) || contentHz <= 0.0)
				contentHz = 0.0;
			pl_tex field = vectorEstimate.LiveFieldOnVp(
				pipelineSlots.OriginalPathway(), sourceSequence, vpvSettings.motionHistoryFixes);
			const double fieldScale = rebaseFactor > 0.0 ? 1.0 / rebaseFactor : 1.0;
			const double fieldScaleX = rebaseFactorX > 0.0 ? 1.0 / rebaseFactorX : 1.0;
			const double quality = snap.reading
				? vpv.sourceAnalysis.sourceMonitor.SharedQuality(snap, SourceIdentity::QualityConsumer::DetailPulse, frameQuiet.Seconds())
				: 1.0;
			const double lines = nativeHeight * rebaseFactor;
			const pl_rect2df activePic = EntranceSegment::NormalisedActivePicture(luma ? luma->params.w : 0, nativeHeight,
				dejudderPicture.available, dejudderPicture.rasterWidth, dejudderPicture.rasterHeight,
				dejudderPicture.left, dejudderPicture.top, dejudderPicture.right, dejudderPicture.bottom, renderImage.crop);
			const Vpv::Skeleton::FrameMemo frameMemo = Vpv::Skeleton::CurrentFrameMemo();
			if (vpvSettings.detailPulseStabilise)
			{
				detailPulseRuns = true;
				DetailPulse::Params& p = detailPulseParams;
				p.cap = (std::max)(DetailPulse::kCapMin, (std::min)(DetailPulse::kCapMax, vpvSettings.detailPulseCap));
				p.fast = vpvSettings.detailPulseFast;
				p.colorDepth = depth;
				p.planeLines = lines;
				p.sourceHz = contentHz;
				p.bitrateQuality = quality;
				p.field = field;
				p.fieldScale = fieldScale;
				p.fieldScaleX = fieldScaleX;
				p.sequence = sourceSequence;
				p.picture = activePic;
				p.lumaSystem = image.repr.sys;
				p.codeLevels = image.repr.levels;
				p.softReset = vpvSettings.cutSoftReset;
				p.memo = frameMemo.memo.get();
				p.vectorVeto = vpvSettings.motionHistoryFixes && p.memo != nullptr;
				p.localExtremaClamp = true;
				char text[200];
				if (detailPulseInactive.empty())
					snprintf(text, sizeof(text), "Detail pulse stabilise: on (cap %.2f%s)", p.cap,
						VpDetailRestore::SoftResetStatusText(p.softReset, detailPulse.SceneSoftResetInactive()));
				else
					snprintf(text, sizeof(text), "Detail pulse stabilise: inactive (%s)", detailPulseInactive.c_str());
				pulseState = text;
			}
			if (vpvSettings.textureRestore)
			{
				textureRestoreRuns = true;
				TextureRestore::Params& p = textureRestoreParams;
				p.cap = (std::max)(TextureRestore::kCapMin, (std::min)(TextureRestore::kCapMax, vpvSettings.textureRestoreCap));
				p.colorDepth = depth;
				p.planeLines = lines;
				p.sourceHz = contentHz;
				p.bitrateQuality = quality;
				p.field = InterpolationTimeline::OnePeriodField(vectorEstimate.dejudderEstimatedPeriods) ? field : nullptr;
				p.fieldScale = fieldScale;
				p.fieldScaleX = fieldScaleX;
				p.sequence = sourceSequence;
				p.picture = activePic;
				p.softReset = vpvSettings.cutSoftReset;
				p.memo = frameMemo.memo.get();
				p.vectorVeto = vpvSettings.motionHistoryFixes && p.memo != nullptr;
				p.localExtremaClamp = true;
				char text[200];
				if (textureRestore.LastYieldedToPulse())
					snprintf(text, sizeof(text), "%s", TextureRestore::kPulseYieldStatus);
				else if (textureRestoreInactive.empty())
					snprintf(text, sizeof(text), "Texture restore: statistical (cap %.2f%s)", p.cap,
						VpDetailRestore::SoftResetStatusText(p.softReset, textureRestore.SceneSoftResetInactive()));
				else
					snprintf(text, sizeof(text), "Texture restore: inactive (%s)", textureRestoreInactive.c_str());
				restoreState = text;
			}
		}
		else if (temporal && textureRestoreSlotRuns)
		{
			if (vpvSettings.detailPulseStabilise)
				pulseState = "Detail pulse stabilise: not applied while smooth motion or deinterlacing runs";
			if (vpvSettings.textureRestore)
				restoreState = "Texture restore: not applied while smooth motion or deinterlacing runs";
		}
		if ((!vpvSettings.detailPulseStabilise || !textureRestoreSlotRuns) && !detailPulseLogged.empty())
			pulseState = "Detail pulse stabilise: off";
		if ((!vpvSettings.textureRestore || !textureRestoreSlotRuns) && !textureRestoreLogged.empty())
			restoreState = "Texture restore: off";
		if (wasPulse && !detailPulseRuns)
			detailPulse.Forget();
		if (wasRestore && !textureRestoreRuns)
			textureRestore.Forget();
		if (!detailPulseRuns)
		{
			detailPulseAheadSequence = 0;
			detailPulseInactive.clear();
			ReleaseFallback("detail pulse");
			ReleaseFallback("detail pulse scene judge");
			ReleaseFallback("product.detail_pulse");
			ReleaseFallback("product.detail_pulse.crop");
		}
		if (!textureRestoreRuns)
		{
			textureRestoreInactive.clear();
			ReleaseFallback("texture restore");
			ReleaseFallback("texture restore scene judge");
			ReleaseFallback("product.texture_restore");
		}
		if (!pulseState.empty() && pulseState != detailPulseLogged)
		{
			detailPulseLogged = pulseState;
			DebugLog::Log("%s", pulseState.c_str());
		}
		if (!restoreState.empty() && restoreState != textureRestoreLogged)
		{
			textureRestoreLogged = restoreState;
			DebugLog::Log("%s", restoreState.c_str());
		}
	}
	// S3-B2 / NEW-03: plan scaling.route_4k (pre-render 4K route) so CoreSegments sees effective post-entrance scaling factors.
	const pl_tex targetLuma = (target.num_planes > 0) ? target.planes[0].texture : nullptr;
	const float route4kFrameSeconds = nominalSourceRateHz > 0.0
		? static_cast<float>(1.0 / nominalSourceRateHz) : AdaptiveFallbackFramePeriod();
	double route4kBitrateScale = 1.0;
	if (pipelineSlots.Runs(PipelineSlots::Id::ScalingRoute4k) && vpvSettings.lowBitrateHandling != "off")
	{
		const SourceResolutionMonitor::Snapshot snap = vpv.sourceAnalysis.sourceMonitor.Read();
		double quality = snap.reading
			? vpv.sourceAnalysis.sourceMonitor.SharedQuality(snap, SourceIdentity::QualityConsumer::AdaptiveScaling, frameQuiet.Seconds())
			: 1.0;
		if (vpvSettings.lowBitrateHandling == "on")
			quality = (std::min)(quality, 0.4);
		route4kBitrateScale = AdaptiveDownscale::BitrateScale(quality, vpvSettings.ssimBitrateFloor);
	}
	const double route4kWBase = vpvSettings.adaptiveUpscaleWBase * route4kBitrateScale;
	bool route4kCflDownstream = false;
	const bool cflLowLatency = EffectiveLowLatency();
	if (shaderSelection.generation == appliedShaderGeneration)
	{
		route4kCflDownstream = customHooks.SubmitsFile("CfL_Prediction.glsl", cflLowLatency);
	}
	else
	{
		for (const ConfiguredShaderRule& rule : shaderSelection.requested)
		{
			if (rule.none || rule.nls)
				continue;
			const size_t slash = rule.filename.find_last_of("/\\");
			const std::string baseName = (slash == std::string::npos) ? rule.filename : rule.filename.substr(slash + 1);
			if (_stricmp(baseName.c_str(), "CfL_Prediction.glsl") == 0)
			{
				route4kCflDownstream = true;
				break;
			}
		}
	}
	entrance.PlanRoute4k(
		vpvSettings.upscaleRoute, vpvSettings.upscaleSharp, vpvSettings.upscaleSafe,
		vpvSettings.upscaleSharpAntiring, vpvSettings.fboFloat32,
		luma ? luma->params.w : 0, nativeHeight,
		target.crop, targetLuma ? targetLuma->params.w : 0, targetLuma ? targetLuma->params.h : 0,
		temporal, renderImage.crop, &vpvSettings.adaptive, route4kFrameSeconds, route4kWBase, &renderImage, route4kCflDownstream);
	NoteRepairTextureIdle(d3d11 ? d3d11->gpu : nullptr);
}
}

// Owner Ruling G2 (2026-11-24) & P-07: OriginalPathway() returns immediately in PlanEntrance before SRM.
// ResetEntrancePlan() clears all VP-V entrance state including sourceAutoActive and sourceRebase.Kernel()
// so a live VP-V -> Original switch stops RenderLoop RunAheadWalk immediately without a spurious frame.
void VpvHostAccess::ImplState::ResetDetailRestoreParams()
{
	detailPulseRuns = textureRestoreRuns = false;
	detailPulseParams = DetailPulse::Params();
	textureRestoreParams = TextureRestore::Params();
}

void VpvHostAccess::ImplState::ResetEntrancePlan()
{
	sourceAutoActive.store(false, std::memory_order_release);
	vpv.sourceAnalysis.sourceMonitor.SyncSceneDemand(this, false);   // Original pathway: the U7 raise is withdrawn
	vectorEngine.SyncSceneDemand(this, false);   // and the motion cut veto's
	HdrInference::SyncSceneDemand(this, false);   // and the HDR SDR veto's
	if (sourceRebase.Kernel() != -1)
		sourceRebase.SetKernel(-1);
	entrance.SetActivePicture(pl_rect2df{});
	if (vpv.sourceAnalysis.sourceMonitorSequence != 0)
	{
		vpv.sourceAnalysis.sourceMonitor.Discontinuity("original pathway");
		vpv.sourceAnalysis.sourceMonitorSequence = 0;
	}
	rebaseFactor = rebaseFactorX = 1.0;
	rebaseFromKernelOverride = false;
	rebaseFromKernel = -1;
	rebaseKernelLastMoments = 0;
	rebaseFade = 1.0;
	debandThreshold = 0.0;
	debandThresholdMeasured = false;
	vpDebandParams = VpDebander::Params();
	detailPulseRuns = textureRestoreRuns = false;
	ResetDetailRestoreParams();
	rebaseP0Status.Clear();
	EntranceSegment::ClearP0Decision(this);
	SyncFallback(FallbackCatalog::RebasePaused(false, rebasePauseSeconds, sourceRebase.LastError()));
	detailPulse.Forget();
	textureRestore.Forget();
	detailPulseAheadSequence = 0;
	detailPulseInactive.clear();
	textureRestoreInactive.clear();
	entrance.ResetRoute4k();
	for (const char* id : {
		"detail pulse",
		"detail pulse scene judge",
		"product.detail_pulse",
		"product.detail_pulse.crop",
		"texture restore",
		"texture restore scene judge",
		"product.texture_restore",
		"4K route"
	})
		ReleaseFallback(id);
}
