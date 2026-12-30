// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostIngressAndQueue.cpp — Ingress, Conversion & RenderLoop Queue/Plan
// =========================================================================
// Purpose:
//   Hosts S1 ingress & conversion (DecideIngress, OnFrameEnqueued, ConvertFrame,
//   OnConvertedPublished), queue lifecycle & reset hooks (OnQueueFlush,
//   OnBacklogDrop, OnStateAccepted, BeforeVideoFrame, BeforeReset,
//   BeforeResetLiveQueue), S2 RenderLoop lookahead / dequeue / output planning
//   (CollectPreviewAhead .. TryResolveQueueTarget), and the IngressPolicy,
//   TimedFileFrames, QueueDelayHold, and QueueTarget .inl bodies.
//
// Thread-Affinity Contract:
//   - Capture / DirectShow thread (ingress/conversion), Render thread
//     (m_renderThread lookahead/dequeue/plan), and UI/Reset threads under
//     Bill m_queueMutex / llPaceMutex contracts.
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <IRenderer.h>
#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/modules/control/renderer/VpvRenderer.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <VP-V/modules/input/capture/EarlyUploadWorkerQueue.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>

void VpvSyncEarlyUploadVram(VpvHostAccess::ImplState& s) noexcept;
void VpvTrackAnalysisCache(
	const std::shared_ptr<VpvHostAccess::ImplState>& host,
	const std::shared_ptr<const void>& cache,
	uint8_t nominalRange) noexcept;
void VpvClearAnalysisCaches(const VpvHostAccess::ImplState* host) noexcept;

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
	using VpvHostInternal::ArmRenderSourceTransitionReset;
	using VpvHostInternal::DrainPendingDynamicDriveAttach;
	using VpvHostInternal::QueueTargetResolvingScope;
	using VpvHostInternal::ResolveSteadyQueueTarget;
}

namespace
{
	void ClearIngressClassifiedFlag(void* ptr) noexcept
	{
		if (ptr)
			static_cast<VpvHostAccess::RendererState*>(ptr)->m_ingressClassifiedBeforeRate = false;
	}


	struct NativeRgbEarlyUploadJob
	{
		std::shared_ptr<VpvHostAccess::ImplState> impl;
		std::shared_ptr<EarlyUploadHandoff> handoff;
		std::shared_ptr<VideoFrame> frame;
		size_t rowBytes = 0;
		int height = 0;
		bool openPool = false;
		int openSlots = 0;
		CComPtr<ID3D11Device> openDevice;
		pl_gpu openGpu = nullptr;
	};

	using NativeRgbEarlyUploadWorker = VpEarlyUpload::PersistentJobWorker<NativeRgbEarlyUploadJob>;

	void PinEarlyUploadModuleForDetach() noexcept
	{
		VpWarmupReaper::PinEnclosingModuleForDetach();
	}

	const void* NativeRgbJobOwner(const NativeRgbEarlyUploadJob& job) noexcept
	{
		return job.impl.get();
	}

	void CancelNativeRgbUploadJob(const NativeRgbEarlyUploadJob& job) noexcept
	{
		if (job.openPool)
		{
			if (job.impl)
				job.impl->earlyOpenPending.store(false, std::memory_order_release);
			return;
		}
		if (job.handoff)
			job.handoff->RunUpload([]() { return std::shared_ptr<void>(); });
	}

	void RunNativeRgbUploadJob(const NativeRgbEarlyUploadJob& job) noexcept
	{
		if (job.openPool)
		{
			if (!job.impl)
				return;
			struct PendingGuard
			{
				VpvHostAccess::ImplState* impl;
				~PendingGuard() noexcept { impl->earlyOpenPending.store(false, std::memory_order_release); }
			} pendingGuard{ job.impl.get() };
			if (!job.impl->earlyOpenAllowed.load(std::memory_order_acquire) ||
				job.impl->pipelineSlots.OriginalPathway() ||
				!job.impl->EarlyActive() ||
				!job.openDevice || !job.openGpu ||
				!job.impl->earlyUpload || job.impl->earlyUpload->IsOpen())
			{
				return;
			}
			if (job.impl->earlyUpload->Open(job.openDevice, job.openGpu, job.openSlots))
			{
				VpvSyncEarlyUploadVram(*job.impl);
				job.impl->earlyOpenSyncFallbackNeeded.store(true, std::memory_order_release);
				DebugLog::Log(
					"Early upload: on (%d slots, up to %zu MB; frames uploaded as they arrive on a second device)",
					job.openSlots,
					job.impl->earlyUpload->CapBytes() >> 20);
			}
			else
			{
				job.impl->earlyOpenFailedAsync.store(true, std::memory_order_release);
				job.impl->earlyGuardBlocked.store(true, std::memory_order_release);
				job.impl->earlyOpenSyncFallbackNeeded.store(true, std::memory_order_release);
				DebugLog::Log(
					"Early upload: not available (%s); the render upload",
					job.impl->earlyUpload->LastError().c_str());
			}
			return;
		}
		if (!job.handoff)
			return;
		job.handoff->RunUpload([&job]() -> std::shared_ptr<void>
		{
			if (!job.impl || !job.frame || !job.impl->EarlyActive() ||
				!job.impl->earlyUpload || !job.impl->earlyUpload->IsOpen())
			{
				return std::shared_ptr<void>();
			}
			std::shared_ptr<void> uploaded(
				job.impl->earlyUpload->Upload(job.frame->GetData(), job.rowBytes, job.height));
			VpvSyncEarlyUploadVram(*job.impl);
			return uploaded;
		});
	}

	const NativeRgbEarlyUploadWorker::Ptr& NativeRgbUploadWorker()
	{
		static const NativeRgbEarlyUploadWorker::Ptr worker =
			NativeRgbEarlyUploadWorker::Create(
				&NativeRgbJobOwner,
				&RunNativeRgbUploadJob,
				&CancelNativeRgbUploadJob,
				&PinEarlyUploadModuleForDetach);
		return worker;
	}

	void EnqueueNativeRgbEarlyUpload(NativeRgbEarlyUploadJob job) noexcept
	{
		if (!job.handoff)
			return;
		if (!job.impl || !job.impl->EarlyActive() || !job.impl->earlyUpload || !job.impl->earlyUpload->IsOpen())
		{
			CancelNativeRgbUploadJob(job);
			return;
		}
		NativeRgbUploadWorker()->Enqueue(std::move(job));
	}
}

bool VpvEnqueueEarlyUploadOpen(
	VpvHostAccess::ImplState& self,
	ID3D11Device* device,
	pl_gpu gpu,
	int slots) noexcept
{
	if (!device || !gpu || slots <= 0 || !self.ownerRenderer)
		return false;
	VpvHostAccess::RendererState* const rs = VpvHostStore::FindRenderer(self.ownerRenderer);
	std::shared_ptr<VpvHostAccess::ImplState> sHold =
		rs ? rs->FindImplShared() : std::shared_ptr<VpvHostAccess::ImplState>();
	if (!sHold)
		return false;
	if (self.earlyOpenPending.exchange(true, std::memory_order_acq_rel))
		return true;
	NativeRgbEarlyUploadJob job;
	job.impl = std::move(sHold);
	job.openPool = true;
	job.openSlots = slots;
	job.openDevice = device;
	job.openGpu = gpu;
	if (!NativeRgbUploadWorker()->Enqueue(std::move(job)))
	{
		self.earlyOpenPending.store(false, std::memory_order_release);
		static std::atomic<bool> s_logged{ false };
		if (!s_logged.exchange(true, std::memory_order_relaxed))
			DebugLog::Log("Early upload: async open enqueue failed");
		return !self.earlyOpenAllowed.load(std::memory_order_acquire);
	}
	return true;
}

void VpvDrainEarlyUploadWorker(const VpvHostAccess::ImplState* target) noexcept
{
	if (!target)
		return;
	NativeRgbUploadWorker()->DrainOwner(target);
}

void VpvShutdownEarlyUploadWorker() noexcept
{
	NativeRgbUploadWorker()->Shutdown();
}

namespace
{

	template <typename QueuedFrameT>
	FrameAnalysis::Rect ResolveArrivalPictureRect(
		const VpvHostAccess::ImplState* s,
		const QueuedFrameT& analysed,
		int sourceW,
		int sourceH) noexcept
	{
		if (sourceW <= 0 || sourceH <= 0)
			return FrameAnalysis::Rect{};
		auto acceptBounds = [sourceW, sourceH](const ActivePictureBounds& b, FrameAnalysis::Rect& out) -> bool
		{
			if (b.rasterWidth != sourceW || b.rasterHeight != sourceH)
				return false;
			if (b.left < 0 || b.top < 0 || b.right > sourceW || b.bottom > sourceH)
				return false;
			if (b.right <= b.left || b.bottom <= b.top)
				return false;
			out.left = b.left;
			out.top = b.top;
			out.right = b.right;
			out.bottom = b.bottom;
			return true;
		};
		FrameAnalysis::Rect rect{};
		if (analysed.activePicturePreviewDecisionAvailable)
		{
			const ActivePictureTransitionDecision& td = analysed.activePicturePreviewDecision.transition;
			if (td.publish && acceptBounds(td.bounds, rect))
				return rect;
			if (td.stable && acceptBounds(td.stableBounds, rect))
				return rect;
		}
		if (analysed.activePicturePreviewAnalyzed && analysed.activePicturePreviewEvidence.available &&
			(analysed.activePicturePreviewEvidence.classification == ActivePictureClassification::BAR_CROP_TRUSTED ||
			 analysed.activePicturePreviewEvidence.classification == ActivePictureClassification::FULL_RASTER_TRUSTED))
		{
			if (acceptBounds(analysed.activePicturePreviewEvidence.trustedBounds, rect))
				return rect;
		}
		if (s != nullptr && analysed.sourceSequence != 0)
		{
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
				Vpv::Capture::SourcePlanes::Find(s, analysed.sourceSequence);
			if (sourceW > 0 && sourceH > 0 &&
				sp && std::isfinite(sp->crop.x0) && std::isfinite(sp->crop.y0) &&
				std::isfinite(sp->crop.x1) && std::isfinite(sp->crop.y1) &&
				sp->crop.x1 > sp->crop.x0 && sp->crop.y1 > sp->crop.y0 &&
				static_cast<double>(sp->crop.x0) >= -1.0 && static_cast<double>(sp->crop.y0) >= -1.0 &&
				static_cast<double>(sp->crop.x1) <= static_cast<double>(sourceW) + 1.0 &&
				static_cast<double>(sp->crop.y1) <= static_cast<double>(sourceH) + 1.0)
			{
				const int ax0 = static_cast<int>(std::floor(static_cast<double>(sp->crop.x0) + 1e-6));
				const int ay0 = static_cast<int>(std::floor(static_cast<double>(sp->crop.y0) + 1e-6));
				const int ax1 = static_cast<int>(std::ceil(static_cast<double>(sp->crop.x1) - 1e-6));
				const int ay1 = static_cast<int>(std::ceil(static_cast<double>(sp->crop.y1) - 1e-6));
				if (ax0 >= 0 && ay0 >= 0 && ax1 <= sourceW && ay1 <= sourceH && ax1 > ax0 && ay1 > ay0)
				{
					rect.left = ax0;
					rect.top = ay0;
					rect.right = ax1;
					rect.bottom = ay1;
					return rect;
				}
			}
		}
		return FrameAnalysis::Rect{};
	}

	template <typename QueuedFrameT>
	void NotifyMotionFeedArrival(
		VpvHostAccess::ImplState* s,
		const QueuedFrameT& queued,
		const VideoState& analysedState,
		const VpvQueuedFrameMeta& meta,
		const VpvAnalysisLumaSource& preparedSource,
		ITimingClock* timingClock,
		double measuredRateHz,
		bool nativePlanarUnconverted) noexcept
	{
		if (!s || s->pipelineSlots.OriginalPathway() || queued.cadenceRepeat ||
			!preparedSource.IsValid() || queued.sourceSequence == 0)
		{
			return;
		}
		const std::shared_ptr<MotionAhead::MotionFeed> feed = s->vectorEngine.MotionFeedPtr();
		if (!feed || feed->Closed())
			return;
		try
		{
			MotionAhead::MotionFeed::Entry entry;
			entry.seq = queued.sourceSequence;
			entry.generation = s->motionValidity.StreamGeneration();
			entry.source = preparedSource;
			struct FrameKeepAlive
			{
				VideoFrame frame;
				explicit FrameKeepAlive(const VideoFrame& f) : frame(f) { frame.SourceBufferAddRef(); }
				FrameKeepAlive(const FrameKeepAlive&) = delete;
				FrameKeepAlive& operator=(const FrameKeepAlive&) = delete;
				~FrameKeepAlive() noexcept { frame.SourceBufferRelease(); }
			};
			entry.frameKeepAlive = std::make_shared<FrameKeepAlive>(queued.frame);

			double frameTime = 0.0;
			LARGE_INTEGER qpcFreq{};
			const bool qpcKnown = QueryPerformanceFrequency(&qpcFreq) && qpcFreq.QuadPart > 0;
			if (meta.filmHz > 0.0 && meta.arrivalQpc > 0 && qpcKnown)
				frameTime = static_cast<double>(meta.arrivalQpc) / static_cast<double>(qpcFreq.QuadPart);
			else if (timingClock && timingClock->TimingClockTicksPerSecond() > 0)
				frameTime = static_cast<double>(queued.frame.GetTimingTimestamp()) / static_cast<double>(timingClock->TimingClockTicksPerSecond());
			entry.aheadFrame.time = frameTime;
			entry.aheadFrame.filmClock = std::isfinite(meta.filmHz) && meta.filmHz > 0.0;
			if (queued.converted)
			{
				VideoFrameEncoding capEnc = Vpv::Capture::CaptureEncodingOf(*queued.converted);
				if (capEnc == VideoFrameEncoding::UNKNOWN)
					capEnc = analysedState.videoFrameEncoding;
				entry.aheadFrame.kind = DejudderPolicy::ClassifyDolbyVisionPayload(*queued.converted, capEnc);
				entry.aheadFrame.matrices = DejudderPolicy::DolbyVisionMatricesOf(queued.converted->dolby);
			}
			double rateHz = (std::isfinite(meta.filmHz) && meta.filmHz > 0.0) ? meta.filmHz : 0.0;
			if (!(rateHz > 0.0))
			{
				const double displayRate = analysedState.displayMode ? analysedState.displayMode->RefreshRateHz() : 0.0;
				rateHz = (std::isfinite(measuredRateHz) && measuredRateHz > 0.0)
					? measuredRateHz
					: ((std::isfinite(displayRate) && displayRate > 0.0) ? displayRate : 0.0);
			}
			entry.rateHz = rateHz;
			entry.gapBefore = meta.gapBefore;
			entry.steadySubRateGap = false;
			entry.filmUpdate = meta.filmUpdate;
			const uint64_t publishedGen = s->publishedFrameGeneration.load(std::memory_order_acquire);
			entry.pendingEpochBoundary = (publishedGen != 0 && queued.generation != publishedGen);
			entry.sourceDiscontinuity = queued.frame.IsSourceDiscontinuity();
			entry.dolbyVisionTunnel = analysedState.dolbyVisionTunnel;
			entry.nativePlanarUnconverted = nativePlanarUnconverted;
			entry.arrivedQpc = meta.arrivalQpc;
			feed->OnArrival(std::move(entry));
		}
		catch (...)
		{
			// Never let a MotionFeed arrival exception disturb capture ingress or conversion.
		}
	}

	// Formats that bypass Bill's ConversionLoop (native planar P010/P210 and native RGB
	// R10b/R10l/ARGB_8BIT/BGRA_8BIT, where formatter == nullptr) never reach OnConvertedPublished.
	// Submit them to the off-thread FrameAnalysis::Producer right after RendererExtension::Ingress
	// so SourceFrameTap::Deliver feeds the AnalysisLane workers ahead of dequeue instead of
	// forcing synchronous 4K CPU live-fills on the render thread inside OnFrameDequeued / Begin.
	template <typename QueuedFrameT>
	void SubmitBypassedIngressFrameAnalysis(
		VpvHostAccess::ImplState* s,
		const QueuedFrameT& queued,
		const VpvQueuedFrameMeta& meta,
		VideoConversionOverride conversionOverride,
		ITimingClock* timingClock = nullptr,
		double measuredRateHz = 0.0) noexcept
	{
		if (!s || s->pipelineSlots.OriginalPathway() || queued.cadenceRepeat ||
			!queued.state || !queued.state->displayMode || queued.state->dolbyVisionTunnel ||
			!queued.frame.GetData() || !s->frameAnalysis.Enabled())
		{
			return;
		}
		const bool bypassesConversionLoop =
			IsNativePlanarUpload(queued.state->videoFrameEncoding, conversionOverride, queued.state->dolbyVisionTunnel) ||
			IsNativeRgbUpload(queued.state->videoFrameEncoding, conversionOverride, queued.state->dolbyVisionTunnel);
		if (!bypassesConversionLoop)
			return;

		std::string prepareErr;
		try
		{
			const VideoState& analysedState = *queued.state;
			const int rawRangeOvr = s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
			const AnalysisLumaRange analysisRangeOvr =
				rawRangeOvr == 2 ? AnalysisLumaRange::Full :
				rawRangeOvr == 1 ? AnalysisLumaRange::Limited : AnalysisLumaRange::Unknown;
			const auto prepared = VpvHostAccess::ImplState::PrepareFrameAnalysis(
				queued.frame,
				analysedState,
				queued.converted,
				queued.analysis,
				AnalysisSourceProfile::QueuedCapture,
				queued.activePictureIdentity.sourceFormatGeneration,
				false,
				analysedState.dolbyVisionTunnel,
				nullptr,
				analysisRangeOvr);
			if (prepared.source.IsValid())
			{
				const FrameAnalysis::Cadence cadenceRecord = Vpv::Ingress::ToRecord(meta.cadenceFacts);
				const FrameAnalysis::Rect arrivalPicture = ResolveArrivalPictureRect(
					s, queued, prepared.source.width, prepared.source.height);
				s->frameAnalysis.OnArrival(
					queued.sourceSequence,
					prepared.source,
					arrivalPicture,
					meta.arrivalQpc,
					queued.cadenceRepeat,
					meta.cadenceFacts.valid ? &cadenceRecord : nullptr);
				// Part D1 (DESIGN-4K-FEED.md section A): Signal 1 (Arrived, unconverted/bypassed) right next to frameAnalysis.OnArrival.
				const bool nativePlanar = IsNativePlanarUpload(analysedState.videoFrameEncoding, conversionOverride, analysedState.dolbyVisionTunnel);
				NotifyMotionFeedArrival(s, queued, analysedState, meta, prepared.source, timingClock, measuredRateHz, nativePlanar);
			}
		}
		catch (const std::exception& e)
		{
			prepareErr = std::string("frame skipped: ") + e.what();
			// VPV-FALLBACK frame_analysis: reported via s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr) below
			DebugLog::Log(
				"Frame analysis: frame %llu skipped at ingress: %s",
				static_cast<unsigned long long>(queued.sourceSequence),
				e.what());
		}
		catch (...)
		{
			prepareErr = "frame skipped: unknown ingress error";
			DebugLog::Log(
				"Frame analysis: frame %llu skipped at ingress: unknown error",
				static_cast<unsigned long long>(queued.sourceSequence));
		}
		try
		{
			std::string behind;
			if (!prepareErr.empty())
				s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr);
			else if (s->frameAnalysis.FallbackReason(behind))
				s->EngageFallback(FrameAnalysis::kFallbackId, behind);
			else
				s->ReleaseFallback(FrameAnalysis::kFallbackId);
		}
		catch (const std::exception& e)
		{
			DebugLog::Log("Frame analysis: fallback state update failed at ingress: %s", e.what());
		}
		catch (...)
		{
			DebugLog::Log("Frame analysis: fallback state update failed at ingress: unknown error");
		}
	}
}


bool VpvHostAccess::RendererState::PopFrontWithMetaAndTransitionLocked()
{
	return Vpv::QueueFlight::PopFrontQueueWithMetaAndTransitionLocked(
		bill.m_frameQueue,
		m_queueFlight,
		[this](QueuedFrame& dropped) {
			bill.m_activePictureTimeline.MarkDiscarded(
				dropped.activePictureIdentity,
				dropped.frame.GetCounter(),
				ActivePictureDiscardReason::BacklogRecovery);
			dropped.frame.SourceBufferRelease();
			bill.m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
		});
}

// VPV-GATED: runs under Bill's m_queueMutex; the early return takes no lock and changes no locking.
namespace VpvHostInternal { void ResetArrivalWalkState(VpvHostAccess::ImplState& s); }

void VpvHostAccess::OnQueueFlush(
	LibplaceboVideoRenderer& r,
	uint64_t generation,
	const char* reason)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.m_queueFlight.frameMeta.clear();
	rs.m_hasPendingIngressMeta = false;
	rs.ClearPendingHdr10Plus();
	rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::GenerationReset);
	const uint32_t clearedTestRepeats = rs.m_testInjectCadenceRepeats.exchange(0u, std::memory_order_acq_rel);
	if (clearedTestRepeats > 0u)
	{
		DebugLog::Log(
			"VP repeat reuse test: OnQueueFlush cleared pending inject_cadence_repeats=%u reason=%s",
			static_cast<unsigned int>(clearedTestRepeats),
			reason ? reason : "unknown");
	}
	rs.m_lastObservedCapacityDrops = r.m_queueCapacityDrops.load(std::memory_order_relaxed);
	rs.m_lastObservedSceneCorrectionDrops = r.m_sceneCorrectionDropCount.load(std::memory_order_relaxed);
	rs.m_fileSlotGate.Notify();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	s->hiccupRepairNoticeResetPending.store(true, std::memory_order_release);
	s->SyncFallback(FallbackCatalog::HiccupRepairUnavailable(false));
	VpvHostInternal::ResetArrivalWalkState(*s);
	s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
	s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
	s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
	s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
	{
		std::lock_guard<std::mutex> guard(s->llPaceMutex);
		s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
	}
	s->grainSeparationHost.ForgetHistory(s);
	s->hdr10PlusResetPending.store(true, std::memory_order_release);
	RendererExtension::NotifyQueue(
		RendererExtension::QueueEvent::Flush,
		s,
		-1,
		static_cast<int64_t>(generation),
		static_cast<uint32_t>(r.m_useFrameQueue ? r.m_frameQueueMaxSize : 1),
		0,
		reason);
	{
		std::lock_guard<std::mutex> lock(s->ingressStatusMutex);
		s->sceneDescriptor = {};
		s->sceneDescriptorObserved = false;
	}
	s->startupHoldRequests.fetch_add(1, std::memory_order_release);
}


// VPV-GATED
void VpvHostAccess::OnBacklogDrop(LibplaceboVideoRenderer& r, size_t droppedFrames)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	const std::shared_ptr<ImplState> sHold = rs ? rs->FindImplShared() : std::shared_ptr<ImplState>();
	ImplState* const s = sHold.get();
	Vpv::QueueFlight::BacklogDropPruneResult prune;
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		if (!s)
		{
			if (rs)
				rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
			return;
		}
		rs->m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::BacklogDrop);
		prune = Vpv::QueueFlight::BacklogDropPruneAndCountLocked(r.m_frameQueue, rs->m_queueFlight);
	}
	// Count only real never-dequeued source frames (excluding cadenceRepeat pops) so OnQueue(Drop) never
	// undershoots [survivor - n, survivor) into already-dequeued live frames, and skip emitting Drop when nextSeq == 0.
	(void)droppedFrames;
	if (!prune.queueEmptyAfterDrop && prune.nextSeq > 0 && prune.realDroppedFrames > 0)
	{
		RendererExtension::NotifyQueue(
			RendererExtension::QueueEvent::Drop,
			s,
			static_cast<int64_t>(prune.nextSeq),
			0,
			static_cast<uint32_t>((std::min<uint64_t>)(prune.realDroppedFrames, (std::numeric_limits<uint32_t>::max)())),
			1);
		// F61: record real backlog drops (zero allocation).
		size_t qDepthAfter = 0;
		{
			std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
			qDepthAfter = r.m_frameQueue.size();
		}
		VpDiagnostics::RecordRendererFrame(
			DiagnosticHistory::StageDropped,
			prune.nextSeq,
			0,
			qDepthAfter,
			1u,
			r.m_droppedFrames.load(std::memory_order_relaxed),
			0u);
	}
	RendererExtension::NotifyQueue(
		RendererExtension::QueueEvent::BacklogFlush,
		s,
		prune.queueEmptyAfterDrop ? -1 : static_cast<int64_t>(prune.nextSeq));
	if (s->RenderAheadActive())
		s->dejudderExtras.renderAheadFlushReanchor.store(true, std::memory_order_release);
}


namespace VpvHostInternal
{
	void ResetArrivalWalkState(VpvHostAccess::ImplState& s)
	{
		{
			std::lock_guard<std::mutex> ewmaLock(s.arrivalWalkEwmaMutex);
			s.motionWalkEwma = VpQueueTiming::ArrivalWalkEwmaState{};
			s.ledWalkEwma = VpQueueTiming::ArrivalWalkEwmaState{};
		}
		s.motionHandoffMaxMs.store(0.0, std::memory_order_relaxed);
		s.motionHandoffTotalMs.store(0.0, std::memory_order_relaxed);
		s.motionHandoffCount.store(0u, std::memory_order_relaxed);
		s.ledWalkTotalMs.store(0.0, std::memory_order_relaxed);
		s.ledWalkCount.store(0u, std::memory_order_relaxed);
		s.lastBackfilledBypassedAnalysisSeq = 0;
		s.vectorEngine.motionAheadLastBypassedSeq = 0;
	}

	void ArmRenderSourceTransitionReset(VpvHostAccess::ImplState& s)
	{
		{
			std::lock_guard<std::mutex> lock(s.ingressStatusMutex);
			s.sceneDescriptor = {};
			s.sceneDescriptorObserved = false;
		}
		s.lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s.lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s.llPaceMutex);
			s.llPaceAnchor = VpvHostAccess::ImplState::LowLatencyPaceAnchor{};
		}
		s.hdr10PlusResetPending.store(true, std::memory_order_release);
		s.hiccupRepairNoticeResetPending.store(true, std::memory_order_release);
		s.SyncFallback(FallbackCatalog::HiccupRepairUnavailable(false));
		s.grainSeparationHost.ForgetHistory(&s);
		ResetArrivalWalkState(s);
	}
}

// VPV-GATED
void VpvHostAccess::OnStateAccepted(
	LibplaceboVideoRenderer& r,
	bool materialSourceTransition)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> lock(s->ingressStatusMutex);
		s->sceneDescriptor = {};
		s->sceneDescriptorObserved = false;
	}
	if (materialSourceTransition)
	{
		rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
		rs.ClearPendingHdr10Plus();
		bool queueEmpty = false;
		{
			// Canonical lock order: caller (LibplaceboVideoRenderer::OnVideoState) ALREADY holds
			// non-recursive r.m_stateMutex on entry; acquire r.m_queueMutex strictly beneath it.
			std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
			queueEmpty = r.m_frameQueue.empty();
			rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::MaterialSourceTransition);
		}
		if (queueEmpty)
			ArmRenderSourceTransitionReset(*s);
		// Read r.m_videoState directly under caller-held r.m_stateMutex (never re-lock r.m_stateMutex).
		const VideoStateComPtr stateRef = r.m_videoState;
		RendererExtension::NotifyLifecycle(
			RendererExtension::Lifecycle::StateAccepted,
			s,
			nullptr,
			nullptr,
			stateRef.p);
	}
}

// =========================================================================
// 6. S1: Ingress & Frame Conversion
// =========================================================================

// VPV-GATED
bool VpvHostAccess::DecideIngress(
	LibplaceboVideoRenderer& r,
	VideoFrame& videoFrame,
	const void* frameStatePtr)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return true;
	const auto& frameState = *static_cast<const VideoStateComPtr*>(frameStatePtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	const bool alreadyClassified = rs.m_ingressClassifiedBeforeRate;
	rs.m_ingressClassifiedBeforeRate = false;
	if (CalibrationLutHost::IsTakingOver(rs.m_calibrationPatternActive))
		return false;
	rs.IngressHardwareArrival(videoFrame);
	uint64_t generation = 0;
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		generation = r.m_queueGeneration;
	}
	if (!alreadyClassified)
	{
		rs.IngressCountersBefore();
		rs.IngressClassifyTimestamp(videoFrame, generation, false);
	}
	const int64_t callbackQpc = PerformanceCounterNow();
	rs.IngressAfterRate(callbackQpc);

	RendererExtension::IngressContext ic;
	ic.host = &r;
	ic.frame = &videoFrame;
	ic.state = &frameState;
	ic.queueGeneration = static_cast<int64_t>(generation);
	ic.gapBefore = rs.m_ingressGapBefore;
	ic.gapCause = rs.m_ingressGapCause;
	ic.gapFrames = rs.m_ingressGapFrames;
	ic.arrivalQpc = rs.m_ingressArrivalQpc;
	if (RendererExtension::DecideIngress(ic) && ic.drop)
		return false;

	VpvQueuedFrameMeta meta;
	meta.arrivalQpc = ic.arrivalQpc;
	meta.arrivalIsFrameStart = ic.arrivalQpc != 0 && rs.m_enqueueArrivalIsFrameStart;
	meta.gapBefore = ic.gapBefore;
	meta.gapCause = ic.gapCause;
	meta.gapFrames = ic.gapFrames;
	meta.filmHz = ic.filmHz;
	meta.filmUpdate = ic.filmUpdate;
	meta.cadenceFacts = Vpv::Ingress::Take(rs.m_pulldownFrameFacts);
	// D2 #2 / HIGH-3: synchronize pending ingress metadata under r.m_queueMutex with OnQueueFlush
	// and OnFrameEnqueued; if the previous frame passed DecideIngress in this generation but was
	// dropped before OnFrameEnqueued (e.g., repeat-preserving drop or identity rejection), accumulate
	// its gap non-destructively into this frame rather than overwriting it.
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		if (r.m_queueGeneration == generation)
		{
			if (rs.m_hasPendingIngressMeta && rs.m_pendingIngressGeneration == generation)
			{
				const bool mergeDroppedGap = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
				const VpvQueuedFrameMeta& dropped = rs.m_pendingIngressMeta;
				const VpQueueRules::GapState prevGap{ dropped.gapBefore, dropped.gapFrames };
				const VpQueueRules::GapState nextGap{ meta.gapBefore, meta.gapFrames };
				const VpQueueRules::GapState merged = VpQueueRules::MergeDroppedGap(prevGap, nextGap, mergeDroppedGap);
				const bool droppedNoFill = dropped.gapBefore && dropped.gapFrames == 0;
				const bool nextNoFill = meta.gapBefore && meta.gapFrames == 0;
				if (!meta.gapBefore || (mergeDroppedGap && droppedNoFill && !nextNoFill))
				{
					meta.gapCause = (mergeDroppedGap && dropped.gapBefore && dropped.gapCause)
						? dropped.gapCause
						: "repeat-preserving queue drop";
				}
				meta.gapBefore = merged.gapBefore;
				meta.gapFrames = merged.gapFrames;
			}
			rs.m_pendingIngressMeta = meta;
			rs.m_pendingIngressGeneration = generation;
			rs.m_hasPendingIngressMeta = true;
		}
	}
	return true;
}

// VPV-GATED
void VpvHostAccess::OnFrameEnqueued(LibplaceboVideoRenderer& r, void* queuedFramePtr)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	auto& queued = *static_cast<LibplaceboVideoRenderer::QueuedFrame*>(queuedFramePtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	// Wave B (T-A3): if a Competitive 0-frame immediate drop slip fired while the queue was momentarily empty,
	// drop this newly arrived frame cleanly before it enters rendering (zero tearing, no Present(0)).
	if (rs.m_queueFlight.pendingLowLatencyDrop.exchange(false, std::memory_order_acq_rel))
	{
		const std::shared_ptr<ImplState> sDrop = rs.FindImplShared();
		if (sDrop && !sDrop->pipelineSlots.OriginalPathway() &&
			VpQueueTiming::IsLowLatencyMode(sDrop->EffectiveLatencyMode()) &&
			!r.m_frameQueue.empty() &&
			r.m_frameQueue.back().sourceSequence == queued.sourceSequence)
		{
			auto dropped = std::move(r.m_frameQueue.back());
			r.m_frameQueue.pop_back();
			r.m_activePictureTimeline.MarkDiscarded(
				dropped.activePictureIdentity,
				dropped.frame.GetCounter(),
				ActivePictureDiscardReason::BacklogRecovery);
			dropped.frame.SourceBufferRelease();
			const uint64_t totalDropped = r.m_droppedFrames.fetch_add(1, std::memory_order_relaxed) + 1u;
			// F13: dropping newly arrived frame K+1 consumed one source frame period; signal a
			// phase-preserving deferred drop atomically (Capture -> Render thread PlanOutputs calls
			// lowLatencyScheduler.ConsumeDeferredDrops before scheduling K+2) without resetting phase
			// or remapping PTS->QPC.
			sDrop->lowLatencyScheduler.NoteDeferredDrop();
			// F61: record real low-latency slip drop (zero allocation).
			VpDiagnostics::RecordRendererFrame(
				DiagnosticHistory::StageDropped,
				dropped.frame.GetCounter(),
				static_cast<int64_t>(dropped.frame.GetTimingTimestamp()),
				r.m_frameQueue.size(),
				2u,
				totalDropped,
				0u);
			rs.m_queueFlight.RecordPendingDropLocked(dropped.sourceSequence);
			rs.m_hasPendingIngressMeta = false;
			Hdr10PlusMetadata discardedHdr;
			(void)rs.ConsumePendingHdr10Plus(discardedHdr);
			return;
		}
	}
	VpvQueuedFrameMeta meta;
	if (rs.m_hasPendingIngressMeta)
	{
		if (rs.m_pendingIngressGeneration == queued.generation)
			meta = rs.m_pendingIngressMeta;
		rs.m_hasPendingIngressMeta = false;
	}
	meta.callbackQpc = queued.callbackQpc;
	meta.hasHdr10Plus = rs.ConsumePendingHdr10Plus(meta.hdr10Plus);
	meta.stateTransitionBefore = rs.m_queueFlight.pendingDequeuedStateTransition.exchange(false, std::memory_order_acq_rel);

	// D2 #2: detect any frames Bill's overflow loop evicted from r.m_frameQueue under m_queueMutex
	// between DecideIngress and OnFrameEnqueued, merge each evicted frame's gap metadata into its
	// surviving successor via VpQueueRules::MergeDroppedGap, and propagate ic.overflowSuccessor.
	uint64_t overflowSuccessorSeq = 0;
	const uint64_t capDrops = r.m_queueCapacityDrops.load(std::memory_order_relaxed);
	if (capDrops != rs.m_lastObservedCapacityDrops)
	{
		rs.m_lastObservedCapacityDrops = capDrops;
		const bool mergeDroppedGap = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
		std::vector<std::pair<uint64_t, VpvQueuedFrameMeta>> evicted;
		for (auto it = rs.m_queueFlight.frameMeta.begin(); it != rs.m_queueFlight.frameMeta.end(); )
		{
			const uint64_t seq = it->first;
			if (it->second.dequeuedOnce)
			{
				bool repeatStillQueued = false;
				for (const auto& qf : r.m_frameQueue)
				{
					if (qf.sourceSequence == seq)
					{
						repeatStillQueued = true;
						break;
					}
				}
				if (repeatStillQueued || (rs.m_currentFrameMeta.arrivalQpc != 0 && rs.m_currentFrameMeta.arrivalQpc == it->second.arrivalQpc))
					++it;
				else
					it = rs.m_queueFlight.frameMeta.erase(it);
				continue;
			}
			bool stillQueued = false;
			for (const auto& qf : r.m_frameQueue)
			{
				if (qf.cadenceRepeat)
					continue;
				if (qf.sourceSequence == seq)
				{
					stillQueued = true;
					break;
				}
			}
			if (!stillQueued)
			{
				evicted.emplace_back(seq, it->second);
				rs.m_queueFlight.RecordPendingDropLocked(seq);
				it = rs.m_queueFlight.frameMeta.erase(it);
			}
			else
			{
				++it;
			}
		}
		std::sort(evicted.begin(), evicted.end(),
			[](const std::pair<uint64_t, VpvQueuedFrameMeta>& a,
			   const std::pair<uint64_t, VpvQueuedFrameMeta>& b)
			{ return a.first < b.first; });
		for (const auto& droppedEntry : evicted)
		{
			const uint64_t droppedSeq = droppedEntry.first;
			const VpvQueuedFrameMeta& droppedMeta = droppedEntry.second;
			uint64_t succSeq = queued.sourceSequence;
			for (const auto& qf : r.m_frameQueue)
			{
				if (qf.cadenceRepeat)
					continue;
				if (qf.sourceSequence > droppedSeq && qf.sourceSequence < succSeq)
					succSeq = qf.sourceSequence;
			}
			const VpQueueRules::GapState droppedGap{ droppedMeta.gapBefore, droppedMeta.gapFrames };
			const bool droppedNoFill = droppedMeta.gapBefore && droppedMeta.gapFrames == 0;
			if (succSeq != queued.sourceSequence)
			{
				VpvQueuedFrameMeta& succMeta = rs.m_queueFlight.frameMeta[succSeq];
				const VpQueueRules::GapState succGap{ succMeta.gapBefore, succMeta.gapFrames };
				const bool succNoFill = succMeta.gapBefore && succMeta.gapFrames == 0;
				const VpQueueRules::GapState merged =
					VpQueueRules::MergeDroppedGap(droppedGap, succGap, mergeDroppedGap);
				if (!succMeta.gapBefore || (mergeDroppedGap && droppedNoFill && !succNoFill))
				{
					succMeta.gapCause = (mergeDroppedGap && droppedMeta.gapBefore && droppedMeta.gapCause)
						? droppedMeta.gapCause
						: "queue overflow drop";
				}
				succMeta.gapBefore = merged.gapBefore;
				succMeta.gapFrames = merged.gapFrames;
				succMeta.stateTransitionBefore = succMeta.stateTransitionBefore || droppedMeta.stateTransitionBefore;
				overflowSuccessorSeq = succSeq;
			}
			else
			{
				meta.stateTransitionBefore = meta.stateTransitionBefore || droppedMeta.stateTransitionBefore;
				const VpQueueRules::GapState nextGap{ meta.gapBefore, meta.gapFrames };
				const bool nextNoFill = meta.gapBefore && meta.gapFrames == 0;
				const VpQueueRules::GapState merged =
					VpQueueRules::MergeDroppedGap(droppedGap, nextGap, mergeDroppedGap);
				if (!meta.gapBefore || (mergeDroppedGap && droppedNoFill && !nextNoFill))
				{
					meta.gapCause = (mergeDroppedGap && droppedMeta.gapBefore && droppedMeta.gapCause)
						? droppedMeta.gapCause
						: "queue overflow drop";
				}
				meta.gapBefore = merged.gapBefore;
				meta.gapFrames = merged.gapFrames;
			}
			// F61: record real queue overflow drop (zero allocation).
			VpDiagnostics::RecordRendererFrame(
				DiagnosticHistory::StageDropped,
				droppedSeq,
				0,
				r.m_frameQueue.size(),
				3u,
				r.m_droppedFrames.load(std::memory_order_relaxed),
				0u);
		}
	}

	rs.m_queueFlight.frameMeta[queued.sourceSequence] = meta;
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	VpvTrackAnalysisCache(sHold, queued.analysis,
		meta.fileFrame ? meta.fileNominalRange : FileFrameTiming::kNominalRangeUnknown);

	// Native RGB formats (R10b / R10l / ARGB_8BIT / BGRA_8BIT) bypass Bill's conversion thread
	// because IsNativeRgbUpload is true. When VP-V native_rgb_ingest is enabled, attach a RawRgb
	// payload here (under m_queueMutex) so render and de-judder unpack them on the GPU through
	// the same GpuRgbUnpack route as R12B / R12L / r210 without modifying Bill's renderer.
	if (!queued.converted && queued.state && !queued.state->dolbyVisionTunnel &&
		queued.frame.GetData() &&
		IsNativeRgbUpload(queued.state->videoFrameEncoding, r.m_videoConversionOverride, queued.state->dolbyVisionTunnel) &&
		GpuRgbUnpack::Supports(queued.state->videoFrameEncoding) &&
		s->rgbGpuWanted.load(std::memory_order_acquire) &&
		!s->rgbGpuFailed.load(std::memory_order_acquire))
	{
		auto raw = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
		auto capture = std::make_shared<Vpv::Capture::PayloadExtension>();
		queued.frame.SourceBufferAddRef();
		const int held = ++*s->rawBuffersHeld;
		int peak = s->rawBuffersPeak.load(std::memory_order_relaxed);
		while (held > peak && !s->rawBuffersPeak.compare_exchange_weak(peak, held))
		{
		}
		std::shared_ptr<std::atomic<int>> heldCounter = s->rawBuffersHeld;
		capture->rawFrame = std::shared_ptr<VideoFrame>(
			new VideoFrame(queued.frame),
			[heldCounter](VideoFrame* f)
			{
				f->SourceBufferRelease();
				delete f;
				--*heldCounter;
			});
		capture->rawRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*queued.state));
		capture->rawBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*queued.state));
		capture->rawEncoding = queued.state->videoFrameEncoding;
		capture->captureEncoding = queued.state->videoFrameEncoding;
		raw->contract = GpuRgbUnpack::Contract(queued.state->videoFrameEncoding);
		const int rangeOverride =
			s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
		const int fileNominal = meta.fileFrame
			? meta.fileNominalRange
			: FileFrameTiming::kNominalRangeUnknown;
		const bool defaultFullRange =
			(fileNominal == FileFrameTiming::kNominalRangeFull) ? true :
			(fileNominal == FileFrameTiming::kNominalRangeLimited) ? false :
			(raw->contract.sampleRange == VideoFrameSampleRange::FULL);
		capture->rawFullRange = Vpv::Capture::ResolveRawFullRange(
			defaultFullRange,
			rangeOverride);
		capture->rawBt2020 = queued.state->colorspace == ColorSpace::BT_2020;
		capture->rawBt601 = (queued.state->colorspace == ColorSpace::REC_601_525 ||
			queued.state->colorspace == ColorSpace::REC_601_576 ||
			queued.state->colorspace == ColorSpace::REC_601_625);
		NativeRgbEarlyUploadJob uploadJob;
		if (s->EarlyActive() && s->earlyUpload && s->earlyUpload->IsOpen() && queued.state->displayMode)
		{
			capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
			capture->earlyHeight = static_cast<int>(queued.state->displayMode->FrameHeight());
			uploadJob.impl = sHold;
			uploadJob.handoff = capture->earlyHandoff;
			uploadJob.frame = capture->rawFrame;
			uploadJob.rowBytes = capture->rawRowBytes;
			uploadJob.height = capture->earlyHeight;
		}
		raw->extension = std::move(capture);
		queued.converted = std::move(raw);
		if (uploadJob.handoff)
			EnqueueNativeRgbEarlyUpload(std::move(uploadJob));
	}
	else if (!queued.converted && !s->pipelineSlots.OriginalPathway() &&
		queued.state && !queued.state->dolbyVisionTunnel &&
		queued.state->displayMode && queued.frame.GetData() &&
		IsNativePlanarUpload(queued.state->videoFrameEncoding, r.m_videoConversionOverride, queued.state->dolbyVisionTunnel) &&
		s->EarlyActive() && s->earlyUpload && s->earlyUpload->IsOpen())
	{
		const int frameH = static_cast<int>(queued.state->displayMode->FrameHeight());
		const size_t rowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*queued.state));
		const size_t frameBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*queued.state));
		const int uploadRows = Vpv::Capture::EarlyUploadRowsBounded(
			queued.state->videoFrameEncoding, frameH, rowBytes, frameBytes);
		if (frameH > 0 && rowBytes > 0 && (rowBytes % 4u) == 0u && uploadRows > 0 &&
			frameBytes >= rowBytes * static_cast<size_t>(uploadRows))
		{
			auto raw = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
			auto capture = std::make_shared<Vpv::Capture::PayloadExtension>();
			std::shared_ptr<std::atomic<int>> heldCounter = s->rawBuffersHeld;
			std::unique_ptr<VideoFrame> frameCopy(new VideoFrame(queued.frame));
			queued.frame.SourceBufferAddRef();
			const int held = ++*heldCounter;
			int peak = s->rawBuffersPeak.load(std::memory_order_relaxed);
			while (held > peak && !s->rawBuffersPeak.compare_exchange_weak(peak, held))
			{
			}
			std::shared_ptr<VideoFrame> heldFrame(
				frameCopy.release(),
				[heldCounter](VideoFrame* f)
				{
					f->SourceBufferRelease();
					delete f;
					--*heldCounter;
				});
			const int rangeOverride =
				s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
			const int fileNominal = meta.fileFrame
				? meta.fileNominalRange
				: FileFrameTiming::kNominalRangeUnknown;
			bool resolvedFullRange = false;
			if (!Vpv::Capture::ApplyNativePlanarEarlyContract(
				queued.state->videoFrameEncoding,
				fileNominal,
				rangeOverride,
				VideoFrameSampleRange::FULL,
				VideoFrameSampleRange::LIMITED,
				resolvedFullRange,
				raw->contract))
			{
				DebugLog::Log(
					"NativePlanarEarly: rejected unsupported encoding %d (skipping early-upload shell)",
					static_cast<int>(queued.state->videoFrameEncoding));
			}
			else
			{
				capture->nativePlanarEarly = true;
				capture->rawRowBytes = rowBytes;
				capture->rawBytes = frameBytes;
				capture->rawEncoding = queued.state->videoFrameEncoding;
				capture->captureEncoding = queued.state->videoFrameEncoding;
				capture->rawFullRange = resolvedFullRange;
				raw->completedQpc = queued.enqueueQpc;
				capture->rawBt2020 = queued.state->colorspace == ColorSpace::BT_2020;
				capture->rawBt601 = (queued.state->colorspace == ColorSpace::REC_601_525 ||
					queued.state->colorspace == ColorSpace::REC_601_576 ||
					queued.state->colorspace == ColorSpace::REC_601_625);
				capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
				capture->earlyHeight = frameH;
				capture->earlyUploadRows = uploadRows;
				NativeRgbEarlyUploadJob uploadJob;
				uploadJob.impl = sHold;
				uploadJob.handoff = capture->earlyHandoff;
				uploadJob.frame = std::move(heldFrame);
				uploadJob.rowBytes = rowBytes;
				uploadJob.height = uploadRows;
				raw->extension = std::move(capture);
				queued.converted = std::move(raw);
				EnqueueNativeRgbEarlyUpload(std::move(uploadJob));
			}
		}
	}

	RendererExtension::IngressContext ic;
	ic.host = s;
	ic.seq = static_cast<int64_t>(queued.sourceSequence);
	ic.queueGeneration = static_cast<int64_t>(queued.generation);
	ic.stateKey = reinterpret_cast<uintptr_t>(queued.state.p);
	ic.formatKey = queued.activePictureIdentity.sourceFormatGeneration;
	ic.frameCounter = static_cast<int64_t>(queued.frame.GetCounter());
	ic.timestamp = static_cast<int64_t>(queued.frame.GetTimingTimestamp());
	ic.ticksPerSecond = r.m_timingClock ?
		static_cast<int64_t>(r.m_timingClock->TimingClockTicksPerSecond()) : 0;
	ic.gapBefore = meta.gapBefore;
	ic.gapFrames = meta.gapFrames;
	ic.gapCause = meta.gapCause;
	ic.discontinuity = queued.frame.IsSourceDiscontinuity();
	ic.fromFile = false;
	ic.measuredRateHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
	ic.overflowSuccessor = static_cast<int64_t>(overflowSuccessorSeq);
	RendererExtension::Ingress(ic);
	SubmitBypassedIngressFrameAnalysis(
		s, queued, meta, r.m_videoConversionOverride,
		r.m_timingClock, r.m_measuredFrameRate.load(std::memory_order_relaxed));
}

// VPV-GATED
bool VpvHostAccess::ConvertFrame(
	LibplaceboVideoRenderer& r,
	const VideoFrame& frame,
	const void* statePtr,
	void* convertedPtr,
	std::string& error)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	const std::shared_ptr<ImplState> sHold = VpvHostStore::FindImplShared(r.m_impl.get());
	ImplState* const s = sHold.get();
	if (!s)
		return false;
	RendererExtension::ConvertContext cc;
	cc.frame = &frame;
	cc.state = statePtr;
	cc.payload = convertedPtr;
	cc.hostObject = &r;
	cc.error = &error;
	const bool handled = RendererExtension::OnConvertedFrame(s, cc);
	if (handled && !error.empty())
		throw std::runtime_error(error);
	return handled;
}

// VPV-GATED
// F63 contract: Bill already published the converted payload and called
// m_queueChanged.notify_all() before invoking OnConvertedPublished. On exception,
// the frame stays queued intact for render; only optional post-publish early-upload
// or frame-analysis work is skipped.
void VpvHostAccess::OnConvertedPublished(
	LibplaceboVideoRenderer& r,
	bool ok,
	const VideoFrame& frame,
	const void* statePtr,
	uint64_t sequence)
{
	std::shared_ptr<ImplState> sHold;
	ImplState* s = nullptr;
	LibplaceboVideoRenderer::QueuedFrame analysed;
	bool analyse = false;
	struct AnalysedFrameGuard
	{
		LibplaceboVideoRenderer::QueuedFrame* qf;
		bool* active;
		~AnalysedFrameGuard() noexcept
		{
			if (active && *active && qf)
			{
				qf->frame.SourceBufferRelease();
				*active = false;
			}
		}
	} analysedGuard{ &analysed, &analyse };
	try
	{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	sHold = rs ? rs->FindImplShared() : std::shared_ptr<ImplState>();
	s = sHold.get();
	if (!s)
		return;

	std::shared_ptr<void> publishedExtension;
	VpvQueuedFrameMeta analysedMeta;
	if (ok)
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		for (auto& entry : r.m_frameQueue)
		{
			if (entry.sourceSequence != sequence || entry.cadenceRepeat)
				continue;
			if (entry.converted && Vpv::Capture::EarlyUploadDue(entry.converted->extension))
				publishedExtension = entry.converted->extension;
			if (s->frameAnalysis.Enabled() && entry.state)
			{
				analysed = entry;
				analysed.frame.SourceBufferAddRef();
				const auto it = rs->m_queueFlight.frameMeta.find(sequence);
				if (it != rs->m_queueFlight.frameMeta.end())
					analysedMeta = it->second;
				VpvTrackAnalysisCache(sHold, entry.analysis,
					analysedMeta.fileFrame ? analysedMeta.fileNominalRange : FileFrameTiming::kNominalRangeUnknown);
				analyse = true;
			}
			break;
		}
	}

	if (ok && publishedExtension)
	{
		RendererExtension::PublishView pv;
		pv.frame = &frame;
		pv.state = statePtr;
		pv.extension = std::move(publishedExtension);
		RendererExtension::AfterPublish(s, pv);
	}

	if (!analyse)
		return;

	std::string prepareErr;
	try
	{
		const VideoState& analysedState = *analysed.state;
		if (analysedState.displayMode)
		{
			const int rawRangeOvr = s->pipelineSlots.OriginalPathway()
				? 0 : s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
			const AnalysisLumaRange analysisRangeOvr =
				rawRangeOvr == 2 ? AnalysisLumaRange::Full :
				rawRangeOvr == 1 ? AnalysisLumaRange::Limited : AnalysisLumaRange::Unknown;
			const auto prepared = VpvHostAccess::ImplState::PrepareFrameAnalysis(
				analysed.frame,
				analysedState,
				analysed.converted,
				analysed.analysis,
				AnalysisSourceProfile::QueuedCapture,
				analysed.activePictureIdentity.sourceFormatGeneration,
				false,
				analysedState.dolbyVisionTunnel,
				nullptr,
				analysisRangeOvr);
			if (!s->pipelineSlots.OriginalPathway())
			{
				const FrameAnalysis::Cadence cadenceRecord =
					Vpv::Ingress::ToRecord(analysedMeta.cadenceFacts);
				const FrameAnalysis::Rect arrivalPicture = ResolveArrivalPictureRect(
					s, analysed, prepared.source.width, prepared.source.height);
				s->frameAnalysis.OnArrival(
					analysed.sourceSequence,
					prepared.source,
					arrivalPicture,
					analysedMeta.arrivalQpc,
					analysed.cadenceRepeat,
					analysedMeta.cadenceFacts.valid ? &cadenceRecord : nullptr);
				// Part D1 (DESIGN-4K-FEED.md section A): Signal 1 (Arrived, converted) right next to frameAnalysis.OnArrival.
				NotifyMotionFeedArrival(
					s, analysed, analysedState, analysedMeta, prepared.source,
					r.m_timingClock, r.m_measuredFrameRate.load(std::memory_order_relaxed), false);
			}
		}
	}
	catch (const std::exception& e)
	{
		prepareErr = std::string("frame skipped: ") + e.what();
		// VPV-FALLBACK frame_analysis: reported via s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr) below
		DebugLog::Log(
			"Frame analysis: frame %llu skipped: %s",
			static_cast<unsigned long long>(sequence),
			e.what());
	}
	analysed.frame.SourceBufferRelease();
	analyse = false;
	std::string behind;
	if (!prepareErr.empty())
		s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr);
	else if (s->frameAnalysis.FallbackReason(behind))
		s->EngageFallback(FrameAnalysis::kFallbackId, behind);
	else
		s->ReleaseFallback(FrameAnalysis::kFallbackId);
	}
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::OnConvertedPublished,
			"OnConvertedPublished",
			"host hook fault",
			"OnConvertedPublished repeated exception; frame stays queued",
			e.what(),
			s);
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::OnConvertedPublished,
			"OnConvertedPublished",
			"host hook fault",
			"OnConvertedPublished repeated exception; frame stays queued",
			"unknown",
			s);
	}
}

// =========================================================================
// 7. S2: RenderLoop Lookahead, Dequeue, Output Planning & Queue Target
// =========================================================================

// VPV-GATED
void VpvHostAccess::CollectPreviewAhead(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	CollectPreviewAheadImpl(r, true);
}

// VPV-GATED (F34 point 4 arrival walk: skips queuedAheadCounts histogram increment)
void VpvHostAccess::CollectPreviewAheadForArrival(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	CollectPreviewAheadImpl(r, false);
}

void VpvHostAccess::CollectPreviewAheadImpl(LibplaceboVideoRenderer& r, bool recordQueueHistogram)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rsPtr = nullptr;
	ImplState* s = nullptr;
	bool committed = false;
	struct CollectPreviewGuard
	{
		RendererState** rs;
		bool* committed;
		~CollectPreviewGuard() noexcept
		{
			if (rs && *rs && committed && !*committed)
			{
				(*rs)->m_pendingBypassedAnalysis.Release();
				(*rs)->ReleasePreviewAheadFrames();
			}
		}
	} collectGuard{ &rsPtr, &committed };
	try
	{
	RendererState& rs = VpvHostStore::RendererOf(r);
	rsPtr = &rs;
	rs.ReleasePreviewAheadFrames();
	rs.m_pendingBypassedAnalysis.Release();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	s = sHold.get();
	if (!s)
		return;
	const size_t futureCount = r.m_frameQueue.size() > 1 ? r.m_frameQueue.size() - 1 : 0;
	if (recordQueueHistogram)
		s->queuedFutureFrames.store(futureCount, std::memory_order_release);
	if (recordQueueHistogram)
	{
		size_t billTarget = 0;
		{
			const QueueTargetResolvingScope scope;
			billTarget = r.PrefillTargetLocked();
		}
		const size_t target = ResolveSteadyQueueTarget(
			&r, billTarget, r.m_frameQueueDesiredDepth, r.m_frameQueueMaxSize);
		// Owner 2026-12-25 (F34 point 4 + F8): When the delay hold is active, target IS the whole look-ahead hold
		// frames remaining after dequeue (never target - 1), except 0-ahead padded holds (hold.targetFrames == 0)
		// which report 0 look-ahead capacity while QueueTarget stays 1 for CanDequeueLocked.
		const RendererState::QueueHold curHold = rs.CurrentQueueHold();
		const int aheadCap = (curHold.active && curHold.targetFrames == 0)
			? 0
			: static_cast<int>(VpQueueRules::QueueAheadCapacityForTarget(target, curHold.active, r.m_frameQueueMaxSize));
		s->queueAheadCapacity.store(aheadCap, std::memory_order_release);
		s->queuedAheadCounts[(std::min)(futureCount, size_t{ 9 })].fetch_add(
			1,
			std::memory_order_relaxed);
	}
	const bool frameAnalysisEnabled = !s->pipelineSlots.OriginalPathway() && s->frameAnalysis.Enabled();
	const VpvQueuedFrameMeta emptyMeta;
	uint64_t nextBackfilledBypassedSeq = s->lastBackfilledBypassedAnalysisSeq;
	for (const auto& qf : r.m_frameQueue)
	{
		if (qf.cadenceRepeat || !qf.analysis)
			continue;
		const auto mIt = rs.m_queueFlight.frameMeta.find(qf.sourceSequence);
		const bool hasMeta = (mIt != rs.m_queueFlight.frameMeta.end());
		VpvTrackAnalysisCache(sHold, qf.analysis,
			(hasMeta && mIt->second.fileFrame)
				? mIt->second.fileNominalRange
				: FileFrameTiming::kNominalRangeUnknown);
		// Backfill cold-startup frames that arrived before SkeletonModule raised frameAnalysis demand
		// on Frame 1 so native planar / native RGB frames 2..3 compute off-thread before dequeue too.
		// Stage under m_queueMutex and submit in RunPreviewAheadWalks after releasing m_queueMutex.
		if (frameAnalysisEnabled && qf.sourceSequence > s->lastBackfilledBypassedAnalysisSeq &&
			qf.state && qf.state->displayMode && !qf.state->dolbyVisionTunnel && qf.frame.GetData() &&
			(IsNativePlanarUpload(qf.state->videoFrameEncoding, r.m_videoConversionOverride, qf.state->dolbyVisionTunnel) ||
				IsNativeRgbUpload(qf.state->videoFrameEncoding, r.m_videoConversionOverride, qf.state->dolbyVisionTunnel)) &&
			!s->frameAnalysis.Store().HasRecord(qf.sourceSequence))
		{
			RendererState::VpvPendingBypassedAnalysisFrame pending;
			pending.queued = qf;
			pending.meta = hasMeta ? mIt->second : emptyMeta;
			pending.conversionOverride = r.m_videoConversionOverride;
			rs.m_pendingBypassedAnalysis.items.push_back(std::move(pending));
			rs.m_pendingBypassedAnalysis.items.back().queued.frame.SourceBufferAddRef();
			nextBackfilledBypassedSeq = (std::max)(nextBackfilledBypassedSeq, qf.sourceSequence);
		}
	}

	MotionAhead::CollectQueueAhead(s, r.m_frameQueue, rs.m_motionAheadFrames, recordQueueHistogram);
	if (r.m_frameQueue.size() >= 2)
	{
		const auto producer = std::atomic_load(&s->vectorEngine.motionProducer);
		if (producer && producer->Running())
		{
			struct OnDemandIdentity
			{
				uint64_t sourceFormatGeneration = 0;
			};
			struct OnDemandSlot
			{
				bool cadenceRepeat = false;
				bool state = false;
				bool fileMotionOff = false;
				bool filmUpdate = false;
				bool gapBefore = false;
				uint64_t generation = 0;
				uint64_t sourceSequence = 0;
				double filmHz = 0.0;
				OnDemandIdentity activePictureIdentity;
				decltype(r.m_frameQueue.front().analysis) analysis;
			};
			struct OnDemandHead
			{
				using value_type = OnDemandSlot;
				std::array<OnDemandSlot, static_cast<size_t>(MotionAhead::kOnDemandMaxLookAhead) + 1> slots;
				size_t count = 0;
				size_t size() const { return count; }
				const OnDemandSlot& operator[](size_t index) const { return slots[index]; }
			} onDemandHead;
			const size_t limit = (std::min)(r.m_frameQueue.size(), onDemandHead.slots.size());
			for (size_t index = 0; index < limit; ++index)
			{
				const auto& q = r.m_frameQueue[index];
				auto& slot = onDemandHead.slots[index];
				slot.cadenceRepeat = q.cadenceRepeat;
				slot.state = (q.state != nullptr);
				slot.generation = q.generation;
				slot.sourceSequence = q.sourceSequence;
				slot.activePictureIdentity.sourceFormatGeneration = q.activePictureIdentity.sourceFormatGeneration;
				slot.analysis = q.analysis;
				const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
				if (metaIt != rs.m_queueFlight.frameMeta.end())
				{
					slot.fileMotionOff = metaIt->second.fileMotionOff;
					slot.filmUpdate = metaIt->second.filmUpdate;
					slot.gapBefore = metaIt->second.gapBefore;
					slot.filmHz = metaIt->second.filmHz;
				}
			}
			onDemandHead.count = limit;
			MotionAhead::StageOnDemandAtWalk(s, onDemandHead);
		}
	}
	uint64_t firstPendingEpochBoundarySeq = 0;
	bool steadySubRateStream = false;
	{
		steadySubRateStream = Vpv::QueueFlight::IsSteadySubRateStream(r.m_frameQueue, rs.m_queueFlight.frameMeta);
		VideoStateComPtr prevState = rs.m_motionLastState;
		for (size_t index = 0; index < r.m_frameQueue.size(); ++index)
		{
			const auto& q = r.m_frameQueue[index];
			if (q.cadenceRepeat || !q.state)
				continue;
			const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
			const bool qGapBefore = !steadySubRateStream &&
				metaIt != rs.m_queueFlight.frameMeta.end() && metaIt->second.gapBefore;
			const bool qFormatChange = prevState && prevState->valid && q.state->valid &&
				!VpvLvrUtil::SameDejudderVideoState(prevState, q.state);
			const bool qGenMismatch = s->currentFrameGeneration != 0 && q.generation != s->currentFrameGeneration;
			if (q.frame.IsSourceDiscontinuity() || qGapBefore || qFormatChange || qGenMismatch)
			{
				firstPendingEpochBoundarySeq = q.sourceSequence;
				break;
			}
			prevState = q.state;
		}
	}
	for (auto& ahead : rs.m_motionAheadFrames)
	{
		const auto metaIt = rs.m_queueFlight.frameMeta.find(ahead.sourceSequence);
		if (metaIt != rs.m_queueFlight.frameMeta.end())
		{
			ahead.filmHz = metaIt->second.filmHz;
			ahead.arrivalQpc = metaIt->second.arrivalQpc;
			ahead.gapBefore = metaIt->second.gapBefore;
			ahead.filmUpdate = metaIt->second.filmUpdate;
		}
		ahead.steadySubRateGap = steadySubRateStream && ahead.gapBefore;
		ahead.pendingEpochBoundary = (firstPendingEpochBoundarySeq != 0 &&
			ahead.sourceSequence >= firstPendingEpochBoundarySeq);
		VideoFrameEncoding enc = ahead.converted
			? Vpv::Capture::CaptureEncodingOf(*ahead.converted)
			: VideoFrameEncoding::UNKNOWN;
		if (enc == VideoFrameEncoding::UNKNOWN && ahead.state)
			enc = ahead.state->videoFrameEncoding;
		ahead.payloadCaptureEncoding = enc;
	}
	const bool autoActive = s->sourceAutoActive.load(std::memory_order_acquire);
	if (autoActive)
	{
		for (size_t index = 1;
			index < r.m_frameQueue.size() && rs.m_sourceAheadFrames.size() < SourceResolution::kSourceAheadCap;
			++index)
		{
			// Do not pre-acquire P1/P4 ahead of a queued Discontinuity / Gap / FormatChange / generation boundary
			// before OnFrameDequeued bumps the memo epoch (matching m_motionAheadFrames above).
			if (firstPendingEpochBoundarySeq != 0 &&
				r.m_frameQueue[index].sourceSequence >= firstPendingEpochBoundarySeq)
				break;
			if (!SourceResolution::ShouldCollectSourceAhead(
				autoActive,
				r.m_frameQueue[index].cadenceRepeat,
				r.m_frameQueue[index].state != nullptr,
				rs.m_sourceAheadFrames.size(),
				SourceResolution::kSourceAheadCap))
				continue;
			rs.m_sourceAheadFrames.push_back(r.m_frameQueue[index]);
			rs.m_sourceAheadFrames.back().frame.SourceBufferAddRef();
		}
	}
	s->lastBackfilledBypassedAnalysisSeq = nextBackfilledBypassedSeq;
	committed = true;
	}
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::CollectPreviewAhead,
			"CollectPreviewAhead",
			"host hook fault",
			"CollectPreviewAhead repeated exception; skipping preview ahead",
			e.what(),
			s);
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::CollectPreviewAhead,
			"CollectPreviewAhead",
			"host hook fault",
			"CollectPreviewAhead repeated exception; skipping preview ahead",
			"unknown",
			s);
	}
}


namespace VpvHostInternal
{
	void DrainPendingDynamicDriveAttach(VpvHostAccess::RendererState& rs)
	{
		if (rs.m_pendingDynamicDriveAttach.load(std::memory_order_acquire) &&
			rs.m_implInitialized.load(std::memory_order_acquire) &&
			!rs.m_unattachedOriginalLock.load(std::memory_order_acquire) &&
			rs.m_pendingDynamicDriveAttach.exchange(false, std::memory_order_acq_rel))
		{
			rs.m_dynamicDrive.Attach(rs.DynamicDriveContext());
		}
	}
}

// VPV-GATED
void VpvHostAccess::RunPreviewAheadWalks(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	ImplState* s = nullptr;
	try
	{
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
		return;
	DrainPendingDynamicDriveAttach(*rs);
	struct PreviewAheadGuard
	{
		RendererState* rs;
		~PreviewAheadGuard() noexcept
		{
			if (rs)
			{
				rs->m_pendingBypassedAnalysis.Release();
				rs->ReleasePreviewAheadFrames();
			}
		}
	} previewAheadGuard{ rs };
	const std::shared_ptr<ImplState> sHold = rs->FindImplShared();
	s = sHold.get();
	if (!s)
		return;

	if (!rs->m_pendingBypassedAnalysis.items.empty())
	{
		std::vector<RendererState::VpvPendingBypassedAnalysisFrame> pendingBypassed;
		pendingBypassed.swap(rs->m_pendingBypassedAnalysis.items);
		struct PendingBypassedGuard
		{
			std::vector<RendererState::VpvPendingBypassedAnalysisFrame>* items;
			~PendingBypassedGuard() noexcept
			{
				for (auto& pending : *items)
					pending.queued.frame.SourceBufferRelease();
				items->clear();
			}
		} pendingBypassedGuard{ &pendingBypassed };
		for (const auto& pending : pendingBypassed)
		{
			SubmitBypassedIngressFrameAnalysis(
				s, pending.queued, pending.meta, pending.conversionOverride,
				r.m_timingClock, r.m_measuredFrameRate.load(std::memory_order_relaxed));
		}
	}

	if (!rs->m_motionAheadFrames.empty() || s->vectorEngine.MotionFeedPtr() != nullptr)
	{
		const auto handoffStarted = SteadyClock::now();
		MotionAhead::AheadView<
			ImplState,
			RendererState::VpvMotionAheadFrame,
			ITimingClock> aheadView{
			*s,
			rs->m_motionAheadFrames,
			r.m_timingClock,
			r.m_measuredFrameRate
		};
		size_t motionProcessedCount = 0;
		MotionAhead::RunQueueWalk(aheadView, &motionProcessedCount);
		for (auto& ahead : rs->m_motionAheadFrames)
			ahead.frame.SourceBufferRelease();
		rs->m_motionAheadFrames.clear();
		if (motionProcessedCount > 0)
		{
			const double handoffMs =
				std::chrono::duration<double, std::milli>(SteadyClock::now() - handoffStarted).count();
			const VpQueueTiming::ArrivalWalkEwmaEpoch motionEpoch =
				VpQueueTiming::MakeMotionWalkEpoch(
					s->publishedFrameGeneration.load(std::memory_order_acquire),
					static_cast<uint64_t>(s->EffectiveLatencyMode()));
			std::lock_guard<std::mutex> ewmaLock(s->arrivalWalkEwmaMutex);
			s->motionHandoffMaxMs.store(
				(std::max)(s->motionHandoffMaxMs.load(std::memory_order_relaxed), handoffMs),
				std::memory_order_relaxed);
			s->motionHandoffTotalMs.store(
				s->motionHandoffTotalMs.load(std::memory_order_relaxed) + handoffMs,
				std::memory_order_relaxed);
			s->motionHandoffCount.fetch_add(1, std::memory_order_relaxed);
			(void)VpQueueTiming::UpdateArrivalWalkEwma(s->motionWalkEwma, motionEpoch, motionProcessedCount, handoffMs);
		}
	}

	if (!rs->m_sourceAheadFrames.empty())
	{
		SourceResolution::SourceAheadView<
			ImplState,
			LibplaceboVideoRenderer::QueuedFrame> sourceView{
			*s,
			rs->m_sourceAheadFrames
		};
		SourceResolution::RunAheadWalk(sourceView);
		if (!s->sourceAheadLogged)
		{
			s->sourceAheadLogged = true;
			DebugLog::Log(
				"Source resolution look-ahead: watching %zu queued frame(s) ahead",
				rs->m_sourceAheadFrames.size());
		}
		for (auto& ahead : rs->m_sourceAheadFrames)
			ahead.frame.SourceBufferRelease();
		rs->m_sourceAheadFrames.clear();
	}
	// F20 S4: feed coming queued frames to the Dynamic Drive look-ahead observer through the ONE
	// tested loop (DynamicDriveShared::RunLookaheadWalk) and measure its time for the arrival-walk margin.
	if (const std::shared_ptr<QueuedFrameStatistics::IObserver> ledObserver =
		s->dynamicDrive.WalkObserver())
	{
		const auto ledWalkStarted = SteadyClock::now();
		const size_t wantedFuture = s->dynamicDrive.WantedLookaheadFrames();
		size_t ledProcessedFrames = 0;
		if (wantedFuture == 0)
		{
			s->dynamicDrive.RunLookaheadWalk(nullptr, 0u, 0u);
		}
		else
		{
			struct LedWalkSnapshot
			{
				LibplaceboVideoRenderer::QueuedFrame qf;
				int fileNominalRange = FileFrameTiming::kNominalRangeUnknown;
			};
			std::vector<LedWalkSnapshot> ledFrames;
			struct LedFramesGuard
			{
				std::vector<LedWalkSnapshot>* items;
				~LedFramesGuard() noexcept
				{
					for (auto& item : *items)
						item.qf.frame.SourceBufferRelease();
					items->clear();
				}
			} ledGuard{ &ledFrames };
			{
				std::lock_guard<std::mutex> queueLock(r.m_queueMutex);
				for (const auto& qf : r.m_frameQueue)
				{
					if (qf.cadenceRepeat || !qf.state || !qf.state->displayMode)
						continue;
					if (!ledFrames.empty() && (ledFrames.size() - 1) >= wantedFuture)
						break;
					int nominalRange = FileFrameTiming::kNominalRangeUnknown;
					if (qf.analysis)
					{
						const auto mIt = rs->m_queueFlight.frameMeta.find(qf.sourceSequence);
						if (mIt != rs->m_queueFlight.frameMeta.end() && mIt->second.fileFrame)
							nominalRange = mIt->second.fileNominalRange;
					}
					ledFrames.push_back(LedWalkSnapshot{ qf, nominalRange });
					ledFrames.back().qf.frame.SourceBufferAddRef();
				}
			}
			for (auto& item : ledFrames)
			{
				if (item.qf.analysis)
					VpvTrackAnalysisCache(sHold, item.qf.analysis, item.fileNominalRange);
			}
			const int rawRangeOvr = s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
			const AnalysisLumaRange analysisRangeOvr =
				rawRangeOvr == 2 ? AnalysisLumaRange::Full :
				rawRangeOvr == 1 ? AnalysisLumaRange::Limited : AnalysisLumaRange::Unknown;
			std::vector<VpvPreparedAnalysisFrame> preparedFrames(ledFrames.size());
			std::vector<LedDrive::DynamicDriveShared::AheadWalkEntry> walkEntries(ledFrames.size());
			for (size_t i = 0; i < ledFrames.size(); ++i)
			{
				const auto& qf = ledFrames[i].qf;
				walkEntries[i].sourceSequence = qf.sourceSequence;
				if (qf.sourceSequence == 0 || !ledObserver->WantsFrame(qf.sourceSequence))
					continue;
				const VideoState& qfState = *qf.state;
				preparedFrames[i] = VpvHostAccess::ImplState::PrepareFrameAnalysis(
					qf.frame,
					qfState,
					qf.converted,
					qf.analysis,
					AnalysisSourceProfile::QueuedCapture,
					qf.activePictureIdentity.sourceFormatGeneration,
					false,
					qfState.dolbyVisionTunnel,
					nullptr,
					analysisRangeOvr);
				if (!preparedFrames[i].source.IsValid())
					continue;
				const FrameAnalysis::Rect arrivalRect = ResolveArrivalPictureRect(
					s, qf, preparedFrames[i].source.width, preparedFrames[i].source.height);
				if (arrivalRect.right > arrivalRect.left && arrivalRect.bottom > arrivalRect.top)
				{
					walkEntries[i].activePicture.left = arrivalRect.left;
					walkEntries[i].activePicture.top = arrivalRect.top;
					walkEntries[i].activePicture.right = arrivalRect.right;
					walkEntries[i].activePicture.bottom = arrivalRect.bottom;
				}
				walkEntries[i].luma = &preparedFrames[i].source;
				++ledProcessedFrames;
			}
			(void)s->dynamicDrive.RunLookaheadWalk(walkEntries.data(), walkEntries.size(), 0u);
		}
		if (wantedFuture > 0 && ledProcessedFrames > 0)
		{
			const double ledWalkMs =
				std::chrono::duration<double, std::milli>(SteadyClock::now() - ledWalkStarted).count();
			const VpQueueTiming::ArrivalWalkEwmaEpoch ledEpoch =
				VpQueueTiming::MakeLedWalkEpoch(
					s->publishedFrameGeneration.load(std::memory_order_acquire),
					static_cast<uint64_t>(wantedFuture));
			std::lock_guard<std::mutex> ewmaLock(s->arrivalWalkEwmaMutex);
			s->ledWalkTotalMs.store(
				s->ledWalkTotalMs.load(std::memory_order_relaxed) + ledWalkMs,
				std::memory_order_relaxed);
			s->ledWalkCount.fetch_add(1, std::memory_order_relaxed);
			(void)VpQueueTiming::UpdateArrivalWalkEwma(s->ledWalkEwma, ledEpoch, ledProcessedFrames, ledWalkMs);
		}
	}
	s->shaderCompile.Mark(s->cache, "preview ahead walks");   // L2 stage A gap mark
	}
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::RunPreviewAheadWalks,
			"RunPreviewAheadWalks",
			"host hook fault",
			"RunPreviewAheadWalks repeated exception; skipping preview walks",
			e.what(),
			s);
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::RunPreviewAheadWalks,
			"RunPreviewAheadWalks",
			"host hook fault",
			"RunPreviewAheadWalks repeated exception; skipping preview walks",
			"unknown",
			s);
	}
}


// VPV-GATED: runs before Bill's OnVideoFrame / UpdateFrameRateAndPPM on VP-V pathway only.
// Returns a scope guard that unconditionally clears m_ingressClassifiedBeforeRate when OnVideoFrame exits.
VpvS3FrameGuard VpvHostAccess::BeforeVideoFrame(LibplaceboVideoRenderer& r, VideoFrame& videoFrame)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return VpvS3FrameGuard{};
	if (r.m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
		return VpvS3FrameGuard{};
	uint64_t enqueueGeneration = 0;
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		if (r.m_stopRequested)
			return VpvS3FrameGuard{};
		enqueueGeneration = r.m_queueGeneration;
	}
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.IngressCountersBefore();
	rs.IngressClassifyTimestamp(videoFrame, enqueueGeneration, true);
	rs.m_ingressClassifiedBeforeRate = true;
	return VpvS3FrameGuard(&rs, &ClearIngressClassifiedFlag);
}

// VpvHostAccess::BeforeStop, AfterRetire, and BeforeRendererDestroying moved to
// src/VP-V/host/LvrHostTeardown.cpp (SCO-S-3 centralized 7-stage teardown engine).

// VPV-GATED
void VpvHostAccess::BeforeReset(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.ClearPendingHdr10Plus();
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		rs.m_lastObservedSceneCorrectionDrops = r.m_sceneCorrectionDropCount.load(std::memory_order_relaxed);
		rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::GenerationReset);
	}
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, s.get());
		s->hiccupRepairNoticeResetPending.store(true, std::memory_order_release);
		s->SyncFallback(FallbackCatalog::HiccupRepairUnavailable(false));
		s->motionLastStateReset.store(true, std::memory_order_release);
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
		s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->ledSeekJumpPending.store(true, std::memory_order_release);   // F140: decouple seek restart from resync_event
		s->grainSeparationHost.ForgetHistory(s.get());
		VpvHostInternal::ResetArrivalWalkState(*s);
		s->vpv.sourceAnalysis.sourceMonitor.PostDiscontinuity("resync or source change");   // SR-6: Reset runs off the render thread
	}
	rs.m_pulldownLiveResetRequested.store(false, std::memory_order_release);
	rs.m_pulldownResetRequested.store(true, std::memory_order_release);
}

// VPV-GATED
void VpvHostAccess::BeforeResetLiveQueue(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.ClearPendingHdr10Plus();
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		rs.m_lastObservedSceneCorrectionDrops = r.m_sceneCorrectionDropCount.load(std::memory_order_relaxed);
		rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::GenerationReset);
	}
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::LiveQueueReset, s.get());
		s->hiccupRepairNoticeResetPending.store(true, std::memory_order_release);
		s->SyncFallback(FallbackCatalog::HiccupRepairUnavailable(false));
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
		s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->ledSeekJumpPending.store(true, std::memory_order_release);   // F140: decouple seek restart from resync_event
		s->grainSeparationHost.ForgetHistory(s.get());
		VpvHostInternal::ResetArrivalWalkState(*s);
		s->vpv.sourceAnalysis.sourceMonitor.PostDiscontinuity(
			"live queue reset (seek or skip)");   // SR-6: ResetLiveQueue runs off the render thread
	}
	rs.m_pulldownLiveResetRequested.store(true, std::memory_order_release);
}


// RendererState ingress, file-frame & queue-timing member bodies
#include <VP-V/modules/input/queue_timing/IngressPolicy.inl>
#include <VP-V/modules/input/queue_timing/TimedFileFrames.inl>
#include <VP-V/modules/input/queue_timing/QueueDelayHold.inl>
#include <VP-V/modules/input/queue_timing/QueueTarget.inl>

