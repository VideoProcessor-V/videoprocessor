// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostRenderEntrance.cpp — RenderLocked Upload, Scene, Entrance & Present
// =========================================================================
// Purpose:
//   Hosts S3 / S4 / S5 per-frame render execution (PrepareRawPayload,
//   AnalyzeScene, ConsumeSceneDetectorSentinel, RestoreLockedBillChroma,
//   RefreshDebandYield, CaptureBillDeband, ApplyRenderParameters,
//   TryCreateAlphaFormatter, FillNativeAnalysisBytes, TryUploadRawOrDv,
//   FinishUploadedImageRepr, StageVpPhaseFrame, AdjustPresentSample,
//   OnEntrance, IsOriginalPathway, AfterRender, PlanPresentInterval,
//   AfterPresent) plus PhaseTimeline.inl, CoreSegments.inl,
//   EntranceHostMembers.inl, and EntrancePlanner.inl.
//
// Ordering & Template Invariant:
//   - PhaseTimeline.inl and EntranceHostMembers.inl stay in this same TU so
//     DrawVpPhasePicture template definitions and instantiations match cleanly.
//
// Thread-Affinity Contract:
//   - Render thread (renderMutex held); IsOriginalPathway safe on any thread.
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/VramUsers.h>
#include <libplacebo/dispatch.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <random>

namespace
{
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ClearSceneSeamDemand;
	using VpvHostInternal::IsNativeRgbUpload;
	using VpvHostInternal::IsNativePlanarUpload;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;

	// Restore subsampled (4:2:0 / 4:2:2) chroma siting overwritten by Bill's unconditional PL_CHROMA_LEFT
	// in LibplaceboVideoRenderer.cpp:14614-14615. Reusable by OnEntrance and any path rebuilding
	// renderImage from Bill's image.
	void ApplySubsampledChromaLocation(
		pl_frame& frame,
		bool nativeRgb,
		const VideoState& state,
		const Vpv::Capture::PayloadExtension* capExt)
	{
		if (nativeRgb || frame.num_planes < 2 || !frame.planes[0].texture || !frame.planes[1].texture)
			return;
		const int lumaW = frame.planes[0].texture->params.w;
		const int lumaH = frame.planes[0].texture->params.h;
		const bool subX = frame.planes[1].texture->params.w < lumaW;
		const bool subY = frame.planes[1].texture->params.h < lumaH;
		if (!subX && !subY)
			return;
		if (capExt &&
			capExt->rawChromaLocation > static_cast<int>(PL_CHROMA_UNKNOWN) &&
			capExt->rawChromaLocation < static_cast<int>(PL_CHROMA_COUNT))
		{
			pl_frame_set_chroma_location(&frame, static_cast<enum pl_chroma_location>(capExt->rawChromaLocation));
		}
		else if (subY &&
			(state.colorspace == ColorSpace::BT_2020 ||
			 frame.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC ||
			 frame.repr.sys == PL_COLOR_SYSTEM_BT_2020_C ||
			 frame.repr.sys == PL_COLOR_SYSTEM_BT_2100_PQ ||
			 frame.repr.sys == PL_COLOR_SYSTEM_BT_2100_HLG))
		{
			pl_frame_set_chroma_location(&frame, PL_CHROMA_TOP_LEFT);
		}
		// pl_frame_set_chroma_location writes both shift_x and shift_y whenever either axis is subsampled;
		// clamp per axis so 4:2:2 (h == lumaH) and 4:4:0 (w == lumaW) never carry a bogus shift on a full-res axis.
		for (int p = 1; p < frame.num_planes; ++p)
		{
			const pl_tex tex = frame.planes[p].texture;
			if (!tex)
				continue;
			if (tex->params.w >= lumaW)
				frame.planes[p].shift_x = 0.0f;
			if (tex->params.h >= lumaH)
				frame.planes[p].shift_y = 0.0f;
		}
	}
}

// ImplState render/entrance/phase-timeline .inl bodies (PhaseTimeline.inl and
// EntranceHostMembers.inl MUST stay in the same TU for DrawVpPhasePicture template).
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/motion/consumers/PhaseTimeline.inl>
#include <VP-V/segments/CoreSegments.inl>
#include <VP-V/segments/EntranceHostMembers.inl>
#include <VP-V/segments/EntrancePlanner.inl>

bool VpvHostAccess::ConsumeSceneDetectorSentinel(void* h) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (s)
	{
		try
		{
			ClearSceneSeamDemand(s->vpv.sourceAnalysis, s);
		}
		catch (const std::exception& e)
		{
			static std::atomic<uint64_t> s_sceneSentinelFaults(0);
			const uint64_t n = s_sceneSentinelFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("VpvHostAccess::ConsumeSceneDetectorSentinel exception (count=%llu): %s",
						static_cast<unsigned long long>(n),
						e.what() ? e.what() : "unknown");
				}
				catch (...) {}
			}
		}
		catch (...)
		{
			static std::atomic<uint64_t> s_sceneSentinelUnknownFaults(0);
			const uint64_t n = s_sceneSentinelUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("VpvHostAccess::ConsumeSceneDetectorSentinel unknown exception (count=%llu)",
						static_cast<unsigned long long>(n));
				}
				catch (...) {}
			}
		}
	}
	if (s && s->vpv.sourceAnalysis.sceneDetectorSentinelArmed)
	{
		s->vpv.sourceAnalysis.sceneDetectorSentinelArmed = false;
		return true;
	}
	return false;
}

// SceneTestHost seams (RegisterSceneTestHost, ReadSceneTestHost, PrepareSceneLiveHost,

// =========================================================================
// 8. S3 / S4 / S5: RenderLocked Upload, Scene Analysis, Entrance, Draw & Present
// =========================================================================

// VPV-GATED
void VpvHostAccess::ImplState::ApplyEdgeBlankingToTargetCrop(pl_frame& targetFrame)
{
	if (pipelineSlots.OriginalPathway())
		return;
	if (!EdgeBlanking::Any(edgeBlanking) || targetFrame.num_planes <= 0 || targetFrame.planes[0].texture == nullptr)
		return;
	if (hasEdgeBlankedCrop &&
	    std::fabs(targetFrame.crop.x0 - lastEdgeBlankedCrop.x0) <= 1e-3f &&
	    std::fabs(targetFrame.crop.y0 - lastEdgeBlankedCrop.y0) <= 1e-3f &&
	    std::fabs(targetFrame.crop.x1 - lastEdgeBlankedCrop.x1) <= 1e-3f &&
	    std::fabs(targetFrame.crop.y1 - lastEdgeBlankedCrop.y1) <= 1e-3f)
	{
		return;
	}
	const double panelW = static_cast<double>(targetFrame.planes[0].texture->params.w);
	const double panelH = static_cast<double>(targetFrame.planes[0].texture->params.h);
	const AlphaSourceCrop::PresentationRect panel{ 0.0, 0.0, panelW, panelH };
	const AlphaSourceCrop::PresentationRect curPic{
		static_cast<double>(targetFrame.crop.x0), static_cast<double>(targetFrame.crop.y0),
		static_cast<double>(targetFrame.crop.x1), static_cast<double>(targetFrame.crop.y1) };
	if (!std::isfinite(curPic.left) || !std::isfinite(curPic.top) ||
	    !std::isfinite(curPic.right) || !std::isfinite(curPic.bottom))
	{
		return;
	}
	EdgeBlanking::Result litResult{};
	const AlphaSourceCrop::PresentationRect fitted =
		EdgeBlanking::FitPictureIntoLitArea(curPic, panel, edgeBlanking, &litResult);
	if (litResult.applied)
	{
		targetFrame.crop.x0 = static_cast<float>(fitted.left);
		targetFrame.crop.y0 = static_cast<float>(fitted.top);
		targetFrame.crop.x1 = static_cast<float>(fitted.right);
		targetFrame.crop.y1 = static_cast<float>(fitted.bottom);
		hasEdgeBlankedCrop = true;
		lastEdgeBlankedCrop = targetFrame.crop;
		if (!edgeBlankingLogged)
		{
			DebugLog::Log(
				"VP edge blanking applied: insets=%d,%d,%d,%d lit=%.0f,%.0f-%.0f,%.0f target=%.1f,%.1f-%.1f,%.1f",
				edgeBlanking.left, edgeBlanking.top, edgeBlanking.right, edgeBlanking.bottom,
				litResult.rect.left, litResult.rect.top, litResult.rect.right, litResult.rect.bottom,
				fitted.left, fitted.top, fitted.right, fitted.bottom);
			edgeBlankingLogged = true;
		}
	}
	else if (litResult.rejected && !edgeBlankingLogged)
	{
		DebugLog::Log(
			"VP edge blanking rejected: insets=%d,%d,%d,%d leave less than half of %.0fx%.0f",
			edgeBlanking.left, edgeBlanking.top, edgeBlanking.right, edgeBlanking.bottom,
			panelW, panelH);
		edgeBlankingLogged = true;
	}
}

// VPV-GATED
bool VpvHostAccess::PrepareRawPayload(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	VideoFrameFormatterOutputContract& formattedContract)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	if (!convertedPayload || !Vpv::Capture::IsRaw(*convertedPayload))
		return false;
	formattedContract = convertedPayload->contract;
	if (!state.dolbyVisionTunnel)
	{
		const ImplState* s = VpvHostStore::FindImpl(h);
		if (s && !s->pipelineSlots.OriginalPathway() && s->vpvSettings.sourceRange != "auto")
		{
			formattedContract.sampleRange = s->vpvSettings.sourceRange == "full"
				? VideoFrameSampleRange::FULL
				: VideoFrameSampleRange::LIMITED;
		}
	}
	return true;
}

namespace
{
	constexpr uint16_t kSceneSeamConsumerId = 0x5343u;   // "SC": unique consumer id for the scene seam's U7 demand (0x444E dither, 0x0600 LED)

	// P6-CUTLAW (prod): on default config (analysis_lane off) U7 has no lane, so the seam raises one (never changes the configuration).
	void EnsureSceneSeamDemand(Vpv::SourceAnalysisState& sa, const void* host, const void* owner)
	{
		Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
		if (!host || !demand)
			return;
		const uint64_t erasures = demand->ExternalErasures(host);
		if (sa.billSceneDemandActive && sa.billSceneDemandHost == host && sa.billSceneDemandErasures == erasures)
			return;
		if (sa.billSceneDemandActive && sa.billSceneDemandHost != nullptr && sa.billSceneDemandHost != host)
			demand->ClearExternalDemand(sa.billSceneDemandHost, owner);
		VpSkeleton::ConsumerDecl c;
		c.id = kSceneSeamConsumerId;
		c.name = "input.scene (scene cuts for Bill resets)";
		VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 0);
		VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 1);
		const uint64_t before = demand->ExternalErasures(host);
		demand->SetRaisingExternalDemand(host, owner, std::vector<VpSkeleton::ConsumerDecl>(1, c),
			std::vector<VpSkeleton::ProductId>(), std::string("scene cuts (Bill resets)"));
		sa.billSceneDemandActive = true;
		sa.billSceneDemandHost = host;
		sa.billSceneDemandErasures = before;
	}

	SceneDetectorResult ReleaseSceneSeamDemandOnOriginal(const void* h)
	{
		if (VpvHostAccess::ImplState* os = VpvHostStore::FindImpl(h))
			ClearSceneSeamDemand(os->vpv.sourceAnalysis, os);
		return SceneDetectorResult();
	}
}

// VPV-GATED
SceneDetectorResult VpvHostAccess::AnalyzeScene(
	void* h,
	bool cadenceRepeat,
	const void* analysisSourcePtr,
	// PRECISION-OK 119#1: byte-addressable pointer to 16-bit P010 luma rows (p010RowBytes)
	const uint8_t* yPixels,
	int width,
	int height,
	size_t p010RowBytes,
	uint64_t sourceSequence,
	int64_t timingTimestamp,
	uint64_t sceneDetectorGeneration,
	const VideoState& state,
	bool enabled)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return ReleaseSceneSeamDemandOnOriginal(h);
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return SceneDetectorResult{};
	s->drawWidth = width;
	s->drawHeight = height;
	s->drawRowBytes = p010RowBytes;
	s->drawSourceSequence = sourceSequence;
	s->drawCadenceRepeat = cadenceRepeat;
	s->drawUploadAttempted = false;
	s->drawUploadReused = false;
	s->drawUploadedRgbRaw = false;
	s->drawRgbCpuFallback = false;
	s->drawNativeRgbUpload = false;
	const auto& analysisSource = *static_cast<const AnalysisLumaSource*>(analysisSourcePtr);
	s->drawAnalysisValid = analysisSource.IsValid();

	auto& sa = s->vpv.sourceAnalysis;
	// P6-CUTLAW (owner D1): on the VP-V pathway Bill's scene consumers (NLS / crop / subtitle resets) follow U7's confirmed cut
	// (BillSceneFromU7); Bill's SceneDetector analysis is NOT run here (sa.sceneDetector12.AnalysisCount() stays 0) and there is no fallback to it.
	// The armed flag stays: ConsumeSceneDetectorSentinel resets Bill's own detector when the pathway returns to Original.
	static_cast<void>(yPixels);
	static_cast<void>(timingTimestamp);
	static_cast<void>(enabled);
	sa.sceneDetectorSentinelArmed = true;
	EnsureSceneSeamDemand(sa, s, s);   // the extension host key is the ImplState (NotifyLifecycle/NotifyFrame pass &s), not the Bill Impl h
	const bool resyncFull = sa.sceneDetector12.ApplyResyncMask(
		VpResync::TakeIfDriving(s->resync, s->resyncDrive, VpResync::Reader::SceneDetector),
		sceneDetectorGeneration);
	if (resyncFull || !sa.billSceneGenerationSet || sa.billSceneGeneration != sceneDetectorGeneration)
	{
		sa.billSceneGeneration = sceneDetectorGeneration;
		sa.billSceneGenerationSet = true;
		sa.billSceneU7.lastNearBlack = false;
		sa.billSceneU7.havePrevious = false;
		sa.billSceneU7.cooldownFrames = 0;
		sa.billSceneUnansweredRun = 0;
	}
	VpvAnalysisLumaSource vpvSource(analysisSource);
	vpvSource.limitedDomain = s->vpvSettings.sourceCodingFixes && !originalPathway;
	vpvSource.fullRangeYuv = vpvSource.limitedDomain &&
		analysisSource.range == AnalysisLumaRange::Full &&
		vpvSource.format != AnalysisLumaFormat::NativeRgb &&
		vpvSource.format != AnalysisLumaFormat::SdrTunnelRgb;
	if (cadenceRepeat || !vpvSource.IsValid())
		return SceneDetectorResult{};

	const double rawRateHz = s->SourceRateHz(state);
	const bool hasDisplayMode = state.displayMode != nullptr;
	const uint64_t frameDuration100ns = FileFrameClock::ComputeSceneFrameDuration100ns(
		rawRateHz,
		hasDisplayMode,
		hasDisplayMode ? state.displayMode->FrameDuration() : 0u,
		hasDisplayMode ? state.displayMode->TimeScale() : 0u);

	// U7's answer for this renderer (`s` is the extension host key) and the shared P4 record.
	Vpv::Skeleton::SceneAnswer answer;
	answer.why = "no skeleton module";
	if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
	{
		// Cover DV tunnel frames and first frames after raising-demand Reconcile (e.g. capture_path: gpu with
		// frame_analysis_store=off) where seq was not delivered before Begin, so P1/P4/U7 never starve on GPU capture.
		if (sourceSequence > 0 && demand->LaneExpected(s) && VpFrameAnalysis::SourceFrameTap::Wants(s) &&
			!demand->HasSourceFrame(s, sourceSequence))
		{
			try
			{
				::ComputeOnce::FrameScope tapScope(static_cast<int64_t>(sourceSequence), "frame-analysis", 0);
				VpSkeleton::SourceFrameView view;
				bool haveView = false;
				if (vpvSource.format == Vpv::AnalysisLuma::kPackedDolbyVision422)
				{
					haveView = VpFrameAnalysis::ShareViewOf12(sourceSequence, vpvSource, view, s);
					if (!haveView)
					{
						VpFrameAnalysis::DecodeSharedLuma(vpvSource);
						haveView = VpFrameAnalysis::SourceViewOf(vpvSource, view);
					}
				}
				else
				{
					VpFrameAnalysis::DecodeSharedLuma(vpvSource);
					haveView = VpFrameAnalysis::TapViewOf(vpvSource, view);
				}
				if (haveView)
				{
					view.seq = sourceSequence;
					VpFrameAnalysis::SourceFrameTap::Deliver(s, view);
				}
				else
				{
					VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
				}
			}
			catch (...)
			{
				VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
			}
		}
		answer = demand->SceneOf(s, sourceSequence);
	}
	VpUnit::SourceStats::Record stats;
	const bool haveStats = answer.known && VpSkeleton::SceneRecordReader::AcquireSourceStatsForOwner(s, sourceSequence, stats, nullptr);
	const bool darkFractionMet = haveStats && BillSceneDarkFractionMet(stats.hist, VpUnit::SourceStats::kHistBins, stats.pixelCount);
	const uint32_t mean12 = haveStats ? (stats.mean >> 4) : 0u;
	const SceneDetectorResult result = BillSceneFromU7(answer, haveStats, mean12, darkFractionMet, haveStats ? stats.pixelCount : 0u,
		frameDuration100ns, sourceSequence, sceneDetectorGeneration, sa.billSceneU7);

	// No silent fallback: unanswered frames are shown (status line) and, past 1 s of source time at the measured rate, a Fallbacks entry.
	sa.billSceneUnansweredRun = answer.known ? 0 : sa.billSceneUnansweredRun + 1;
	const double persistFrames = FileFrameClock::ComputeSceneUnknownPersistFrames(rawRateHz, frameDuration100ns);
	const bool persistent = static_cast<double>(sa.billSceneUnansweredRun) > persistFrames;
	s->SyncFallback(FallbackCatalog::SceneCutU7Unknown(persistent, answer.why != nullptr ? answer.why : "scene unknown"));
	sa.statusU7Cuts.store(sa.billSceneU7.u7Cuts, std::memory_order_relaxed);
	sa.statusUnanswered.store(sa.billSceneU7.unknownFrames, std::memory_order_relaxed);
	sa.statusSeen.store(true, std::memory_order_relaxed);
	return result;
}

void VpvHostAccess::RestoreLockedBillChroma(void* h)
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s || !s->unattachedOriginalLock.load(std::memory_order_acquire) || !s->hasLockedBillChromaUpscaler)
		return;
	s->hasLockedBillChromaUpscaler = false;
	std::string err;
	if (!Vpv::RenderParameters::ApplyBillChromaUpscaler(
		s->lockedBillChromaUpscaler, s->renderParams, err))
	{
		throw std::runtime_error(
			"could not configure libplacebo render parameters: " + err);
	}
}

void VpvHostAccess::ImplState::RecomputeBillDebandEligibility()
{
	if (!billDebandCaptured)
		return;
	const std::string normStrength = ConfigFile::NormalizeName(lastRawDebandStrength);
	const bool isExplicit = billDebandExplicit.load(std::memory_order_acquire);
	const bool migratedDefault = !isExplicit && normStrength == "default";
	billDebandMigratedDefault = migratedDefault;
	billDeband.eligible = migratedDefault
		? true
		: (lastRawDebandStrength == "auto" && lastRawDebandIsAuto);
	if (normStrength == "default" && !lastRawDebandIsAuto &&
		(!billDebandDefaultLogValid || billDebandDefaultLogExplicit != isExplicit))
	{
		billDebandDefaultLogValid = true;
		billDebandDefaultLogExplicit = isExplicit;
		DebugLog::Log(isExplicit
			? "libplacebo deband: deband_strength=default kept explicit (not eligible for deband_vp_exclusive yield)"
			: "libplacebo deband: deband_strength=default recognized as QualityProfileMigration default from auto/absent (eligible for deband_vp_exclusive yield)");
	}
}

void VpvHostAccess::ImplState::RefreshDebandYield(bool originalPathway)
{
	if (!billDebandCaptured)
		return;
	// Original restores Bill's deband only to undo a VP-V yield; the snapshot is fresh then (last VP-V frame).
	if (originalPathway && !debandYieldedToVp)
		return;
	// F115 / N1: yield libplacebo deband ONLY when the VP deband step actually runs.
	// If the repair.deband slot is switched off (or a rendered frame bypassed VP deband without measuring
	// a positive threshold, e.g. temporal / DV skip), pass 0.0 so libplacebo never yields.
	// Before any frame has entered (currentSourceSequence == 0) with the slot on, pass -1.0 for projection-time setup.
	const bool debandSlotRuns = pipelineSlots.Runs(PipelineSlots::Id::RepairDeband);
	const double activeVpThreshold = !debandSlotRuns
		? 0.0
		: (debandThresholdMeasured
			? debandThreshold
			: (currentSourceSequence > 0 ? 0.0 : -1.0));
	const bool yield = Vpv::DebandYield::Decide(
		billDeband, vpvSettings.debandVpExclusive, vpvSettings.debandVp,
		vpvSettings.debandVpGrainGuard, originalPathway, lastSourceTransferIsHdr,
		activeVpThreshold);
	const bool wasYielded = debandYieldedToVp;
	Vpv::DebandYield::Apply(
		yield, billDeband, renderParams, debandParams,
		debandYieldedToVp, yieldedDebandOn, yieldedDebandParams);
	if (wasYielded != debandYieldedToVp)
	{
		DebugLog::Log(debandYieldedToVp
			? (billDebandMigratedDefault
				? "libplacebo deband: yields to VP's debander (deband_vp_exclusive) [Bill deband_strength=default migrated from auto/absent]"
				: "libplacebo deband: yields to VP's debander (deband_vp_exclusive)")
			: (billDeband.eligible
				? "libplacebo deband: restored (VP's debander no longer replaces it)"
				: "libplacebo deband: restored (VP's debander no longer replaces it) [Bill deband explicit or non-auto]"));
	}
}

void VpvHostAccess::ImplState::ApplyYieldedDebandGrainPolicy()
{
	if (yieldedDebandOn && hasBillDebandGrain)
		yieldedDebandParams.grain = vpvSettings.debandGrain ? billDebandGrain : 0.0f;
}

double VpvHostAccess::EffectiveCaptureRateHz(void* h, double captureRateHz, double fallbackHz)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h))
		return ImplState::EffectiveCaptureRateHz(*s, captureRateHz, fallbackHz);
	return captureRateHz > 0.0 ? captureRateHz : fallbackHz;
}

void VpvHostAccess::DrainOriginalPathwayRenderThreadIfPending(void* h)
{
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
	pl_vpv_set_limited_range_btb_wtw(false);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
	pl_vpv_set_dark_scene_peak_clamp(false);
#endif
	Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
	if (!hub.AnyPendingOriginalDrain())
		return;
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h))
		hub.DrainOriginalPathwayRenderThread(s.get());
}

// VPV-GATED
void VpvHostAccess::CaptureBillDeband(void* h, const std::string& debandStrength, bool debandIsAuto)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	s.lastRawDebandStrength = debandStrength;
	s.lastRawDebandIsAuto = debandIsAuto;
	s.billDeband = Vpv::DebandYield::Capture(debandStrength, debandIsAuto, s.renderParams);
	s.billDebandCaptured = true;
	s.RecomputeBillDebandEligibility();
}

// VPV-GATED
void VpvHostAccess::ApplyRenderParameters(void* h, const std::string& chromaUpscaler)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return RestoreLockedBillChroma(h);
	ImplState& s = VpvHostStore::ImplOf(h);
	LoadTestShaderCacheOverrideOnce(s);
	s.RefreshDebandYield(false);
	// Bill's pristine projected debandParams.grain (from the snapshot, so a yield cannot lose it) BEFORE VP-V
	// modifies debandParams.grain, so live toggles of deband_grain off -> on restore Bill's exact grain value.
	s.billDebandGrain = s.billDeband.on ? s.billDeband.params.grain : 0.0f;
	s.hasBillDebandGrain = s.billDeband.on;
	Vpv::RenderParameters::Overrides ov{};
	ov.active = true;
	ov.originalPathway = false;
	ov.saturation = s.vpvSettings.saturation;
	ov.debandGrain = s.vpvSettings.debandGrain;
	ov.colorAdjustmentStorage = &s.colorAdjustment;
	std::string err;
	if (!Vpv::RenderParameters::ApplyPostBuild(
		chromaUpscaler, ov, s.renderParams, s.debandParams, err))
	{
		throw std::runtime_error(
			"could not configure libplacebo render parameters: " + err);
	}
	s.ApplyYieldedDebandGrainPolicy();
}

// VP-V-only encodings; Bill encodings fall through to Bill's lines (nullptr: Bill's own throw follows the call).
std::unique_ptr<IVideoFrameFormatter> VpvHostAccess::TryCreateAlphaFormatter(
	VideoFrameEncoding encoding,
	bool dolbyVisionTunnel)
{
	if (!dolbyVisionTunnel &&
		(encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016))
	{
		return std::unique_ptr<IVideoFrameFormatter>(new CTwoPlane420VideoFrameFormatter());
	}
	return nullptr;
}

// True (both sizes set) only for the VP-V two-plane file encodings; false leaves both untouched so
// Bill's own two lines run (Bill's VideoState::BytesPerRow throws for Nv12, hence the guard comes first).
bool VpvHostAccess::FillNativeAnalysisBytes(
	const VideoState& state,
	size_t& nativeBytes,
	size_t& nativeRowBytes)
{
	if (state.videoFrameEncoding != Vpv::FileEncoding::kNv12 &&
		state.videoFrameEncoding != Vpv::FileEncoding::kP016)
	{
		return false;
	}
	nativeBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(state));
	nativeRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(state));
	return true;
}


// VPV-GATED
bool VpvHostAccess::IsExtraTunnelRgbFallback(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	const ImplState& s = VpvHostStore::ImplOf(h);
	if (s.ownerRenderer)
	{
		if (RendererState* rs = VpvHostStore::FindRenderer(s.ownerRenderer))
		{
			std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
			rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
		}
	}
	return state.dolbyVisionTunnel &&
		convertedPayload &&
		s.vpvSettings.dvTunnelFixes &&
		DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby);
}

// VPV-GATED
bool VpvHostAccess::IsRawRgbUpload(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	bool tunnelRgbFallback)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	if (tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l))
	{
		return true;
	}
	return !state.dolbyVisionTunnel &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
}

// VPV-GATED
int VpvHostAccess::TryUploadRawOrDv(
	void* h,
	const VideoState& state,
	const VideoFrame& videoFrame,
	const void* convertedPayloadPtr,
	int width,
	int height,
	pl_frame& image,
	bool nativeRgbUpload,
	bool lossless422Upload,
	bool tunnelRgbFallback,
	void* statusCtx,
	void (*setIngressStatusFn)(void*, const std::string&))
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 0;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	auto setIngressStatus = [statusCtx, setIngressStatusFn](const std::string& text) {
		if (setIngressStatusFn)
			setIngressStatusFn(statusCtx, text);
	};
	ImplState& s = VpvHostStore::ImplOf(h);
	s.drawUploadAttempted = true;
	s.drawUploadReused = false;
	s.drawUploadedRgbRaw = false;
	s.drawRgbCpuFallback = false;
	s.drawNativeRgbUpload = nativeRgbUpload;
	s.lastLossless422Upload = lossless422Upload;
	s.dejudderDolbyVisionTunnel = state.dolbyVisionTunnel;

	const VpvDolbyVisionMetadata dvMeta = convertedPayload ?
		Vpv::Capture::DvMetadataOf(*convertedPayload) : VpvDolbyVisionMetadata{};

	auto clearUploadedPlanes = [&s]() {
		s.vpUploadedSequence = 0;
		s.vpUploadedPlanes[0] = pl_plane{};
		s.vpUploadedPlanes[1] = pl_plane{};
		s.vpUploadedRepr = VpvUploadedRepr{};
	};

	// Tunnel SDR passthrough repack (r210/R10b/R10l -> BGRA8) so libplacebo never endian-swaps 10-bit words.
	const bool tunnelSdrRepack = tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l);
	if (tunnelSdrRepack)
	{
		const unsigned shift =
			convertedPayload && convertedPayload->dolby.rgbBitAlignment == 1 ? 2u : 0u;
		const VideoFrameEncoding enc = state.videoFrameEncoding;
		const uint8_t* src = static_cast<const uint8_t*>(videoFrame.GetData());
		const size_t srcStride = state.BytesPerRow();
		if (src && width > 0 && height > 0)
		{
			s.tunnelSdrBgra.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
			for (int y = 0; y < height; ++y)
			{
				const uint8_t* row = src + static_cast<size_t>(y) * srcStride;
				uint32_t* out = s.tunnelSdrBgra.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				for (int x = 0; x < width; ++x)
				{
					const uint8_t* b = row + static_cast<size_t>(x) * 4;
					const uint32_t w = enc == VideoFrameEncoding::R10l ?
						(uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24)) :
						((uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]));
					const uint32_t r10 = enc == VideoFrameEncoding::R210 ? ((w >> 20) & 0x3FFu) : ((w >> 22) & 0x3FFu);
					const uint32_t g10 = enc == VideoFrameEncoding::R210 ? ((w >> 10) & 0x3FFu) : ((w >> 12) & 0x3FFu);
					const uint32_t b10 = enc == VideoFrameEncoding::R210 ? (w & 0x3FFu) : ((w >> 2) & 0x3FFu);
					const uint32_t r8 = (r10 >> shift) & 0xFFu;
					const uint32_t g8 = (g10 >> shift) & 0xFFu;
					const uint32_t b8 = (b10 >> shift) & 0xFFu;
					out[x] = b8 | (g8 << 8) | (r8 << 16) | 0xFF000000u;
				}
			}
			struct pl_plane_data plane{};
			plane.type = PL_FMT_UNORM;
			plane.pixel_stride = 4;
			plane.row_stride = static_cast<size_t>(width) * 4;
			plane.width = width;
			plane.height = height;
			plane.pixels = s.tunnelSdrBgra.data();
			plane.component_size[0] = 8;
			plane.component_size[1] = 8;
			plane.component_size[2] = 8;
			plane.component_map[0] = PL_CHANNEL_B;
			plane.component_map[1] = PL_CHANNEL_G;
			plane.component_map[2] = PL_CHANNEL_R;
			if (pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &plane))
			{
				image.num_planes = 1;
				image.planes[0].shift_x = 0.0f;
				image.planes[0].shift_y = 0.0f;
				image.planes[0].flipped = state.invertedVertical;
				s.dejudderRgbLuma = nullptr;
				setIngressStatus("Dolby Vision RGB tunnel (SDR passthrough, repacked BGRA8)");
				return 1;
			}
			DebugLog::Log("VP-V tunnel SDR BGRA8 repack upload failed; aborting frame upload");
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		DebugLog::Log("VP-V tunnel SDR BGRA8 repack missing source frame; aborting frame upload");
		clearUploadedPlanes();
		image.num_planes = 0;
		return -1;
	}
	if (tunnelRgbFallback)
	{
		clearUploadedPlanes();
		return 0;
	}

	const bool payloadRaw = convertedPayload && Vpv::Capture::IsRaw(*convertedPayload);
	const bool payloadDvRaw = convertedPayload && Vpv::Capture::DvTunnelRawOf(*convertedPayload);
	if (payloadRaw && s.drawAnalysisValid && s.rawAnalysisLoggedGeneration != s.currentFrameGeneration)
	{
		s.rawAnalysisLoggedGeneration = s.currentFrameGeneration;
		DebugLog::Log(
			"Alpha raw-frame analysis: the CPU reads the captured frame (generation=%llu encoding=%d %dx%d)",
			static_cast<unsigned long long>(s.currentFrameGeneration),
			static_cast<int>(state.videoFrameEncoding),
			width,
			height);
	}

	auto reportYcbcrIngress = [&]() {
		if (lossless422Upload)
		{
			switch (state.videoFrameEncoding)
			{
			case VideoFrameEncoding::ARGB_8BIT:
			case VideoFrameEncoding::BGRA_8BIT:
			case VideoFrameEncoding::R210:
			case VideoFrameEncoding::R10b:
			case VideoFrameEncoding::R10l:
				setIngressStatus(
					std::string(payloadDvRaw
						? "Dolby Vision RGB tunnel (12-bit 4:2:2) [GPU unpack]"
						: "Dolby Vision RGB tunnel (12-bit 4:2:2)") +
					s.dvStage.IngressSuffix(dvMeta));
				break;
			case VideoFrameEncoding::P210:
				setIngressStatus("P210 (native capture; no CPU repack)");
				break;
			case VideoFrameEncoding::V210:
				setIngressStatus(payloadRaw ? "P210 (lossless v210 4:2:2, GPU unpack)" : "P210 (lossless v210 4:2:2)");
				break;
			case VideoFrameEncoding::HDYC:
				setIngressStatus(payloadRaw ? "P210 (lossless HDYC 4:2:2, GPU unpack)" : "P210 (lossless HDYC 4:2:2)");
				break;
			default:
				setIngressStatus(payloadRaw ? "P210 (lossless UYVY 4:2:2, GPU unpack)" : "P210 (lossless UYVY 4:2:2)");
				break;
			}
		}
		else if (state.videoFrameEncoding == VideoFrameEncoding::P010 && !s.fileFrameSource)
		{
			setIngressStatus("P010 (card capture; 10-bit 4:2:0; no CPU repack)");
		}
		else if (state.videoFrameEncoding == Vpv::FileEncoding::kNv12)
		{
			setIngressStatus("File NV12 (4:2:0 8-bit)");
		}
		else if (state.videoFrameEncoding == VideoFrameEncoding::P010)
		{
			setIngressStatus("File P010 (4:2:0 10-bit)");
		}
		else if (state.videoFrameEncoding == Vpv::FileEncoding::kP016)
		{
			setIngressStatus("File P016 (4:2:0 16-bit)");
		}
		else
		{
			setIngressStatus("P010 (source fallback)");
		}
	};

	// Two-plane YCbCr / DV reuse (runs BEFORE Bill's P010/P210/converted and raw GPU unpack paths):
	// 1. Stage B repeat / skipped-output reuse (vpUploadedPlanes);
	// 2. efficiency_fixes next-frame plane handoff (TakeNextPlanes).
	if (!nativeRgbUpload)
	{
		const bool reuseUpload = s.vpTimelineActive &&
			s.drawSourceSequence != 0 &&
			s.textures[0] && s.textures[1] &&
			s.vpUploadedPlanes[0].texture == s.textures[0] &&
			s.vpUploadedPlanes[1].texture == s.textures[1] &&
			((s.drawCadenceRepeat &&
			  s.vpUploadedSequence == s.drawSourceSequence &&
			  s.vpUploadedGeneration == s.currentFrameGeneration) ||
			 s.vpSkipOutput);
		if (reuseUpload)
		{
			image.planes[0] = s.vpUploadedPlanes[0];
			image.planes[1] = s.vpUploadedPlanes[1];
			image.num_planes = 2;
			++s.vpUploadsSaved;
			s.drawUploadReused = true;
			s.drawRgbCpuFallback = s.vpUploadedRgbCpuFallback;
			s.dejudderRgbLuma = nullptr;
			reportYcbcrIngress();
			return 1;
		}
		const int chromaHeight = lossless422Upload ? height : (height + 1) / 2;
		const size_t p010RowBytes = static_cast<size_t>(width) * sizeof(uint16_t);
		if (s.TakeNextPlanes(
			convertedPayload,
			s.drawSourceSequence,
			width,
			height,
			chromaHeight,
			p010RowBytes,
			state.invertedVertical,
			image.planes))
		{
			image.num_planes = 2;
			s.dejudderRgbLuma = nullptr;
			reportYcbcrIngress();
			return 1;
		}
	}

	if (!payloadRaw)
	{
		// Single-upload EarlyUpload consume path for native planar P010 / P210: when the frame
		// already landed on the GPU via EarlyUpload, unpack it directly on the GPU into
		// s.textures[0..1] (R16 / RG16) and return 1 so Bill's render-thread pl_upload_plane is
		// skipped completely (one upload total, zero duplicate upload at every resolution).
		// If the early slot is absent/late or unpack declines, fall through (return 0) to Bill's
		// render-thread pl_upload_plane cleanly (still a single upload).
		if (!nativeRgbUpload && !state.dolbyVisionTunnel && s.d3d11 &&
			!s.nativePlanarEarlyUnpackDisabled.load(std::memory_order_acquire) &&
			convertedPayload && Vpv::Capture::IsNativePlanarEarly(*convertedPayload))
		{
			const Vpv::Capture::PayloadExtension* const planarCap =
				Vpv::Capture::CaptureOf(*convertedPayload);
			if (planarCap && GpuCaptureUnpack::SupportsTwoPlane(planarCap->rawEncoding))
			{
				EarlyUpload::Slot* slot = nullptr;
				const double uploadCpuStart = PassTimerHook::Hook::NowMs();
				ImplState::EarlyTake take;
				const pl_tex early = VpvImpl::EarlyTexture(s, *convertedPayload, slot, &take);
				if (early)
				{
					if (!s.captureUnpack)
						s.captureUnpack = std::make_unique<GpuCaptureUnpack>(s.log, s.d3d11->gpu);
					pl_tex planes[2] = { s.textures[0], s.textures[1] };
					const bool unpacked = s.captureUnpack->Unpack(
						planarCap->rawEncoding,
						nullptr,
						planarCap->rawRowBytes,
						width,
						height,
						planes,
						early);
					// Always write back recreated plane handles even if PassDetailed failed so
					// s.textures[0..1] never dangle after pl_tex_recreate freed the old textures.
					s.textures[0] = planes[0];
					s.textures[1] = planes[1];
					if (slot)
						s.earlyUpload->Used(*slot);
					VpvImpl::BookUploadTimers(s, early, take, uploadCpuStart);
					if (unpacked)
					{
						image.planes[0] = pl_plane{};
						image.planes[0].texture = planes[0];
						image.planes[0].components = 1;
						image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
						image.planes[0].shift_x = 0.0f;
						image.planes[0].shift_y = 0.0f;
						image.planes[0].flipped = state.invertedVertical;
						image.planes[1] = pl_plane{};
						image.planes[1].texture = planes[1];
						image.planes[1].components = 2;
						image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
						image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
						image.planes[1].shift_x = 0.0f;
						image.planes[1].shift_y = 0.0f;
						image.planes[1].flipped = state.invertedVertical;
						image.num_planes = 2;
						s.dejudderRgbLuma = nullptr;
						reportYcbcrIngress();
						return 1;
					}
					s.nativePlanarEarlyUnpackDisabled.store(true, std::memory_order_release);
					const std::string unpackErr = s.captureUnpack->Error();
					const std::string reason = unpackErr.empty()
						? std::string("native planar early unpack disabled for session: unknown error")
						: std::string("native planar early unpack disabled for session: ") + unpackErr;
					// VPV-FALLBACK capture GPU unpack: reported via s.EngageFallback on next line
					DebugLog::Log("Capture path gpu: %s", reason.c_str());
					s.EngageFallback("capture GPU unpack", reason);
				}
				else
				{
					VpvImpl::BookUploadTimers(s, nullptr, take, uploadCpuStart);
				}
			}
		}
		// R10b / R10l with native_rgb_ingest off (or after GPU unpack failure): Bill's native RGB
		// path skips the conversion thread and D3D11 cannot upload packed 10-bit R10b/R10l directly
		// via pl_upload_plane; convert to 2-plane P010 on the CPU instead.
		if (nativeRgbUpload && !state.dolbyVisionTunnel &&
			videoFrame.GetData() &&
			!GpuRgbUnpack::Is8Bit(state.videoFrameEncoding) &&
			GpuRgbUnpack::Supports(state.videoFrameEncoding))
		{
			if (s.UnpackRgbFrameOnCpu(videoFrame, state.videoFrameEncoding, state) &&
				VpvLvrHelpers::UploadRgbCpuFallbackPlanes(s, state, width, height, image))
			{
				setIngressStatus("P010 (CPU conversion)");
				return 1;
			}
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		clearUploadedPlanes();
		return 0;
	}

	// Native RGB raw GPU unpack (R12B / R12L / r210 / R10b / R10l / ARGB / BGRA)
	const bool rgbRawFrame = !state.dolbyVisionTunnel &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	if (rgbRawFrame)
	{
		if (!s.UnpackRgbPayload(
			*convertedPayload,
			width,
			height,
			state.colorspace == ColorSpace::BT_2020,
			s.textures[0],
			s.rgbIngestLuma))
		{
			// A frame queued as raw RGB before the GPU unpack failed: the session's CPU route for it, not a dropped frame.
			const int fallback = VpvLvrHelpers::RgbCpuFallbackUpload(s, state, *convertedPayload, width, height, image);
			if (fallback != 0)
			{
				if (fallback > 0)
					setIngressStatus("P010 (CPU fallback after GPU unpack failure)");
				else
					clearUploadedPlanes();
				return fallback > 0 ? 1 : 0;
			}
			DebugLog::Log("VP-V native RGB raw GPU unpack failed; aborting frame upload");
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		image.planes[0] = pl_plane{};
		image.planes[0].texture = s.textures[0];
		image.planes[0].components = 3;
		image.planes[0].component_mapping[0] = PL_CHANNEL_R;
		image.planes[0].component_mapping[1] = PL_CHANNEL_G;
		image.planes[0].component_mapping[2] = PL_CHANNEL_B;
		image.planes[0].flipped = state.invertedVertical;
		image.num_planes = 1;
		const VideoFrameEncoding enc = Vpv::Capture::RawEncodingOf(*convertedPayload);
		VpvLvrHelpers::SetKernelRgbRepr(image, enc, s.EffectiveDrawRgbRange());
		s.drawUploadedRgbRaw = true;
		s.dejudderRgbLuma = s.rgbIngestLuma;
		s.dejudderRgbBt2020 = state.colorspace == ColorSpace::BT_2020;
		s.dejudderRgbBt601 = (state.colorspace == ColorSpace::REC_601_525 ||
			state.colorspace == ColorSpace::REC_601_576 ||
			state.colorspace == ColorSpace::REC_601_625);
		setIngressStatus("native RGB 4:4:4 (GPU unpack)");
		return 1;
	}
	if (nativeRgbUpload)
	{
		clearUploadedPlanes();
		return 0;
	}

	// Raw YCbCr (v210/UYVY/HDYC) or Dolby Vision tunnel GPU unpack
	pl_tex planes[2] = { s.textures[0], s.textures[1] };
	const bool unpacked = payloadDvRaw ?
		VpvImpl::UnpackDolbyVisionPayload(s, *convertedPayload, width, height, planes, true) :
		s.UnpackRawPayload(*convertedPayload, width, height, planes, true);
	if (unpacked)
	{
		s.textures[0] = planes[0];
		s.textures[1] = planes[1];
		image.planes[0] = pl_plane{};
		image.planes[0].texture = planes[0];
		image.planes[0].components = 1;
		image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		image.planes[0].flipped = state.invertedVertical;
		image.planes[1] = pl_plane{};
		image.planes[1].texture = planes[1];
		image.planes[1].components = 2;
		image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		image.planes[1].flipped = state.invertedVertical;
		image.num_planes = 2;
		s.dejudderRgbLuma = nullptr;
		if (payloadDvRaw)
		{
			setIngressStatus(
				std::string("Dolby Vision RGB tunnel (12-bit 4:2:2) [GPU unpack]") +
				s.dvStage.IngressSuffix(dvMeta));
		}
		else
		{
			setIngressStatus("P210 (4:2:2, GPU unpack)");
		}
		return 1;
	}

	// DV tunnel CPU fallback when GPU unpack failed on an already-raw DV payload.
	if (payloadDvRaw &&
		s.UnpackDolbyVisionOnCpu(*convertedPayload, width, height, s.dvFallbackPixels))
	{
		const size_t yStride = static_cast<size_t>(width) * 2;
		// PRECISION-OK 119#1: byte pointer to 16-bit UNORM planar buffer (pixel_stride=2, component_size=16)
		const uint8_t* yPtr = s.dvFallbackPixels.data();
		const uint8_t* uvPtr = yPtr + yStride * static_cast<size_t>(height);
		struct pl_plane_data yData{};
		yData.type = PL_FMT_UNORM;
		yData.pixel_stride = 2;
		yData.row_stride = yStride;
		yData.width = width;
		yData.height = height;
		yData.pixels = yPtr;
		yData.component_size[0] = 16;
		yData.component_map[0] = PL_CHANNEL_Y;
		struct pl_plane_data uvData{};
		uvData.type = PL_FMT_UNORM;
		uvData.pixel_stride = 4;
		uvData.row_stride = yStride;
		uvData.width = width / 2;
		uvData.height = height;
		uvData.pixels = uvPtr;
		uvData.component_size[0] = 16;
		uvData.component_size[1] = 16;
		uvData.component_map[0] = PL_CHANNEL_CB;
		uvData.component_map[1] = PL_CHANNEL_CR;
		if (pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &yData) &&
			pl_upload_plane(s.d3d11->gpu, &image.planes[1], &s.textures[1], &uvData))
		{
			image.num_planes = 2;
			image.planes[0].shift_x = 0.0f;
			image.planes[0].shift_y = 0.0f;
			image.planes[0].flipped = state.invertedVertical;
			image.planes[1].shift_x = 0.0f;
			image.planes[1].shift_y = 0.0f;
			image.planes[1].flipped = state.invertedVertical;
			s.dejudderRgbLuma = nullptr;
			setIngressStatus(
				std::string("Dolby Vision RGB tunnel (12-bit 4:2:2) [CPU unpack fallback]") +
				s.dvStage.IngressSuffix(dvMeta));
			return 1;
		}
	}
	DebugLog::Log("VP-V raw/DV GPU unpack failed; aborting frame upload");
	clearUploadedPlanes();
	image.num_planes = 0;
	return -1;
}

namespace
{
	void ForgetUploadedReprOnOriginal(const void* h)
	{
		if (VpvHostAccess::ImplState* s = VpvHostStore::FindImpl(h))
			s->vpUploadedRepr = VpvUploadedRepr{};
	}
}

// VPV-GATED
void VpvHostAccess::FinishUploadedImageRepr(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	bool tunnelRgbFallback,
	pl_frame& image)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return ForgetUploadedReprOnOriginal(h);
	ImplState* s = VpvHostStore::FindImpl(h);
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	// A-1: Bill's batch restored the planes of an earlier upload (no VP-V upload attempt this draw). The record says what
	// that texture is; a match re-applies its repr exactly as the upload frame did, anything else keeps Bill's repr.
	const VpvUploadedRepr* const rec = s && !s->drawUploadAttempted && s->vpUploadedRepr.valid &&
		image.num_planes == s->vpUploadedRepr.planes && image.planes[0].texture == s->vpUploadedRepr.tex0
		? &s->vpUploadedRepr : nullptr;
	bool rangeNotApplied = false;
	const VideoFrameSampleRange preOverrideSampleRange =
		image.repr.levels == PL_COLOR_LEVELS_FULL
			? VideoFrameSampleRange::FULL
			: VideoFrameSampleRange::LIMITED;
	if (tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l))
	{
		image.repr.bits.sample_depth = 8;
		image.repr.bits.color_depth = 8;
		image.repr.bits.bit_shift = 0;
	}
	else
	{
		// "GPU-unpacked RGB" is what the kernel produced this draw (drawUploadedRgbRaw), not that the payload is raw: a raw
		// frame queued before a GPU failure is the CPU fallback's P010 or Bill's native upload, with their own repr.
		const bool rgbRawUpload = !state.dolbyVisionTunnel && s && (rec ? rec->rgbRaw :
			(s->drawUploadAttempted && s->drawUploadedRgbRaw &&
			convertedPayload && Vpv::Capture::IsRaw(*convertedPayload) &&
			GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload))));
		const bool cpuFallbackRepr = s && (rec ? rec->cpuFallback : (s->drawUploadAttempted && s->drawRgbCpuFallback));
		if (rgbRawUpload)
		{
			// The kernel's texture carries the override in its repr (levels, depth and shift together).
			const VideoFrameEncoding enc = rec ? rec->rgbEncoding : Vpv::Capture::RawEncodingOf(*convertedPayload);
			VpvLvrHelpers::SetKernelRgbRepr(image, enc, rec ? rec->rgbRange : s->EffectiveDrawRgbRange());
		}
		else if (cpuFallbackRepr)
		{
			// The in-flight frame's P010 from Bill's formatter: its own levels and bits; when Bill's
			// nativeRgbUpload path had tagged repr.sys as RGB (R10b / R10l), restore the YCbCr matrix
			// matching state.colorspace for the 2-plane P010 upload.
			if (image.num_planes == 2 && image.repr.sys == PL_COLOR_SYSTEM_RGB)
			{
				switch (state.colorspace)
				{
				case ColorSpace::REC_601_525:
				case ColorSpace::REC_601_576:
				case ColorSpace::REC_601_625:
					image.repr.sys = PL_COLOR_SYSTEM_BT_601;
					break;
				case ColorSpace::BT_2020:
					image.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
					break;
				default:
					image.repr.sys = PL_COLOR_SYSTEM_BT_709;
					break;
				}
			}
			const VideoFrameFormatterOutputContract& cc = rec ? rec->cpuContract : s->drawRgbCpuContract;
			image.repr.levels = cc.sampleRange == VideoFrameSampleRange::FULL
				? PL_COLOR_LEVELS_FULL
				: PL_COLOR_LEVELS_LIMITED;
			image.repr.bits.sample_depth = 16;
			image.repr.bits.color_depth = cc.colorDepth;
			image.repr.bits.bit_shift = cc.bitShift;
		}
		// Compute AFTER cpuFallbackRepr restores image.repr.sys so R10b/R10l CPU P010 fallback is
		// never misclassified as Bill's native RGB upload when applying source_range.
		const bool nativeRgbUploaded = !state.dolbyVisionTunnel && !cpuFallbackRepr &&
			image.repr.sys == PL_COLOR_SYSTEM_RGB;
		// DirectShow file nominal range (DXVA2_NominalRange_0_255 / 16_235) applies when source_range
		// is auto; explicit user source_range overrides below still take precedence.
		if (!state.dolbyVisionTunnel && s && !s->pipelineSlots.OriginalPathway() &&
			s->vpvSettings.sourceRange == "auto" &&
			s->drawFileNominalRange != FileFrameTiming::kNominalRangeUnknown &&
			!rgbRawUpload && !cpuFallbackRepr)
		{
			if (s->drawFileNominalRange == FileFrameTiming::kNominalRangeFull)
				image.repr.levels = PL_COLOR_LEVELS_FULL;
			else if (s->drawFileNominalRange == FileFrameTiming::kNominalRangeLimited)
				image.repr.levels = PL_COLOR_LEVELS_LIMITED;
		}
		// source_range full / limited: honor the captured codes' range across all non-DV-tunnel
		// formats whose uploaded picture still carries them (P010, P210, V210, UYVY, HDYC,
		// native-RGB, and GPU-RGB-unpack). RGB converted on the CPU to 4:2:0 was converted with
		// the format's range: leave untouched and log once.
		if (!state.dolbyVisionTunnel && s && !s->pipelineSlots.OriginalPathway() &&
			s->vpvSettings.sourceRange != "auto")
		{
			const bool cpuRgb = !nativeRgbUploaded && !rgbRawUpload &&
				GpuRgbUnpack::Supports(state.videoFrameEncoding);
			if (!cpuRgb && !rgbRawUpload)
			{
				image.repr.levels = s->vpvSettings.sourceRange == "full"
					? PL_COLOR_LEVELS_FULL
					: PL_COLOR_LEVELS_LIMITED;
			}
			else if (cpuRgb)
			{
				rangeNotApplied = true;
			}
		}
	}
	// The row follows the state every frame it can change: engaged while the override is dropped, released on every other frame.
	if (s && (rangeNotApplied || s->sourceRangeRowEngaged))
	{
		s->SyncFallback(FallbackCatalog::SourceRangeOverride(
			rangeNotApplied, s->vpvSettings.sourceRange, state.videoFrameEncoding,
			s->vpvSettings.nativeRgbIngest, s->rgbGpuFailed.load(std::memory_order_acquire)));
		s->sourceRangeRowEngaged = rangeNotApplied;
	}

	if (!s || s->pipelineSlots.OriginalPathway() || !s->drawUploadAttempted)
		return;
	// Recorded at every VP-V upload attempt (overwritten each time); Bill's restore of these planes re-reads it above.
	const GpuRgbUnpack::RangeOverride effectiveUploadedRgbRange = s->EffectiveDrawRgbRange();
	s->vpUploadedRepr = VpvUploadedRepr{ true, image.planes[0].texture, image.num_planes, s->drawUploadedRgbRaw,
		s->drawUploadedRgbRaw && convertedPayload ? Vpv::Capture::RawEncodingOf(*convertedPayload) : VideoFrameEncoding::UNKNOWN,
		effectiveUploadedRgbRange, s->drawRgbCpuFallback, s->drawRgbCpuContract };
	if (!s->drawUploadReused && !s->drawNativeRgbUpload && !s->drawUploadedRgbRaw &&
		image.num_planes == 2)
	{
		s->vpUploadedPlanes[0] = image.planes[0];
		s->vpUploadedPlanes[1] = image.planes[1];
		s->vpUploadedSequence = s->drawSourceSequence;
		s->vpUploadedGeneration = s->currentFrameGeneration;
		s->vpUploadedRgbCpuFallback = s->drawRgbCpuFallback;
	}
	const bool interlaced = state.displayMode && state.displayMode->IsInterlaced();
	const double sourceHz = s->SourceRateHz(state);
	if (s->drawUploadedRgbRaw && convertedPayload)
	{
		s->dejudderRgbLuma = s->rgbIngestLuma;
		s->dejudderRgbBt2020 = state.colorspace == ColorSpace::BT_2020;
		s->dejudderRgbBt601 = (state.colorspace == ColorSpace::REC_601_525 ||
			state.colorspace == ColorSpace::REC_601_576 ||
			state.colorspace == ColorSpace::REC_601_625);
		const GpuRgbUnpack::RangeOverride effectiveDrawRgbRange = effectiveUploadedRgbRange;
		VideoFrameFormatterOutputContract dejudderContract = convertedPayload->contract;
		dejudderContract.sampleRange = GpuRgbUnpack::Repr(Vpv::Capture::RawEncodingOf(*convertedPayload), effectiveDrawRgbRange).full
			? VideoFrameSampleRange::FULL
			: VideoFrameSampleRange::LIMITED;
		s->UpdateDejudderEstimate(
			s->dejudderNextConvertedPayload, convertedPayload, dejudderContract,
			s->drawWidth, s->drawHeight, 0, 0, false, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, !s->vpvSettings.dejudderWarpRendered,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
	else if (s->drawNativeRgbUpload)
	{
		s->dejudderRgbLuma = nullptr;
		s->UpdateDejudderEstimate(
			nullptr, nullptr, VideoFrameFormatterOutputContract{},
			s->drawWidth, s->drawHeight, 0, 0, false, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, true,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
	else
	{
		s->dejudderRgbLuma = nullptr;
		const bool hasNonPlanarEarlyConverted = convertedPayload &&
			!Vpv::Capture::IsNativePlanarEarly(*convertedPayload);
		VideoFrameFormatterOutputContract contract{};
		if (hasNonPlanarEarlyConverted)
		{
			contract = convertedPayload->contract;
		}
		else
		{
			contract.sampleRange = preOverrideSampleRange;
			contract.colorDepth = static_cast<uint8_t>(image.repr.bits.color_depth);
			contract.bitShift = static_cast<uint8_t>(image.repr.bits.bit_shift);
		}
		contract.sampleRange = (image.repr.levels == PL_COLOR_LEVELS_FULL)
			? VideoFrameSampleRange::FULL
			: VideoFrameSampleRange::LIMITED;
		const int chromaHeight = s->lastLossless422Upload
			? s->drawHeight
			: (s->drawHeight + 1) / 2;
		const std::shared_ptr<const VpvHostAccess::ImplState::ConvertedPayload> estimateCurrentPayload =
			hasNonPlanarEarlyConverted ? convertedPayload : nullptr;
		s->UpdateDejudderEstimate(
			s->dejudderNextConvertedPayload, estimateCurrentPayload, contract,
			s->drawWidth, s->drawHeight, s->drawRowBytes, chromaHeight,
			s->lastLossless422Upload, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, false,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
}

// VPV-GATED
bool VpvHostAccess::StageVpPhaseFrame(
	void* h,
	uint64_t sourceSequence,
	const pl_frame& image,
	bool nativeRgbUpload,
	bool lossless422Upload)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	ImplState& s = VpvHostStore::ImplOf(h);
	if (s.vpTimelineActive)
	{
		s.vpOutputPhase = s.vpPlannedDrawIndex < s.vpPlannedPhases.size()
			? s.vpPlannedPhases[s.vpPlannedDrawIndex]
			: 0.0;
		++s.vpPlannedDrawIndex;
	}
	return s.VpStageBFrame(
		sourceSequence,
		s.dejudderNextSourceSequence,
		!nativeRgbUpload && !s.drawUploadedRgbRaw,
		lossless422Upload,
		image.repr.levels == PL_COLOR_LEVELS_FULL);
}

// VPV-GATED
void VpvHostAccess::AdjustPresentSample(
	void* h,
	AlphaDxgiPresentationSample& sample,
	IDXGISwapChain* nativeSwapchain)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	if (!sample.available)
		return;
	const ImplState* s = VpvHostStore::FindImpl(h);
	if (s)
		s->AdjustSampleForDejudderExtras(sample, nativeSwapchain);
}

// VPV-GATED
void VpvHostAccess::OnEntrance(
	void* h,
	pl_frame& renderImage,
	pl_frame& target,
	const pl_frame& image,
	uint64_t sourceSequence,
	double captureRateHz,
	const VideoState& state,
	const void* convertedPayloadPtr,
	const VideoFrame& videoFrame,
	VideoConversionOverride videoConversionOverride)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return DrainOriginalPathwayRenderThreadIfPending(h);
	ImplState& s = VpvHostStore::ImplOf(h);
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
	// F53: obey preserve_extended_range on the VP-V pathway; Original stays strictly false above.
	pl_vpv_set_limited_range_btb_wtw(s.vpvSettings.preserveExtendedRange);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
	pl_vpv_set_dark_scene_peak_clamp(true);
#endif
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	// D-S6 (F99): anchor entranceStartQpc to dequeuedRenderStartQpc (stamped before upload + scene analysis)
	// so s.lastRenderMs and AfterPresent workMs count upload and scene analysis as well as entrance + draw.
	int64_t dequeuedStartQpc = 0;
	if (s.ownerRenderer)
	{
		if (RendererState* rs = VpvHostStore::FindRenderer(s.ownerRenderer))
		{
			std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
			rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
			if (rs->m_queueFlight.dequeuedRenderInFlight && rs->m_queueFlight.dequeuedRenderStartQpc > 0)
				dequeuedStartQpc = rs->m_queueFlight.dequeuedRenderStartQpc;
		}
	}
	s.entranceStartQpc = dequeuedStartQpc > 0 ? dequeuedStartQpc : PerformanceCounterNow();
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(s);
	if (s.pipelineSlots.OriginalPathway())
		return DrainOriginalPathwayRenderThreadIfPending(h);
	s.ResolveAndApplyOutputDepth(target, nullptr);
	// PROD-BUG-EDGE-BLANKING-UNAPPLIED + SWEEP2B-12: reset per-frame idempotence stamp at OnEntrance and
	// apply VP-V viewport edge blanking (blank_left/top/right/bottom) to target.crop so blanked panel
	// edges remain part of the cleared black matte across cold NLS fallback, StartupCropHold, retries, and extras.
	s.hasEdgeBlankedCrop = false;
	s.ApplyEdgeBlankingToTargetCrop(target);

	// L2 stage A mark: everything since the dequeue (scene analysis, the raw / DV upload, the settings) is charged here.
	s.shaderCompile.Mark(s.cache, "before entrance (dequeue, upload, scene analysis)");
	s.currentFrameCounter = videoFrame.GetCounter();
	s.passTimerHook.BeginFrame();
	s.passTimerHook.CpuBegin();

	// Retires A3-R5 cleanly: refresh per-frame VP-V facts under renderMutex.
	s.contentIntent->Configure(
		s.vpvSettings.intentContent,
		s.vpvSettings.intentContentHoldSeconds);
	s.ConfigureIntentInterpreter();
	if (s.ownerRenderer)
	{
		RendererState* rs = VpvHostStore::FindRenderer(s.ownerRenderer);
		if (rs)
		{
			s.pulldownFilmHz = rs->m_currentFrameMeta.filmHz;
			s.fileFrameSource = rs->m_currentFrameMeta.fileFrame;
			s.pulldownCadence = rs->m_pulldownCadence.load(std::memory_order_relaxed);
			s.pulldownAcquiring = rs->m_pulldownAcquiring.load(std::memory_order_relaxed);
			s.pulldownSkipped = rs->m_pulldownSkipped.load(std::memory_order_relaxed);
		}
	}
	s.dejudderExtras.vpPlanInterlaced =
		state.displayMode && state.displayMode->IsInterlaced();
	const bool rawRgb = !state.dolbyVisionTunnel &&
		s.vpvSettings.nativeRgbIngest &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	const bool billNativeRgb = !state.dolbyVisionTunnel &&
		videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
		AlphaCanUseNativeRgbUpload(state.videoFrameEncoding);
	const bool dvSdrFallback = state.dolbyVisionTunnel && convertedPayload &&
		(DolbyVisionTunnelSdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby) ||
		 (s.vpvSettings.dvTunnelFixes &&
		  DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby)));
	s.dejudderExtras.vpPlanNativeRgb = rawRgb || billNativeRgb || dvSdrFallback;
	const Vpv::Capture::PayloadExtension* const capExt =
		convertedPayload ? Vpv::Capture::CaptureOf(*convertedPayload) : nullptr;
	ApplySubsampledChromaLocation(renderImage, s.dejudderExtras.vpPlanNativeRgb, state, capExt);

	const double cropSpanX = (std::isfinite(renderImage.crop.x0) && std::isfinite(renderImage.crop.x1))
		? std::fabs(static_cast<double>(renderImage.crop.x1) - static_cast<double>(renderImage.crop.x0)) : 0.0;
	const double cropSpanY = (std::isfinite(renderImage.crop.y0) && std::isfinite(renderImage.crop.y1))
		? std::fabs(static_cast<double>(renderImage.crop.y1) - static_cast<double>(renderImage.crop.y0)) : 0.0;
	const int width = RampMath::ClampFiniteFloorToInt(cropSpanX, 0, (std::numeric_limits<int>::max)() / 2);
	const int height = RampMath::ClampFiniteFloorToInt(cropSpanY, 0, (std::numeric_limits<int>::max)() / 2);
	const double nominalSourceRateHz = s.SourceRateHz(state);
	// F11/F141: normalize captureRateHz to locked pulldownFilmHz across all OnEntrance consumers.
	captureRateHz = ImplState::EffectiveCaptureRateHz(s, captureRateHz, nominalSourceRateHz);
	// F-03: stage template-expanded vp_NLS*.glsl into bridged nlsShaderSource before PrepareNlsPipeline runs
	// so background warm-up compiles the exact VP-V shader (restored on Original / OnShaderSelection).
	{
		CustomHookChain::TemplateValues nlsTemplates;
		nlsTemplates.outputWidth = RampMath::ClampFiniteSpanToInt(target.crop.x0, target.crop.x1, false);
		nlsTemplates.outputHeight = RampMath::ClampFiniteSpanToInt(target.crop.y0, target.crop.y1, false);
		nlsTemplates.sigmaDeltaGrids = s.vpvSettings.efficiencyFixes;
		nlsTemplates.sourceWidth = width;
		nlsTemplates.sourceHeight = height;
		nlsTemplates.refreshHz = s.customHookRefreshHz;
		nlsTemplates.sourceFps = nominalSourceRateHz;
		const std::map<std::string, std::string> nlsFixed = s.bill.FixedNlsParameters(s.nlsRule);
		Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
			&s, s.nlsShaderSource, s.nlsRule, nlsFixed, nlsTemplates,
			&VpvHostInternal::ReadUserShader);
	}
	if (s.grainSeparationHost.Active())
	{
		s.OfferGrainSeparationFrame(
			renderImage,
			sourceSequence,
			nominalSourceRateHz > 0.0 ? nominalSourceRateHz : captureRateHz,
			videoFrame.IsSourceDiscontinuity());
	}
	if (!s.pipelineSlots.OriginalPathway())
		FrameQuiet::Deferred::ForThisThread().PreArm(s.d3d11 ? s.d3d11->gpu : nullptr);
	RendererExtension::NotifyEntrance(
		&s,
		static_cast<int64_t>(sourceSequence),
		static_cast<int64_t>(s.dejudderNextSourceSequence),
		static_cast<int64_t>(s.lastRenderLockedGeneration),
		&renderImage,
		&target,
		width,
		height,
		s.drawCadenceRepeat,
		captureRateHz > 0.0 ? captureRateHz : nominalSourceRateHz);
	s.PlanEntrance(
		renderImage,
		target,
		image,
		sourceSequence,
		captureRateHz,
		nominalSourceRateHz,
		state);
	// Sync EarlyUpload for native planar P010/P210 AFTER NotifyEntrance + PlanEntrance so any
	// active Tier::T1 consumers declare VRAM first and EarlyUploadPolicy observes real DXGI usage
	// across all formats/resolutions (independent of which processing modules are enabled).
	// EarlyUpload::Open runs asynchronously on the early-upload worker so Frame 1 incurs zero
	// D3D11CreateDevice render-thread stall and Frame 2+ already has the upload device open.
	if (!s.pipelineSlots.OriginalPathway() && s.d3d11 && state.displayMode &&
		IsNativePlanarUpload(state.videoFrameEncoding, videoConversionOverride, state.dolbyVisionTunnel))
	{
		VpvImpl::SyncEarlyUpload(s, static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(state)));
	}
	s.shaderCompile.Mark(s.cache, "entrance planner (analysis lane, source analysis, entrance params)");   // L2 stage A mark
}

bool VpvHostAccess::IsOriginalPathway(const void* h) noexcept
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	return !s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway();
}

// VPV-GATED
void VpvHostAccess::AfterRender(
	void* h,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	bool rendered,
	bool retried,
	uint32_t errors)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return DrainOriginalPathwayRenderThreadIfPending(h);
	ImplState& s = VpvHostStore::ImplOf(h);
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
	// F53: obey preserve_extended_range on the VP-V pathway; Original stays strictly false above.
	pl_vpv_set_limited_range_btb_wtw(s.vpvSettings.preserveExtendedRange);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
	pl_vpv_set_dark_scene_peak_clamp(true);
#endif
	static const LARGE_INTEGER kRenderQpcFreq = []() {
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		return f;
	}();
	if (s.entranceStartQpc > 0 && kRenderQpcFreq.QuadPart > 0)
	{
		s.lastRenderMs = static_cast<double>(PerformanceCounterNow() - s.entranceStartQpc) * 1000.0 /
			static_cast<double>(kRenderQpcFreq.QuadPart);
	}
	s.lastRenderLockedGeneration = frameGeneration;
	if (retried)
	{
		if (s.vpNlsHook != nullptr)
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&s, s.vpNlsHook);
		s.SyncFallback(FallbackCatalog::GeometrySafeFit(true));
		s.dejudderExtras.dejudderCache.Invalidate();
		s.dejudderExtras.dejudderGeometryValid = false;
		s.dejudderExtras.dejudderGeometry.numHolds = 0;
		s.dejudderExtras.dejudderNlsRetrySequence = sourceSequence;
	}
	else if (s.nlsPreparationFailed.load(std::memory_order_acquire))
	{
		// Rule 4: background NLS shader preparation failed and Bill fell back to
		// "NLS: Safe fit (preparation unavailable)" before NlsHookRecovery::Render;
		// surface the exact "geometry" fallback instead of leaving Fallbacks engaged: none.
		s.SyncFallback(FallbackCatalog::GeometrySafeFit(true));
	}
	else if (!Vpv::RendererHost::IsVpNlsSafeFitLatched(&s))
	{
		s.SyncFallback(FallbackCatalog::GeometrySafeFit(false));
	}
	s.repeatReuse.NoteRendered(s.repeatReuse.Key(), rendered && !retried);
	// B1/F85: pin already-published kP10gGrainLevel AFTER this frame's readers ran (read-only TryReadPublishedGpu:
	// never fills, never latches splitLaw) so the next pair's matcher Estimate reuses it without pre-latching Single.
	// Surface "grain unknown" visibly on screen via FallbackStatus when the matcher has run without a grain level.
	if (s.dejudder != nullptr)
	{
		if (rendered && sourceSequence != 0)
		{
			if (const std::shared_ptr<VpSkeleton::SkeletonMemo> fm = s.vectorEngine.SkeletonMemoFor(sourceSequence))
				s.dejudder->RetainPublishedGrainLevel(fm.get(), sourceSequence);
		}
		const std::string& gStatus = s.dejudder->LastGrainStatus();
		if (!s.dejudder->LastGrainKnown() && !gStatus.empty() && gStatus != "grain unknown (warm-up)" &&
			s.vectorEngine.WorkCounters().matcherEstimates > 0u)
		{
			s.SyncFallback(FallbackCatalog::Engaged("motion.grain_level", gStatus));
		}
		else
		{
			s.SyncFallback(FallbackCatalog::Released("motion.grain_level"));
		}
	}
	else
	{
		s.SyncFallback(FallbackCatalog::Released("motion.grain_level"));
	}
	s.ReportRenderErrors();
	s.dynamicDrive.CollectMeasurements();
	// SchedulerContract R8: withhold optional post-submit GPU gap work while draining a queue backlog
	// (qSize > target), matching AfterPresent's spareBacklogDrain guard.
	bool renderBacklogDrain = false;
	size_t renderQueueDepth = 0;
	if (s.ownerRenderer)
	{
		std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
		const size_t qTarget = s.ownerRenderer->PrefillTargetLocked();
		renderQueueDepth = s.ownerRenderer->m_frameQueue.size();
		renderBacklogDrain = (qTarget > 0u && renderQueueDepth > qTarget);
	}
	VpDiagnostics::RecordRendererFrame(
		DiagnosticHistory::StageRendered,
		s.currentFrameCounter,
		0,
		renderQueueDepth,
		retried ? 1u : 0u,
		s.ownerRenderer ? s.ownerRenderer->m_droppedFrames.load(std::memory_order_relaxed) : 0u,
		s.diagRendererGeneration,
		0u,
		PerformanceCounterNow());
	// Fix soak-shader / L2: AfterPresent always runs (even when !rendered) and is the single authoritative FrameEnd site,
	// so Frame 1's deferred FrameQuiet work is billed to Frame 1 and failed !rendered frames never double-close the window.
	RendererExtension::NotifyAfterRender(
		&s,
		static_cast<int64_t>(sourceSequence),
		static_cast<int64_t>(frameGeneration),
		static_cast<int>(errors),
		retried ? 1 : 0,
		rendered,
		nullptr,
		renderBacklogDrain);
}

unsigned int VpvHostAccess::PlanPresentInterval(void* h)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 1u;
	ImplState& s = VpvHostStore::ImplOf(h);
	if (VpQueueTiming::IsLowLatencyMode(s.EffectiveLatencyMode()))
	{
		// NEVER return 0u (Present(0) tears); hold prior frame on repeat slip via valid DXGI interval [1..4].
		const uint32_t repeatExtra = s.lastLowLatencyRepeatVsyncs.exchange(0u, std::memory_order_acq_rel);
		return static_cast<unsigned int>(1u + (std::min)(repeatExtra, 3u));
	}
	RendererExtension::PresentPlan plan;
	plan.presenter = &s.renderAheadPresenter;
	RendererExtension::PlanPresent(&s, plan);
	return plan.interval;
}

// VPV-GATED
void VpvHostAccess::AfterPresent(
	void* h,
	const pl_frame& renderImage,
	const pl_frame& target,
	const pl_render_params& frameParams,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	bool rendered,
	bool submitted,
	bool cadenceRepeat,
	int64_t swapEndQpc,
	bool targetTimingKnown,
	double& presentationTargetLeadMs,
	double captureRateHz)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	// F11/F141: normalize captureRateHz to locked pulldownFilmHz across all AfterPresent consumers.
	captureRateHz = ImplState::EffectiveCaptureRateHz(s, captureRateHz, s.dejudderSourceHz);
	// 2A.9: surface de-judder unavailable status on native RGB, incompatible plane formats,
	// and the main F10 capture-card case (NoNextFrame when de-judder or interpolation is requested).
	const bool dejudderRequested =
		DejudderPolicy::Configured(s.vpvSettings.dejudderStrength, s.vpvSettings.dejudderStrengthEven) ||
		s.vpvSettings.interpolation != InterpolationPolicy::Mode::Off;
	const bool dejudderSourceUnavailable =
		s.dejudderReason == DejudderPolicy::Reason::NativeRgb ||
		s.dejudderReason == DejudderPolicy::Reason::PlaneFormat ||
		(dejudderRequested && s.dejudderReason == DejudderPolicy::Reason::NoNextFrame);
	s.SyncFallback(FallbackCatalog::DejudderUnavailable(
		dejudderSourceUnavailable,
		s.dejudderReason == DejudderPolicy::Reason::NativeRgb
			? "cannot show in-between pictures from this native RGB capture source yet"
			: (s.dejudderReason == DejudderPolicy::Reason::PlaneFormat
				? "cannot show in-between pictures from this plane format yet"
				: (dejudderRequested && s.dejudderReason == DejudderPolicy::Reason::NoNextFrame
					? "in-between pictures need a future frame in the queue (increase look-ahead delay)"
					: std::string()))));
	// CF-C LUT: Bill's flag (set just before this seam from target.lut) is false while the VP stage applies the LUT
	// (target.lut stays empty), so Ctrl+I, ActiveProfileStatus and Config read the LUT as not attached. Add the VP stage.
	if (bool* attached = s.bill.bridge.calibrationLutAttached)
		*attached = *attached || s.calibrationHost.LutAttached(rendered, false);
	if (!rendered && !s.displayLutParsed && s.displayLutStatus == "Rejected: render error")
		s.SyncFallback(s.calibrationHost.LutDropped(s.displayLutPath));
	s.dejudderExtrasSpentTime = false;
	s.shaderCompile.Mark(s.cache, "post-render before after_present");   // L2 stage A gap mark

	static const LARGE_INTEGER kPresentQpcFreq = []() {
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		return f;
	}();
	const double workMs = (kPresentQpcFreq.QuadPart > 0 && s.entranceStartQpc > 0) ?
		static_cast<double>(swapEndQpc - s.entranceStartQpc) * 1000.0 /
			static_cast<double>(kPresentQpcFreq.QuadPart) :
		0.0;

	if (rendered && submitted &&
		s.dejudderReason == DejudderPolicy::Reason::Active &&
		s.dejudderExtrasAllowed)
	{
		LibplaceboVideoRenderer* owner = s.ownerRenderer;
		std::function<bool()> nextFrameArrived = [owner, frameGeneration]() -> bool {
			if (!owner)
				return true;
			std::lock_guard<std::mutex> queueGuard(owner->m_queueMutex);
			RendererState* rs = VpvHostStore::FindRenderer(owner);
			if (rs && !owner->m_frameQueue.empty())
			{
				const auto it = rs->m_queueFlight.frameMeta.find(owner->m_frameQueue.front().sourceSequence);
				if (it != rs->m_queueFlight.frameMeta.end() && it->second.fileFrame)
				{
					return owner->m_stopRequested ||
						owner->m_frameQueue.front().generation != frameGeneration ||
						rs->FileHeadTicksUntilDueLocked() <= 0;
				}
			}
			return owner->m_stopRequested ||
				owner->m_frameQueue.size() >= owner->PrefillTargetLocked() ||
				(!owner->m_frameQueue.empty() &&
				 owner->m_frameQueue.front().generation != frameGeneration);
		};
		pl_frame extrasTarget = target;
		s.ApplyEdgeBlankingToTargetCrop(extrasTarget);
		Vpv::Dejudder::ExtrasFrame extrasFrame;
		extrasFrame.image = &renderImage;
		extrasFrame.target = &extrasTarget;
		extrasFrame.params = &frameParams;
		extrasFrame.ledMeasurementHook = s.dynamicDrive.MeasurementHookPointer();
		extrasFrame.lossless422 = s.lastLossless422Upload;
		extrasFrame.cadenceRepeat = cadenceRepeat;
		extrasFrame.frameGeneration = frameGeneration;
		extrasFrame.sourceSequence = sourceSequence;
		extrasFrame.pictureProcessingEpoch = s.pictureProcessingEpoch;
		extrasFrame.nextSourceSequence = s.dejudderNextSourceSequence;
		extrasFrame.callbackQpc = s.dejudderArrivalQpc > 0 ?
			s.dejudderArrivalQpc : s.currentCallbackQpc;
		extrasFrame.mainCallQpc = swapEndQpc;
		extrasFrame.captureRateHz = captureRateHz > 0.0 ? captureRateHz : s.dejudderSourceHz;
		extrasFrame.renderMs = s.lastRenderMs;
		extrasFrame.workMs = workMs;
		extrasFrame.nextFrameArrived = &nextFrameArrived;
		extrasFrame.swapEndQpc = swapEndQpc;
		FastObjects::FastObjectTrackSet extrasFastObjects;
		if (s.fastObjectsHost.Active() && s.fastObjectsHost.TrackSetForFrame(sourceSequence, extrasFastObjects))
			extrasFrame.fastObjects = &extrasFastObjects;
		s.diagExtrasCounter = s.currentFrameCounter;
		s.diagExtrasSequence = sourceSequence;
		s.dejudderExtrasSpentTime = VpvLvrHelpers::PresentDejudderExtrasImpl(s, extrasFrame);
	}
	else
	{
		s.dejudderPredictedVsync = 0.0;
		if (rendered && submitted && s.vectorDemand.mode != VectorDemand::Mode::Off)
		{
			s.BuildSigmaDeltaVectorsWithoutExtras(
				sourceSequence,
				s.dejudderNextSourceSequence);
		}
	}
	s.shaderCompile.Mark(s.cache, "after_present extras/vectors");   // L2 stage A gap mark

	const auto kind = !(rendered && submitted) ?
		RendererExtension::AfterPresentKind::Plain :
		(s.dejudderReason == DejudderPolicy::Reason::Active && s.dejudderExtrasAllowed) ?
			RendererExtension::AfterPresentKind::AfterLastExtra :
			RendererExtension::AfterPresentKind::NoExtras;
	const double effectiveCaptureHz = captureRateHz > 0.0 ? captureRateHz : s.dejudderSourceHz;
	if (kind == RendererExtension::AfterPresentKind::NoExtras)
		s.UpdateRenderAheadBudget(effectiveCaptureHz);

	// SchedulerContract R8 ("no slot or overload action may skip, repeat or delay a presentation"):
	// when the frame queue is already above its steady target (backlog drain active), signal
	// PostPresentSpare to withhold optional spare work until the queue drains back to <= target.
	bool spareBacklogDrain = false;
	size_t presentQueueDepth = 0;
	if (s.ownerRenderer)
	{
		std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
		const size_t qTarget = s.ownerRenderer->PrefillTargetLocked();
		presentQueueDepth = s.ownerRenderer->m_frameQueue.size();
		spareBacklogDrain = (qTarget > 0u && presentQueueDepth > qTarget);
	}
	s.renderAheadPresenter.spareBacklogDrain = spareBacklogDrain;
	presentationTargetLeadMs = Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(
		&s,
		false,
		sourceSequence,
		frameGeneration,
		kind,
		s.renderAheadPresenter,
		s.swapchain,
		s.RenderAheadActive(),
		captureRateHz > 0.0 ? captureRateHz : s.dejudderSourceHz,
		s.renderLoadDisplayRefreshHz.load(std::memory_order_acquire),
		s.presentationTelemetry.Snapshot().measuredDisplayHz,
		rendered,
		submitted,
		cadenceRepeat,
		s.dejudderExtrasSpentTime,
		swapEndQpc,
		targetTimingKnown,
		presentationTargetLeadMs,
		s.lastRenderMs,
		effectiveCaptureHz);
	s.renderAheadPresenter.spareBacklogDrain = false;
	if (rendered && submitted)
	{
		VpDiagnostics::PresentedFacts pf;
		pf.swapEndQpc = swapEndQpc;
		pf.counter = s.currentFrameCounter;
		pf.sourceTimestamp = s.hasDequeuedTimingTimestamp.load(std::memory_order_acquire)
			? s.dequeuedTimingTimestamp.load(std::memory_order_acquire)
			: 0;
		pf.qpcFrequency = kPresentQpcFreq.QuadPart;
		pf.targetTimingKnown = targetTimingKnown;
		pf.targetLeadMs = presentationTargetLeadMs;
		pf.queueDepth = presentQueueDepth;
		pf.renderMs = s.lastRenderMs;
		pf.callbackQpc = s.dejudderArrivalQpc > 0 ? s.dejudderArrivalQpc : s.currentCallbackQpc;
		pf.interpolated = (s.dejudderReason == DejudderPolicy::Reason::Active && s.dejudderExtrasAllowed);
		pf.renderAhead = s.RenderAheadActive();
		pf.openLoop = s.renderAheadPresenter.displayRate.openLoop;
		pf.mainInterval = s.renderAheadPresenter.mainInterval;
		pf.vectorsValid = s.vpPhaseVectors;
		pf.hdr = pl_color_transfer_is_hdr(renderImage.color.transfer);
		pf.cadenceRepeat = cadenceRepeat;
		pf.width = s.drawWidth;
		pf.height = s.drawHeight;
		pf.holds = s.dejudderExtras.dejudderExtraStats.holds;
		pf.rendererGeneration = s.diagRendererGeneration;
		VpDiagnostics::RecordPresented(pf);
	}
	s.shaderCompile.Mark(s.cache, "after_present presenter");   // L2 stage A gap mark
	const ShaderCompileCounter::FrameResult compiled = s.shaderCompile.FrameEnd(s.cache, sourceSequence, rendered);
	if (compiled.logLine)
		DebugLog::Log("%s", ShaderCompileCounter::FormatCompileLine(compiled.added, sourceSequence, compiled.stages).c_str());
	if (compiled.summaryLine)
		DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
			static_cast<unsigned long long>(s.shaderCompile.Snapshot().renderCompiles));
	// Sub-ms QPC exit-latency gauge for VP-V pathway (preserves fractional ms instead of
	// Bill's integer-ms TimingClockDiffMs truncation; fails closed on skipped/unsubmitted frames).
	if (rendered && submitted && !s.pipelineSlots.OriginalPathway() &&
		s.hasDequeuedTimingTimestamp.load(std::memory_order_acquire) &&
		s.ownerRenderer && s.ownerRenderer->m_timingClock)
	{
		const timingclocktime_t startTicks =
			static_cast<timingclocktime_t>(s.dequeuedTimingTimestamp.load(std::memory_order_acquire));
		const timingclocktime_t nowTicks = s.ownerRenderer->m_timingClock->TimingClockNow();
		const timingclocktime_t ticksPerSec = s.ownerRenderer->m_timingClock->TimingClockTicksPerSecond();
		if (startTicks != TIMING_CLOCK_TIME_INVALID &&
			nowTicks != TIMING_CLOCK_TIME_INVALID &&
			ticksPerSec > 0 &&
			nowTicks >= startTicks)
		{
			const double captureToSubmitMs =
				static_cast<double>(nowTicks - startTicks) * 1000.0 /
				static_cast<double>(ticksPerSec);
			if (std::isfinite(captureToSubmitMs) && captureToSubmitMs >= 0.0)
				s.vpvExitLatencyMs.store(captureToSubmitMs, std::memory_order_release);
		}
	}
	// Reload display calibration LUT strictly after RenderLocked and dejudder extras have finished
	// using baseTarget.lut, target.lut, and calibrationHost.Stage().Lut() (prevents mid-frame UAF).
	s.MaybeReloadDisplayLut();
	// Arm one-shot render-thread post-render backlog check ONLY after all in-present PrefillTargetLocked()
	// helpers (including dejudder extras' nextFrameArrived) have finished, so strictly the post-render
	// ShouldRecoverBacklog callsite (LibplaceboVideoRenderer.cpp:27385) observes the VP-V slack guard.
	if (s.ownerRenderer && !OriginalPathwayOf(*s.ownerRenderer))
	{
		if (RendererState* rs = VpvHostStore::FindRenderer(s.ownerRenderer))
		{
			// Only arm on the final draw of a motionDraws batch so an intermediate motionDraw==0
			// cannot leave the arm set if a subsequent draw exits RenderLocked early before OnEntrance.
			const bool finalMotionDraw = !s.temporalRenderer.Active() ||
				s.temporalRenderer.outputs.empty() ||
				s.temporalRenderer.outputPts == s.temporalRenderer.outputs.back();
			if (rendered && submitted && finalMotionDraw)
			{
				// Wire VpFixedBudgetPolicy::EvaluateBacklog for non-timing-restarting HeldBacklog sheds
				// (delay-budget held backlog/excess and R30 sustained low-latency excess) strictly on VP-V.
				// Explicit Games/Competitive immediate drop stays single-owner in PlanOutputs (LowLatencyScheduler)
				// so normal 1-frame vsync overlap never drops a healthy frame, and RenderStall/StaleAge stays on
				// RenderLoop's ResetTimingAfterBacklogRecovery path.
				const bool explicitLowLatencyMode = VpQueueTiming::IsLowLatencyMode(s.EffectiveLatencyMode());
				const bool externalPolicy = !explicitLowLatencyMode &&
					rs->QueuePolicy().GetKind() == QueueTimingPolicy::Kind::External;
				const bool lowLatency =
					rs->m_lowLatencyQueue.load(std::memory_order_acquire) || s.EffectiveLowLatency();
				const uint32_t currentThreadId = ::GetCurrentThreadId();
				QueueTimingPolicy::HoldPlan hold{};
				LARGE_INTEGER qpcFreq{};
				int64_t nowQpc = 0;
				bool qpcAvail = false;
				double ticksToMs = 0.0;
				if (externalPolicy)
				{
					// Snapshot hold plan BEFORE acquiring m_queueMutex (strict leaf-lock ordering).
					hold = rs->CurrentQueueHold();
					nowQpc = VpvHostInternal::PerformanceCounterNow();
					qpcAvail = (nowQpc > 0 && QueryPerformanceFrequency(&qpcFreq) && qpcFreq.QuadPart > 0);
					ticksToMs = qpcAvail ? (1000.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;
				}
				size_t shedCount = 0;
				size_t shedTarget = 0;
				size_t shedQueueBefore = 0;
				bool cutHideTimedOut = false;
				double cutHideWaitedSec = 0.0;
				{
					std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
					if (externalPolicy)
					{
						if (s.ownerRenderer->m_queueGeneration == frameGeneration && !s.ownerRenderer->m_frameQueue.empty())
						{
							QueueTimingPolicy::BacklogContext bctx;
							bctx.queueBefore = s.ownerRenderer->m_frameQueue.size();
							bctx.target = s.ownerRenderer->PrefillTargetLocked();
							const auto& front = s.ownerRenderer->m_frameQueue.front();
							const auto metaIt = rs->m_queueFlight.frameMeta.find(front.sourceSequence);
							const VpvQueuedFrameMeta* frontMeta =
								(metaIt != rs->m_queueFlight.frameMeta.end()) ? &metaIt->second : nullptr;
							bctx.fileSource = rs->m_currentFrameMeta.fileFrame || (frontMeta != nullptr && frontMeta->fileFrame);
							bctx.captureRateHz = (front.state && front.state->displayMode)
								? front.state->displayMode->RefreshRateHz()
								: 0.0;
							bctx.measuredSignalRateHz = (rs->m_queueFlight.dequeuedMeasuredRateHz > 0.0)
								? rs->m_queueFlight.dequeuedMeasuredRateHz
								: s.ownerRenderer->m_measuredFrameRate.load(std::memory_order_relaxed);
							bctx.frontFilmHz = (frontMeta != nullptr) ? frontMeta->filmHz : 0.0;
							bctx.qpcAvailable = qpcAvail;
							bctx.hold = hold;
							if (qpcAvail)
							{
								bctx.oldestQueuedAgeMs = (front.enqueueQpc > 0 && nowQpc > front.enqueueQpc)
									? static_cast<double>(nowQpc - front.enqueueQpc) * ticksToMs
									: 0.0;
								if (frontMeta != nullptr && frontMeta->arrivalQpc > 0)
								{
									bctx.headArrivalAgeMs = (nowQpc > frontMeta->arrivalQpc)
										? static_cast<double>(nowQpc - frontMeta->arrivalQpc) * ticksToMs
										: 0.0;
									bctx.headArrivalIsFrameStart = frontMeta->arrivalIsFrameStart;
								}
								bctx.renderCycleMs = (rs->m_queueFlight.dequeuedRenderStartQpc > 0 &&
									nowQpc > rs->m_queueFlight.dequeuedRenderStartQpc)
									? static_cast<double>(nowQpc - rs->m_queueFlight.dequeuedRenderStartQpc) * ticksToMs
									: 0.0;
							}
							const QueueTimingPolicy::BacklogDecision bdec =
								rs->QueuePolicy().EvaluateBacklog(bctx, rs->m_queueFlight.backlogRun);
							const bool freshHeldDrop = bdec.recover && !bdec.restartsTiming && bdec.maxDrop > 0;
							size_t dropBudget = 0;
							if (bctx.hold.active && !bctx.fileSource)
							{
								// D-S5 (F45): bounded cut-or-1s wait on the held-backlog drop path (never blocks
								// the render thread; sole owner of driftDropCutWaitStartQpc while hold.active == true).
								const bool sceneCutDetected = s.lastPlannedSceneCut.load(std::memory_order_acquire);
								const VpQueueTiming::HeldBacklogCutHideOutcome cutOutcome =
									VpQueueTiming::EvaluateHeldBacklogCutHide(
										freshHeldDrop,
										bdec.maxDrop,
										bctx.queueBefore,
										bctx.target,
										sceneCutDetected,
										qpcAvail,
										nowQpc,
										qpcFreq.QuadPart,
										rs->m_queueFlight.driftDropCutWaitStartQpc);
								dropBudget = cutOutcome.dropCount;
								cutHideTimedOut = cutOutcome.timedOut;
								cutHideWaitedSec = cutOutcome.waitedSeconds;
							}
							else if (freshHeldDrop)
							{
								// Low-latency R30 excess shed: immediate without cut deferral (does not touch cut timer).
								dropBudget = bdec.maxDrop;
							}
							if (dropBudget > 0)
							{
								shedTarget = bctx.target;
								shedQueueBefore = bctx.queueBefore;
								while (shedCount < dropBudget && s.ownerRenderer->m_frameQueue.size() > bctx.target)
								{
									if (!rs->PopFrontWithMetaAndTransitionLocked())
										break;
									++shedCount;
								}
							}
						}
						else
						{
							rs->m_queueFlight.backlogRun.Reset();
							if (hold.active)
								rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
						}
					}
					else
					{
						rs->m_queueFlight.backlogRun.Reset();
						if (hold.active)
							rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
					}
					// Arm atomically under r.m_queueMutex across BOTH Branch A and Branch B.
					rs->m_queueFlight.ArmPostRenderBacklogCheckLocked(lowLatency, frameGeneration, currentThreadId);
				}
				if (cutHideTimedOut && shedCount > 0)
				{
					const uint64_t timeouts =
						rs->m_queueFlight.driftDropCutTimeoutCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
					if (timeouts == 1u || (timeouts % 30u) == 0u)
					{
						// VPV-FALLBACK none: bounded cut-hide held-backlog drop wait expired; proceeding visibly with shed (F45)
						DebugLog::Log(
							"VP held-backlog cut-hide timeout (F45): count=%llu waited=%.3fs queueBefore=%zu target=%zu; proceeding with shed",
							static_cast<unsigned long long>(timeouts), cutHideWaitedSec, shedQueueBefore, shedTarget);
					}
				}
				if (shedCount > 0)
				{
					VpDiagnostics::RecordRendererFrame(
						DiagnosticHistory::StageDropped,
						s.currentFrameCounter,
						0,
						shedQueueBefore > shedCount ? shedQueueBefore - shedCount : 0,
						0u,
						s.ownerRenderer->m_droppedFrames.load(std::memory_order_relaxed),
						s.diagRendererGeneration,
						0u,
						nowQpc);
					rs->m_fileSlotGate.Notify();
					s.ownerRenderer->m_queueChanged.notify_all();
					DebugLog::Log(
						"VP held backlog shed: dropped=%zu queueBefore=%zu target=%zu",
						shedCount, shedQueueBefore, shedTarget);
				}
			}
			else
			{
				std::lock_guard<std::mutex> queueGuard(s.ownerRenderer->m_queueMutex);
				rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
			}
		}
	}
}

namespace
{
	struct GrainOnEntranceTestOut
	{
		uint32_t onEntranceCalls;
		int32_t hasOffer;
		uint64_t offerSeq;
		uint32_t pendingOfferCount;
		int32_t settledBack;
		int32_t settledAhead;
		double lastOfferRateHz;
		int32_t memoValid;
		uint32_t populatedNeighbours;
		uint32_t populatedBack;
		uint32_t populatedAhead;
		char diag[256];
	};
}

// Must-Fix #4 (F34 A7) + Closing R2 follow-up: test-only export driving the REAL VpvHostAccess::OnEntrance host path
// with 12 frames (8+4 window, queueAhead = 4), real SkeletonMemo kP10dSingleSplitD, and real VectorEngine p2Slot pairs.
// Fails immediately if LvrHostRenderEntrance.cpp:1497 (s.OfferGrainSeparationFrame) OR
// LvrHostSubsystemBridges.cpp:807 (grainSeparationHost.PopulateNeighboursFromHost) is removed.
int VpvHostAccess::RendererState::RunGrainOnEntranceForTest(void* outVoid, size_t outSize) noexcept
{
	if (outVoid == nullptr || outSize != sizeof(GrainOnEntranceTestOut))
		return -1;
	GrainOnEntranceTestOut* out = static_cast<GrainOnEntranceTestOut*>(outVoid);
	*out = GrainOnEntranceTestOut{};
	try
	{
		GrainSplit::LevelGpu::RegisterGrainLevelModule();
		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0))
			return -1;
		struct ScopedHost
		{
			const void* h;
			~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); }
		} hostGuard{ &hostTag };

		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		if (s.pipelineSlots.OriginalPathway())
			return -2;
		s.vpvSettings.grainSeparation = GrainLevel::GrainSeparationMode::Full;
		s.vpvSettings.temporalDetail = "on";
		s.UpdatePipelineSlots(s.vpvSettings);
		s.queueAheadCapacity.store(4, std::memory_order_release);
		s.grainSeparationHost.OnSettingsApplied(&s, s.vpvSettings, false, 4, false, nullptr);
		if (!s.grainSeparationHost.Active())
			return -3;

		constexpr int kW = 128;
		constexpr int kH = 128;
		pl_fmt_t r16Fmt{};
		r16Fmt.type = PL_FMT_UNORM;
		r16Fmt.num_components = 1;
		r16Fmt.component_depth[0] = 16;
		pl_tex_t dummyTex{};
		dummyTex.params.w = kW;
		dummyTex.params.h = kH;
		dummyTex.params.format = &r16Fmt;
		dummyTex.params.sampleable = true;

		struct ScopedGrainRelease
		{
			VpvHostAccess::ImplState* st;
			void* tag;
			~ScopedGrainRelease()
			{
				std::atomic_store(&st->vectorEngine.motionProducer, std::shared_ptr<MotionAhead::Producer>());
				st->grainSeparationHost.Release(st, nullptr);
				VpvHostAccess::OnGpuReleased(tag);
			}
		} grainGuard{ &s, &hostTag };

		VpvHostAccess::OnGpuCreated(&hostTag, nullptr, nullptr);
		RendererExtension::LifecycleFacts lookAheadFacts;
		lookAheadFacts.value = 4.0;
		RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::SettingsApplied, &s, nullptr, nullptr, &lookAheadFacts);
		if (auto* ownerMod = static_cast<GrainSplit::Gpu::GrainSplitOwnerModule*>(
				Vpv::Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
		{
			ownerMod->Observe(&s, VpSkeleton::Dims{ static_cast<uint32_t>(kW), static_cast<uint32_t>(kH) }, VpSkeleton::Dims{});
			ownerMod->SetSingleSplitDKeepFrames(&s, 8u);
		}

		const Vpv::Skeleton::FrameMemo fmInit = Vpv::Skeleton::MemoForHost(&s, 1u);
		if (fmInit.Valid() && fmInit.memo)
		{
			out->memoValid = 1;
			fmInit.memo->SetRenderThread(std::this_thread::get_id());
			VpSkeleton::OwnerFill p10dFill;
			p10dFill.view = true;
			p10dFill.frameScoped = true;
			p10dFill.keepFrames = 10;
			p10dFill.aheadDepth = 6;
			p10dFill.requireRangeStamp = true;
			p10dFill.variantAxes = GrainSplit::Gpu::VariantOwner::SingleSplitDServedAxes();
			p10dFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& fillOut) -> bool {
				if (req.seq < 1u || req.seq > 20u ||
					req.variant.splitLaw != VpSkeleton::kSplitLawSingle ||
					req.variant.range == VpSkeleton::kRangeUnstamped)
					return false;
				auto df = std::make_shared<GrainSplit::Gpu::SingleSplitDFrame>();
				df->dTex = &dummyTex;
				df->w = kW;
				df->h = kH;
				df->active = GrainSplit::Gpu::ActiveRect{ 0, 0, kW, kH };
				df->codeUnit = 64.0 / 65535.0;
				df->baseScale = 1.0f;
				df->seq = req.seq;
				df->range = req.variant.range;
				df->splitLaw = VpSkeleton::kSplitLawSingle;
				fillOut.gpu.resource = df.get();
				fillOut.gpu.keepAlive = df;
				fillOut.gpu.width = static_cast<uint32_t>(kW);
				fillOut.gpu.height = static_cast<uint32_t>(kH);
				return true;
			};
			(void)fmInit.memo->ReplaceOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu,
				GrainSplit::Gpu::kOwnerUnit, std::move(p10dFill));
		}

		// Publish 15 contiguous pairs (1->2 .. 15->16) in the real host VectorEngineState so frame 12 has
		// 8 back + 4 ahead pairs available for PopulateNeighboursFromHost.
		const auto testProducer = std::make_shared<MotionAhead::Producer>();
		const uint64_t epochNow = s.motionValidity.Epoch();
		if (s.vectorEngine.p2Slot)
		{
			s.vectorEngine.SetDeclaredPairsKeptBehind(8);
			const uint64_t gen = s.motionValidity.StreamGeneration();
			s.vectorEngine.p2Slot->SetGeneration(gen);
			for (uint64_t to = 2u; to <= 16u; ++to)
			{
				auto f = std::make_shared<MotionAhead::Flow>();
				f->halfW = kW / 2;
				f->halfH = kH / 2;
				f->gridW = f->halfW / NvOpticalFlow::Engine::Grid;
				f->gridH = f->halfH / NvOpticalFlow::Engine::Grid;
				const size_t cells = static_cast<size_t>(f->gridW) * static_cast<size_t>(f->gridH);
				f->forward.assign(cells * 2u, int16_t(32));
				f->backward.assign(cells * 2u, int16_t(-32));
				f->forwardCost.assign(cells, uint8_t(0));
				f->backwardCost.assign(cells, uint8_t(0));
				(void)s.vectorEngine.p2Slot->Publish(to - 1u, to, gen, std::move(f), false, VpIndicator::Stamp{}, epochNow);
			}
			for (uint64_t seqKeep = 1u; seqKeep <= 16u; ++seqKeep)
				(void)s.motionValidity.NoteKept(seqKeep);
			s.vectorEngine.NoteAheadField(1u, 2u, epochNow, 0);
		}

		std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload> emptyPayload;
		VideoState state;
		state.valid = true;
		VideoFrame frame(nullptr, 0, 0, nullptr);
		pl_frame renderImage{};
		pl_frame target{};
		pl_frame image{};
		renderImage.num_planes = 1;
		renderImage.planes[0].texture = &dummyTex;
		renderImage.planes[0].components = 1;
		renderImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
		renderImage.repr.levels = PL_COLOR_LEVELS_LIMITED;
		renderImage.repr.bits.sample_depth = 16;
		renderImage.repr.bits.color_depth = 10;
		renderImage.repr.bits.bit_shift = 6;
		renderImage.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
		target.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
		image.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };

		constexpr uint32_t kFrames = 12u;
		for (uint32_t seq = 1u; seq <= kFrames; ++seq)
		{
			// CaptureHost::OnEntrance invokes PlanMotionProducer on each NotifyEntrance (which stops an unstarted
			// test producer when no GPU device is bound); keep the test producer + flow size published before each entrance.
			std::atomic_store(&s.vectorEngine.motionProducer, testProducer);
			s.vectorEngine.NoteFlowSourceSize(kW, kH, kW / 2, kH / 2);
			VpvHostAccess::OnEntrance(
				&hostTag, renderImage, target, image, static_cast<uint64_t>(seq), 24.0,
				state, &emptyPayload, frame, VideoConversionOverride::VIDEOCONVERSION_NONE);
			++out->onEntranceCalls;
		}

		if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
		{
			if (const std::shared_ptr<GrainSplit::LevelGpu::TemporalRuntime> rt = gm->TemporalForHost(&s))
			{
				std::lock_guard<std::mutex> tg(rt->mutex);
				out->hasOffer = rt->hasOffer ? 1 : 0;
				out->offerSeq = rt->offerSeq;
				out->pendingOfferCount = static_cast<uint32_t>(rt->pendingOffers.size());
				out->settledBack = rt->offer.settledWindow.back;
				out->settledAhead = rt->offer.settledWindow.ahead;
				out->populatedNeighbours = static_cast<uint32_t>(rt->offer.neighbours.size());
				for (const auto& nb : rt->offer.neighbours)
				{
					if (nb.offset < 0) ++out->populatedBack;
					if (nb.offset > 0) ++out->populatedAhead;
				}
				const std::string flowMiss = s.vectorEngine.LastFlowMissReason();
				const std::string cvCause = (fmInit.Valid() && fmInit.memo)
					? fmInit.memo->LastCause(VpSkeleton::kComposedVectors) : std::string("-");
				const std::string dCause = (fmInit.Valid() && fmInit.memo)
					? fmInit.memo->LastCause(VpSkeleton::kP10dSingleSplitD) : std::string("-");
				std::snprintf(out->diag, sizeof(out->diag),
					"eng=%d ll=%d hasD=%d mv=%d mnk=%d mm=%d flow=%s cv=%s d=%s",
					s.MotionVectorsRun() ? 1 : 0,
					s.EffectiveLowLatency() ? 1 : 0,
					(fmInit.Valid() && fmInit.memo && fmInit.memo->HasOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu)) ? 1 : 0,
					rt->offer.neighbourMisses.missingVectors,
					rt->offer.neighbourMisses.pictureNotKept,
					rt->offer.neighbourMisses.memory,
					flowMiss.empty() ? "-" : flowMiss.c_str(),
					cvCause.empty() ? "-" : cvCause.c_str(),
					dCause.empty() ? "-" : dCause.c_str());
			}
		}
		if (fmInit.Valid() && fmInit.memo)
			fmInit.memo->ReleaseGpuSpots();
		out->lastOfferRateHz = s.grainSeparationHost.LastOfferRateHz();
		return 1;
	}
	catch (...)
	{
		return -1;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboGrainOnEntranceForTest(void* outVoid, size_t outSize)
{
	return VpvHostAccess::RendererState::RunGrainOnEntranceForTest(outVoid, outSize);
}

namespace
{
	struct GrainPinHostTestOut
	{
		uint32_t framesRun;
		uint32_t multiFrames;
		int32_t unknownFallbackEngaged;
		int32_t unknownAfterKnownReleased;
		int32_t secondPairGrainKnown;
		int32_t secondPairUsedRetained;
		int32_t secondPairEstimateOk;
		int32_t errStep;
		char unknownReason[128];
		char secondPairStatus[128];
		uint32_t firstSingleSeq;
		char firstSingleDiag[192];
	};
}

// Must-Fix #2 (F34 B1 / F85): test-only export driving REAL VpvHostAccess::OnEntrance AND
// VpvHostAccess::AfterRender with a synthetic 64x64 picture, real Dejudder::MotionWarp, real
// SkeletonMemo, real SourcePlanes, real VariantOwner, and real GrainLevelModule:
//   - Fails if LvrHostRenderEntrance.cpp:1602 is removed (unknownFallbackEngaged stays 0).
//   - Fails if LvrHostRenderEntrance.cpp:1596 is removed (secondPairGrainKnown / secondPairUsedRetained stay 0).
//   - Verifies 30 frames all publish Multi splitLaw.
int VpvHostAccess::RendererState::RunGrainPinHostForTest(void* outVoid, size_t outSize) noexcept
{
	if (outVoid == nullptr || outSize != sizeof(GrainPinHostTestOut))
		return -1;
	GrainPinHostTestOut* out = static_cast<GrainPinHostTestOut*>(outVoid);
	*out = GrainPinHostTestOut{};
	auto copyText = [](char(&dst)[128], const std::string& src) {
		const size_t n = (std::min)(src.size(), sizeof(dst) - 1u);
		if (n > 0)
			std::memcpy(dst, src.data(), n);
		dst[n] = '\0';
	};
	try
	{
		Vpv::Capture::RegisterSourcePlanesModule();
		Vpv::Skeleton::RegisterSkeletonModule();
		GrainSplit::Gpu::RegisterGrainSplitOwnerModule();
		GrainSplit::LevelGpu::RegisterGrainLevelModule();

		struct ScopedD3d11
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_renderer renderer = nullptr;
			~ScopedD3d11()
			{
				if (renderer) pl_renderer_destroy(&renderer);
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) pl_d3d11_destroy(&d3d11);
				if (log) pl_log_destroy(&log);
			}
			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_ERR;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log) return false;
				pl_d3d11_params dp{};
				dp.force_software = true;
				dp.allow_software = true;
				d3d11 = pl_d3d11_create(log, &dp);
				if (!d3d11 || !d3d11->gpu) return false;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				renderer = pl_renderer_create(log, gpu);
				return dispatch != nullptr && renderer != nullptr;
			}
		} dev;
		if (!dev.Create()) { out->errStep = 1; return -2; }

		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0)) { out->errStep = 2; return -3; }
		struct ScopedHost
		{
			const void* h;
			~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); }
		} hostGuard{ &hostTag };

		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		if (s.pipelineSlots.OriginalPathway()) { out->errStep = 3; return -4; }

		s.vpvSettings.grainSeparation = GrainLevel::GrainSeparationMode::Full;
		s.vpvSettings.temporalDetail = "on";
		s.queueAheadCapacity.store(4, std::memory_order_release);
		s.grainSeparationHost.OnSettingsApplied(&s, s.vpvSettings, false, 4, false, nullptr);
		if (!s.grainSeparationHost.Active()) { out->errStep = 4; return -5; }

		s.d3d11 = dev.d3d11;
		s.log = dev.log;
		s.renderer = dev.renderer;
		struct ScopedHostState
		{
			VpvHostAccess::ImplState* st;
			const void* tag;
			~ScopedHostState()
			{
				if (st->dejudder) st->dejudder.reset();
				st->grainSeparationHost.Release(st, nullptr);
				Vpv::Capture::SourcePlanes::Forget(st);
				VpvHostAccess::OnGpuReleased(const_cast<void*>(tag));
				st->renderer = nullptr;
				st->d3d11 = nullptr;
				st->log = nullptr;
			}
		} stateGuard{ &s, &hostTag };

		VpvHostAccess::OnGpuCreated(&hostTag, dev.gpu, dev.d3d11->device);
		const std::shared_ptr<VpSkeleton::SkeletonMemo> realMemo = s.vectorEngine.SkeletonMemoFor(1u);
		if (!realMemo) { out->errStep = 5; return -6; }
		realMemo->SetRenderThread(std::this_thread::get_id());
		realMemo->SetGpuDispatcherPresent(true);
		realMemo->SetGpuBudget(true, uint64_t(256) << 20);

		constexpr int kW = 64;
		constexpr int kH = 64;
		constexpr int kCW = kW / 2;
		constexpr int kCH = kH / 2;
		constexpr uint32_t kMultiFramesWanted = 30u;

		const pl_fmt fmtY = pl_find_fmt(dev.gpu, PL_FMT_UNORM, 1, 16, 16,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
		const pl_fmt fmtC = pl_find_fmt(dev.gpu, PL_FMT_UNORM, 2, 16, 16,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
		if (!fmtY || !fmtC) { out->errStep = 6; return -7; }

		pl_tex lumaTex[3] = {};
		pl_tex chromaTex = nullptr;
		struct ScopedTexes
		{
			pl_gpu gpu;
			pl_tex* lumas;
			pl_tex* chroma;
			~ScopedTexes()
			{
				for (int i = 0; i < 3; ++i)
					if (lumas[i]) pl_tex_destroy(gpu, &lumas[i]);
				if (*chroma) pl_tex_destroy(gpu, chroma);
			}
		} texGuard{ dev.gpu, lumaTex, &chromaTex };

		std::mt19937 rng(0xB1F85A11u);
		std::normal_distribution<float> grain(0.0f, 12.0f * (1023.0f / 255.0f));
		constexpr float kTenToSixteen = 65535.0f / 1023.0f;
		for (int fi = 0; fi < 3; ++fi)
		{
			std::vector<uint16_t> y(static_cast<size_t>(kW) * kH);
			for (int row = 0; row < kH; ++row)
				for (int col = 0; col < kW; ++col)
				{
					const float base = 512.0f
						+ 114.0f * std::sin(0.15f * static_cast<float>(col)) * std::cos(0.15f * static_cast<float>(row));
					const float c10 = (std::max)(64.0f, (std::min)(940.0f, std::round(base + grain(rng))));
					y[static_cast<size_t>(row) * kW + col] = static_cast<uint16_t>(std::round(c10 * kTenToSixteen));
				}
			pl_tex_params tp{};
			tp.w = kW;
			tp.h = kH;
			tp.format = fmtY;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.initial_data = y.data();
			lumaTex[fi] = pl_tex_create(dev.gpu, &tp);
			if (!lumaTex[fi]) { out->errStep = 7; return -8; }
		}
		{
			std::vector<uint16_t> uv(static_cast<size_t>(kCW) * kCH * 2u, 32768u);
			pl_tex_params tp{};
			tp.w = kCW;
			tp.h = kCH;
			tp.format = fmtC;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.initial_data = uv.data();
			chromaTex = pl_tex_create(dev.gpu, &tp);
			if (!chromaTex) { out->errStep = 8; return -9; }
		}

		Dejudder::Settings ds;
		ds.estCandidates = true;
		ds.estQpel = true;
		ds.estStillZero = false;
		ds.vectorSmooth = false;
		ds.matchTolerance = 20.0f;
		s.dejudder.reset(new Dejudder::MotionWarp(dev.log, dev.gpu, ds));

		auto makePlanes = [&](uint64_t seq) -> Dejudder::Planes {
			Dejudder::Planes p;
			p.luma = lumaTex[seq % 3u];
			p.chroma = chromaTex;
			p.chromaShiftX = 1;
			p.chromaShiftY = 1;
			p.fullRange = false;
			p.sequence = seq;
			return p;
		};

		auto offerSource = [&](uint64_t seq) {
			Vpv::Capture::SourcePlaneSet sp;
			sp.seq = seq;
			sp.planes = 1;
			sp.tex[0] = lumaTex[seq % 3u];
			sp.components[0] = 1;
			sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
			sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
			sp.repr.bits.sample_depth = 16;
			sp.repr.bits.color_depth = 10;
			sp.repr.bits.bit_shift = 6;
			Vpv::Capture::SourcePlanes::BeginFrame(&s);
			(void)Vpv::Capture::SourcePlanes::Offer(&s, sp);
		};

		std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload> emptyPayload;
		VideoState state;
		state.valid = true;
		VideoFrame frame(nullptr, 0, 0, nullptr);
		pl_frame renderImage{};
		pl_frame target{};
		pl_frame image{};
		renderImage.num_planes = 1;
		renderImage.planes[0].texture = lumaTex[1];
		renderImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
		renderImage.repr.levels = PL_COLOR_LEVELS_LIMITED;
		renderImage.repr.bits.sample_depth = 16;
		renderImage.repr.bits.color_depth = 10;
		renderImage.repr.bits.bit_shift = 6;
		renderImage.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
		target.crop = renderImage.crop;
		image.crop = renderImage.crop;

		// Phase A: Matcher runs pair (1 -> 2) with NO reader publishing kP10gGrainLevel.
		// AfterRender(1) MUST engage FallbackCatalog "motion.grain_level" (fails if LvrHostRenderEntrance.cpp:1602 is removed).
		s.vpvSettings.temporalDetail = "off";
		if (auto* ownerMod = static_cast<GrainSplit::Gpu::GrainSplitOwnerModule*>(
				Vpv::Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
		{
			(void)ownerMod->SetSingleSplitDKeepFrames(&s, 8u);
		}
		realMemo->OnSeal(1u);
		s.dejudder->SetSkeletonMemo(realMemo.get(), 2u);
		if (!s.dejudder->Estimate(makePlanes(1u), makePlanes(2u))) { out->errStep = 9; return -10; }
		++s.vectorEngine.WorkCounters().matcherEstimates;
		VpvHostAccess::OnEntrance(&hostTag, renderImage, target, image, 1u, 24.0, state, &emptyPayload, frame,
			VideoConversionOverride::VIDEOCONVERSION_NONE);
		VpvHostAccess::AfterRender(&hostTag, 1u, 1u, true, false, 0u);
		s.vpvSettings.temporalDetail = "on";
		out->unknownFallbackEngaged = s.fallbacks.Engaged("motion.grain_level") ? 1 : 0;
		for (const FallbackStatus::Entry& e : s.fallbacks.Entries())
		{
			if (e.id == "motion.grain_level")
			{
				copyText(out->unknownReason, e.reason);
				break;
			}
		}

		// Prime frame 1's kept D plane so frame 2 has a real back neighbour.
		offerSource(1u);
		const VpSkeleton::VariantKey dKey = GrainSplit::Gpu::SingleSplitDVariantFor(
			kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
		if (!realMemo->Acquire(VpSkeleton::kP10dSingleSplitD, 1u, VpSkeleton::AcquireForm::Gpu, dKey).Ok())
		{
			out->errStep = 10;
			return -11;
		}

		GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
		if (!gm) { out->errStep = 11; return -12; }
		auto zeroFlow = std::make_shared<VpComposed::Plane>();
		zeroFlow->w = 8;
		zeroFlow->h = 8;
		zeroFlow->step = 8;
		zeroFlow->srcW = kW;
		zeroFlow->srcH = kH;
		zeroFlow->dx.assign(64u, 0.0f);
		zeroFlow->dy.assign(64u, 0.0f);
		zeroFlow->trust.assign(64u, 1.0f);
		zeroFlow->unc.assign(64u, 0.0f);

		// Phase B: 30 frames (t = 2..31) through real OnEntrance + reader Acquire(kP10gGrainLevel) + AfterRender.
		VpSkeleton::SkeletonMemo emptyMemo;
		emptyMemo.SetRenderThread(std::this_thread::get_id());
		const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);

		for (uint64_t t = 2u; t < 2u + kMultiFramesWanted; ++t)
		{
			renderImage.planes[0].texture = lumaTex[t % 3u];
			VpvHostAccess::OnEntrance(&hostTag, renderImage, target, image, t, 24.0, state, &emptyPayload, frame,
				VideoConversionOverride::VIDEOCONVERSION_NONE);
			offerSource(t);

			// Right after AfterRender(2) ran LvrHostRenderEntrance.cpp:1596, estimate pair (2 -> 3)
			// against an EMPTY memo so the ONLY way grain is known is the post-reader retained pin!
			if (t == 3u)
			{
				s.dejudder->SetSkeletonMemo(&emptyMemo, 3u);
				out->secondPairEstimateOk = s.dejudder->Estimate(makePlanes(2u), makePlanes(3u)) ? 1 : 0;
				out->secondPairGrainKnown = s.dejudder->LastGrainKnown() ? 1 : 0;
				out->secondPairUsedRetained = (s.dejudder->LastGrainStatus().find("retained") != std::string::npos) ? 1 : 0;
				copyText(out->secondPairStatus, s.dejudder->LastGrainStatus());
				s.dejudder->SetSkeletonMemo(realMemo.get(), t);
			}

			realMemo->OnSeal(t);
			const VpSkeleton::AcquireResult prevD = realMemo->Acquire(
				VpSkeleton::kP10dSingleSplitD, t - 1u, VpSkeleton::AcquireForm::Gpu, dKey);
			const GrainSplit::Gpu::SingleSplitDFrame* pdf = GrainSplit::Gpu::SingleSplitDFrameOf(prevD);
			if (!prevD.Ok() || pdf == nullptr || pdf->dTex == nullptr)
			{
				out->errStep = 12;
				return -13;
			}

			GrainSplit::LevelGpu::TemporalFrameOffer offer;
			offer.sourceHz = 24.0;
			offer.sourcePeriodMs = 1000.0 / 24.0;
			offer.nowMs = static_cast<double>(t) * offer.sourcePeriodMs;
			offer.queueAhead = 0;
			offer.lowLatency = false;
			offer.hasSettledWindow = true;
			offer.settledWindow = win;
			offer.engineOn = true;
			offer.pairTrusted = true;
			offer.wantPixelOutputs = true;
			// Phase A primed frame 1's kP10dSingleSplitD without running Acquire(kP10gGrainLevel, 1),
			// so seed offer.prevD on t == 2 only; frames t >= 3 exercise production GrainLevelTemporalGpu::m_prevD.
			if (t == 2u)
				offer.prevD = pdf->dTex;
			offer.prevFlow.ownedPlane = zeroFlow;
			offer.prevFlow.flowStepPx = zeroFlow->step;
			offer.prevFlow.bilinear = true;
			GrainSplit::LevelGpu::TemporalNeighbourInput nb;
			nb.dTex = pdf->dTex;
			nb.flow.ownedPlane = zeroFlow;
			nb.flow.flowStepPx = zeroFlow->step;
			nb.flow.bilinear = true;
			nb.epoch = 0;
			nb.offset = -1;
			nb.repeatFact = GrainLevel::RepeatFact::Unknown;
			nb.activeX0 = pdf->active.x0;
			nb.activeY0 = pdf->active.y0;
			nb.activeX1 = pdf->active.x1;
			nb.activeY1 = pdf->active.y1;
			nb.dPin = prevD.pin;
			offer.neighbours.push_back(std::move(nb));
			gm->OfferTemporalFrame(&s, t, offer);

			// Reader publishes kP10gGrainLevel for frame t (and latches Multi via Option B).
			const VpSkeleton::AcquireResult p10g = realMemo->Acquire(
				VpSkeleton::kP10gGrainLevel, t, VpSkeleton::AcquireForm::Gpu);
			if (!p10g.Ok()) { out->errStep = 13; return -14; }
			const VpSkeleton::FrameSplitForm form = realMemo->FrameSplitFormOf(t);
			if (form.splitLaw == VpSkeleton::kSplitLawMulti)
			{
				++out->multiFrames;
			}
			else if (out->firstSingleSeq == 0u)
			{
				out->firstSingleSeq = static_cast<uint32_t>(t);
				const std::string diag = std::string("reason=")
					+ (form.fallbackReason ? form.fallbackReason : "")
					+ " | ctrlI=" + gm->CtrlIWindowLine(&s)
					+ " | tier=" + gm->TierStatusLine(&s);
				const size_t n = (std::min)(diag.size(), sizeof(out->firstSingleDiag) - 1u);
				if (n > 0) std::memcpy(out->firstSingleDiag, diag.data(), n);
				out->firstSingleDiag[n] = '\0';
			}

			VpvHostAccess::AfterRender(&hostTag, t, t, true, false, 0u);
			if (t == 3u)
				out->unknownAfterKnownReleased = !s.fallbacks.Engaged("motion.grain_level") ? 1 : 0;
			++out->framesRun;
		}
		realMemo->ReleaseGpuSpots();
		return 1;
	}
	catch (...)
	{
		out->errStep = 99;
		return -1;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboGrainPinHostForTest(void* outVoid, size_t outSize)
{
	return VpvHostAccess::RendererState::RunGrainPinHostForTest(outVoid, outSize);
}

