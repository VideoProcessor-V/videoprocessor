// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostSubsystemBridges.cpp — ImplState Subsystem Forwarding Bridges
// =========================================================================
// Purpose:
//   Hosts ImplState forwarding bridges for frame-analysis preparation, LED /
//   ambient intent, repair-stack idle release, Wave B Fast Objects & Temporal
//   Detail connections, render-ahead / repeat-reuse, motion / de-judder /
//   sigma-delta forwarding, hooks / LUT / NLS / shader status publishing,
//   motion-producer planning, and de-judder extras presentation, plus the
//   CaptureImpl .inl body (VectorEngineEstimate, EngineKeeper, and
//   DejudderPolicyRunner now compile as standalone Host.cpp TUs).
//
// Thread-Affinity Contract:
//   - Primarily Render thread (renderMutex held); ResetLowLatencyState and
//     InvalidateOutputDepthCache may also be called from DisplayChange /
//     QueueFlush / Settings paths under their documented internal locks.
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <VP-V/core/RunningPathway.h>
#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/host/VpvPreparedAnalysisOwner.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_compensation/NeutralIdleRepaint.h>

#include <libplacebo/shaders/custom.h>
#include <cctype>
#include <cmath>
#include <thread>

namespace
{
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ClearSceneSeamDemand;
	using VpvHostInternal::IsNativeRgbUpload;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;

	bool HasPipelineSlotOffToken(const std::string& list, const char* slotName)
	{
		if (list.empty() || slotName == nullptr || *slotName == '\0')
			return false;
		const size_t wantLen = std::strlen(slotName);
		size_t i = 0;
		while (i < list.size())
		{
			while (i < list.size() && (list[i] == ',' || list[i] == ' ' || list[i] == ';' || list[i] == '\t'))
				++i;
			const size_t start = i;
			while (i < list.size() && list[i] != ',' && list[i] != ' ' && list[i] != ';' && list[i] != '\t')
				++i;
			if (i - start == wantLen)
			{
				bool match = true;
				for (size_t k = 0; k < wantLen; ++k)
				{
					if (std::tolower(static_cast<unsigned char>(list[start + k])) !=
					    std::tolower(static_cast<unsigned char>(slotName[k])))
					{
						match = false;
						break;
					}
				}
				if (match)
					return true;
			}
		}
		return false;
	}
}

void VpvDrainEarlyUploadWorker(const VpvHostAccess::ImplState* target) noexcept;

namespace
{
	using HostAnalysisCacheRegistry = VpvAnalysisCacheRegistry<
		VpvHostAccess::ImplState,
		void>;

	HostAnalysisCacheRegistry& AnalysisCacheRegistry()
	{
		static HostAnalysisCacheRegistry reg;
		return reg;
	}
}

void VpvSyncEarlyUploadVram(VpvHostAccess::ImplState& s) noexcept
{
	const bool active = !s.pipelineSlots.OriginalPathway() && s.EarlyActive() && s.earlyUpload != nullptr;
	if (active)
		s.earlyUpload->SyncVramDeclaration(&s, true);
	else
		EarlyUpload::ReleaseVramDeclaration(&s);
}

void VpvCloseEarlyUploadVram(VpvHostAccess::ImplState& s) noexcept
{
	VpvDrainEarlyUploadWorker(&s);
	EarlyUpload::ReleaseVramDeclaration(&s);
}

void VpvTrackAnalysisCache(
	const std::shared_ptr<VpvHostAccess::ImplState>& host,
	const std::shared_ptr<const void>& cache,
	uint8_t nominalRange) noexcept
{
	AnalysisCacheRegistry().Track(host, cache, nominalRange);
}

void VpvClearAnalysisCaches(const VpvHostAccess::ImplState* host) noexcept
{
	AnalysisCacheRegistry().ClearForHost(host);
}

// ImplState member bodies owned by this subsystem-bridges TU
#include <VP-V/modules/input/capture/CaptureImpl.inl>

VpvPreparedAnalysisFrame VpvHostAccess::ImplState::PrepareFrameAnalysis(
	const VideoFrame& frame,
	const VideoState& state,
	const std::shared_ptr<const ConvertedPayload>& converted,
	const std::shared_ptr<LibplaceboVideoRenderer::QueuedFrame::AnalysisPayload>& cache,
	AnalysisSourceProfile profile,
	uint64_t generation,
	bool rendererUsesNative,
	bool converted422,
	const char** failureReason,
	AnalysisLumaRange sourceRangeOverride)
{
	if (!cache || !state.displayMode)
		return {};
	std::shared_ptr<const void> nativeOwner;
	{
		std::lock_guard<std::mutex> guard(cache->mutex);
		if (!cache->nativeOwner && frame.GetData())
		{
			auto owner = std::shared_ptr<VideoFrame>(new VideoFrame(frame),
				[](VideoFrame* p) {
					p->SourceBufferRelease();
					delete p;
				});
			owner->SourceBufferAddRef();
			cache->nativeOwner = owner;
		}
		nativeOwner = cache->nativeOwner;
	}
	VpvAnalysisFrameInput input;
	input.nativeData = reinterpret_cast<const uint8_t*>(frame.GetData());
	input.nativeBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(state));
	input.nativeRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(state));
	input.nativeOwner = nativeOwner;
	input.width = static_cast<int>(state.displayMode->FrameWidth());
	input.height = static_cast<int>(state.displayMode->FrameHeight());
	input.encoding = state.videoFrameEncoding;
	input.colorspace = state.colorspace;
	input.transferKey = static_cast<uint32_t>(state.eotf);
	input.sourceGeneration = generation;
	input.profile = profile;
	input.rendererUsesNative = rendererUsesNative;
	input.converted422 = converted422;
	input.dolbyVisionTunnel = state.dolbyVisionTunnel;
	input.tunnelSdrRgbRange = state.tunnelSdrRgbRange;
	input.vpLimitedDomain = VpFrameAnalysis::Host::LimitedDomain();
	input.sourceRangeOverride = sourceRangeOverride;
	const bool hasNonPlanarEarlyConverted = converted && !Vpv::Capture::IsNativePlanarEarly(*converted);
	if (hasNonPlanarEarlyConverted)
	{
		input.convertedData = converted->pixels.data();
		input.convertedBytes = converted->pixels.size();
		input.convertedOwner = converted;
		input.convertedContract = converted->contract;
		input.dolby = converted->dolby;
		if (Vpv::Capture::DvTunnelRawOf(*converted))
		{
			input.dolbyTunnelPackedAlignment =
				Vpv::Capture::DvTunnelHighAlignedOf(*converted) ? 1u : 2u;
		}
	}
	uint8_t queuedNominalRange = FileFrameTiming::kNominalRangeUnknown;
	std::shared_ptr<ImplState> cacheOwner;
	if (!AnalysisCacheRegistry().Lookup(cache, cacheOwner, queuedNominalRange))
		queuedNominalRange = FileFrameTiming::kNominalRangeUnknown;
	using ActiveImplCandidate = VpvPreparedAnalysisOwnerCandidate;
	std::vector<ActiveImplCandidate> candidates;
	size_t matchedIdx = ~size_t(0);
	std::vector<std::shared_ptr<ImplState>> implSnapshot;
	{
		std::lock_guard<std::mutex> storeLock(VpvHostStore::StoreMutex());
		implSnapshot.reserve(VpvHostStore::ImplMap().size());
		for (const auto& kv : VpvHostStore::ImplMap())
		{
			if (kv.second)
				implSnapshot.push_back(kv.second);
		}
	}
	candidates.reserve(implSnapshot.size());
	for (const auto& impl : implSnapshot)
	{
		ActiveImplCandidate c;
		{
			std::lock_guard<std::mutex> pubLock(impl->publishedVpvMutex);
			c.havePublished = impl->publishedVpvAvailable;
			if (c.havePublished)
			{
				c.originalPathway = impl->publishedOriginalPathway;
				c.sourceRange = impl->publishedVpvSettings.sourceRange;
			}
		}
		c.drawNominalRange = impl->publishedDrawFileNominalRange.load(std::memory_order_acquire);
		c.currentGen = impl->publishedFrameGeneration.load(std::memory_order_acquire);
		c.currentFormatKey = impl->publishedFormatKey.load(std::memory_order_acquire);
		if (cacheOwner && impl == cacheOwner)
			matchedIdx = candidates.size();
		candidates.push_back(std::move(c));
	}
	if (matchedIdx == ~size_t(0))
		queuedNominalRange = FileFrameTiming::kNominalRangeUnknown;
	const uint64_t stateFormatKey =
		(matchedIdx < candidates.size() || candidates.size() == 1) ? 0u : AlphaSourceFormatKey(state);
	const ActiveImplCandidate* matched = VpvResolvePreparedAnalysisOwner(
		candidates, matchedIdx, generation, stateFormatKey);
	const bool isOriginalPath = (matched && matched->havePublished)
		? matched->originalPathway
		: (!input.vpLimitedDomain && Vpv::RunningPathway::Original());
	if (!state.dolbyVisionTunnel)
	{
		const auto* rawExt = hasNonPlanarEarlyConverted ? Vpv::Capture::RawOf(*converted) : nullptr;
		input.sourceSampleRangeOverride = VpvResolveNonDvSampleRangeOverride(
			isOriginalPath,
			matched ? matched->sourceRange : std::string(),
			queuedNominalRange,
			matched ? matched->drawNominalRange : FileFrameTiming::kNominalRangeUnknown,
			rawExt != nullptr,
			rawExt != nullptr && rawExt->dvTunnelRaw,
			rawExt != nullptr && rawExt->rawFullRange,
			converted != nullptr && converted->pixels.empty(),
			converted != nullptr ? converted->contract.sampleRange : VideoFrameSampleRange::UNKNOWN);
	}
	VpvPreparedAnalysisFrame prepared = VpvPrepareAnalysisFrame(input, failureReason);
	// A6 (4K motion feed): attach the shared luma plane once per prepared frame on the VP-V pathway so every reader
	// shares one unpack instead of decoding privately.
	if (!isOriginalPath && prepared.source.IsValid())
		VpFrameAnalysis::Host::AttachIfEnabled(prepared.source);
	return prepared;
}

// ---- 2b. LED / ambient intent forwarding --------------------------------

void VpvHostAccess::ImplState::ConfigureIntentInterpreter()
{
	if (pipelineSlots.OriginalPathway())
		return;
	ConfigureIntentMotion();
	ConfigureIntentAmbient();
}

void VpvHostAccess::ImplState::ConfigureIntentAmbient()
{
	Vpv::LedIntent::ConfigureAmbient(
		vpv.led.intent,
		vpvSettings);
}

double VpvHostAccess::ImplState::IntentTargetBlackNits(uint64_t sourceSequence)
{
	return Vpv::LedIntent::TargetBlackNits(
		vpv.led.intent,
		vpv.motion.intent,
		sdrBlackNits,
		sourceSequence);
}

void VpvHostAccess::ImplState::EvaluateIntentBlackDisplay(
	const SceneDescriptor& scene,
	const DisplayProfile& display)
{
	Vpv::LedIntent::EvaluateBlackDisplay(
		vpv.led.intent,
		vpv.motion.intent,
		vpvSettings,
		sdrBlackNits,
		dynamicDrive,
		scene,
		display);
}

// ---- 2b'. P6-IDLE: the repair stack's idle texture release ---------------
// Called once per picture at the end of PlanEntrance, after the run flags are decided. A module is "active" while it runs this
// frame, or while its switch is on (its history/hold state must not be dropped under a feature that is on); only after a
// switch-off does the Releaser free the textures (deband auto sits at threshold 0 on clean content while on: still active).
// Release() gives every module the same
// state as after a GPU teardown, so its next run is a first frame (history restart) exactly as after a fresh start.
void VpvHostAccess::ImplState::NoteRepairTextureIdle(pl_gpu gpu)
{
	if (!vpvSettings.efficiencyFixes || !gpu)
		return;
	const double now = std::chrono::duration<double>(SteadyClock::now().time_since_epoch()).count();
	const bool debandOn = vpvSettings.debandVp != "off" && pipelineSlots.Runs(PipelineSlots::Id::RepairDeband);
	if (debanderIdle.Note(debandOn || debandThreshold > 0.0, debander.HoldsTextures(), now))
	{
		debander.Release(gpu);
		DebugLog::Log("VP deband: idle, textures released (%llu so far)", static_cast<unsigned long long>(debanderIdle.Releases()));
	}
	const bool textureRestoreSlotRuns = pipelineSlots.Runs(PipelineSlots::Id::RepairTextureRestore);
	if (detailPulseIdle.Note(detailPulseRuns || (vpvSettings.detailPulseStabilise && textureRestoreSlotRuns), detailPulse.HoldsTextures(), now))
	{
		detailPulse.Release(gpu);
		DebugLog::Log("Detail pulse stabilise: idle, textures released (%llu so far)", static_cast<unsigned long long>(detailPulseIdle.Releases()));
	}
	if (textureRestoreIdle.Note(textureRestoreRuns || (vpvSettings.textureRestore && textureRestoreSlotRuns), textureRestore.HoldsTextures(), now))
	{
		textureRestore.Release(gpu);
		DebugLog::Log("Texture restore: idle, textures released (%llu so far)", static_cast<unsigned long long>(textureRestoreIdle.Releases()));
	}
	const bool tdSlotSwitchedOff =
		HasPipelineSlotOffToken(vpvSettings.pipelineSlotsOff, "repair.temporal_detail") ||
		((vpvSettings.temporalDetail == "on" || pipelineSlots.HasComponent(PipelineSlots::Id::RepairTemporalDetail)) &&
		 !pipelineSlots.Enabled(PipelineSlots::Id::RepairTemporalDetail));
	if ((vpvSettings.temporalDetail == "off" || tdSlotSwitchedOff) && tdHost.HoldsGpuResources())
	{
		tdHost.ReleaseGpu(gpu);
	}
}

// ---- 2b1. Wave B: live Fast Objects / Sports Ball tracker connection ----
// Once per picture at the top of PlanEntrance, BEFORE NoteTemporalDetailHost (so TD receives this frame's
// published fast-object protection mask) and BEFORE the Original gate (so a switch to Original or off releases
// VRAM, worker thread, demand, and fallbacks immediately). When fast_objects == off or Original pathway and
// inactive, returns immediately with 0 COM calls, 0 allocations, 0 VRAM, 0 threads, and 0 GPU dispatches.
void VpvHostAccess::ImplState::NoteFastObjectsHost(
	const pl_frame& renderImage,
	uint64_t sourceSequence,
	double captureRateHz,
	double nominalSourceRateHz,
	const VideoState& /*state*/)
{
	const bool originalPath = pipelineSlots.OriginalPathway() ||
		!pipelineSlots.Runs(PipelineSlots::Id::MotionEstimation);
	if (!fastObjectsHost.Active() && (originalPath || !vpvSettings.fastObjects))
		return;

	FastObjects::FastObjectHostConnection::Frame f;
	f.settings = &vpvSettings;
	f.originalPathway = originalPath;
	f.host = this;
	f.seq = sourceSequence;
	f.nextSeq = dejudderNextSourceSequence;
	f.cropWidth = RampMath::ClampFiniteSpanToInt(renderImage.crop.x0, renderImage.crop.x1, true);
	f.cropHeight = RampMath::ClampFiniteSpanToInt(renderImage.crop.y0, renderImage.crop.y1, true);
	if (renderImage.num_planes > 0 && renderImage.planes[0].texture)
	{
		f.sourceWidth = renderImage.planes[0].texture->params.w;
		f.sourceHeight = renderImage.planes[0].texture->params.h;
	}
	if (renderImage.repr.bits.color_depth >= 8 && renderImage.repr.bits.color_depth <= 16)
		f.sourceBits = renderImage.repr.bits.color_depth;
	else if (renderImage.repr.bits.sample_depth >= 8 && renderImage.repr.bits.sample_depth <= 16)
		f.sourceBits = renderImage.repr.bits.sample_depth;

	LARGE_INTEGER qpcFreq{};
	QueryPerformanceFrequency(&qpcFreq);
	const double invFreq = qpcFreq.QuadPart > 0 ? (1.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;
	const int64_t qpcNow = currentCallbackQpc > 0 ? currentCallbackQpc : 0;
	if (qpcNow > 0 && invFreq > 0.0)
		f.timestampSec = static_cast<double>(qpcNow) * invFreq;

	// Measured inter-frame duration (M4: never invent 1/60s; 0 -> FastObjectTracker abstains visibly).
	double dtSec = 0.0;
	if (std::isfinite(captureRateHz) && captureRateHz > 0.0)
		dtSec = 1.0 / captureRateHz;
	else if (std::isfinite(nominalSourceRateHz) && nominalSourceRateHz > 0.0)
		dtSec = 1.0 / nominalSourceRateHz;
	else if (qpcNow > 0 && fastObjectsPrevQpc > 0 && qpcNow > fastObjectsPrevQpc && invFreq > 0.0 &&
		sourceSequence > fastObjectsPrevSeq && fastObjectsPrevSeq != 0u)
	{
		dtSec = static_cast<double>(qpcNow - fastObjectsPrevQpc) * invFreq /
			static_cast<double>(sourceSequence - fastObjectsPrevSeq);
	}
	f.dtFromPrevSec = (std::isfinite(dtSec) && dtSec > 0.0) ? dtSec : 0.0;

	if (sourceSequence != 0u && sourceSequence != fastObjectsPrevSeq)
	{
		fastObjectsPrevSeq = sourceSequence;
		fastObjectsPrevQpc = qpcNow;
	}

	f.resyncGeneration = motionValidity.Epoch();
	f.pairVectorsValid = (sourceSequence <= 1u) || motionValidity.PairValidAt(sourceSequence - 1u, sourceSequence);
	f.repeatOfPrevious = drawCadenceRepeat;

	ID3D11Device* const dev = (!originalPath && vpvSettings.fastObjects && d3d11) ? d3d11->device : nullptr;
	ID3D11DeviceContext* ctx = nullptr;
	if (dev)
		dev->GetImmediateContext(&ctx);
	f.device = dev;
	f.context = ctx;
	f.plLog = const_cast<void*>(static_cast<const void*>(log));
	f.plGpu = (!originalPath && vpvSettings.fastObjects && d3d11) ? const_cast<void*>(static_cast<const void*>(d3d11->gpu)) : nullptr;
	f.syncFallback = [this](const FallbackCatalog::Decision& d) { SyncFallback(d); };

	fastObjectsHost.OnFrame(f);

	// FO-04: Pre-build TD's shared GPU swept-corridor mask strictly BEFORE frameQuiet.Arm
	// so NoteTemporalDetailHost never dispatches raw D3D11 compute inside the FrameQuiet window.
	const bool tdSlotSwitchedOff =
		HasPipelineSlotOffToken(vpvSettings.pipelineSlotsOff, "repair.temporal_detail") ||
		((vpvSettings.temporalDetail == "on" || pipelineSlots.HasComponent(PipelineSlots::Id::RepairTemporalDetail)) &&
		 !pipelineSlots.Enabled(PipelineSlots::Id::RepairTemporalDetail));
	const bool tdActiveForMask = !originalPath && vpvSettings.temporalDetail != "off" && !tdSlotSwitchedOff;
	if (tdActiveForMask && ctx != nullptr && fastObjectsHost.Active())
	{
		const int maskW = (f.sourceWidth > 0) ? f.sourceWidth : f.cropWidth;
		const int maskH = (f.sourceHeight > 0) ? f.sourceHeight : f.cropHeight;
		if (maskW > 0 && maskH > 0)
		{
			ID3D11ShaderResourceView* foMaskSrv = nullptr;
			(void)fastObjectsHost.BuildTdSweptMaskForFrame(
				ctx, sourceSequence, maskW, maskH, 0.0f, 0.0f, foMaskSrv, nullptr);
		}
	}

	if (ctx)
		ctx->Release();
}

// ---- 2b2. FP4: temporal detail's connection to the renderer (read path only; the picture pass is not connected) ----
// Once per picture at the top of PlanEntrance, BEFORE the Original gate, so a switch to Original or off withdraws the demand. With
// temporal_detail off (the default) or the Original pathway and nothing declared, TdHostConnection::OnFrame returns at its first statement.
void VpvHostAccess::ImplState::NoteTemporalDetailHost(const pl_frame& renderImage, uint64_t sourceSequence)
{
	TdV2::TdHostConnection::Frame f;
	f.settings = &vpvSettings;
	f.originalPathway = pipelineSlots.OriginalPathway();
	f.host = this;
	f.seq = sourceSequence;
	f.repeatOfPrevious = drawCadenceRepeat;
	if (renderImage.num_planes > 0 && renderImage.planes[0].texture)
	{
		f.sourceWidth = renderImage.planes[0].texture->params.w;
		f.sourceHeight = renderImage.planes[0].texture->params.h;
	}
	const int cropW = RampMath::ClampFiniteSpanToInt(renderImage.crop.x0, renderImage.crop.x1, true);
	const int cropH = RampMath::ClampFiniteSpanToInt(renderImage.crop.y0, renderImage.crop.y1, true);
	f.width = (cropW > 0 && cropH > 0) ? cropW : f.sourceWidth;
	f.height = (cropW > 0 && cropH > 0) ? cropH : f.sourceHeight;
	f.cropOriginX = (std::isfinite(renderImage.crop.x0) && std::isfinite(renderImage.crop.x1))
		? (std::min)(renderImage.crop.x0, renderImage.crop.x1) : 0.0f;   // VPV-FALLBACK none: inverted crop normalization
	f.cropOriginY = (std::isfinite(renderImage.crop.y0) && std::isfinite(renderImage.crop.y1))
		? (std::min)(renderImage.crop.y0, renderImage.crop.y1) : 0.0f;   // VPV-FALLBACK none: inverted crop normalization
	const bool rebaseSlotRuns = pipelineSlots.Runs(PipelineSlots::Id::ScalingRebase);
	f.rebaseScaled = rebaseSlotRuns &&
		((rebaseFactor > 0.0 && rebaseFactor < 1.0 - 1e-4) ||
		 (rebaseFactorX > 0.0 && rebaseFactorX < 1.0 - 1e-4));
	f.syncFallback = [this](const FallbackCatalog::Decision& d) { SyncFallback(d); };
	const bool tdSlotSwitchedOff =
		HasPipelineSlotOffToken(vpvSettings.pipelineSlotsOff, "repair.temporal_detail");
	if (f.originalPathway || vpvSettings.temporalDetail == "off" || tdSlotSwitchedOff)
	{
		if (tdSlotSwitchedOff)
			tdHost.Release(d3d11 ? d3d11->gpu : nullptr);
		else
			tdHost.OnFrame(f);
		ReleaseFallback("product.temporal_detail");
		ReleaseFallback("scratch_arena");
		return;
	}
	// Wave B (T-A3 + T-A7) + Stage 4 + AUD-15: enforce LatencyMode & queue-profile low-latency priority + fallback cleanup.
	const int queuedAhead = queueAheadCapacity.load(std::memory_order_acquire);
	VpSkeleton::Admission::LatencyMode effLat = EffectiveLatencyMode();
	if (effLat == VpSkeleton::Admission::LatencyMode::Standard &&
		pipelineSlots.Runs(PipelineSlots::Id::InputQueueTiming) &&
		EffectiveLowLatency())
	{
		effLat = (queuedAhead <= 0)
			? VpSkeleton::Admission::LatencyMode::Competitive
			: VpSkeleton::Admission::LatencyMode::Games;
	}
	TdV2::QueuePriorityInput qpi;
	qpi.tdEnabled = true;
	qpi.latencyMode = effLat;
	qpi.tdGamesMode = vpvSettings.tdGamesMode;
	qpi.queuedAheadFrames = queuedAhead;
	const TdV2::QueuePriorityDecision qp = TdV2::EvaluateQueuePriority(qpi);
	if (!qp.tdProductsAllowed)
	{
		SyncFallback(qp.tdLatencyFallback);
		tdHost.Release(d3d11 ? d3d11->gpu : nullptr);
		ReleaseFallback("scratch_arena");
		return;
	}
	f.picturePassConnected = EntranceSegment::Wired(EntranceSegment::Stage::TemporalDetail);
	f.latencyMode = effLat;
	f.hasLatencyModeOverride = true;
	f.tdGamesMode = vpvSettings.tdGamesMode;
	f.lookaheadFrames = qp.tdBackwardOnly ? 0 : EffectiveTdLookaheadFrames();
	f.backwardOnly = qp.tdBackwardOnly;
	Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand();
	if (demand != nullptr)
	{
		f.windowBoard = demand->WindowBoardOf(this);
		const Vpv::Skeleton::SceneAnswer sa = demand->SceneOf(this, sourceSequence);
		if (sa.known)
			f.sceneCut = sa.cut;
		double periodMs = 0.0, renderMs = 0.0, budgetMs = 0.0;
		bool measured = false;
		if (demand->SlotBudgetSnapshotOf(this, periodMs, renderMs, budgetMs, measured) && measured && periodMs > 0.0)
		{
			double demandSingleMs = 0.0;
			const bool haveDemandSingle = demand->LastFrameRenderMsOf(this, demandSingleMs) && demandSingleMs > 0.0;
			const double singleFrameRenderMs = haveDemandSingle
				? demandSingleMs
				: ((lastRenderMs > 0.0) ? lastRenderMs : renderMs);
			f.renderBudgetExceeded = (singleFrameRenderMs > periodMs);
			f.renderHeadroomAllowsAssist = (budgetMs > 0.0 && !f.renderBudgetExceeded);
		}
	}
	const bool rebaseRuns = rebaseSlotRuns &&
		!temporalRenderer.Active() &&
		!(SteadyClock::now() < rebasePausedUntil) &&
		!rebaseWarmup.Pending();
	f.rebaseFactorX = rebaseRuns ? rebaseFactorX : 1.0;
	f.rebaseFactorY = rebaseRuns ? rebaseFactor : 1.0;
	double planFx = 1.0, planFy = 1.0;
	if (rebaseRuns && f.sourceHeight > 0)
	{
		if (vpvSettings.sourceResolution == "auto")
		{
			const double ar = vpv.sourceAnalysis.sourceMonitor.AutoRatio();
			planFx = (rebaseFactorX > 0.0 && rebaseFactorX < 1.0) ? rebaseFactorX : ((ar > 0.0 && ar < 1.0) ? ar : 1.0);
			planFy = (rebaseFactor > 0.0 && rebaseFactor < 1.0) ? rebaseFactor : ((ar > 0.0 && ar < 1.0) ? ar : 1.0);
		}
		else
		{
			planFy = SourceRebase::Factor(vpvSettings.sourceResolution, f.sourceHeight);
			planFx = SourceRebase::FactorX(vpvSettings.sourceResolution, f.sourceWidth, f.sourceHeight);
		}
	}
	const bool rebaseActive = rebaseRuns &&
		((planFx > 0.0 && planFx < 1.0 - 1.0e-4) || (planFy > 0.0 && planFy < 1.0 - 1.0e-4) || rebaseFade < 1.0);
	f.rebaseActive = rebaseActive;

	FastObjects::FastObjectTrackSet foTracks;
	if (fastObjectsHost.Active())
	{
		f.fastObjectsForSeq = [this](uint64_t seq, FastObjects::FastObjectTrackSet& out) {
			return fastObjectsHost.Active() && fastObjectsHost.TrackSetForFrame(seq, out);
		};
		if (fastObjectsHost.TrackSetForFrame(sourceSequence, foTracks))
		{
			f.fastObjects = &foTracks;
			f.fastObjectMaskD3dTex = (!rebaseActive)
				? fastObjectsHost.TdSweptMaskTextureForFrame(sourceSequence)
				: nullptr;
		}
	}
	tdHost.OnFrame(f);
	if (d3d11 && d3d11->gpu)
	{
		EnsureRebaseDispatch();
		if (rebaseDispatch)
		{
			const bool tdResyncDiscontinuity = resync.Driving() &&
				((resyncDrive.Peek(VpResync::Reader::SourceMonitor) & VpIndicator::Bit(VpIndicator::kFull)) != 0);
			tdHost.ArmRenderContext(
				d3d11->gpu,
				rebaseDispatch,
				renderImage,
				&vectorEngine,
				dejudderSourceHz,
				tdResyncDiscontinuity,
				f.syncFallback,
				rebaseActive);
		}
	}
}

void VpvHostAccess::ImplState::ResetLowLatencyState(bool releaseFallbacks)
{
	lowLatencyScheduler.Reset();
	lastLowLatencyDecision = VpQueueTiming::LowLatency::ScheduleDecision{};
	lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
	lowLatencyDiscontinuityPending.store(false, std::memory_order_release);
	llHasPtsToQpcOffset = false;
	llPtsToQpcOffsetSec = 0.0;
	{
		std::lock_guard<std::mutex> guard(llPaceMutex);
		llPaceAnchor = LowLatencyPaceAnchor{};
	}
	if (ownerRenderer)
		if (RendererState* rs = VpvHostStore::FindRenderer(ownerRenderer))
			rs->m_queueFlight.pendingLowLatencyDrop.store(false, std::memory_order_release);
	{
		std::lock_guard<std::mutex> guard(lowLatencyStatusMutex);
		lowLatencyStatus.clear();
	}
	if (releaseFallbacks)
	{
		ReleaseFallback(VpQueueTiming::LowLatency::kModeFallbackId);
		ReleaseFallback(VpQueueTiming::LowLatency::kSlipFallbackId);
	}
}

void VpvHostAccess::ImplState::SyncGrainSeparationConfig(const RendererSettingsExtension& settings)
{
	const int queueAhead = queueAheadCapacity.load(std::memory_order_acquire);
	const bool lowLatency = EffectiveLowLatency();
	grainSeparationHost.OnSettingsApplied(
		this,
		settings,
		settings.pipelineOriginalPathway,
		queueAhead,
		lowLatency,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });

	// F34 M1 / M2 / M3 / M5: declared need drives vector pair retention (up to 10 behind in the 16-pair ring),
	// kept single-frame D-plane window (kP10dSingleSplitD), grain's own ahead demand (independent of motion/TD),
	// and the early-B pre-offer callback. When Off or Original, restore today's defaults (3 behind, 0 kept D, 0 ahead).
	const GrainLevel::ResolvedWindow declared = Vpv::GrainSeparationHost::Connection::DeclaredWindowNeed(
		settings, settings.pipelineOriginalPathway, queueAhead, lowLatency);
	const bool active = !settings.pipelineOriginalPathway && grainSeparationHost.Active();
	vectorEngine.SetDeclaredPairsKeptBehind(active ? declared.back : MotionAhead::kPairsKeptBehind);
	if (GrainSplit::Gpu::GrainSplitOwnerModule* ownerMod =
		static_cast<GrainSplit::Gpu::GrainSplitOwnerModule*>(
			Vpv::Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
	{
		ownerMod->SetSingleSplitDKeepFrames(this, active ? static_cast<uint8_t>((std::max)(0, declared.back)) : uint8_t(0));
	}
	if (Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand())
	{
		if (active && declared.ahead > 0)
		{
			VpSkeleton::ConsumerDecl c;
			c.id = 0x0325;
			c.name = "grain separation";
			VpSkeleton::AddConsume(c, VpSkeleton::kP10dSingleSplitD, 0);
			VpSkeleton::AddConsume(c, VpSkeleton::kComposedVectors, 0);
			c.aheadDepth = static_cast<uint8_t>((std::min)(declared.ahead, static_cast<int>(VpSkeleton::kAheadCeiling)));
			demand->SetRaisingExternalDemandWithAhead(
				this, &grainSeparationHost, { c }, {}, "grain separation",
				static_cast<uint16_t>(c.aheadDepth), "grain separation");
		}
		else
		{
			demand->ClearExternalDemand(this, &grainSeparationHost);
		}
	}
	if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
	{
		if (active)
		{
			gm->SetPreOfferCallback(this, [this](const pl_frame& rawB, uint64_t bSeq) {
				if (pipelineSlots.OriginalPathway() || !grainSeparationHost.Active())
					return;
				const double rateHz = grainSeparationHost.LastOfferRateHz();
				OfferGrainSeparationFrame(rawB, bSeq, rateHz, false, /*isPreOffer=*/true);
			});
		}
		else
		{
			gm->SetPreOfferCallback(this, nullptr);
		}
	}
}

void VpvHostAccess::ImplState::OfferGrainSeparationFrame(
	const pl_frame& renderImage,
	uint64_t sourceSequence,
	double sourceRateHz,
	bool discontinuity,
	bool isPreOffer)
{
	if (pipelineSlots.OriginalPathway() || !grainSeparationHost.Active())
		return;
	bool confirmedCut = false;
	bool confirmedFade = false;
	// IN-49: query the shared U7 scene verdict (cut + fade) so F34 resets history on fade start (Reset::FadeStart / offer.fading).
	VpSkeleton::SceneRecordReader::SceneVerdict sceneVerdict;
	if (VpSkeleton::SceneRecordReader::AcquireSceneForOwner(this, sourceSequence, sceneVerdict, nullptr))
	{
		confirmedCut = sceneVerdict.cut;
		confirmedFade = sceneVerdict.fade;
	}
	else
	{
		(void)VpSkeleton::SceneRecordReader::CutOfForOwner(this, sourceSequence, confirmedCut);
	}
	// F34 M4 (audit C S6 withdrawn): produce Multi pixel outputs whenever ANY P10 reader runs
	// (VP debander with grain guard + split, Temporal Detail, Texture Restore, or Chroma CFL).
	const bool tdSlotSwitchedOff =
		((vpvSettings.temporalDetail == "on" || pipelineSlots.HasComponent(PipelineSlots::Id::RepairTemporalDetail)) &&
			!pipelineSlots.Enabled(PipelineSlots::Id::RepairTemporalDetail));
	const bool debandSplitRuns =
		pipelineSlots.Runs(PipelineSlots::Id::RepairDeband) &&
		vpvSettings.debandVp != "off" &&
		vpvSettings.debandVpGrainGuard &&
		vpvSettings.debandVpGrainSplit;
	const bool tdRuns = vpvSettings.temporalDetail != "off" && !tdSlotSwitchedOff;
	const bool trRuns = textureRestoreRuns || (vpvSettings.textureRestore && pipelineSlots.Runs(PipelineSlots::Id::RepairTextureRestore));
	const bool chromaCflRuns = pipelineSlots.Runs(PipelineSlots::Id::ScalingChromaUpscale);
	const bool wantPixelOutputs = debandSplitRuns || tdRuns || trRuns || chromaCflRuns;
	const double nowMs = static_cast<double>(GetTickCount64());
	const int queueAhead = queueAheadCapacity.load(std::memory_order_acquire);
	const bool lowLatency = EffectiveLowLatency();
	const int motionEpoch = static_cast<int>(motionValidity.Epoch());
	const bool engineOn = MotionVectorsRun();
	// Owner 2026-12-25 (F34 points 1-3, 5) + Audit C S3: pass live delay budget, exact QueueHold fixed costs
	// (including render-ahead and locked-pulldown cadence lead), display/signal rates, and measured conversion + upload + motion times.
	double delayBudgetMs = 0.0;
	double fixedCostsMsOverride = -1.0;
	double signalHz = 0.0;
	double conversionMs = 0.0;
	if (ownerRenderer)
	{
		if (RendererState* rs = VpvHostStore::FindRenderer(ownerRenderer))
		{
			const RendererState::QueueHold hold = rs->CurrentQueueHold();
			if (hold.active)
			{
				delayBudgetMs = hold.fixedMs + hold.holdMs;
				fixedCostsMsOverride = hold.fixedMs;
				if (hold.transferMs > 0.0)
					signalHz = 1000.0 / hold.transferMs;
			}
		}
		double convCurUs = 0.0, convAvg10sUs = 0.0, convMax10sUs = 0.0;
		if (ownerRenderer->GetConversionPerformance(convCurUs, convAvg10sUs, convMax10sUs))
		{
			const double us = (std::isfinite(convAvg10sUs) && convAvg10sUs > 0.0) ? convAvg10sUs : convCurUs;
			if (std::isfinite(us) && us > 0.0)
				conversionMs = us / 1000.0;
		}
	}
	const double displayHz = TimelineDisplayHz();
	const int swapchainFrames = delaySwapchainFrames.load(std::memory_order_acquire);
	double uploadMs = 0.0;
	if (earlyUpload)
	{
		// Recent EMA of EarlyUpload CPU-copy + signal time (falls back to cumulative mean if EMA unpopulated).
		const EarlyUpload::Stats eu = earlyUpload->GetStats();
		if (std::isfinite(eu.copyCpuMsEma) && eu.copyCpuMsEma > 0.0)
			uploadMs = eu.copyCpuMsEma;
		else if (eu.uploads > 0u && std::isfinite(eu.copyCpuMsTotal) && eu.copyCpuMsTotal > 0.0)
			uploadMs = eu.copyCpuMsTotal / static_cast<double>(eu.uploads);
	}
	double motionMs = 0.0;
	if (const auto prod = std::atomic_load(&vectorEngine.motionProducer))
	{
		// Prefer smoothed pair service EMA (Slice 16 D1), falling back to lastPairMs only before EMA populates.
		const auto ps = prod->GetStats();
		if (std::isfinite(ps.serviceEmaMs) && ps.serviceEmaMs > 0.0)
			motionMs = ps.serviceEmaMs;
		else if (std::isfinite(ps.lastPairMs) && ps.lastPairMs > 0.0)
			motionMs = ps.lastPairMs;
	}

	// Must-Fix #1 + M1/M3/S3/S7: preview the exact settled dynamic window and populate TemporalFrameOffer::neighbours
	// through the real host path (kComposedVectors id 34, kept kP10dSingleSplitD id 39 first, P13/P10 fallback).
	const double sourcePeriodMs = (sourceRateHz > 0.0) ? (1000.0 / sourceRateHz) : 0.0;
	GrainLevel::ResolvedWindow settledWindow;
	bool hasSettledWindow = false;
	if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
	{
		settledWindow = gm->PreviewSettledWindow(
			this, nowMs, sourcePeriodMs, queueAhead, lowLatency,
			delayBudgetMs, displayHz, signalHz, swapchainFrames,
			conversionMs, uploadMs, motionMs, fixedCostsMsOverride,
			pipelineSlots.OriginalPathway());
		hasSettledWindow = (settledWindow.Total() > 0);
	}
	if (hasSettledWindow)
	{
		const GrainLevel::ResolvedWindow declWin = Vpv::GrainSeparationHost::Connection::DeclaredWindowNeed(
			vpvSettings, pipelineSlots.OriginalPathway(), queueAhead, lowLatency);
		vectorEngine.SetDeclaredPairsKeptBehind((std::max)(settledWindow.back, declWin.back));
		if (GrainSplit::Gpu::GrainSplitOwnerModule* ownerMod =
			static_cast<GrainSplit::Gpu::GrainSplitOwnerModule*>(
				Vpv::Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
		{
			ownerMod->SetSingleSplitDKeepFrames(this, static_cast<uint8_t>((std::max)(0, (std::max)(settledWindow.back, declWin.back))));
		}
	}
	std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> hostNeighbours;
	GrainLevel::NeighbourMissCounts neighbourMisses;
	double composingMs = 0.0;
	double neighbourSplitMs = 0.0;
	if (engineOn && wantPixelOutputs && hasSettledWindow && !discontinuity && !confirmedCut && !confirmedFade)
	{
		const pl_tex srcTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;
		const int srcW = srcTex ? srcTex->params.w : 0;
		const int srcH = srcTex ? srcTex->params.h : 0;
		const int srcBits = GrainSplit::LevelGpu::ColorDepthOf(
			renderImage.repr.bits, srcTex ? srcTex->params.format : nullptr);
		const GrainSplit::Gpu::ActiveRect activeRect = GrainSplit::Gpu::ActiveRectFromCrop(
			renderImage.crop.x0, renderImage.crop.y0, renderImage.crop.x1, renderImage.crop.y1, srcW, srcH);
		const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(this, sourceSequence);
		if (fm.Valid() && srcW > 0 && srcH > 0)
		{
			grainSeparationHost.PopulateNeighboursFromHost(
				this,
				fm.memo.get(),
				&vectorEngine,
				[this](uint64_t a, uint64_t b) { return motionValidity.PairValidAt(a, b); },
				sourceSequence,
				srcW,
				srcH,
				renderImage.repr.levels,
				motionEpoch,
				discontinuity || confirmedCut || confirmedFade,
				lowLatency,
				vpvSettings.dejudderConsistencyPx,
				settledWindow,
				hostNeighbours,
				srcBits,
				&neighbourMisses,
				&composingMs,
				&neighbourSplitMs,
				activeRect,
				isPreOffer);
		}
	}

	if (engineOn && !discontinuity && !confirmedCut && !confirmedFade && sourceSequence >= 2u)
	{
		// 1. Primary P2 optical-flow path: native backward (t -> t-1) vectors + per-cell backward trust memo.
		VpMotion::FlowView flowView;
		if (vectorEngine.FlowOf(sourceSequence, flowView) &&
		    flowView.from + 1u == sourceSequence &&
		    flowView.to == sourceSequence &&
		    flowView.rawBackward != nullptr &&
		    flowView.gridW > 0 && flowView.gridH > 0 &&
		    flowView.rawUnitsPerEnginePx > 0.0 &&
		    flowView.enginePxToSource > 0.0 &&
		    flowView.blockSize > 0.0)
		{
			const float trustTolEnginePx = static_cast<float>(
				(std::isfinite(vpvSettings.dejudderConsistencyPx) && vpvSettings.dejudderConsistencyPx > 0.0)
					? vpvSettings.dejudderConsistencyPx
					: 2.0);
			const float* cellTrust = flowView.CellTrustBackward(trustTolEnginePx);
			if (cellTrust != nullptr)
			{
				const size_t cells = static_cast<size_t>(flowView.gridW) * static_cast<size_t>(flowView.gridH);
				const double ey = (flowView.enginePxToSourceY > 0.0)
					? flowView.enginePxToSourceY
					: flowView.enginePxToSource;
				const double toSourceX = flowView.enginePxToSource / flowView.rawUnitsPerEnginePx;
				const double toSourceY = ey / flowView.rawUnitsPerEnginePx;
				const pl_tex srcTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;

				VpComposed::Plane plane;
				plane.seq = sourceSequence;
				plane.dir = VpComposed::Dir::Back;
				plane.k = 1;
				plane.step = (std::max)(1, static_cast<int>(std::lround(flowView.blockSize)));
				plane.srcW = srcTex ? srcTex->params.w : static_cast<int>(std::lround(flowView.engineW * flowView.enginePxToSource));
				plane.srcH = srcTex ? srcTex->params.h : static_cast<int>(std::lround(flowView.engineH * ey));
				plane.w = flowView.gridW;
				plane.h = flowView.gridH;
				plane.dx.resize(cells);
				plane.dy.resize(cells);
				plane.trust.resize(cells);
				plane.unc.assign(cells, 0.0f);
				bool anyTrusted = false;
				for (size_t i = 0; i < cells; ++i)
				{
					plane.dx[i] = static_cast<float>(flowView.rawBackward[i * 2] * toSourceX);
					plane.dy[i] = static_cast<float>(flowView.rawBackward[i * 2 + 1] * toSourceY);
					const float tr = (std::isfinite(cellTrust[i]) && cellTrust[i] > 0.0f) ? cellTrust[i] : 0.0f;
					plane.trust[i] = tr;
					if (tr > 0.0f)
						anyTrusted = true;
				}
				if (anyTrusted)
				{
					grainSeparationHost.OfferFrameWithPlane(
						this,
						sourceSequence,
						sourceRateHz,
						nowMs,
						queueAhead,
						lowLatency,
						discontinuity,
						confirmedCut,
						motionEpoch,
						engineOn,
						true,
						std::move(plane),
						confirmedFade,
						wantPixelOutputs,
						delayBudgetMs,
						displayHz,
						signalHz,
						swapchainFrames,
						uploadMs,
						motionMs,
						fixedCostsMsOverride,
						conversionMs,
						std::move(hostNeighbours),
						hasSettledWindow,
						settledWindow,
						neighbourMisses,
						composingMs,
						neighbourSplitMs,
						isPreOffer);
					return;
				}
			}
		}

		// 2. Fallback P3 verified matcher field (optical_flow: off, non-NVIDIA/WARP, or P2 miss).
		VpMotion::VerifiedField vf;
		if (vectorEngine.FieldOf(sourceSequence, vf) &&
		    vf.pairFrom + 1u == sourceSequence &&
		    vf.pairTo == sourceSequence)
		{
			const int stepPx = vf.blockSize > 0 ? vf.blockSize : 16;
			const float scalePx = (std::isfinite(vf.scaleToSourcePx) && vf.scaleToSourcePx > 0.0f)
				? vf.scaleToSourcePx
				: 1.0f;
			if (vf.bwd != nullptr)
			{
				grainSeparationHost.OfferFrame(
					this,
					renderImage,
					sourceSequence,
					sourceRateHz,
					nowMs,
					queueAhead,
					lowLatency,
					discontinuity,
					confirmedCut,
					motionEpoch,
					engineOn,
					true,
					vf.bwd,
					stepPx,
					scalePx,
					false,
					confirmedFade,
					wantPixelOutputs,
					delayBudgetMs,
					displayHz,
					signalHz,
					swapchainFrames,
					uploadMs,
					motionMs,
					fixedCostsMsOverride,
					conversionMs,
					std::move(hostNeighbours),
					hasSettledWindow,
					settledWindow,
					neighbourMisses,
					composingMs,
					neighbourSplitMs,
					isPreOffer);
				return;
			}
			if (vf.fwd != nullptr)
			{
				grainSeparationHost.OfferFrame(
					this,
					renderImage,
					sourceSequence,
					sourceRateHz,
					nowMs,
					queueAhead,
					lowLatency,
					discontinuity,
					confirmedCut,
					motionEpoch,
					engineOn,
					true,
					vf.fwd,
					stepPx,
					scalePx,
					true,
					confirmedFade,
					wantPixelOutputs,
					delayBudgetMs,
					displayHz,
					signalHz,
					swapchainFrames,
					uploadMs,
					motionMs,
					fixedCostsMsOverride,
					conversionMs,
					std::move(hostNeighbours),
					hasSettledWindow,
					settledWindow,
					neighbourMisses,
					composingMs,
					neighbourSplitMs,
					isPreOffer);
				return;
			}
		}
	}

	grainSeparationHost.OfferFrame(
		this,
		renderImage,
		sourceSequence,
		sourceRateHz,
		nowMs,
		queueAhead,
		lowLatency,
		discontinuity,
		confirmedCut,
		motionEpoch,
		engineOn,
		false,
		nullptr,
		0,
		1.0f,
		false,
		confirmedFade,
		wantPixelOutputs,
		delayBudgetMs,
		displayHz,
		signalHz,
		swapchainFrames,
		uploadMs,
		motionMs,
		fixedCostsMsOverride,
		conversionMs,
		std::move(hostNeighbours),
		hasSettledWindow,
		settledWindow,
		neighbourMisses,
		composingMs,
		neighbourSplitMs,
		isPreOffer);
}

void VpvHostAccess::ImplState::SyncGrainSeparationStatusAndFallbacks()
{
	grainSeparationHost.SyncStatusAndFallbacks(
		this,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });
}

void VpvHostAccess::ImplState::InvalidateOutputDepthCache()
{
	linkDepthQuery.Invalidate();
}

void VpvHostAccess::ImplState::ReleaseOutputDepthState()
{
	linkDepthQuery.Invalidate();
	lastOutputDepthDecision = OutputDepthPolicy::OutputDepthDecision{};
	resolvedOutputBitDepth.store(0, std::memory_order_release);
	ReleaseFallback("output_depth_mismatch");
	ReleaseFallback("output_depth_query");
	{
		std::lock_guard<std::mutex> guard(outputDepthStatusMutex);
		outputDepthStatus.clear();
	}
}

OutputDepthPolicy::OutputDepthDecision VpvHostAccess::ImplState::ResolveAndApplyOutputDepth(
	pl_frame& primaryTarget, pl_frame* secondaryTarget)
{
	if (pipelineSlots.OriginalPathway() || !pipelineSlots.Runs(PipelineSlots::Id::OutputDither))
		return OutputDepthPolicy::OutputDepthDecision{};
	const OutputDepthPolicy::OutputDepthMode mode =
		OutputDepthPolicy::ParseMode(vpvSettings.outputDepth);
	const OutputDepthPolicy::LinkDepthResult linkResult =
		linkDepthQuery.QueryForWindow(videoHwnd);
	const bool isFloatSurface =
		(primaryTarget.num_planes > 0 && primaryTarget.planes[0].texture &&
		 primaryTarget.planes[0].texture->params.format &&
		 primaryTarget.planes[0].texture->params.format->type == PL_FMT_FLOAT) ||
		primaryTarget.repr.bits.sample_depth >= OutputDepthPolicy::kMinFloatSurfaceBits ||
		// PRECISION-OK T-B1-OUTDEPTH: read-only DXGI swapchain format query for HDMI output-depth auto-match (scRGB 16F)
		negotiatedSwapchainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const OutputDepthPolicy::OutputDepthDecision decision = OutputDepthPolicy::Resolve(
		mode, linkResult, primaryTarget.repr.bits.sample_depth, isFloatSurface);
	Vpv::RenderParameters::ApplyResolvedOutputDepth(
		decision.effectiveColorDepth, primaryTarget.repr);
	if (secondaryTarget)
	{
		Vpv::RenderParameters::ApplyResolvedOutputDepth(
			decision.effectiveColorDepth, secondaryTarget->repr);
	}
	lastOutputDepthDecision = decision;
	resolvedOutputBitDepth.store(decision.effectiveColorDepth, std::memory_order_release);
	if (decision.hasMismatchNotice)
		EngageFallback("output_depth_mismatch", decision.mismatchNotice);
	else
		ReleaseFallback("output_depth_mismatch");
	if (decision.hasQueryNotice)
		EngageFallback("output_depth_query", decision.queryNotice);
	else
		ReleaseFallback("output_depth_query");
	{
		std::lock_guard<std::mutex> guard(outputDepthStatusMutex);
		outputDepthStatus = decision.statusLine;
	}
	return decision;
}

// ---- 2c. Presentation, render-ahead & repeat-reuse forwarding -----------

double VpvHostAccess::ImplState::RenderAheadNow()
{
	return Vpv::PresentationHost::RenderAheadNow();
}

void VpvHostAccess::ImplState::RenderAheadBreak()
{
	Vpv::PresentationHost::RenderAheadBreak(renderAheadPresenter);
}

void VpvHostAccess::ImplState::ResetRenderAheadGate(const char* why)
{
	Vpv::PresentationHost::ResetRenderAheadGate(renderAheadPresenter, why);
}

double VpvHostAccess::ImplState::OpenLoopGridVsync(
	double displayHz,
	double now,
	double qpcFrequency)
{
	return Vpv::PresentationHost::OpenLoopGridVsync(
		displayHz,
		now,
		qpcFrequency,
		&DwmCompositionTiming);
}

void VpvHostAccess::ImplState::ResolveRenderAheadTimers()
{
	Vpv::PresentationHost::ResolveRenderAheadTimers(
		renderAheadPresenter,
		renderAheadTimersReady,
		renderTimingContext.p,
		renderAheadExtraTimer,
		renderAheadEstimateTimer,
		dejudderExtras.dejudderExtraStats.ditherLastExternal);
}

int VpvHostAccess::ImplState::UpdateRenderAheadGate(
	double now,
	double sourcePeriod,
	double displayPeriod,
	bool late,
	int maxExtras)
{
	return Vpv::PresentationHost::UpdateRenderAheadGate(
		renderAheadPresenter,
		now,
		sourcePeriod,
		displayPeriod,
		late,
		maxExtras,
		vpvSettings.renderAheadUtilisation,
		vpOwnedSwapchain != nullptr,
		false,   // D11: the sigma-delta no longer searches for itself by choice (dither_vectors own was removed)
		dejudderExtras.dejudderExtraStats.ditherMsOwn,
		dejudderExtras.dejudderExtraStats.ditherMsExternal);
}

UINT VpvHostAccess::ImplState::DejudderExtrasBetween(UINT from, UINT to) const
{
	return Vpv::PresentationHost::DejudderExtrasBetween(dejudderExtras, from, to);
}

void VpvHostAccess::ImplState::AdjustSampleForDejudderExtras(
	AlphaDxgiPresentationSample& sample,
	IDXGISwapChain* native) const
{
	Vpv::PresentationHost::AdjustSampleForDejudderExtras(dejudderExtras, sample, native);
}

double VpvHostAccess::ImplState::RenderAheadChainRatio() const
{
	return Vpv::PresentationHost::RenderAheadChainRatio(
		dejudderSourceHz,
		renderLoadDisplayRefreshHz.load(std::memory_order_acquire));
}

uint64_t VpvHostAccess::ImplState::DisplayLutSignature() const
{
	return Vpv::PresentationHost::DisplayLutSignature(
		calibrationHost.Reload().ObservedBytes(),
		calibrationHost.Reload().ObservedWriteTime(),
		displayLutParsed,
		displayLut != nullptr);
}

OpenLoopDisplayRate::Choice VpvHostAccess::ImplState::SelectDejudderDisplayRate()
{
	Vpv::PresentationHost::DisplayRateHost h{
		RenderAheadActive(),
		vpvSettings.queueTimingFixes,
		dejudderExtras.dejudderHeldNoDisplayRate,
		videoHwnd,
		swapchain,
		presentationTelemetry,
		renderLoadDisplayRefreshHz,
		openLoopCandidatesTick,
		openLoopCadenceTick,
		openLoopDisplayConfigHz,
		openLoopModeIntegerHz,
		openLoopCadence,
		openLoopGridRate,
		openLoopGridRateLogged,
		dejudderDisplayRateLogged,
		&VpvLvrUtil::MonitorDisplayConfigHz,
		&MonitorRefreshHz,
		&DwmCompositionTiming,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); }
	};
	return Vpv::PresentationHost::SelectDejudderDisplayRate(h);
}

void VpvHostAccess::ImplState::UpdateRenderAheadBudget(double captureRateHz)
{
	Vpv::PresentationHost::BudgetHost h{
		vpvSettings.renderAhead,
		vpvSettings.renderAheadQueueCredit,
		renderAheadBudgetVeto,
		renderAheadBudgetCredit,
		renderLoadDisplayRefreshHz,
		earlyUploadQueueTarget,
		presentationTelemetry,
		renderAheadPresenter,
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); },
		[this](const char* id) { ReleaseFallback(id); }
	};
	Vpv::PresentationHost::UpdateRenderAheadBudget(h, captureRateHz);
}

void VpvHostAccess::ImplState::CheckRenderAheadChainDepthLocked()
{
	auto queryLiveChainDepth = [this](RenderAhead::ChainDepth& out) -> bool {
		if (!vpOwnedSwapchain)
			return false;
		DXGI_SWAP_CHAIN_DESC1 desc{};
		if (FAILED(vpOwnedSwapchain->GetDesc1(&desc)) || desc.BufferCount == 0)
			return false;
		UINT latency = bill.appliedPresentationDepth;
		if (d3d11 && d3d11->device)
		{
			CComPtr<IDXGIDevice1> dxgiDevice;
			if (SUCCEEDED(d3d11->device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) && dxgiDevice)
			{
				UINT queriedLatency = 0;
				if (SUCCEEDED(dxgiDevice->GetMaximumFrameLatency(&queriedLatency)) && queriedLatency > 0)
					latency = queriedLatency;
			}
		}
		out.buffers = static_cast<int>(desc.BufferCount);
		out.latency = latency;
		return true;
	};
	const bool renderAheadActive = RenderAheadActive();
	const bool lowLatency = lowLatencyQueueActive.load(std::memory_order_acquire);
	const double ratio = RenderAheadChainRatio();
	// F12: Bill's RecreateSwapchain always builds PresentationConfig::BufferCount(appliedPresentationDepth, blit)
	// and latency appliedPresentationDepth; when the live swapchain already matches that configured depth and differs
	// from wanted, avoid destroying/recreating an identical chain in a flicker loop and report the mismatch visibly.
	if (vpvSettings.renderAhead && vpOwnedSwapchain != nullptr && !swapchainBlit && swapchain != nullptr)
	{
		RenderAhead::ChainDepth liveDepth;
		if (queryLiveChainDepth(liveDepth))
		{
			renderAheadPresenter.chainDepth = liveDepth;
			const RenderAhead::ChainDepth wanted = RenderAhead::ChainDepthFor(renderAheadActive, lowLatency, ratio);
			const int billBuffers = static_cast<int>(
				PresentationConfig::BufferCount(bill.appliedPresentationDepth, swapchainBlit));
			if (!(liveDepth == wanted) &&
				liveDepth.buffers == billBuffers &&
				liveDepth.latency == bill.appliedPresentationDepth)
			{
				renderAheadChainWantedSince = -1.0;
				const std::string why = "swapchain kept configured depth " + std::to_string(liveDepth.buffers) +
					" / latency " + std::to_string(liveDepth.latency) + " (requested " +
					std::to_string(wanted.buffers) + " / " + std::to_string(wanted.latency) +
					"; RecreateSwapchain uses appliedPresentationDepth)";
				EngageFallback("render-ahead", why);
				return;
			}
		}
	}
	Vpv::PresentationHost::ChainDepthHost h{
		vpvSettings.renderAhead,
		renderAheadActive,
		vpOwnedSwapchain != nullptr,
		swapchainBlit,
		swapchain != nullptr,
		lowLatency,
		ratio,
		renderAheadChainWantedSince,
		renderAheadPresenter,
		[this]() {
			return RecreateSwapchain(
				swapchainBlit,
				suppressLimitedNegotiation,
				"render-ahead chain depth");
		},
		[this]() { EnsureAutoLimitedFallback("render-ahead chain depth"); },
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); },
		queryLiveChainDepth
	};
	Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(h);
}

VpRepeatReuse::VpContext VpvHostAccess::ImplState::RepeatReuseContext(
	const pl_frame& image,
	const pl_frame& target)
{
	Vpv::PresentationHost::RepeatReuseHost h{
		interpolating || VpvImpl::VpPhaseDrawn(*this, image),
		dejudderReason == DejudderPolicy::Reason::Active && dejudderExtrasAllowed,
		rebaseFade < 1.0,
		startupHoldBlack || contrastRecoveryWarmupHeld || contrastRecoveryWarmup.Pending(),
		temporalRenderer.Active(),
		smoothMotionEngine || temporalRenderer.Mixing(),
		frameHooks,
		dynamicDrive.MeasurementHookPointer(),
		&dejudderExtras.dejudderCache,
		d3d11 ? d3d11->gpu : nullptr,
		outputEncodingRepair.Get(),
		calibrationHost.Stage().Get(),
		extendedRangeHooks,
		adaptiveDownscale,
		entrance.PostScalingFactorY(),
		entrance.PostScalingFactorX(),
		sourceRebase.Kernel(),
		DisplayLutSignature(),
		std::string(),
		pipelineSlots,
		&outputFinish.RepairLatch(),
		occlusionMaskHook.Get(),
		{},
		0,
		vpv.sourceAnalysis.sourceMonitorSequence != 0,
		entrance.PlannedStageEpoch(image),
		true,
		Vpv::PresentationHost::RepeatReuseFallbacksSignature(fallbacks)
	};
	auto addExtraKnown = [&](const pl_hook* hook, VpRepeatReuse::HookKind kind, uint64_t gen, const char* name)
	{
		if (hook != nullptr && h.extraKnownCount < static_cast<int>(h.extraKnown.size()))
			h.extraKnown[static_cast<size_t>(h.extraKnownCount++)] = { hook, kind, gen, name };
	};
	const uint64_t apLutGen = RepeatRenderReuse::Signature()
		.Add(dvStage.AppearanceLut().DeviceEpoch())
		.Add(dvStage.AppearanceLut().Rebuilds())
		.Add(static_cast<const void*>(dvStage.AppearanceLut().Texture()))
		.Value();
	std::vector<const pl_hook*> apHooks;
	dvStage.AppearanceHook().Collect(false, apHooks);
	for (const pl_hook* apHook : apHooks)
		addExtraKnown(apHook, VpRepeatReuse::HookKind::Generation, apLutGen, "CAM16 appearance");
	std::vector<const pl_hook*> tsHooks;
	sdrToneShape.Collect(false, tsHooks);
	for (const pl_hook* tsHook : tsHooks)
		addExtraKnown(tsHook, VpRepeatReuse::HookKind::Generation, sdrToneShapeTexGen, "SDR tone shape");
	return Vpv::PresentationHost::BuildRepeatReuseContext(h, image, target);
}

// ---- 2d. Motion estimation, de-judder & sigma-delta vector forwarding ---

bool VpvHostAccess::ImplState::MotionVectorsRun() const
{
	return Vpv::MotionHost::MotionVectorsRun(pipelineSlots);
}

bool VpvHostAccess::ImplState::DitherVectorsSupported() const
{
	return Vpv::MotionHost::DitherVectorsSupported(pipelineSlots);
}

bool VpvHostAccess::ImplState::SameGeometry(
	const DejudderRendered::Geometry& a,
	const DejudderRendered::Geometry& b)
{
	return Vpv::MotionHost::SameGeometry(a, b);
}

float VpvHostAccess::ImplState::AdaptiveFallbackFramePeriod() const
{
	return Vpv::MotionHost::AdaptiveFallbackFramePeriod(customHookRefreshHz);
}

Dejudder::Settings VpvHostAccess::ImplState::RenderedWarpSettings(int outputHeight) const
{
	return Vpv::MotionHost::RenderedWarpSettings(*dejudder, outputHeight);
}

double VpvHostAccess::ImplState::SourceRateHz(const VideoState& state) const
{
	const double modeHz = state.displayMode ? state.displayMode->RefreshRateHz() : 0.0;
	return Vpv::MotionHost::SourceRateHz(pulldownFilmHz, modeHz);
}

void VpvHostAccess::ImplState::RequestMotionInvalidate(MotionValidity::Cause cause)
{
	Vpv::MotionHost::RequestMotionInvalidate(motionValidity, frameAnalysis, cause);
}

void VpvHostAccess::ImplState::ApplyResyncLibplaceboFlush(uint64_t sourceSequence)
{
	Vpv::MotionHost::ApplyResyncLibplaceboFlush(
		resync,
		resyncDrive,
		renderer,
		vpvSettings.pipelineOriginalPathway,
		resyncLibplaceboFlushes,
		sourceSequence,
		[this]() { temporalRenderer.Clear(); });
}

VectorDemand::Input VpvHostAccess::ImplState::VectorDemandInput(bool interlaced) const
{
	Vpv::MotionHost::VectorDemandHost h{
		vpvSettings,
		pipelineSlots,
		EffectiveLowLatency(),
		queueAheadCapacity.load(std::memory_order_acquire),
		smoothMotionEngine,
		temporalRenderer.Active(),
		temporalRenderer.Mixing(),
		sigmaDeltaRanLast,
		DitherVectorsSupported(),
		adaptiveGrainMapWanted,
		EntranceOnce(),
		vpv.motion.intent.intentInterpreter && vpv.motion.intent.intentInterpreter->Active(),
		tdHost.WantsVectors(),
		EffectiveLatencyMode()
	};
	return Vpv::MotionHost::BuildVectorDemandInput(h, interlaced);
}

void VpvHostAccess::ImplState::ApplyMotionInvalidate()
{
	Vpv::MotionHost::MotionInvalidateHost h{
		pipelineSlots.OriginalPathway(),
		resync,
		vectorEngine,
		dejudder,
		dejudderAhead,
		dejudderExtras,
		dejudderEstimatedSequence,
		dejudderEstimatedEpoch,
		dejudderLiveFieldFrom,
		motionEngineWarmPending,
		adaptiveDownscale,
		debander,
		detailPulse,
		textureRestore,
		[this]() { vectorEstimate.EndSnapshotLease(pipelineSlots.OriginalPathway()); },
		[this]() { ReleaseDejudder(); },
		[this]() {
			dejudderAheadPayload.reset();
			dejudderAheadPayloadSequence = 0;
			if (!pipelineSlots.OriginalPathway())
			{
				Vpv::MotionHost::ResetCameraBlend(this);
				grainSeparationHost.ForgetHistory(this);
				tdHost.ForgetHistory();
			}
		}
	};
	Vpv::MotionHost::ApplyMotionInvalidate(h);
}

void VpvHostAccess::ImplState::UpdateDejudderEstimate(
	const std::shared_ptr<const ConvertedPayload>& next,
	const std::shared_ptr<const ConvertedPayload>& current,
	const VideoFrameFormatterOutputContract& contract,
	int width,
	int height,
	size_t rowBytes,
	int chromaHeight,
	bool lossless422,
	bool flipped,
	uint64_t sourceSequence,
	bool cadenceRepeat,
	bool nativeRgb,
	bool interlaced,
	double sourceHz,
	uint64_t nextSourceSequence)
{
	RunDejudderPolicy(DejudderEstimateCall{
		next,
		current,
		contract,
		width,
		height,
		rowBytes,
		chromaHeight,
		lossless422,
		flipped,
		sourceSequence,
		cadenceRepeat,
		nativeRgb,
		interlaced,
		sourceHz,
		nextSourceSequence
	});
}

void VpvHostAccess::ImplState::BuildSigmaDeltaVectorsWithoutExtras(
	uint64_t sourceSequence,
	uint64_t nextSourceSequence)
{
	Vpv::MotionHost::DitherVectorsHost h{
		this,
		log,
		d3d11,
		vpvSettings,
		pipelineSlots,
		customHooks,
		vectorDemand,
		vectorEngine,
		motionValidity,
		dejudderExtras,
		dejudder,
		dejudderEstimatedEpoch,
		interpolating,
		vpTimelineActive,
		[this](uint64_t seq) { return DejudderLiveFieldFor(seq); },
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); }
	};
	Vpv::MotionHost::BuildSigmaDeltaVectorsWithoutExtras(h, sourceSequence, nextSourceSequence);
}

// ---- 2e. Renderer hooks, calibration LUT, NLS, shader status & entrance bindings ----

void VpvHostAccess::ImplState::EnsureRebaseDispatch()
{
	Vpv::RendererHost::EnsureRebaseDispatch(rebaseDispatch, log, d3d11);
}

void VpvHostAccess::ImplState::TagSlotHooks(size_t start, PipelineSlots::Id slot)
{
	Vpv::RendererHost::TagSlotHooks(frameHooks, frameSlotHooks, start, slot);
}

void VpvHostAccess::ImplState::EngageFallback(const char* id, const std::string& reason)
{
	Vpv::RendererHost::EngageFallback(fallbacks, id, reason);
}

void VpvHostAccess::ImplState::ReleaseFallback(const char* id)
{
	Vpv::RendererHost::ReleaseFallback(fallbacks, id);
}

void VpvHostAccess::ImplState::SyncFallback(const FallbackCatalog::Decision& decision)
{
	Vpv::RendererHost::SyncFallback(fallbacks, decision);
}

void VpvHostAccess::ImplState::NoteDejudderPairUnpack(bool failed, const std::string& what)
{
	std::lock_guard<std::mutex> guard(dejudderPairFailuresMutex);
	SyncFallback(dejudderPairFailures.Note(failed, what));
}

CustomHookChain::Loader VpvHostAccess::ImplState::GlslHookLoader()
{
	return Vpv::RendererHost::BuildGlslHookLoader(d3d11, &ReadUserShader);
}

void VpvHostAccess::ImplState::MaybeReloadDisplayLut()
{
	if (displayLutParsed && displayLut != nullptr && !displayLutPath.empty() &&
		!calibrationHost.Reload().ObservedAvailable() &&
		(lastNotedDisplayLutPath != displayLutPath ||
		 lastNotedDisplayLutSignature != displayLut->signature))
	{
		calibrationHost.NoteLutFileVersion(
			LibplaceboDisplayLut::ProbeFileVersion(displayLutPath),
			GetTickCount64());
		lastNotedDisplayLutPath = displayLutPath;
		lastNotedDisplayLutSignature = displayLut->signature;
	}
	Vpv::RendererHost::MaybeReloadDisplayLut(
		calibrationHost,
		displayLutPath,
		activeSettings.calibrationLutEnabled,
		[this]() {
			displayLutCache.Clear();
			LoadDisplayLut(activeSettings, true);
			if (!displayLutPath.empty())
			{
				calibrationHost.NoteLutFileVersion(
					LibplaceboDisplayLut::ProbeFileVersion(displayLutPath),
					GetTickCount64());
				lastNotedDisplayLutPath = displayLutPath;
				lastNotedDisplayLutSignature = (displayLutParsed && displayLut != nullptr)
					? displayLut->signature : 0;
			}
			else
			{
				lastNotedDisplayLutPath.clear();
				lastNotedDisplayLutSignature = 0;
			}
		});
}

bool VpvHostAccess::ImplState::PresentCalibrationPattern()
{
	return Vpv::RendererHost::PresentCalibrationPattern(
		calibrationHost,
		d3d11,
		vpOwnedSwapchain,
		swapchain,
		negotiatedSwapchainFormat,
		outputResourcesRetired,
		[this](
			ID3D11Texture2D* b,
			std::vector<uint32_t>& px,
			D3D11_TEXTURE2D_DESC& d,
			std::string& err) {
			return ReadR10Texture(b, px, d, err);
		},
		fallbacks);
}

pl_hook_res VpvHostAccess::ImplState::CapturePreCompPictureHook(void* priv, const pl_hook_params* params)
{
	pl_hook_res none{};
	none.output = PL_HOOK_SIG_NONE;
	if (!priv || !params || !params->gpu || !params->tex || params->stage != PL_HOOK_PRE_OUTPUT)
		return none;
	ImplState* self = static_cast<ImplState*>(priv);
	const pl_tex src = params->tex;
	if (!src->params.blit_src || !src->params.format ||
		!(src->params.format->caps & PL_FMT_CAP_BLITTABLE) ||
		src->params.w <= 0 || src->params.h <= 0)
	{
		static std::atomic<bool> s_loggedUnsupported{ false };
		if (!s_loggedUnsupported.exchange(true, std::memory_order_acq_rel))
			// VPV-FALLBACK none: non-blittable pre-comp texture cannot be copied; idle repaint clears to black with visible log
			DebugLog::Log("Dynamic Drive: pre-compensation picture capture skipped (source texture not blittable: %dx%d, blit_src=%d)",
				src->params.w, src->params.h, src->params.blit_src ? 1 : 0);
		return none;
	}
	if (self->lastPreCompPictureGpu != params->gpu)
	{
		self->lastPreCompPictureTex = nullptr;
		self->lastPreCompPictureGpu = params->gpu;
		self->lastPreCompPictureValid = false;
		self->lastPreCompTargetValid = false;
	}
	pl_tex_params dstParams{};
	dstParams.w = src->params.w;
	dstParams.h = src->params.h;
	dstParams.d = 0;
	dstParams.format = src->params.format;
	dstParams.blit_src = true;
	dstParams.blit_dst = true;
	dstParams.sampleable = true;
	if (!pl_tex_recreate(params->gpu, &self->lastPreCompPictureTex, &dstParams) || !self->lastPreCompPictureTex)
	{
		self->lastPreCompPictureValid = false;
		return none;
	}
	pl_tex_blit_params blit{};
	blit.src = src;
	blit.dst = self->lastPreCompPictureTex;
	blit.src_rc = { 0, 0, 0, src->params.w, src->params.h, 1 };
	blit.dst_rc = { 0, 0, 0, dstParams.w, dstParams.h, 1 };
	blit.sample_mode = PL_TEX_SAMPLE_NEAREST;
	pl_tex_blit(params->gpu, &blit);
	self->lastPreCompPictureValid = true;
	return none;
}

const pl_hook* VpvHostAccess::ImplState::PreCompCaptureHook()
{
	if (!preCompCaptureHook.hook)
	{
		preCompCaptureHook.stages = PL_HOOK_PRE_OUTPUT;
		preCompCaptureHook.input = PL_HOOK_SIG_TEX;
		preCompCaptureHook.priv = this;
		preCompCaptureHook.hook = &ImplState::CapturePreCompPictureHook;
		// "VPPCPTR\0"
		preCompCaptureHook.signature = 0x5650504350545231ull;
	}
	return &preCompCaptureHook;
}

bool VpvHostAccess::ImplState::PresentNeutralIdleFrame()
{
	const std::shared_ptr<LedDrive::LedDriveModule> led = dynamicDrive.Module();
	if (!led || !led->IdleRestoreAwaitingNeutralRedraw())
		return false;
	// Must-Fix #3a (F131): if the last rendered frame was already neutral (gain == 1, boost == 1,
	// no shadow lift * veil), draw nothing, present nothing, and complete the idle restore at once.
	if (led->LastFrameWasNeutral())
	{
		led->NotifyNeutralRedrawShown();
		return false;
	}
	// Must-Fix #3b (F131): refuse to acquire a swapchain frame, clear, or present unless we have a valid
	// cached pre-compensation picture and finite non-empty target crop on this GPU.
	const bool cropValid = lastPreCompTargetValid &&
		std::isfinite(lastPreCompTargetCrop.x0) && std::isfinite(lastPreCompTargetCrop.y0) &&
		std::isfinite(lastPreCompTargetCrop.x1) && std::isfinite(lastPreCompTargetCrop.y1) &&
		std::fabs(lastPreCompTargetCrop.x1 - lastPreCompTargetCrop.x0) > 0.0f &&
		std::fabs(lastPreCompTargetCrop.y1 - lastPreCompTargetCrop.y0) > 0.0f;
	const bool prePaintPossible = !outputResourcesRetired && d3d11 && d3d11->gpu &&
		lastPreCompPictureValid && lastPreCompPictureTex &&
		lastPreCompPictureGpu == d3d11->gpu &&
		lastPreCompPictureTex->params.sampleable &&
		lastPreCompPictureTex->params.format != nullptr &&
		lastPreCompPictureTex->params.w > 0 && lastPreCompPictureTex->params.h > 0 &&
		cropValid;
	if (!prePaintPossible)
	{
		DebugLog::Log("Dynamic Drive: idle restore neutral repaint skipped without clearing (valid=%d, tex=%p, gpuMatch=%d, targetValid=%d, cropValid=%d, retired=%d)",
			lastPreCompPictureValid ? 1 : 0,
			static_cast<const void*>(lastPreCompPictureTex),
			(d3d11 && d3d11->gpu && lastPreCompPictureGpu == d3d11->gpu) ? 1 : 0,
			lastPreCompTargetValid ? 1 : 0,
			cropValid ? 1 : 0,
			outputResourcesRetired ? 1 : 0);
		return false;
	}
	// F131: non-video redraw does not reset the idle timer; show a neutral frame (gain = 1.0) BEFORE raising projector light.
	// Host menu redraw is not connected (only idle-restore neutral repaint calls BeginNonVideoRedraw here).
	(void)led->BeginNonVideoRedraw();
	bool presented = false;
	auto paintNeutralTarget = [this](pl_gpu gpu, pl_tex dstTex, pl_frame& target) -> bool
	{
		const LedDrive::NeutralIdleRepaintResult r = LedDrive::PaintNeutralIdleTarget(
			gpu,
			lastPreCompPictureTex,
			lastPreCompPictureValid,
			lastPreCompPictureGpu,
			lastPreCompTargetCrop,
			lastPreCompTargetRepr,
			lastPreCompTargetValid,
			dstTex,
			target);
		if (!r.paintedPicture)
		{
			DebugLog::Log("Dynamic Drive: idle restore neutral repaint did not paint (%s; cleared=%d, valid=%d, tex=%p, gpuMatch=%d, targetValid=%d, dstRender=%d)",
				r.fallbackReason.c_str(),
				r.clearedBlack ? 1 : 0,
				lastPreCompPictureValid ? 1 : 0,
				static_cast<const void*>(lastPreCompPictureTex),
				(lastPreCompPictureGpu == gpu) ? 1 : 0,
				lastPreCompTargetValid ? 1 : 0,
				(dstTex && dstTex->params.renderable) ? 1 : 0);
		}
		return r.paintedPicture;
	};
	if (vpOwnedSwapchain)
	{
		CComPtr<ID3D11Texture2D> backbuffer;
		if (SUCCEEDED(vpOwnedSwapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) && backbuffer)
		{
			pl_d3d11_wrap_params wrapParams{};
			wrapParams.tex = static_cast<ID3D11Resource*>(backbuffer.p);
			pl_tex targetTexture = pl_d3d11_wrap(d3d11->gpu, &wrapParams);
			if (targetTexture && targetTexture->params.renderable && targetTexture->params.blit_dst)
			{
				pl_swapchain_frame frame{};
				frame.fbo = targetTexture;
				pl_frame target{};
				pl_frame_from_swapchain(&target, &frame);
				const bool painted = paintNeutralTarget(d3d11->gpu, targetTexture, target);
				if (painted)
					pl_gpu_flush(d3d11->gpu);
				pl_tex_destroy(d3d11->gpu, &targetTexture);
				backbuffer.Release();
				if (painted)
					presented = SUCCEEDED(vpOwnedSwapchain->Present(1, 0));
			}
			else if (targetTexture)
			{
				pl_tex_destroy(d3d11->gpu, &targetTexture);
			}
		}
	}
	else if (swapchain)
	{
		pl_swapchain_frame swapchainFrame{};
		if (pl_swapchain_start_frame(swapchain, &swapchainFrame))
		{
			pl_frame target{};
			pl_frame_from_swapchain(&target, &swapchainFrame);
			const bool painted = paintNeutralTarget(d3d11->gpu, swapchainFrame.fbo, target);
			if (pl_swapchain_submit_frame(swapchain) && painted)
			{
				pl_swapchain_swap_buffers(swapchain);
				presented = true;
			}
		}
	}
	if (presented)
		led->NotifyNeutralRedrawShown();
	return presented;
}

bool VpvHostAccess::ImplState::IsSigmaDeltaRule(const ConfiguredShaderRule& rule)
{
	return Vpv::RendererHost::IsSigmaDeltaRule(rule);
}

std::vector<ConfiguredShaderRule> VpvHostAccess::ImplState::TemporalDitherSelection(
	const std::vector<ConfiguredShaderRule>& requested,
	const std::string& mode)
{
	return Vpv::RendererHost::TemporalDitherSelection(requested, mode);
}

NlsMaskMapping::Mapping VpvHostAccess::ImplState::KnownNlsMapping() const
{
	return Vpv::RendererHost::KnownNlsMapping(
		nlsRule,
		bill.FixedNlsParameters(nlsRule),
		nlsDecision.stretchRatio,
		nlsDecision.verticalWarp);
}

void VpvHostAccess::ImplState::SetNlsSampling(const struct pl_hook* hook, bool catmull)
{
	Vpv::RendererHost::SetNlsSampling(hook, catmull);
}

void VpvHostAccess::ImplState::PublishCustomShaderStatus()
{
	Vpv::RendererHost::CustomShaderStatusHost h{
		customHooks,
		lowLatencyQueueActive.load(std::memory_order_acquire),
		vpvSettings,
		adaptiveDownscale,
		adaptiveNoSsimLogged,
		bitrateWeightScale,
		adaptiveStage,
		vpv.sourceAnalysis.sourceMonitor,
		debandLogged,
		debander,
		debanderIdle,
		detailPulseRuns,
		detailPulseLogged,
		detailPulseIdle,
		textureRestoreRuns,
		textureRestoreLogged,
		textureRestoreIdle,
		textureRestore.LastP11EnergyFallback(),
		shaderStatusMutex,
		activeCustomShaders,
		pipelineSlots.OriginalPathway(),
		&detailPulse.LastP11CropNote(),
		&appliedTemporalDither,
		pipelineSlots.Runs(PipelineSlots::Id::RepairDeband)
	};
	Vpv::RendererHost::PublishCustomShaderStatus(h);
	// Hooks that did not load or were disabled at runtime (the chain republishes on every change): shown, never log-only.
	SyncFallback(FallbackCatalog::CustomHooksNotLoaded(customHooks.LoadFailures()));
}

EntranceSegment::Bindings VpvHostAccess::ImplState::EntranceBindings()
{
	return EntranceSegment::Bindings{
		&sourceRebase,
		&debander,
		&detailPulse,
		&textureRestore,
		&pipelineSlots,
		&vpvSettings.pipelineEntranceOnce,
		&rebaseFactor,
		&rebaseFactorX,
		&rebaseFromFactor,
		&rebaseFromFactorX,
		&debandThreshold,
		&vpDebandParams,
		&detailPulseParams,
		&textureRestoreParams,
		&detailPulseRuns,
		&textureRestoreRuns,
		&detailPulseInactive,
		&textureRestoreInactive,
		&detailPulseAheadSequence,
		&tdHost
	};
}

// ---- 2f. Intent motion, SDR lift & motion-producer planning -------------

void VpvHostAccess::ImplState::ConfigureIntentMotion()
{
	Vpv::IntentMotion::Configure(
		vpv.motion.intent,
		vpvSettings,
		contentIntent.get());
}

double VpvHostAccess::ImplState::EaseBlackShare(double measured, bool haveMeasurement)
{
	return Vpv::IntentMotion::EaseBlackShare(
		vpv.motion.intent,
		vpvSettings.intentEaseSeconds,
		measured,
		haveMeasurement);
}

double VpvHostAccess::ImplState::LedDisplayGamma(enum pl_color_transfer transfer)
{
	return Vpv::LedSdrLift::DisplayGamma(transfer);
}

void VpvHostAccess::ImplState::PlanMotionProducer()
{
	VpMotion::VectorEngine::ProducerInputs pin;
	pin.lowLatency = &lowLatencyQueueActive;
	pin.queuedFutureFrames = &queuedFutureFrames;
	pin.opticalFlow = vpvSettings.opticalFlow;
	pin.motionAheadFrames = vpvSettings.motionAheadFrames;
	pin.generalRateFixes = vpvSettings.generalRateFixes;
	pin.sourceHz = dejudderSourceHz;
	pin.gpu = d3d11 ? d3d11->gpu : nullptr;
	pin.dejudderPresent = dejudder != nullptr;
	pin.vectorDemand = vpvSettings.vectorDemand;   // MOA-9
	pin.dejudderEstimating = dejudder &&
		(dejudderReason == DejudderPolicy::Reason::Active ||
		 dejudderReason == DejudderPolicy::Reason::NoNextFrame ||
		 dejudderReason == DejudderPolicy::Reason::NextFrameDiffers);
	pin.dejudderCanEngage = dejudder &&
		DejudderPolicy::CanEngageOrAcquiring(dejudderReason, pulldownAcquiring);
	pin.tdNeedsForwardVectors = tdHost.WantsVectors() && tdHost.AheadDeclared() > 0;
	vectorEngine.PlanProducer(pin);
}


namespace VpvLvrHelpers
{
	bool PresentDejudderExtrasImpl(
		VpvHostAccess::ImplState& i,
		const Vpv::Dejudder::ExtrasFrame& f)
	{
		struct Calls final : Vpv::Dejudder::ExtrasHostCalls
		{
			VpvHostAccess::ImplState& i;
			explicit Calls(VpvHostAccess::ImplState& impl) : i(impl) {}
			void DejudderHold(const char* why) override { i.DejudderHold(why); }
			void UpdateRenderAheadBudget(double captureRateHz) override
			{
				i.UpdateRenderAheadBudget(captureRateHz);
			}
			bool RenderAheadActive() const override { return i.RenderAheadActive(); }
			::Dejudder::Settings RenderedWarpSettings(int outputHeight) const override
			{
				return i.RenderedWarpSettings(outputHeight);
			}
			OpenLoopDisplayRate::Choice SelectDejudderDisplayRate() override
			{
				return i.SelectDejudderDisplayRate();
			}
			void ResolveRenderAheadTimers() override { i.ResolveRenderAheadTimers(); }
			void ResetRenderAheadGate(const char* why) override { i.ResetRenderAheadGate(why); }
			double OpenLoopGridVsync(
				double displayHz,
				double now,
				double qpcFrequency) const override
			{
				return VpvHostAccess::ImplState::OpenLoopGridVsync(displayHz, now, qpcFrequency);
			}
			int UpdateRenderAheadGate(
				double now,
				double sourcePeriod,
				double displayPeriod,
				bool late,
				int maxExtras) override
			{
				return i.UpdateRenderAheadGate(now, sourcePeriod, displayPeriod, late, maxExtras);
			}
			bool EntranceOnce() const override { return i.EntranceOnce(); }
			bool EntranceOnceExtra(
				const pl_frame& image,
				uint64_t sourceSequence,
				uint64_t nextSourceSequence,
				bool interpolating,
				const ::Dejudder::Planes& a,
				::Dejudder::Planes& processedA,
				::Dejudder::Planes& processedB,
				const pl_frame*& processedFrame) override
			{
				return VpvImpl::EntranceOnceExtra(
					i,
					image,
					sourceSequence,
					nextSourceSequence,
					interpolating,
					a,
					processedA,
					processedB,
					processedFrame);
			}
			void DrainEntranceBeforeRender() override { VpvImpl::DrainEntranceBeforeRender(i); }
			bool DitherVectorsSupported() const override { return i.DitherVectorsSupported(); }
			bool RenderCrossfadeMix(
				const pl_frame& from,
				const pl_frame& to,
				pl_frame& target,
				const pl_render_params& params,
				const pl_color_space* historyColor,
				double factor) override
			{
				return VpvImpl::RenderCrossfadeMix(
					i,
					from,
					to,
					target,
					params,
					historyColor,
					factor);
			}
			bool EstimateAhead(
				uint64_t sourceSequence,
				uint64_t nextSourceSequence,
				bool renderedPath,
				Vpv::Dejudder::FrameGpuTimingScope* timing) override
			{
				return VpvImpl::EstimateAhead(
					i,
					sourceSequence,
					nextSourceSequence,
					renderedPath,
					timing);
			}
			void SyncFallback(const FallbackCatalog::Decision& entry) override
			{
				i.SyncFallback(entry);
			}
			VpMotion::P3FieldSet LiveFieldSet() const override { return i.vectorEstimate.Live(); }
			void RefreshSnapshotFields(
				pl_tex& warpField,
				pl_tex& warpTrust,
				pl_tex& warpSub,
				pl_tex& warpCamera,
				pl_tex& warpMask,
				pl_tex& warpVectorOk) const override
			{
				const auto snapSet = i.vectorEstimate.Snapshot();
				warpField = snapSet.Field();
				warpTrust = i.vectorEstimate.LookAheadTrust();
				warpSub = snapSet.SubField();
				if (warpCamera)
					warpCamera = snapSet.Camera();
				if (warpMask)
					warpMask = snapSet.PixelMask();
				if (warpVectorOk)
					warpVectorOk = snapSet.VectorOk();
			}
			pl_tex Occlusion(int slot) const override { return i.vectorEstimate.Occlusion(slot); }
			void CaptureRenderedOutputIfRequested(
				ID3D11Texture2D* authoritativeBackbuffer,
				const char* presentOwner,
				uint64_t frameGeneration,
				uint64_t sourceSequence,
				const pl_frame& sourceImage) override
			{
				if (i.captureAnchorOnly.load(std::memory_order_acquire))
					return;
				i.bill.CaptureRenderedOutputIfRequested(
					authoritativeBackbuffer,
					presentOwner,
					frameGeneration,
					sourceSequence,
					sourceImage);
			}
		} calls(i);

		Vpv::Dejudder::ExtrasHost host{
			&i,
			i.log,
			i.d3d11,
			i.renderer,
			i.swapchain,
			i.vpOwnedSwapchain.p,
			i.vpvSettings,
			i.actualOutput.presentationModel == LibplaceboOutput::PresentationModel::FLIP,
			i.textures,
			i.presentationTelemetry,
			i.gpuFrameTimer,
			i.passTimerHook,
			i.renderTimingContext.p,
			i.outputEncodingRepair,
			i.occlusionMaskHook,
			i.grainToleranceParamSet,
			i.dejudderMaskParamSet,
			i.temporalRenderer.Active(),
			i.outputMerger.get(),
			i.entrance,
			i.entranceOnceAheadNow,
			i.startupHoldBlack,
			i.rebaseFade,
			i.resync,
			i.resyncDrive,
			i.frameInterpolator,
			i.renderAheadExtraTimer,
			i.renderAheadEstimateTimer,
			i.renderAheadTimersReady,
			i.dejudderPolicy,
			i.renderAheadPresenter,
			i.motionValidity,
			i.dejudder,
			i.dejudderEstimatedSequence,
			i.dejudderEstimatedEpoch,
			i.dejudderLayout.valid,
			i.dejudderLayout.rgb,
			i.dejudderNextTextures,
			i.dejudderAhead,
			i.renderAheadBudgetCredit,
			&calls,
			&i.outputFinish.RepairLatch()
		};
		// F121: de-judder extras share frameHooks with the main frame (including source-drawn extras
		// at DejudderExtrasPresent.cpp:645/~1169 and fallback A-frame redraws at ~1266); wrap the entire
		// PresentExtras call with the same RAII guard as EntranceHostMembers.inl:368-374 so no extra
		// pass can advance residualSequence or overwrite rs_prev.
		const bool prevAllowResidualStore = i.adaptiveDownscale.AllowResidualStore();
		i.adaptiveDownscale.SetAllowResidualStore(false);
		struct RestoreResidualStore {
			AdaptiveDownscale::Module& mod;
			bool prev;
			~RestoreResidualStore() { mod.SetAllowResidualStore(prev); }
		} restoreResidualStore{ i.adaptiveDownscale, prevAllowResidualStore };
		return Vpv::Dejudder::PresentExtras(host, i.dejudderExtras, f);
	}
}

const void* VpvHostAccess::RendererState::EmptyConvertedPayloadPtr() noexcept
{
	static const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload> s_empty;
	return &s_empty;
}

namespace
{
	struct NeutralIdleScriptGainOneOut
	{
		int32_t neutralReturnedFalse = 0;
		int32_t neutralClearedAwaiting = 0;
		int32_t neutralPresentCountUnchanged = 0;
		int32_t neutralBackbufferUnchanged = 0;
		int32_t invalidNonNeutralReturnedFalse = 0;
		int32_t invalidNonNeutralPresentCountUnchanged = 0;
		int32_t invalidNonNeutralBackbufferUnchanged = 0;
		int32_t backbufferSampleBefore = -1;
		int32_t backbufferSampleAfterNeutral = -1;
		int32_t backbufferSampleAfterInvalid = -1;
	};

	struct CollectFrameHooksWiringOut
	{
		int32_t resolvedDepthEight = 0;
		int32_t ledCodeSpanEight = 0;
		int32_t ditherDomainEight = 0;
		int32_t resolvedDepthTen = 0;
		int32_t ledCodeSpanTen = 0;
		int32_t ditherDomainTen = 0;
		int32_t mainPhaseAllowResidualStoreTrue = 0;
		int32_t extraPhaseAllowResidualStoreFalse = 0;
		double observedLedCodeSpanEight = 0.0;
		double observedLedCodeSpanTen = 0.0;
		int32_t observedDitherDomainEight = 0;
		int32_t observedDitherDomainTen = 0;
	};

	int32_t ReadBackbufferCenterR(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* backbuffer)
	{
		if (!dev || !ctx || !backbuffer)
			return -1;
		D3D11_TEXTURE2D_DESC desc{};
		backbuffer->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.MiscFlags = 0;
		CComPtr<ID3D11Texture2D> staging;
		if (FAILED(dev->CreateTexture2D(&desc, nullptr, &staging)) || !staging)
			return -1;
		ctx->CopyResource(staging.p, backbuffer);
		ctx->Flush();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(ctx->Map(staging.p, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData)
			return -1;
		const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + size_t(desc.Height / 2) * mapped.RowPitch;
		const int32_t r = static_cast<int32_t>(row[(desc.Width / 2) * 4u]);
		ctx->Unmap(staging.p, 0);
		return r;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboNeutralIdleScriptGainOneForTest(void* outVoid, size_t outSize)
{
	if (!outVoid || outSize != sizeof(NeutralIdleScriptGainOneOut))
		return -1;
	NeutralIdleScriptGainOneOut* out = static_cast<NeutralIdleScriptGainOneOut*>(outVoid);
	*out = NeutralIdleScriptGainOneOut{};
	try
	{
		HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
		if (!hwnd)
			return -2;
		struct ScopedHwnd { HWND h; ~ScopedHwnd() { if (h) DestroyWindow(h); } } hwndGuard{ hwnd };

		const D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
		CComPtr<ID3D11Device> dev;
		CComPtr<ID3D11DeviceContext> ctx;
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2,
			D3D11_SDK_VERSION, &dev, &fl, &ctx)) || !dev || !ctx)
			return -3;

		CComPtr<IDXGIDevice> dxgiDev;
		CComPtr<IDXGIAdapter> adapter;
		CComPtr<IDXGIFactory2> factory;
		if (FAILED(dev.QueryInterface(&dxgiDev)) ||
			FAILED(dxgiDev->GetAdapter(&adapter)) ||
			FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || !factory)
			return -4;

		DXGI_SWAP_CHAIN_DESC1 scd{};
		scd.Width = 16;
		scd.Height = 16;
		scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // PRECISION-OK F131: WARP test-only 8-bit flip-discard swapchain
		scd.SampleDesc.Count = 1;
		scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scd.BufferCount = 2;
		scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		CComPtr<IDXGISwapChain1> swapchain;
		if (FAILED(factory->CreateSwapChainForHwnd(dev.p, hwnd, &scd, nullptr, nullptr, &swapchain)) || !swapchain)
			return -5;

		pl_log_params logParams{};
		pl_log log = pl_log_create(PL_API_VER, &logParams);
		if (!log)
			return -6;
		struct ScopedLog { pl_log l; ~ScopedLog() { if (l) pl_log_destroy(&l); } } logGuard{ log };

		pl_d3d11_params d3dParams{};
		d3dParams.device = dev.p;
		pl_d3d11 plD3d = pl_d3d11_create(log, &d3dParams);
		if (!plD3d)
			return -7;
		struct ScopedPlD3d { pl_d3d11 d; ~ScopedPlD3d() { if (d) pl_d3d11_destroy(&d); } } plD3dGuard{ plD3d };

		CComPtr<ID3D11Texture2D> backbuffer;
		if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) || !backbuffer)
			return -8;
		CComPtr<ID3D11RenderTargetView> rtv;
		if (FAILED(dev->CreateRenderTargetView(backbuffer.p, nullptr, &rtv)) || !rtv)
			return -9;
		const float grey[4] = { 128.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, 1.0f };
		ctx->ClearRenderTargetView(rtv.p, grey);
		ctx->Flush();
		out->backbufferSampleBefore = ReadBackbufferCenterR(dev.p, ctx.p, backbuffer.p);
		UINT presentBefore = 0;
		swapchain->GetLastPresentCount(&presentBefore);

		pl_renderer renderer = pl_renderer_create(log, plD3d->gpu);
		if (!renderer)
			return -10;
		struct ScopedPlRenderer { pl_renderer r; ~ScopedPlRenderer() { if (r) pl_renderer_destroy(&r); } } plRendGuard{ renderer };

		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0))
			return -10;
		struct ScopedHost { const void* h; ~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); } } hostGuard{ &hostTag };
		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		s.d3d11 = plD3d;
		s.renderer = renderer;
		s.vpOwnedSwapchain = swapchain;
		s.outputResourcesRetired = false;
		struct ScopedHostRes
		{
			VpvHostAccess::ImplState* st;
			~ScopedHostRes()
			{
				st->dynamicDrive.PublishModule(nullptr);
				st->vpOwnedSwapchain.Release();
				st->renderer = nullptr;
				st->d3d11 = nullptr;
				st->lastPreCompPictureTex = nullptr;
				st->lastPreCompPictureGpu = nullptr;
				st->lastPreCompPictureValid = false;
				st->lastPreCompTargetValid = false;
			}
		} hostResGuard{ &s };

		auto clock = std::make_shared<LedDrive::ManualClock>();
		LedDrive::ProjectorConfig proj;
		proj.protocol = "jvc";
		proj.readBack = false;
		LedDrive::LedDriveConfig cfg;
		cfg.enabled = true;
		cfg.mode = LedDrive::Mode::Script;
		cfg.idleRestoreS = 1;
		cfg.tickMs = 20;
		auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, cfg, nullptr, clock);
		struct ScopedModStop { std::shared_ptr<LedDrive::LedDriveModule> m; ~ScopedModStop() { if (m) m->Stop(); } } modGuard{ mod };
		s.dynamicDrive.PublishModule(mod);

		std::atomic<int> cbCount{ 0 };
		mod->SetIdleRepaintCallback([&]() { cbCount.fetch_add(1, std::memory_order_acq_rel); });
		mod->Start();
		// Trigger awaiting neutral redraw (simulating lastFrameNeutral=false at the moment idle fired).
		mod->NoteLastFrameNeutral(false);
		(void)mod->BeginFrameAt(1, 0.0, 24.0); // GENERAL-REF: synthetic LED idle-restore test export fixture rate
		clock->Advance(1500.0);
		for (int i = 0; i < 200 && !mod->IdleRestoreAwaitingNeutralRedraw(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		if (!mod->IdleRestoreAwaitingNeutralRedraw())
			return -11;

		// Case 1: script mode, gain == 1 (neutral) driven through REAL VpvHostAccess::CollectFrameHooks
		// (hitting CoreSegments.inl:1240 ledModule->NoteLastFrameNeutral(!colourFrame.ledCompensation || compIdentity))
		// -> draw nothing, present nothing, call NotifyNeutralRedrawShown().
		{
			pl_frame baseTarget{};
			pl_frame target{};
			pl_frame renderImage{};
			baseTarget.repr.sys = PL_COLOR_SYSTEM_RGB;
			baseTarget.repr.levels = PL_COLOR_LEVELS_LIMITED;
			baseTarget.repr.bits.sample_depth = 10;
			baseTarget.repr.bits.color_depth = 10;
			baseTarget.color.primaries = PL_COLOR_PRIM_BT_709;
			baseTarget.color.transfer = PL_COLOR_TRC_GAMMA22;
			baseTarget.crop = { 0.0f, 0.0f, 64.0f, 64.0f };
			target = baseTarget;
			renderImage.crop = { 0.0f, 0.0f, 64.0f, 64.0f };
			renderImage.color = baseTarget.color;

			HdrPeakAnalysisCrop::TrustedPicture trustedPic;
			SubtitleCutPasteGeometry relocSub;
			const pl_hook* submittedNls = nullptr;
			pl_render_params frameParams = pl_render_default_params;
			VideoState state;
			state.valid = true;
			VideoFrame videoFrame(nullptr, 0, 0, nullptr);

			VpvS3FrameGuard guard = VpvHostAccess::CollectFrameHooks(
				&hostTag, baseTarget, renderImage, target, 64, 64, false, 1u, 1u, 24.0,
				state, videoFrame, VpvHostAccess::RendererState::EmptyConvertedPayloadPtr(), &trustedPic, &relocSub, false, submittedNls, frameParams);
			(void)guard;
		}
		const bool presented1 = s.PresentNeutralIdleFrame();
		UINT presentAfter1 = 0;
		swapchain->GetLastPresentCount(&presentAfter1);
		out->neutralReturnedFalse = presented1 ? 0 : 1;
		out->neutralClearedAwaiting = mod->IdleRestoreAwaitingNeutralRedraw() ? 0 : 1;
		out->neutralPresentCountUnchanged = (presentAfter1 == presentBefore) ? 1 : 0;
		out->backbufferSampleAfterNeutral = ReadBackbufferCenterR(dev.p, ctx.p, backbuffer.p);
		out->neutralBackbufferUnchanged = (std::abs(out->backbufferSampleAfterNeutral - out->backbufferSampleBefore) <= 1) ? 1 : 0;

		// Case 2 (negative control): non-neutral frame with invalid/missing pre-comp picture must NOT clear or present.
		mod->NoteLastFrameNeutral(false);
		(void)mod->BeginFrameAt(2, 100.0, 24.0); // GENERAL-REF: synthetic LED idle-restore test export fixture rate
		clock->Advance(1500.0);
		for (int i = 0; i < 200 && !mod->IdleRestoreAwaitingNeutralRedraw(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		if (!mod->IdleRestoreAwaitingNeutralRedraw())
			return -12;
		s.lastPreCompPictureValid = false;
		s.lastPreCompPictureTex = nullptr;
		const bool presented2 = s.PresentNeutralIdleFrame();
		UINT presentAfter2 = 0;
		swapchain->GetLastPresentCount(&presentAfter2);
		out->invalidNonNeutralReturnedFalse = presented2 ? 0 : 1;
		out->invalidNonNeutralPresentCountUnchanged = (presentAfter2 == presentBefore) ? 1 : 0;
		out->backbufferSampleAfterInvalid = ReadBackbufferCenterR(dev.p, ctx.p, backbuffer.p);
		out->invalidNonNeutralBackbufferUnchanged = (std::abs(out->backbufferSampleAfterInvalid - out->backbufferSampleBefore) <= 1) ? 1 : 0;
		return 1;
	}
	catch (...)
	{
		return -99;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboCollectFrameHooksWiringForTest(void* outVoid, size_t outSize)
{
	if (!outVoid || outSize != sizeof(CollectFrameHooksWiringOut))
		return -1;
	CollectFrameHooksWiringOut* out = static_cast<CollectFrameHooksWiringOut*>(outVoid);
	*out = CollectFrameHooksWiringOut{};
	try
	{
		pl_log_params logParams{};
		pl_log log = pl_log_create(PL_API_VER, &logParams);
		if (!log)
			return -2;
		struct ScopedLog { pl_log l; ~ScopedLog() { if (l) pl_log_destroy(&l); } } logGuard{ log };

		pl_d3d11_params d3dParams{};
		d3dParams.allow_software = true;
		d3dParams.force_software = true;
		pl_d3d11 plD3d = pl_d3d11_create(log, &d3dParams);
		if (!plD3d)
			return -3;
		struct ScopedPlD3d { pl_d3d11 d; ~ScopedPlD3d() { if (d) pl_d3d11_destroy(&d); } } plD3dGuard{ plD3d };

		pl_renderer renderer = pl_renderer_create(log, plD3d->gpu);
		if (!renderer)
			return -4;
		struct ScopedPlRenderer { pl_renderer r; ~ScopedPlRenderer() { if (r) pl_renderer_destroy(&r); } } plRendGuard{ renderer };

		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0))
			return -4;
		struct ScopedHost { const void* h; ~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); } } hostGuard{ &hostTag };
		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		if (s.pipelineSlots.OriginalPathway())
			return -5;
		s.d3d11 = plD3d;
		s.renderer = renderer;

		LedDrive::ProjectorConfig proj;
		proj.protocol = "jvc";
		proj.readBack = false;
		LedDrive::LedDriveConfig ledCfg;
		ledCfg.enabled = true;
		ledCfg.mode = LedDrive::Mode::Script;
		ledCfg.gammaBoost = 2.0; // != displayGamma (2.2) so compensation is non-identity and code_span is pushed
		auto mod = std::make_shared<LedDrive::LedDriveModule>(proj, ledCfg);
		s.dynamicDrive.PublishModule(mod);
		LedDrive::DynamicDriveParams ddp;
		ddp.gammaBoost = 2.0;
		s.dynamicDrive.PublishParams(ddp);

		const pl_fmt extraFmt = pl_find_named_fmt(plD3d->gpu, "r16");
		if (!extraFmt)
			return -6;
		auto makeExtraTex = [&]() -> pl_tex
		{
			pl_tex_params tp{};
			tp.w = 64;
			tp.h = 64;
			tp.format = extraFmt;
			tp.sampleable = true;
			return pl_tex_create(plD3d->gpu, &tp);
		};
		pl_tex extraTexA = makeExtraTex();
		pl_tex extraTexB = makeExtraTex();
		if (!extraTexA || !extraTexB)
		{
			if (extraTexA) pl_tex_destroy(plD3d->gpu, &extraTexA);
			if (extraTexB) pl_tex_destroy(plD3d->gpu, &extraTexB);
			return -7;
		}
		struct ScopedCleanup
		{
			VpvHostAccess::ImplState* st;
			pl_gpu gpu;
			pl_tex* texA;
			pl_tex* texB;
			~ScopedCleanup()
			{
				st->customHooks.Clear();
				st->dynamicDrive.PublishParams(LedDrive::DynamicDriveParams{});
				st->dynamicDrive.PublishModule(nullptr);
				st->dynamicDrive.Release();
				st->textures[0] = nullptr;
				st->textures[1] = nullptr;
				st->vpPhasePlanesValid = false;
				if (gpu && texA && *texA) pl_tex_destroy(gpu, texA);
				if (gpu && texB && *texB) pl_tex_destroy(gpu, texB);
				st->renderer = nullptr;
				st->d3d11 = nullptr;
			}
		} cleanupGuard{ &s, plD3d->gpu, &extraTexA, &extraTexB };

		// Configure the real bundled LED compensation and Temporal sigma-delta shaders so
		// CollectFrameHooks exercises BOTH CoreSegments.inl:1207 and :1390 end-to-end.
		auto& compChain = s.dynamicDrive.Compensation();
		ConfiguredShaderRule compRule;
		compRule.name = "led_compensation";
		compRule.filename = "LED compensation.glsl";
		compChain.Configure({ compRule });
		CustomHookChain::TemplateValues tv;
		tv.outputWidth = 64; tv.outputHeight = 64;
		compChain.Ensure(tv);

		ConfiguredShaderRule sdRule;
		sdRule.name = "sigma_delta";
		sdRule.filename = "Temporal sigma-delta.glsl";
		s.customHooks.Configure({ sdRule });
		s.customHooks.Ensure(tv);

		// Drive real CollectFrameHooks on a 10-bit limited-range target with outputDepth="8" (F55/F74:
		// code_span must be 219 and dither domain color 8) and then outputDepth="10" (negative control:
		// code_span must be 876 and dither domain color 10), plus main vs extra phase (F121).
		auto runCollect = [&](const char* depthMode, bool extraPhase, double& outCodeSpan, int32_t& outDitherColor, int32_t& outResolvedDepth, bool& outAllowStore)
		{
			s.vpvSettings.outputDepth = depthMode;
			s.sigmaDeltaDomainLogged = -1;
			pl_frame baseTarget{};
			pl_frame target{};
			pl_frame renderImage{};
			baseTarget.repr.sys = PL_COLOR_SYSTEM_RGB;
			baseTarget.repr.levels = PL_COLOR_LEVELS_LIMITED;
			baseTarget.repr.bits.sample_depth = 10;
			baseTarget.repr.bits.color_depth = 10;
			baseTarget.color.primaries = PL_COLOR_PRIM_BT_709;
			baseTarget.color.transfer = PL_COLOR_TRC_GAMMA22;
			baseTarget.crop = { 0.0f, 0.0f, 64.0f, 64.0f };
			target = baseTarget;
			renderImage.crop = { 0.0f, 0.0f, 64.0f, 64.0f };
			renderImage.color = baseTarget.color;

			if (extraPhase)
			{
				s.textures[0] = extraTexA;
				s.textures[1] = extraTexB;
				s.vpPhasePlanesValid = true;
				renderImage.num_planes = 2;
				renderImage.planes[0].texture = s.textures[0];
				renderImage.planes[1].texture = s.textures[1];
			}
			else
			{
				s.textures[0] = nullptr;
				s.textures[1] = nullptr;
				s.vpPhasePlanesValid = false;
			}

			HdrPeakAnalysisCrop::TrustedPicture trustedPic;
			SubtitleCutPasteGeometry relocSub;
			const pl_hook* submittedNls = nullptr;
			pl_render_params frameParams = pl_render_default_params;
			VideoState state;
			state.valid = true;
			VideoFrame videoFrame(nullptr, 0, 0, nullptr);

			VpvS3FrameGuard guard = VpvHostAccess::CollectFrameHooks(
				&hostTag, baseTarget, renderImage, target, 64, 64, false, 1u, 1u, 24.0,
				state, videoFrame, VpvHostAccess::RendererState::EmptyConvertedPayloadPtr(), &trustedPic, &relocSub, false, submittedNls, frameParams);
			outResolvedDepth = s.lastOutputDepthDecision.effectiveColorDepth;
			outAllowStore = s.adaptiveDownscale.AllowResidualStore();
			outDitherColor = (s.sigmaDeltaDomainLogged >= 0) ? ((s.sigmaDeltaDomainLogged >> 8) & 0xff) : 0;
			outCodeSpan = 0.0;
			for (const pl_hook* hk : s.frameHooks)
			{
				if (!hk) continue;
				for (int p = 0; p < hk->num_parameters; ++p)
				{
					if (hk->parameters[p].name && hk->parameters[p].data &&
						std::strcmp(hk->parameters[p].name, "code_span") == 0 &&
						hk->parameters[p].type == PL_VAR_FLOAT)
					{
						outCodeSpan = static_cast<double>(hk->parameters[p].data->f);
					}
				}
			}
		};

		int32_t res8 = 0, res10 = 0;
		bool allowMain = false, allowExtra = true;
		runCollect("8", false, out->observedLedCodeSpanEight, out->observedDitherDomainEight, res8, allowMain);
		out->resolvedDepthEight = (res8 == 8) ? 1 : 0;
		out->ledCodeSpanEight = (std::fabs(out->observedLedCodeSpanEight - 219.0) <= 1e-3) ? 1 : 0;
		out->ditherDomainEight = (out->observedDitherDomainEight == 8) ? 1 : 0;
		out->mainPhaseAllowResidualStoreTrue = allowMain ? 1 : 0;

		runCollect("10", true, out->observedLedCodeSpanTen, out->observedDitherDomainTen, res10, allowExtra);
		out->resolvedDepthTen = (res10 == 10) ? 1 : 0;
		out->ledCodeSpanTen = (std::fabs(out->observedLedCodeSpanTen - 876.0) <= 1e-3) ? 1 : 0;
		out->ditherDomainTen = (out->observedDitherDomainTen == 10) ? 1 : 0;
		out->extraPhaseAllowResidualStoreFalse = allowExtra ? 0 : 1;
		return 1;
	}
	catch (...)
	{
		return -99;
	}
}

namespace
{
	struct DejudderExtraResidualGuardOut
	{
		int32_t extraDrawRan = 0;
		int32_t allowResidualStoreFalseInsideExtra = 0;
		int32_t allowResidualStoreRestoredAfter = 0;
		int32_t guardedMatchesRef = 0;
		int32_t unguardedCorrupted = 0;
		double guardedMaxDiff = 0.0;
		double unguardedMaxDiff = 0.0;
		int32_t errStep = 0;
		char holdReason[128] = {};
	};

	struct ExtraStoreProbeCtx
	{
		AdaptiveDownscale::Module* mod = nullptr;
		int32_t calls = 0;
		int32_t sawTrue = 0;
	};

	pl_hook_res ExtraStoreProbeHookFn(void* priv, const pl_hook_params* p)
	{
		ExtraStoreProbeCtx* ctx = static_cast<ExtraStoreProbeCtx*>(priv);
		if (ctx && ctx->mod)
		{
			++ctx->calls;
			if (ctx->mod->AllowResidualStore())
				ctx->sawTrue = 1;
		}
		(void)p;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_NONE;
		return res;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboDejudderExtraResidualGuardForTest(void* outVoid, size_t outSize)
{
	if (!outVoid || outSize != sizeof(DejudderExtraResidualGuardOut))
		return -1;
	DejudderExtraResidualGuardOut* out = static_cast<DejudderExtraResidualGuardOut*>(outVoid);
	*out = DejudderExtraResidualGuardOut{};
	try
	{
		constexpr int sw = 128, sh = 96, ow = 256, oh = 192;
		HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, ow, oh, nullptr, nullptr, nullptr, nullptr);
		if (!hwnd) { out->errStep = 1; return -2; }
		struct ScopedHwnd { HWND h; ~ScopedHwnd() { if (h) DestroyWindow(h); } } hwndGuard{ hwnd };

		const D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
		CComPtr<ID3D11Device> dev;
		CComPtr<ID3D11DeviceContext> ctx;
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2,
			D3D11_SDK_VERSION, &dev, &fl, &ctx)) || !dev || !ctx)
		{
			out->errStep = 2;
			return -3;
		}

		CComPtr<IDXGIDevice> dxgiDev;
		CComPtr<IDXGIAdapter> adapter;
		CComPtr<IDXGIFactory2> factory;
		if (FAILED(dev.QueryInterface(&dxgiDev)) ||
			FAILED(dxgiDev->GetAdapter(&adapter)) ||
			FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || !factory)
		{
			out->errStep = 3;
			return -4;
		}

		DXGI_SWAP_CHAIN_DESC1 scd{};
		scd.Width = ow;
		scd.Height = oh;
		scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // PRECISION-OK F131: WARP test-only 8-bit flip-discard swapchain
		scd.SampleDesc.Count = 1;
		scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scd.BufferCount = 3;
		scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		CComPtr<IDXGISwapChain1> swapchain;
		if (FAILED(factory->CreateSwapChainForHwnd(dev.p, hwnd, &scd, nullptr, nullptr, &swapchain)) || !swapchain)
		{
			out->errStep = 4;
			return -5;
		}
		// Ensure GetLastPresentCount() >= 1 before PresentExtras reads mainPresentId.
		if (FAILED(swapchain->Present(0, 0))) { out->errStep = 5; return -6; }

		std::string plErrMsg;
		pl_log_params logParams{};
		logParams.log_level = PL_LOG_ERR;
		logParams.log_priv = &plErrMsg;
		logParams.log_cb = [](void* priv, enum pl_log_level, const char* msg) {
			auto* s = static_cast<std::string*>(priv);
			if (s && msg && s->size() < 96u)
			{
				if (!s->empty()) *s += " | ";
				*s += msg;
			}
		};
		pl_log log = pl_log_create(PL_API_VER, &logParams);
		if (!log) { out->errStep = 6; return -7; }
		struct ScopedLog { pl_log l; ~ScopedLog() { if (l) pl_log_destroy(&l); } } logGuard{ log };

		pl_d3d11_params d3dParams{};
		d3dParams.device = dev.p;
		pl_d3d11 plD3d = pl_d3d11_create(log, &d3dParams);
		if (!plD3d) { out->errStep = 7; return -8; }
		struct ScopedPlD3d { pl_d3d11 d; ~ScopedPlD3d() { if (d) pl_d3d11_destroy(&d); } } plD3dGuard{ plD3d };

		pl_d3d11_swapchain_params swParams{};
		swParams.swapchain = swapchain.p;
		pl_swapchain plSw = pl_d3d11_create_swapchain(plD3d, &swParams);
		if (!plSw) { out->errStep = 8; return -9; }
		struct ScopedPlSw { pl_swapchain s; ~ScopedPlSw() { if (s) pl_swapchain_destroy(&s); } } plSwGuard{ plSw };

		pl_renderer renderer = pl_renderer_create(log, plD3d->gpu);
		if (!renderer) { out->errStep = 9; return -10; }
		struct ScopedRenderer { pl_renderer r; ~ScopedRenderer() { if (r) pl_renderer_destroy(&r); } } rendererGuard{ renderer };

		const pl_fmt fmtR16 = pl_find_named_fmt(plD3d->gpu, "r16");
		const pl_fmt fmtRg16 = pl_find_named_fmt(plD3d->gpu, "rg16");
		const pl_fmt fmtOut = pl_find_named_fmt(plD3d->gpu, "rgba32f");
		const pl_fmt fmtR32f = pl_find_named_fmt(plD3d->gpu, "r32f");
		if (!fmtR16 || !fmtRg16 || !fmtOut || !fmtR32f) { out->errStep = 10; return -11; }

		auto makeLuma = [&](bool checkers) -> pl_tex
		{
			std::vector<uint16_t> data(size_t(sw) * sh);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					data[size_t(y) * sw + x] = checkers ? ((((x / 2) + (y / 2)) & 1) ? 59000u : 6500u) : 32768u;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = fmtR16;
			tp.sampleable = true; tp.initial_data = data.data();
			return pl_tex_create(plD3d->gpu, &tp);
		};
		auto makeChroma = [&]() -> pl_tex
		{
			std::vector<uint16_t> data(size_t(sw / 2) * (sh / 2) * 2u, 32768u);
			pl_tex_params tp{};
			tp.w = sw / 2; tp.h = sh / 2; tp.format = fmtRg16;
			tp.sampleable = true; tp.initial_data = data.data();
			return pl_tex_create(plD3d->gpu, &tp);
		};
		pl_tex_params outTp{};
		outTp.w = ow; outTp.h = oh; outTp.format = fmtOut;
		outTp.renderable = true; outTp.sampleable = true; outTp.host_readable = true;
		pl_tex f1Luma = makeLuma(true);
		pl_tex f2Luma = makeLuma(false);
		pl_tex chroma = makeChroma();
		pl_tex outTex = pl_tex_create(plD3d->gpu, &outTp);
		constexpr int fw = sw / 16, fh = sh / 16;
		std::vector<float> fieldData(size_t(fw) * fh * 4u, 0.0f);
		for (size_t idx = 0; idx < size_t(fw) * fh; ++idx)
			fieldData[idx * 4u + 2u] = 1.0f; // trust = 1.0, zero displacement
		pl_tex_params fieldTp{};
		fieldTp.w = fw; fieldTp.h = fh; fieldTp.format = fmtOut;
		fieldTp.sampleable = true; fieldTp.initial_data = fieldData.data();
		pl_tex fieldTex = pl_tex_create(plD3d->gpu, &fieldTp);
		const float trustOne = 1.0f;
		pl_tex_params trustTp{};
		trustTp.w = 1; trustTp.h = 1; trustTp.format = fmtR32f;
		trustTp.sampleable = true; trustTp.initial_data = &trustOne;
		pl_tex trustTex = pl_tex_create(plD3d->gpu, &trustTp);
		struct ScopedTex { pl_gpu g; pl_tex t; ~ScopedTex() { if (g && t) pl_tex_destroy(g, &t); } }
			t1{ plD3d->gpu, f1Luma }, t2{ plD3d->gpu, f2Luma }, t3{ plD3d->gpu, chroma }, t4{ plD3d->gpu, outTex },
			t5{ plD3d->gpu, fieldTex }, t6{ plD3d->gpu, trustTex };
		if (!f1Luma || !f2Luma || !chroma || !outTex || !fieldTex || !trustTex) { out->errStep = 11; return -12; }

		auto readOut = [&]() -> std::vector<float>
		{
			std::vector<float> px(size_t(ow) * oh * 4u, 0.0f);
			pl_tex_transfer_params xp{};
			xp.tex = outTex;
			xp.ptr = px.data();
			xp.row_pitch = size_t(ow) * 4u * sizeof(float);
			pl_tex_download(plD3d->gpu, &xp);
			return px;
		};
		auto makeYuvFrame = [&](pl_tex yTex) -> pl_frame
		{
			pl_frame f{};
			f.num_planes = 2;
			f.planes[0].texture = yTex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = 0;
			f.planes[1].texture = chroma; f.planes[1].components = 2;
			f.planes[1].component_mapping[0] = 1; f.planes[1].component_mapping[1] = 2;
			f.planes[1].shift_x = 0.5f; f.planes[1].shift_y = 0.5f;
			f.repr = pl_color_repr_hdtv;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color = pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			return f;
		};
		auto makeOutTarget = [&]() -> pl_frame
		{
			pl_frame tgt{};
			tgt.num_planes = 1;
			tgt.planes[0].texture = outTex;
			tgt.planes[0].components = 4;
			tgt.planes[0].component_mapping[0] = 0; tgt.planes[0].component_mapping[1] = 1;
			tgt.planes[0].component_mapping[2] = 2; tgt.planes[0].component_mapping[3] = 3;
			tgt.repr = pl_color_repr_rgb;
			tgt.color = pl_color_space_bt709;
			tgt.crop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
			return tgt;
		};

		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0)) { out->errStep = 12; return -13; }
		struct ScopedHost { const void* h; ~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); } } hostGuard{ &hostTag };
		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		s.log = log;
		s.d3d11 = plD3d;
		s.renderer = renderer;
		s.swapchain = plSw;
		s.vpOwnedSwapchain = swapchain;
		s.actualOutput.presentationModel = LibplaceboOutput::PresentationModel::FLIP;
		s.vpvSettings.renderAhead = true;
		s.vpvSettings.renderAheadQueueCredit = true;
		s.vpvSettings.dejudderWarpRendered = false;
		s.renderAheadBudgetVeto = false;
		s.renderAheadPresenter.activeQueueTarget.store(4u, std::memory_order_release);
		s.earlyUploadQueueTarget.store(4u, std::memory_order_release);
		s.openLoopDisplayConfigHz = 48.0;
		s.openLoopCandidatesTick = GetTickCount64();
		s.renderLoadDisplayRefreshHz = 48.0;
		s.dejudderPolicy.dejudderReason = DejudderPolicy::Reason::Active;
		s.dejudderPolicy.dejudderEffectiveStrength = 1.0;
		s.dejudderPolicy.interpolating = false;
		s.dejudderPolicy.dejudderEvenCycle = 2;
		s.dejudderEstimatedSequence = 1u;
		s.dejudderEstimatedEpoch = s.motionValidity.Epoch();
		s.dejudderLayout.valid = true;
		s.dejudderLayout.rgb = false;
		s.dejudderExtras.dejudderGeometryValid = false;
		s.dejudderExtras.dejudderSubtitleComposed = false;
		(void)swapchain->Present(0, 0);

		::Dejudder::Settings ds;
		s.dejudder.reset(new ::Dejudder::MotionWarp(log, plD3d->gpu, ds));
		struct ScopedHostCleanup
		{
			VpvHostAccess::ImplState* st;
			~ScopedHostCleanup()
			{
				st->adaptiveDownscale.Release();
				if (st->dejudder) st->dejudder.reset();
				st->vpOwnedSwapchain.Release();
				st->swapchain = nullptr;
				st->renderer = nullptr;
				st->d3d11 = nullptr;
				st->log = nullptr;
				st->textures[0] = nullptr;
				st->textures[1] = nullptr;
			}
		} hostCleanup{ &s };

		AdaptiveDownscale::Settings adSt;
		adSt.float32Picture = true;
		adSt.cnnResidualStabilise = true;
		adSt.motionStrength = 0.0f;
		adSt.motionSmoothMs = 0.0f;
		AdaptiveDownscale::Upscale adUp;
		adUp.on = true;
		adUp.nativeWidth = static_cast<float>(sw);
		adUp.nativeHeight = static_cast<float>(sh);
		adUp.hasSafeFilter = true;
		adUp.safeFilter.kind = ScalerKernels::Kind::CatmullRom;
		AdaptiveDownscale::Motion adMotion;
		adMotion.field = fieldTex;
		adMotion.frameTrust = trustTex;
		adMotion.minTrustedShare = 0.25f;
		adMotion.fieldBlockPx = 16;
		adMotion.scaleToSourcePx = 1.0f;
		adMotion.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

		auto initRenderParams = [&](const pl_hook* const* hksPtr, int numHks) -> pl_render_params
		{
			pl_render_params rp = pl_render_default_params;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			rp.fbo_float32 = true;
#endif
			rp.dither_params = nullptr;
			rp.error_diffusion = nullptr;
			rp.sigmoid_params = nullptr;
			rp.deband_params = nullptr;
			rp.disable_linear_scaling = true;
			rp.upscaler = &pl_filter_lanczos;
			rp.downscaler = &pl_filter_lanczos;
			rp.antiringing_strength = 0.5f;
			rp.hooks = hksPtr;
			rp.num_hooks = numHks;
			return rp;
		};
		auto renderMain = [&](pl_tex yTex, uint64_t seq) -> std::vector<float>
		{
			s.adaptiveDownscale.SetAllowResidualStore(true);
			s.adaptiveDownscale.SetFrame(adSt, seq, 1.0f / 24.0f); // GENERAL-REF: synthetic dejudder-extra test export fixture frame period
			s.adaptiveDownscale.SetUpscale(adUp);
			s.adaptiveDownscale.SetMotion(adMotion);
			pl_frame src = makeYuvFrame(yTex);
			pl_frame tgt = makeOutTarget();
			const pl_hook* hks[2] = { s.adaptiveDownscale.Measure(), s.adaptiveDownscale.Blend() };
			pl_render_params rp = initRenderParams(hks, 2);
			(void)pl_render_image(renderer, &src, &tgt, &rp);
			pl_gpu_finish(plD3d->gpu);
			return readOut();
		};

		// Reference: pure main frames 1 (checkers) -> 2 (flat) with no extra pass.
		s.adaptiveDownscale.Release();
		(void)renderMain(f1Luma, 1u);
		const std::vector<float> refOut = renderMain(f2Luma, 2u);

		// Guarded (REAL production path): main frame 1 -> PresentDejudderExtrasImpl (flat extra, seq=1) -> main frame 2.
		s.adaptiveDownscale.Release();
		(void)renderMain(f1Luma, 1u);

		::Dejudder::Planes estPlanes{};
		estPlanes.luma = f2Luma;
		estPlanes.chroma = chroma;
		estPlanes.chromaShiftX = 1;
		estPlanes.chromaShiftY = 1;
		if (!s.dejudder->Estimate(estPlanes, estPlanes)) { out->errStep = 13; return -14; }

		ExtraStoreProbeCtx probeCtx{ &s.adaptiveDownscale, 0, 0 };
		pl_hook probeHook{};
		probeHook.stages = PL_HOOK_PRE_OUTPUT;
		probeHook.input = PL_HOOK_SIG_TEX;
		probeHook.priv = &probeCtx;
		probeHook.hook = &ExtraStoreProbeHookFn;
		probeHook.signature = 0x5650463132315052ull;

		const pl_hook* extraHooks[3] = { s.adaptiveDownscale.Measure(), s.adaptiveDownscale.Blend(), &probeHook };
		pl_render_params extraParams = initRenderParams(extraHooks, 3);

		s.textures[0] = f2Luma;
		s.textures[1] = chroma;
		pl_frame extraImg = makeYuvFrame(f2Luma);
		pl_frame extraTgt = makeOutTarget();
		LARGE_INTEGER qpcFreq{};
		QueryPerformanceFrequency(&qpcFreq);
		LARGE_INTEGER nowLi{};
		QueryPerformanceCounter(&nowLi);
		const int64_t qpc = qpcFreq.QuadPart > 0 ? qpcFreq.QuadPart : 10000000ll;
		std::function<bool()> nextArrived = []() { return false; };
		Vpv::Dejudder::ExtrasFrame ef;
		ef.image = &extraImg;
		ef.target = &extraTgt;
		ef.params = &extraParams;
		ef.frameGeneration = 1u;
		ef.sourceSequence = 1u;
		ef.nextSourceSequence = 2u;
		ef.callbackQpc = nowLi.QuadPart - (qpc / 100);
		ef.mainCallQpc = nowLi.QuadPart - ((qpc * 2) / 1000);
		ef.swapEndQpc = nowLi.QuadPart;
		ef.captureRateHz = 24.0; // GENERAL-REF: synthetic dejudder-extra test export fixture rate
		ef.workMs = 2.0;
		ef.renderMs = 1.0;
		ef.nextFrameArrived = &nextArrived;

		s.openLoopDisplayConfigHz = 48.0;
		s.openLoopCandidatesTick = GetTickCount64();
		s.adaptiveDownscale.SetAllowResidualStore(true);
		s.adaptiveDownscale.SetFrame(adSt, 1u, 1.0f / 24.0f); // GENERAL-REF: synthetic dejudder-extra test export fixture frame period
		s.adaptiveDownscale.SetUpscale(adUp);
		s.adaptiveDownscale.SetMotion(adMotion);
		(void)VpvLvrHelpers::PresentDejudderExtrasImpl(s, ef);
		if (!s.dejudderExtras.dejudderExtraStats.lastHold.empty())
		{
			const std::string& hold = s.dejudderExtras.dejudderExtraStats.lastHold;
			const size_t n = (std::min)(hold.size(), sizeof(out->holdReason) - 1u);
			std::memcpy(out->holdReason, hold.data(), n);
			out->holdReason[n] = '\0';
		}
		out->extraDrawRan = (probeCtx.calls > 0) ? 1 : 0;
		out->allowResidualStoreFalseInsideExtra = (probeCtx.calls > 0 && probeCtx.sawTrue == 0) ? 1 : 0;
		out->allowResidualStoreRestoredAfter = s.adaptiveDownscale.AllowResidualStore() ? 1 : 0;
		const std::vector<float> guardedOut = renderMain(f2Luma, 2u);

		// Negative control: same flat extra draw WITHOUT the allowResidualStore=false guard.
		s.adaptiveDownscale.Release();
		(void)renderMain(f1Luma, 1u);
		(void)renderMain(f2Luma, 1u);
		const std::vector<float> unguardedOut = renderMain(f2Luma, 2u);

		double gErr = 0.0, uErr = 0.0;
		for (int y = 16; y < oh - 16; ++y)
		{
			for (int x = 16; x < ow - 16; ++x)
			{
				const size_t idx = (size_t(y) * ow + x) * 4u;
				gErr = (std::max)(gErr, static_cast<double>(std::fabs(guardedOut[idx] - refOut[idx])));
				uErr = (std::max)(uErr, static_cast<double>(std::fabs(unguardedOut[idx] - refOut[idx])));
			}
		}
		out->guardedMaxDiff = gErr;
		out->unguardedMaxDiff = uErr;
		out->guardedMatchesRef = (gErr <= 1e-4) ? 1 : 0;
		out->unguardedCorrupted = (uErr > 1e-3) ? 1 : 0;
		if (out->holdReason[0] == '\0' && uErr <= 1e-3)
		{
			const pl_render_errors rerr = pl_renderer_get_errors(renderer);
			std::snprintf(out->holdReason, sizeof(out->holdReason),
				"a=%d f=%llu s=%llu e=0x%x %s",
				s.adaptiveDownscale.Active() ? 1 : 0,
				static_cast<unsigned long long>(s.adaptiveDownscale.Failures()),
				static_cast<unsigned long long>(s.adaptiveDownscale.StabilisedFrames()),
				static_cast<unsigned>(rerr.errors),
				plErrMsg.c_str());
		}
		return 1;
	}
	catch (...)
	{
		out->errStep = 99;
		return -99;
	}
}
