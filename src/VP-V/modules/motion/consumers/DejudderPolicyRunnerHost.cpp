// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Vector Engine Reorganization Phase 2: compiled renderer host TU for de-judder policy runner
// (RunDejudderPolicy, LogInterpolationDecision, LogDejudderAhead, DejudderHold, FlushDejudderHolds).
// Moved out of DejudderPolicyRunner.inl (formerly textually included by LvrHostSubsystemBridges.cpp) with BOTH reorganization
// phases applied (NOT verbatim): Phase 1 consolidated the matcher lifecycle (creation counter, kUserMotionMatcher VramUsers
// accounting, idle demotion / release, budget polling) into MotionEngineLifecycle.h's MatcherLifecycle, so the bodies call it
// instead of the former inline bookkeeping; Phase 2 extracted the result into this standalone compiled TU.
// Compiled strictly into renderer DLLs via VpvRendererCommon.items.props.
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>

//
// M2 P5b-3 (doc 59 section 2.1 items d, e, f): the renderer side of the de-judder policy. Out-of-line member
// definitions of VpvHostAccess::ImplState / ImplFn, compiled as a standalone renderer host TU via
// VpvRendererCommon.items.props:
//   - RunDejudderPolicy = the old UpdateDejudderEstimate body (the Impl keeps a one-line forwarder with the same
//     15 arguments, packed into DejudderEstimateCall with the same values); its arguments are unpacked into
//     references of the old names, so the moved statements are unchanged. The decision part in the middle is
//     VpMotion::RunDejudderDecision (DejudderPolicyRunner.h, CPU-tested over the recorded rows) with
//     ImplDecisionHost below: each host call is the old statement at the old point.
//   - LogInterpolationDecision (via VpMotion::LogInterpolationDecisionFor), LogDejudderAhead, DejudderHold,
//     FlushDejudderHolds: the old bodies.
// Render thread (RenderLocked, renderMutex held); FlushDejudderHolds also from the shutdown path (renderMutex).

#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.h>
#include <VP-V/modules/motion/estimation/DitherVectorSource.h>

namespace
{
	// The renderer side of RunDejudderDecision (the old statements, at the old points). A template on the Impl
	// type (named only inside its member functions).
	template<class ImplT, class CallT>
	struct ImplDecisionHost
	{
		ImplT& impl;
		const CallT& call;
		int Width() const { return call.width; }
		int Height() const { return call.height; }
		bool WarmPending() const { return impl.motionEngineWarmPending; }
		void SetWarmPending(bool v) { impl.motionEngineWarmPending = v; }
		bool LowLatency() const { return impl.lowLatencyQueueActive.load(std::memory_order_acquire); }
		AlphaPresentationSnapshot telemetry{};
		void SnapshotTelemetry() { telemetry = impl.presentationTelemetry.Snapshot(); }
		double DecisionDisplayHz() const
		{
			if (telemetry.measuredDisplayHz > 0.0)
				return telemetry.measuredDisplayHz;
			if (impl.RenderAheadActive() && impl.renderAheadPresenter.displayRate.openLoop)
				return impl.renderAheadPresenter.displayRate.hz;
			return impl.customHookRefreshHz;
		}
		bool NextMatches() const
		{
			const auto& next = call.next;
			const auto& current = call.current;
			const auto& contract = call.contract;
			const auto classifyDv = [&](const auto& p)
			{
				const VideoFrameEncoding capEnc = Vpv::Capture::CaptureEncodingOf(p);
				const VideoFrameEncoding enc = capEnc != VideoFrameEncoding::UNKNOWN
					? capEnc
					: (impl.bill.formatterState
						? impl.bill.formatterState->videoFrameEncoding
						: VideoFrameEncoding::UNKNOWN);
				const bool sdrFallbackRenders =
					enc == VideoFrameEncoding::R210 ||
					(impl.vpvSettings.dvTunnelFixes &&
						(enc == VideoFrameEncoding::R10b || enc == VideoFrameEncoding::R10l));
				return DejudderPolicy::ClassifyDolbyVisionFrame(
					p.dolby.valid,
					p.dolby.requiresBlackFrame,
					p.dolby.allowSdrFallback,
					p.dolby.rgbBitAlignment == 1 || p.dolby.rgbBitAlignment == 2,
					sdrFallbackRenders);
			};
			return next && current &&
				(Vpv::Capture::IsRaw(*next) || !next->pixels.empty()) &&
				(Vpv::Capture::IsRaw(*current) || !current->pixels.empty()) &&
				Vpv::Capture::BytesOf(*next) == Vpv::Capture::BytesOf(*current) &&
				Vpv::Capture::IsRaw(*next) == Vpv::Capture::IsRaw(*current) &&
				(!Vpv::Capture::IsRaw(*next) ||
					Vpv::Capture::RawEncodingOf(*next) == Vpv::Capture::RawEncodingOf(*current)) &&
				Vpv::Capture::DvTunnelRawOf(*next) == Vpv::Capture::DvTunnelRawOf(*current) &&
				next->contract.sampleRange == current->contract.sampleRange &&
				next->contract.colorDepth == contract.colorDepth &&
				next->contract.bitShift == contract.bitShift &&
				DejudderPolicy::DolbyVisionPairTrusted(
					impl.dejudderDolbyVisionTunnel,
					classifyDv(*current),
					classifyDv(*next),
					DejudderPolicy::DolbyVisionMatricesOf(current->dolby),
					DejudderPolicy::DolbyVisionMatricesOf(next->dolby),
					impl.vpvSettings.motionHistoryFixes);
		}
		bool PlaneFormatsUsable(bool nativeRgb) const
		{
			const auto usable = [](pl_tex tex)
			{
				return tex && tex->params.sampleable && (tex->params.format->caps & PL_FMT_CAP_LINEAR) &&
					(tex->params.format->caps & PL_FMT_CAP_STORABLE);
			};
			return nativeRgb || (impl.dejudderRgbLuma ? usable(impl.dejudderRgbLuma) :
				(usable(impl.textures[0]) && usable(impl.textures[1])));
		}
		bool TemporalMixing() const { return impl.temporalRenderer.Mixing(); }
		double IntentMotionScale(uint64_t sourceSequence) const { return impl.vpv.motion.intent.intentInterpreter->AppliedMotionScale(sourceSequence); }
		double TimelineDisplayHz() const { return impl.TimelineDisplayHz(); }
		void LogInterpolationDecision(const InterpolationPolicy::Input& ii) { VpvImpl::LogInterpolationDecision(impl, ii); }
		void SetCadenceRatio(double ratio) { impl.dejudderExtras.dejudderExtraStats.cadenceRatio = ratio; }
		ULONGLONG Tick() const { return GetTickCount64(); }
		void RecordDecision(const char* kind, const char* name, int64_t a, int64_t b, double x, double y)
		{
			DiagnosticHistory::Global().RecordDecision(kind, name, a, b, x, y);
		}
		template<class... Args> void Log(const char* format, Args... args) { DebugLog::Log(format, args...); }
		void PublishDejudderStatus(bool force) { impl.PublishDejudderStatus(force); }
		void ClearStatusIfPublished()
		{
			if (impl.dejudderStatusTick != 0)
			{
				impl.dejudderStatusTick = 0;
				std::lock_guard<std::mutex> guard(impl.dejudderStatusMutex);
				impl.dejudderStatus.clear();
			}
		}
		void PollMotionEngineBudget(int width, int height, bool held) { VpvImpl::PollMotionEngineBudget(impl, width, height, held); }
		MotionEngineIdle::Keeper& IdleKeeper() { return impl.vectorEstimate.motionLifecycle.Keeper(); }
		unsigned long long& IdleReleasesLogged() { return impl.vectorEstimate.motionLifecycle.IdleReleasesLogged(); }
		void WarmIdleMotionEngine() { VpvImpl::WarmIdleMotionEngine(impl, call.contract, call.lossless422, call.nativeRgb); }
		void ReleaseDejudder() { impl.ReleaseDejudder(); }
	};
	// LogInterpolationDecision's clock and log.
	struct DejudderLogHost
	{
		ULONGLONG Tick() const { return GetTickCount64(); }
		template<class... Args> void Log(const char* format, Args... args) { DebugLog::Log(format, args...); }
	};
}

// Stage 6b-1: decide whether the de-judder runs for this source frame and,
// if so, upload B (the next frame) and estimate the motion A->B once per
// source frame. Nothing is presented differently yet (6b-2). Off: B is
// not uploaded, nothing is estimated, and the matcher is freed.
void VpvHostAccess::ImplState::RunDejudderPolicy(const DejudderEstimateCall& call)
{
	const std::shared_ptr<const QueuedFrame::ConvertedPayload>& next = call.next;
	const VideoFrameFormatterOutputContract& contract = call.contract;
	const int width = call.width, height = call.height;
	const size_t rowBytes = call.rowBytes;
	const int chromaHeight = call.chromaHeight;
	const bool lossless422 = call.lossless422, flipped = call.flipped;
	const uint64_t sourceSequence = call.sourceSequence, nextSourceSequence = call.nextSourceSequence;
	const bool cadenceRepeat = call.cadenceRepeat, nativeRgb = call.nativeRgb, interlaced = call.interlaced;
	const double sourceHz = call.sourceHz;
	// MotionValidity step 1 C: the kept run. Cadence repeats and smooth motion's
	// extra draws carry the same sequence (Repeat: the run continues); a hole
	// nothing else reported (a drop) invalidates here, before this estimate.
	const MotionValidity::Continuity keptContinuity = motionValidity.NoteKept(sourceSequence, MotionValidity::Cause::DriftDrop);
	// R21 / FIX3-D1: RenderLocked loaded THIS frame's live per-frame C (`dejudderAheadPayload`) before calling us.
	// A non-release ApplyMotionInvalidate() forgets stale prior-epoch history (matcher, dejudderAhead,
	// snapshot lease, mask/segment slots) and also clears dejudderAheadPayload; restore this frame's live
	// C only when ApplyMotionInvalidate() did NOT release resources (recorded directly by
	// TakeDejudderHistoryAction) and C strictly follows this frame's B.
	const std::shared_ptr<const QueuedFrame::ConvertedPayload> liveAheadPayload = dejudderAheadPayload;
	const uint64_t liveAheadSequence = dejudderAheadPayloadSequence;
	ApplyMotionInvalidate();
	const bool released = vectorEngine.motionResyncReaders.LastHistoryActionReleased();
	if (!dejudderAheadPayload && VpMotion::ShouldPreserveLiveAheadAfterInvalidate(
			released, liveAheadPayload != nullptr, liveAheadSequence, next != nullptr, nextSourceSequence))
	{
		dejudderAheadPayload = liveAheadPayload;
		dejudderAheadPayloadSequence = liveAheadSequence;
	}
	// W2-C8 (owner 2026-11-11 22:39, doc 91:108): the sigma-delta's motion compensation for this frame's renders - on (the
	// configured default) only while the pair that ends here is valid and the engine runs; else off, visibly (DitherVectorSource.h).
	{
		namespace DV = VpMotion::DitherVectors;
		double configured = 0.0;
		DV::CompensationFacts cf;
		// A loaded sigma-delta always notes the decision (a rule set to 0 shows as "rule", status only); only a configured one is
		// switched per frame. Invariant: a hook reload (Ensure, on a template change) re-applies the rule value 1 until the next
		// frame's gate - the same moment the shader's instance_tag resets its carry, so no stale compensation crosses it.
		if (customHooks.QuantizerConfigured("motion_compensation", configured))
		{
			cf.configured = configured >= 0.5;
			cf.engineOff = DV::EngineFullyOff(vpvSettings.vectorDemand, MotionVectorsRun());
			cf.continuity = keptContinuity;
			cf.keptPairValid = sourceSequence > 1 && motionValidity.KeptPairValid(sourceSequence - 1, sourceSequence);
			if (sourceSequence > 1)
				cf.span = motionValidity.SpanStatus(sourceSequence - 1, sourceSequence);
			// GEM W1A VE MUST-8 / sigma-delta MUST-7: the confirmed-cut veto lives only in PairValidAt. Asked (and counted) once per new
			// frame, only where nothing else already refuses the pair, so a false answer can only be the cut: its own visible reason.
			cf.confirmedCut = sourceSequence > 1 && keptContinuity == MotionValidity::Continuity::Contiguous && cf.keptPairValid &&
				cf.span != MotionValidity::State::SpanState::Invalid && !motionValidity.PairValidAt(sourceSequence - 1, sourceSequence);
			cf.invalidations = motionValidity.Total();
			cf.lastCause = motionValidity.LastCause();
			const DV::Compensation compensation = DV::DecideCompensation(cf);
			if (cf.configured)
				customHooks.SetQuantizerParameter("motion_compensation", compensation.on ? 1.0 : 0.0);
			DV::Tracker& tracker = DV::Registry::ForHost(this);
			const unsigned long long nowMs = GetTickCount64();
			tracker.NoteCompensation(compensation, nowMs);
			// The vector chain (BuildSigmaDeltaVectorsWithoutExtras) is asked only while the engine runs (its call site's
			// vectorDemand.mode != Off). With the engine off the sigma-delta searches itself (step 4, "not served"): say so per
			// frame here, so that state is never without a status line (GPU A/B 2026-11-12: no segment in that case).
			if (vectorDemand.mode == VectorDemand::Mode::Off)
			{
				DV::Facts vf;
				vf.slotRuns = pipelineSlots.Runs(PipelineSlots::Id::OutputDither);
				vf.patch = SigmaDeltaVectorsSupported();
				vf.motionCompensation = cf.configured;
				vf.served = false;
				tracker.Note(DV::Choose(vf), false, nowMs);
			}
			// GEM-SD-VECTORS MUST-3: every frame, whatever the compensation did: with extras active BuildSigmaDeltaVectorsWithoutExtras (the
			// other sync) does not run, so a held entry would never release. Decisions() already applies the kHoldMs hold.
			for (const FallbackCatalog::Decision& decision : tracker.Decisions(nowMs))
				SyncFallback(decision);
		}
	}
	dejudderSourceHz = sourceHz;
	// Vector engine on demand: what wants vectors this frame (previous-frame state), and the forward statistics service.
	// VPV-HOOK
	VpSkeleton::Admission::LatencyMode activeLatencyMode = VpSkeleton::Admission::LatencyMode::Standard;
	{
	auto vectorHost = VpMotion::MakeVectorEngineHost(*this);
	VpMotion::VectorEngine::UpdateFacts vectorFacts;
	vectorFacts.vectorDemandSetting = vpvSettings.vectorDemand;
	vectorFacts.sigmaDeltaRanLast = sigmaDeltaRanLast;
	vectorFacts.opticalFlow = vpvSettings.opticalFlow;
	// CAMERA-BUILD-SPEC-2 Step 2 & Step 3: the scene camera reads the matcher's own shared hinted NVIDIA pair;
	// never open or run the legacy unhinted Flow::camera NVOF session in production.
	vectorFacts.sceneCameraModel = vpvSettings.sceneCameraModel && !pipelineSlots.OriginalPathway() && vpvSettings.vectorDemand;
	vectorFacts.disableLegacyCameraStream = true;
	if (!vpvSettings.sceneCameraModel || pipelineSlots.OriginalPathway())
	{
		SyncFallback(FallbackCatalog::Released("camera_model"));
		UpdateSceneCameraStatus(std::string());
	}
	// Batch B (plan-motion-engine-switch.md): the engine is ONE switch (vector_demand); any registered want is served, there is no
	// starter. The wants are previous-frame state (VectorDemandInput).
	VectorDemand::Input vectorInput = VectorDemandInput(interlaced);
	activeLatencyMode = vectorInput.latencyMode;
	// W2-C8 (C8-FINDING): the sigma-delta asks the engine for vectors only when its motion compensation can use them (the
	// configured motion_compensation of the loaded quantiser; DitherVectorSource.h). A VP-V predicate here, not in Bill's file.
	vectorInput.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)] =
		VpMotion::DitherVectors::SigmaDeltaWantsVectors(vectorInput.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)],
			CustomHookChain::QuantizerOn(customHooks, "motion_compensation"));
	// Batch B Q1: every hybrid scaler is a vector user (owner 2026-11-15): the adaptive downscale / upscale form that registered reads
	// the motion (residual hold, grain map, motion-adapted blend) whether or not the grain-map estimate is asked for, so it registers its
	// want here (VP-V module code; the renderer's VectorDemandInput is Bill's and stays as it is). Registered under its own consumer
	// (ResidualStabilise, the same SourceField domain as the grain map, so served identically); the grain map's want stays as Bill sets it.
	vectorInput.wants[static_cast<int>(VectorDemand::Consumer::ResidualStabilise)] = adaptiveStage.UsesVectors();
	// Audit B S1 (F34): raise GrainSeparation under its own consumer so Ctrl+I and telemetry name the real reason.
	vectorInput.wants[static_cast<int>(VectorDemand::Consumer::GrainSeparation)] = grainSeparationHost.Active();
	// W1R-R27: EntranceSegment only reads vectors in ProcessedB when a stateful entrance stage (DebandHold / DetailPulse)
	// and a synthesis consumer (DejudderExtras / Interpolator / HiccupRepair) are active (VP-V predicate here, not in Bill's file).
	{
		using C = VectorDemand::Consumer;
		const bool statefulEntrance = vectorInput.wants[static_cast<int>(C::DebandHold)] || vectorInput.wants[static_cast<int>(C::DetailPulse)];
		const bool synthesisConsumer = vectorInput.wants[static_cast<int>(C::DejudderExtras)] || vectorInput.wants[static_cast<int>(C::Interpolator)]
			|| vectorInput.wants[static_cast<int>(C::HiccupRepair)];
		vectorInput.wants[static_cast<int>(C::EntranceSegment)] = vectorInput.wants[static_cast<int>(C::EntranceSegment)] && statefulEntrance && synthesisConsumer;
	}
	// CFA-2 (owner 2026-12-05, OD:1176): the engine starts only for its users. The de-judder / hiccup synthesis demand is the
	// standing warm demand ProducerPlan keeps the producer for (previous-frame reason, like every want here); with it, or with a
	// starter (VectorDemand::Starts), the reuse-only consumers are served; otherwise they take their non-motion path.
	vectorInput.synthesisRunsProducer = VectorDemand::SynthesisRunsProducer(dejudder != nullptr,
		dejudder && (dejudderReason == DejudderPolicy::Reason::Active || dejudderReason == DejudderPolicy::Reason::NoNextFrame ||
			dejudderReason == DejudderPolicy::Reason::NextFrameDiffers),
		dejudder && DejudderPolicy::CanEngageOrAcquiring(dejudderReason, pulldownAcquiring),
		vectorInput.wants[static_cast<int>(VectorDemand::Consumer::HiccupRepair)], vpvSettings.opticalFlow,
		vpvSettings.motionAheadFrames, lowLatencyQueueActive.load(std::memory_order_acquire), vectorInput.latencyMode);
	// The governor's release is a state of this frame: a held matcher is not released (the keeper's latch alone would stay set).
	vectorEngine.NoteVramRelease(vectorEstimate.motionLifecycle.VramReleaseActive(dejudder != nullptr));
	vectorEngine.UpdateVectorEngine(vectorInput, vectorFacts, vectorHost);
	if (vectorDemand.mode != VectorDemand::Mode::Off && !cadenceRepeat)
	{
		VpMotion::VectorEngine::ServeFacts serve;
		serve.legacyConsumer = (dejudder && (dejudderReason == DejudderPolicy::Reason::Active ||
			dejudderReason == DejudderPolicy::Reason::NoNextFrame || dejudderReason == DejudderPolicy::Reason::NextFrameDiffers)) || interpolating;
		serve.lowResSearch = vpvSettings.dejudderLowRes != "off";
		serve.pictureHeight = dejudderPicture.available && dejudderPicture.rasterHeight == height &&
			dejudderPicture.bottom > dejudderPicture.top ? dejudderPicture.bottom - dejudderPicture.top : height;
		vectorEngine.ServeStatistics(sourceSequence, nextSourceSequence, width, height, serve, vectorHost);
		// Always publish source dimensions and producer target size whenever the forward NVOF producer is running,
		// even when vectorDemand.estimate is true (e.g. CameraFit / TemporalDetail on native planar P010/P210 where
		// RunDejudderDecision takes NoEstimate without reaching RunDejudderEstimate). Without this, SetTargetSize
		// stays 0x0 and FlowOf rejects every pair as unscaled.
		if (vectorDemand.mode == VectorDemand::Mode::Forward &&
		    vectorEngine.motionProducer && vectorEngine.motionProducer->Running() && width > 0 && height > 0)
		{
			int engineW = 0, engineH = 0, halvings = 0;
			VpMotion::VectorEngine::SizeFor(serve.lowResSearch, width, height, engineW, engineH, halvings);
			vectorEngine.NoteFlowSourceSize(width, height, engineW, engineH);
			vectorEngine.motionProducer->SetTargetSize(engineW, engineH);
		}
	}
	}
	// VPV-HOOK-END
	// The decision (DejudderPolicyRunner.h): the policy, the interpolation decision, the gap repair, the status and
	// reason logs, the idle engine keeper; then today's returns.
	bool analysisEstimate = false;
	{
		VpMotion::DecisionFacts facts;
		facts.sourceHz = sourceHz;
		facts.nativeRgb = nativeRgb;
		facts.interlaced = interlaced;
		facts.cadenceRepeat = cadenceRepeat;
		facts.sourceSequence = sourceSequence;
		facts.haveNext = next != nullptr;
		facts.adaptiveGrainMapWanted = adaptiveGrainMapWanted;
		facts.vpGapFillStandalone = vpGapFillStandalone;
		facts.dejudderHeld = dejudder != nullptr;
		facts.nextTextureHeld = dejudderNextTextures[0] != nullptr;
		facts.dejudderRgbLuma = dejudderRgbLuma != nullptr;
		facts.smoothMotionEngine = smoothMotionEngine;
		facts.pulldownFilmHz = pulldownFilmHz;
		facts.dejudderEstimatedSequence = dejudderEstimatedSequence;
		facts.vectorDemand = &vectorDemand;
		ImplDecisionHost<ImplState, DejudderEstimateCall> host{ *this, call };
		const VpMotion::DecisionOutcome outcome =
			VpMotion::RunDejudderDecision(vpvSettings, dejudderPolicy, facts, host, &analysisEstimate);
		// U7 demand-driven (owner 2026-12-05 10:18): the cut veto raise follows the de-judder POLICY (engaged or acquiring), the producer
		// and the estimate, not this frame's outcome (a cadence repeat is NoEstimate and must not flap the store). See MotionCutVetoWanted.
		vectorEngine.SyncSceneDemand(this, !pipelineSlots.OriginalPathway() && VpMotion::MotionCutVetoWanted(vectorDemand,
			dejudder != nullptr && DejudderPolicy::CanEngageOrAcquiring(dejudderReason, pulldownAcquiring),
			lowLatencyQueueActive.load(std::memory_order_acquire), queueAheadCapacity.load(std::memory_order_acquire),
			activeLatencyMode));
		// GF-P4 S4: the settled-off branch (de-judder off, 60p / video rate, smooth motion, low latency, native RGB, Original): no estimate
		// runs, so the matcher builds no pyramid of its own. Its row (synced only in RunDejudderEstimate) is released here, never left
		// engaged. A transient NoEstimate (cadence repeat, the same frame) keeps the row as the last estimate set it.
		VpMotion::SyncPolicyMotionWarpRelease(outcome, [&](const FallbackCatalog::Decision& d) { SyncFallback(d); });
		if (outcome == VpMotion::DecisionOutcome::ReleaseBranch && dejudder)
		{
			const bool preserveCacheForRepeatReuse =
				vpvSettings.repeatRenderReuse &&
				!pipelineSlots.OriginalPathway() &&
				pipelineSlots.Runs(PipelineSlots::Id::OutputPresentation);
			Vpv::Dejudder::ReleaseIdleConsumers(this, d3d11 ? d3d11->gpu : nullptr, dejudderExtras, frameInterpolator,
				dejudderNextTextures, dejudderRgbScratch, dejudderAheadTextures, dejudderAhead,
				preserveCacheForRepeatReuse);
			vectorEstimate.motionLifecycle.OnConsumersIdled(this);   // Vector Engine Phase 1: atomic VramUsers + active_ demotion
			// Owner decision (2026-12-08) + Bug hunt 3 F4: keep the idle hiccup-repair matcher loaded so
			// mid-playback teardown/recreate never causes stutter; ReleaseIdleConsumers already freed heavy
			// consumer buffers (~160 MB interpolator/caches) and VectorEngine::UpdateLaneAhead sheds optional
			// ahead rings under VramGovernor pressure. Only MotionEngineIdle::Keeper's emergency valve (>=95%
			// DXGI budget or real allocation failure, DejudderPolicyRunner.h) unloads the idle matcher.
			SyncFallback(FallbackCatalog::Released("product.interpolator"));
			dejudderNextUploadedSequence = 0;
			dejudderNextUpload.Clear();
			dejudderAheadUpload.Clear();
			dejudderAheadPayload.reset();
			dejudderAheadPayloadSequence = 0;
		}
		if (outcome != VpMotion::DecisionOutcome::PairCheck)
		{
			if (vectorDemand.mode == VectorDemand::Mode::Forward && vectorDemand.estimate && !cadenceRepeat &&
			    vectorEngine.motionProducer && vectorEngine.motionProducer->Running() && sourceSequence > 0)
			{
				vectorEngine.PruneBehindRender(sourceSequence);
			}
			return;
		}
	}
	// MotionValidity step 1 D: (A, B) only as adjacent frames of the current epoch
	// (the dequeue already drops B after a gap, a repeat, a film update or a
	// different state).
	// Gap fill: the pair the render loop offered across a short loss (a dropped queued frame
	// leaves a sequence hole), in the current epoch.
	const bool fillPair = vpFillNextSequence != 0 && vpFillNextSequence == nextSourceSequence &&
		nextSourceSequence > sourceSequence &&
		nextSourceSequence - sourceSequence <= static_cast<uint64_t>((std::max)(vpFillMaxSpan, 1)) &&
		motionValidity.Current(motionValidity.EpochOfLastKept()) &&
		motionValidity.SpanStatus(sourceSequence, nextSourceSequence, true) !=
			::MotionValidity::State::SpanState::Invalid;   // W1-C2a MUST 1 / C2a-F 1: no FULL / settings[motion] across
	if (!fillPair && !motionValidity.PairServes(sourceSequence, nextSourceSequence, motionValidity.EpochOfLastKept(),
		motionValidity.Epoch()))   // W1-C2a A1 / S2
		return;
	// Stage B: a frame no refresh shows (a source faster than the display) needs no
	// pair (the producer still computes its pairs ahead).
	if (vpTimelineActive && vpSkipOutput)
		return;
	// B's layout, for C (estimate ahead) to match.
	dejudderLayout.valid = true;
	dejudderLayout.width = width;
	dejudderLayout.height = height;
	dejudderLayout.chromaHeight = chromaHeight;
	dejudderLayout.rowBytes = rowBytes;
	dejudderLayout.pixelBytes = Vpv::Capture::BytesOf(*next);
	dejudderLayout.raw = Vpv::Capture::IsRaw(*next);
	dejudderLayout.rawEncoding = Vpv::Capture::IsRaw(*next) ? Vpv::Capture::RawEncodingOf(*next) : VideoFrameEncoding::UNKNOWN;
	dejudderLayout.dvTunnelRaw = Vpv::Capture::DvTunnelRawOf(*next);
	dejudderLayout.rgb = dejudderRgbLuma != nullptr;
	dejudderLayout.bt2020 = dejudderRgbBt2020;
	dejudderLayout.lossless422 = lossless422;
	dejudderLayout.fullRange = (dejudderRgbLuma != nullptr && dejudderLayout.raw)
		? GpuRgbUnpack::Repr(dejudderLayout.rawEncoding, EffectiveDrawRgbRange()).full
		: (contract.sampleRange == VideoFrameSampleRange::FULL);
	dejudderLayout.contract = contract;
	Vpv::Capture::SourcePlanes::NoteHostLayout(
		this,
		width,
		height,
		contract.colorDepth > 0 ? contract.colorDepth : (dejudderLayout.dvTunnelRaw ? 12 : 10),
		contract.bitShift,
		dejudderLayout.bt2020 || dejudderLayout.dvTunnelRaw,
		!dejudderLayout.bt2020 && !dejudderLayout.dvTunnelRaw && dejudderRgbBt601);
	// Owner 2026-10-13 (estimate ahead): this pair (A, B) was estimated in
	// the last frame's extras, with B the same frame: the field, the trust,
	// A's mask and the grain are ready, and B's planes are the ahead ones.
	// E12 (B3-Z Z2): a hit only for an entry made in the current epoch, stamped with the entry's own epoch.
	// CFA-3B: a pair the post-present slot made (P3 once per queued pair): only the ESTIMATE is skipped below; B is uploaded for the render as for any
	// pair (synthesis and the occlusion fill read those textures). Peek first so a held/upload-failed draw never discards the ring entry or bumps
	// m_renderSaved; render-side dejudderAhead still owns entries not made by the slot.
	const bool laneAheadPending = vectorEngine.HasLaneAheadAtRender(sourceSequence, nextSourceSequence);
	if (laneAheadPending && MotionEstimateHeld())
	{
		VpvImpl::LogDejudderAhead(*this);
		return;
	}
	const bool haveAheadUpload = dejudderAhead.Consume(sourceSequence, nextSourceSequence, motionValidity.Epoch());
	if (haveAheadUpload)
	{
		std::swap(dejudderNextTextures[0], dejudderAheadTextures[0]);
		std::swap(dejudderNextTextures[1], dejudderAheadTextures[1]);
		std::swap(dejudderNextUpload, dejudderAheadUpload);   // efficiency_fixes: the records follow
		dejudderNextUploadedSequence = nextSourceSequence;
		// Re-offer the swapped ahead texture (exact same pl_tex pointer as @estimate_ahead:0 on frame N-1)
		// into frame N's SourcePlanes + slotSets so post-present @lane:11 reuses it as a zero-work P13 view
		// instead of falling through to a duplicate Case (ii) SourceRing GPU unpack.
		if (!dejudderLayout.rgb && !dejudderLayout.dvTunnelRaw && dejudderNextTextures[0])
		{
			vectorEngine.OfferMatcherPlanes(
				nextSourceSequence, dejudderNextTextures[0], dejudderNextTextures[1],
				dejudderLayout.fullRange, true);
		}
	}
	if (!laneAheadPending && haveAheadUpload)
	{
		dejudderEstimatedSequence = sourceSequence;
		dejudderEstimatedEpoch = dejudderAhead.ConsumedEpoch();
		dejudderAhead.NoteEpoch(dejudderEstimatedEpoch);   // E12: the next entry is made in this field's epoch
		vectorEstimate.dejudderEstimatedNextSequence = nextSourceSequence;   // T-AR3-N1: the P3 view's pair gate
		vectorEstimate.dejudderEstimatedPeriods = 1;   // estimated ahead: an adjacent pair
		VpvImpl::LogDejudderAhead(*this);
		return;
	}
	VpvImpl::LogDejudderAhead(*this);
	// Fix soak-shader: the motion engine's first estimate waits (visibly, within a hold budget) until the preparation worker has
	// compiled its shaders into the shared cache; the vectors' users fall back until a fresh pair, as at any other gap.
	if (MotionEstimateHeld())   // VPV-HOOK
		return;
	// B: the same plane layout as A's upload above (reuse dejudderAheadTextures when already uploaded for this pair).
	if (!haveAheadUpload)
	{
		dejudderNextUploadedSequence = 0;
		if (!VpvImpl::UploadDejudderPlanes(*this, next, dejudderNextTextures, &dejudderNextUpload, nextSourceSequence))
		{
			vectorEstimate.motionLifecycle.NoteAllocationFailure(static_cast<double>(GetTickCount64()) / 1000.0);   // Bug hunt 3 F4
			if (++dejudderFailures == 1 || dejudderFailures % 2400 == 0)
				DebugLog::Log("De-judder: uploading the next frame failed; off for this frame (%llu failures)",
					dejudderFailures);
			return;
		}
		dejudderNextUploadedSequence = nextSourceSequence;
	}
	(void)flipped;   // A and B share the orientation; the warp keeps it.
	Dejudder::Planes a, b;
	a.luma = dejudderRgbLuma ? dejudderRgbLuma : textures[0];
	a.chroma = dejudderRgbLuma ? nullptr : textures[1];
	a.chromaShiftX = 1;
	a.chromaShiftY = lossless422 ? 0 : 1;
	a.fullRange = dejudderLayout.fullRange;   // delta 5, D5-3
	b = a;
	b.luma = dejudderNextTextures[0];
	b.chroma = dejudderRgbLuma ? nullptr : dejudderNextTextures[1];
	int laneAheadSlot = -1;
	const uint64_t estimateEpoch = motionValidity.Epoch();
	// P0-2: the P3 post-present slot estimates from luma-only P13 views (a.chroma = b.chroma = nullptr),
	// leaving chroma warp formats unset on MotionWarp. Only skip render-time RunDejudderEstimate when
	// extras do not run or Stage 6d rendered-warp caching is actually eligible for this frame.
	const bool nlsInChain = (vpNlsHook != nullptr) ||
		nlsDecision.mode == NlsMappingMode::ACTIVE ||
		nlsDecision.mode == NlsMappingMode::SAFE_FIT;
	const bool renderedWarpEligible = !dejudderPolicy.dejudderExtrasAllowed ||
		(vpvSettings.dejudderWarpRendered && !dejudderPolicy.interpolating && (!nlsInChain || KnownNlsMapping().valid));
	const bool consumedLaneAhead = renderedWarpEligible && vectorEngine.ConsumeLaneAheadAtRender(
		sourceSequence, nextSourceSequence, estimateEpoch, &laneAheadSlot);
	if (consumedLaneAhead)
	{
		if (analysisEstimate)
			++vectorEngine.WorkCounters().analysisEstimates;
		dejudderEstimatedSequence = sourceSequence;
		dejudderEstimatedEpoch = estimateEpoch;
		dejudderAhead.NoteEpoch(estimateEpoch);
		vectorEstimate.dejudderEstimatedNextSequence = nextSourceSequence;
		vectorEstimate.dejudderEstimatedPeriods = 1;   // adjacent pairs only
		return;
	}
	else if (laneAheadPending && !renderedWarpEligible)
	{
		vectorEngine.DiscardLaneAheadAtRender(VpMotion::LaneAhead::DiscardCause::PictureChanged);
	}
	// P1 Seam 2,3: preserve live pair (N-1, N) in MotionWarp's snapshot slot before RunDejudderEstimate(N, N+1)
	// overwrites fields_[0] with to = N+1, so Frame-N Acquire(kP3AnalysisField, N) still resolves (N-1, N).
	if (dejudder && dejudderLiveFieldFrom != 0 && dejudderLiveFieldFrom < sourceSequence &&
		vectorEstimate.dejudderEstimatedNextSequence == sourceSequence && vectorDemand.served != 0)
	{
		if (dejudder->SnapshotForWarp())
			vectorEngine.NoteSnapshotTaken(dejudderLiveFieldFrom);
	}
	uint64_t usedEstimateEpoch = estimateEpoch;
	if (RunDejudderEstimate(a, b, sourceSequence, nextSourceSequence, false, &usedEstimateEpoch))
	{
		if (VpMotion::CommitEstimateResult(
			motionValidity,
			usedEstimateEpoch,
			analysisEstimate,
			vectorEngine.WorkCounters().analysisEstimates,
			sourceSequence,
			dejudderEstimatedSequence,
			dejudderEstimatedEpoch))
		{
			dejudderAhead.NoteEpoch(usedEstimateEpoch);   // E12: an entry made ahead of this field keeps its epoch
			vectorEstimate.dejudderEstimatedNextSequence = nextSourceSequence;   // T-AR3-N1 (a gap pair: B != A + 1)
			// Bug hunt 3 F10: a gap pair's field spans the missed periods too.
			vectorEstimate.dejudderEstimatedPeriods = InterpolationTimeline::FieldPeriods(fillPair && vpFillGapFrames > 0, vpFillGapFrames);
		}
	}
}

// Interpolation: the decision when it changes (at most one line per 5 s), with the
// measured rates it came from (VpMotion::LogInterpolationDecisionFor: the old statements).
void VpvHostAccess::ImplFn::LogInterpolationDecision(
	VpvHostAccess::ImplState& self,
	const InterpolationPolicy::Input& in)
{
	DejudderLogHost host;
	VpMotion::LogInterpolationDecisionFor(
		self.vpvSettings, self.dejudderPolicy, self.dejudderExtras.interpolatedPresents, in, host);
}

void VpvHostAccess::ImplFn::LogDejudderAhead(VpvHostAccess::ImplState& self)
{
	if (!self.vpvSettings.dejudderEstimateAhead)
		return;
	const ULONGLONG now = GetTickCount64();
	if (self.dejudderPolicy.dejudderAheadLogTick != 0 && now - self.dejudderPolicy.dejudderAheadLogTick < 5000)
		return;
	self.dejudderPolicy.dejudderAheadLogTick = now;
	using Reason = ::Dejudder::AheadSchedule::Reason;
	DebugLog::Log("De-judder estimate ahead: %llu frames ahead, %llu before the frame (%llu estimated ahead for a "
		"pair that did not come, %llu of them from an older epoch); not ahead: no frame after next %llu, source "
		"warp %llu, other %llu; last: %s",
		self.dejudderAhead.Hits(), self.dejudderAhead.Sequential(), self.dejudderAhead.Misses(), self.dejudderAhead.EpochMisses(),
		self.dejudderAhead.Count(Reason::NoAfter), self.dejudderAhead.Count(Reason::SourceWarp),
		self.dejudderAhead.Count(Reason::AfterNotNew) + self.dejudderAhead.Count(Reason::NotEstimated) +
			self.dejudderAhead.Count(Reason::Layout) + self.dejudderAhead.Count(Reason::SnapshotFailed) +
			self.dejudderAhead.Count(Reason::UploadFailed) + self.dejudderAhead.Count(Reason::EstimateFailed) +
			self.dejudderAhead.Count(Reason::NoNext) + self.dejudderAhead.Count(Reason::NotActive),
		::Dejudder::AheadSchedule::Name(self.dejudderAhead.LastReason()));
}

void VpvHostAccess::ImplState::DejudderHold(const char* why)
{
	// Report-a-problem: one repeated-stage frame row per hold and a decision when the
	// reason changes; the hold lines (VP diagnostics adapter).
	VpDiagnostics::RecordDejudderHold({ why, diagExtrasCounter, diagExtrasSequence, RenderAheadActive(),
		renderAheadPresenter.displayRate.openLoop, diagRendererGeneration, dejudderExtras.dejudderExtraStats.holds }, diagLastHoldCode);
	++dejudderExtras.dejudderExtraStats.holds;
	dejudderExtras.dejudderExtraStats.lastHold = why;
	dejudderHoldLog.OnHold(why, dejudderExtras.dejudderExtraStats.holds);
	// Render-ahead: every hold also shows on the "Render-ahead:" line with the gate's level.
	if (RenderAheadActive())
		Vpv::Dejudder::LogRenderAhead(dejudderExtras, dejudderPolicy, renderAheadPresenter, vpvSettings.dejudderGate,
			true, renderAheadTimersReady, dejudderExtras.dejudderExtraStats.cadenceRatio, renderAheadPresenter.gate.Level(), why);
}

// The last hold lines at teardown, so the last holds are never lost.
void VpvHostAccess::ImplState::FlushDejudderHolds()
{
	dejudderHoldLog.Flush(dejudderExtras.dejudderExtraStats.holds);
}
