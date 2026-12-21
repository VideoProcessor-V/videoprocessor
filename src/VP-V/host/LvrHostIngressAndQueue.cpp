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
#include <exception>
#include <new>
#include <VP-V/modules/input/capture/EarlyUploadWorkerQueue.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/core/WarmupWorkerReaper.h>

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
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;
}

namespace
{
	void ClearIngressClassifiedFlag(void* ptr) noexcept
	{
		if (ptr)
			static_cast<VpvHostAccess::RendererState*>(ptr)->m_ingressClassifiedBeforeRate = false;
	}

	thread_local bool g_resolvingQueueTarget = false;

	struct QueueTargetResolvingScope
	{
		QueueTargetResolvingScope() { g_resolvingQueueTarget = true; }
		~QueueTargetResolvingScope() { g_resolvingQueueTarget = false; }
	};

	// Steady VP-V queue target (without the transient +1 cadence-repeat / pre-5s startup
	// backlog-trim exemptions applied only for Bill's backlog recovery in TryResolveQueueTarget).
	size_t ResolveSteadyQueueTarget(
		const LibplaceboVideoRenderer* r,
		size_t billTarget,
		size_t desired,
		size_t capacity)
	{
		RendererExtension::QueueTargetContext qc;
		qc.desired = desired;
		qc.capacity = capacity;
		return RendererExtension::ResolveQueueTarget(r, qc, billTarget);
	}

	struct NativeRgbEarlyUploadJob
	{
		std::shared_ptr<VpvHostAccess::ImplState> impl;
		std::shared_ptr<EarlyUploadHandoff> handoff;
		std::shared_ptr<VideoFrame> frame;
		size_t rowBytes = 0;
		int height = 0;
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
		if (job.handoff)
			job.handoff->RunUpload([]() { return std::shared_ptr<void>(); });
	}

	void RunNativeRgbUploadJob(const NativeRgbEarlyUploadJob& job) noexcept
	{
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
	rs.m_fileSlotGate.Notify();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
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
	}
	RendererExtension::NotifyQueue(RendererExtension::QueueEvent::BacklogFlush, s);
	if (s->RenderAheadActive())
		s->dejudderExtras.renderAheadFlushReanchor.store(true, std::memory_order_release);
}

// VPV-GATED
namespace
{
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
		s.grainSeparationHost.ForgetHistory(&s);
	}
}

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
			r.m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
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
void VpvHostAccess::OnConvertedPublished(
	LibplaceboVideoRenderer& r,
	bool ok,
	const VideoFrame& frame,
	const void* statePtr,
	uint64_t sequence)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	const std::shared_ptr<ImplState> sHold = rs ? rs->FindImplShared() : std::shared_ptr<ImplState>();
	ImplState* const s = sHold.get();
	if (!s)
		return;

	std::shared_ptr<void> publishedExtension;
	LibplaceboVideoRenderer::QueuedFrame analysed;
	VpvQueuedFrameMeta analysedMeta;
	bool analyse = false;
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
	std::string behind;
	if (!prepareErr.empty())
		s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr);
	else if (s->frameAnalysis.FallbackReason(behind))
		s->EngageFallback(FrameAnalysis::kFallbackId, behind);
	else
		s->ReleaseFallback(FrameAnalysis::kFallbackId);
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
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.ReleasePreviewAheadFrames();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* s = sHold.get();
	if (!s)
		return;
	const size_t futureCount = r.m_frameQueue.size() > 1 ? r.m_frameQueue.size() - 1 : 0;
	s->queuedFutureFrames.store(futureCount, std::memory_order_release);
	size_t billTarget = 0;
	{
		const QueueTargetResolvingScope scope;
		billTarget = r.PrefillTargetLocked();
	}
	const size_t target = ResolveSteadyQueueTarget(
		&r, billTarget, r.m_frameQueueDesiredDepth, r.m_frameQueueMaxSize);
	s->queueAheadCapacity.store(
		static_cast<int>(target > 1 ? target - 1 : 0),
		std::memory_order_release);
	s->queuedAheadCounts[(std::min)(futureCount, size_t{ 9 })].fetch_add(
		1,
		std::memory_order_relaxed);
	for (const auto& qf : r.m_frameQueue)
	{
		if (qf.cadenceRepeat || !qf.analysis)
			continue;
		const auto mIt = rs.m_queueFlight.frameMeta.find(qf.sourceSequence);
		VpvTrackAnalysisCache(sHold, qf.analysis,
			(mIt != rs.m_queueFlight.frameMeta.end() && mIt->second.fileFrame)
				? mIt->second.fileNominalRange
				: FileFrameTiming::kNominalRangeUnknown);
	}

	MotionAhead::CollectQueueAhead(s, r.m_frameQueue, rs.m_motionAheadFrames);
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
	{
		VideoStateComPtr prevState = rs.m_motionLastState;
		for (size_t index = 0; index < r.m_frameQueue.size(); ++index)
		{
			const auto& q = r.m_frameQueue[index];
			if (q.cadenceRepeat || !q.state)
				continue;
			const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
			const bool qGapBefore = metaIt != rs.m_queueFlight.frameMeta.end() && metaIt->second.gapBefore;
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
}

namespace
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
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
		return;
	DrainPendingDynamicDriveAttach(*rs);
	struct PreviewAheadGuard
	{
		RendererState* rs;
		~PreviewAheadGuard() noexcept { if (rs) rs->ReleasePreviewAheadFrames(); }
	} previewAheadGuard{ rs };
	ImplState* s = rs->FindImpl();
	if (!s)
		return;

	if (!rs->m_motionAheadFrames.empty())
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
		MotionAhead::RunQueueWalk(aheadView);
		for (auto& ahead : rs->m_motionAheadFrames)
			ahead.frame.SourceBufferRelease();
		rs->m_motionAheadFrames.clear();
		const double handoffMs =
			std::chrono::duration<double, std::milli>(SteadyClock::now() - handoffStarted).count();
		s->motionHandoffMaxMs = (std::max)(
			s->motionHandoffMaxMs.load(std::memory_order_relaxed),
			handoffMs);
		s->motionHandoffTotalMs =
			s->motionHandoffTotalMs.load(std::memory_order_relaxed) + handoffMs;
		s->motionHandoffCount.fetch_add(1, std::memory_order_relaxed);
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
	s->shaderCompile.Mark(s->cache, "preview ahead walks");   // L2 stage A gap mark
}

// VPV-GATED
void VpvHostAccess::OnFrameDequeued(
	LibplaceboVideoRenderer& r,
	const void* statePtr,
	const VideoFrame& frame,
	uint64_t sourceSequence,
	uint64_t frameGeneration)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	const auto& state = *static_cast<const VideoStateComPtr*>(statePtr);
	const bool discontinuity = frame.IsSourceDiscontinuity();
	RendererState& rs = VpvHostStore::RendererOf(r);
	DrainPendingDynamicDriveAttach(rs);
	rs.m_fileSlotGate.Notify();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	s->ownerRenderer = &r;
	const timingclocktime_t dequeuedTimingTs = frame.GetTimingTimestamp();
	if (dequeuedTimingTs != TIMING_CLOCK_TIME_INVALID)
	{
		s->dequeuedTimingTimestamp.store(static_cast<int64_t>(dequeuedTimingTs), std::memory_order_release);
		s->hasDequeuedTimingTimestamp.store(true, std::memory_order_release);
	}
	else
	{
		s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
	}
	const uint64_t prevSourceSequence = s->currentSourceSequence;
	const uint64_t prevFrameGeneration = s->currentFrameGeneration;
	const bool isRepeatDequeueOfSameFrame =
		(sourceSequence != 0 && sourceSequence == prevSourceSequence && frameGeneration == prevFrameGeneration);
	s->currentSourceSequence = sourceSequence;
	s->currentFrameGeneration = frameGeneration;
	s->publishedFrameGeneration.store(frameGeneration, std::memory_order_release);
	s->publishedFormatKey.store(state ? AlphaSourceFormatKey(*state) : 0u, std::memory_order_release);

	VpvQueuedFrameMeta dequeuedMeta;
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		const auto it = rs.m_queueFlight.frameMeta.find(sourceSequence);
		if (it != rs.m_queueFlight.frameMeta.end())
		{
			dequeuedMeta = it->second;
			// Preserve steady per-frame metadata (HDR10+, filmHz, arrivalQpc, fileFrame) across cadenceRepeat
			// re-dequeues of sourceSequence (pruned when sourceSequence + 1 dequeues), while consuming one-shot
			// ingress gap/discontinuity transition flags once on the initial dequeue.
			it->second.dequeuedOnce = true;
			it->second.gapBefore = false;
			it->second.gapFrames = 0;
			it->second.gapCause = nullptr;
			it->second.fileDiscontinuity = false;
			it->second.filmUpdate = false;
			s->drawFileNominalRange = dequeuedMeta.fileFrame
				? dequeuedMeta.fileNominalRange
				: FileFrameTiming::kNominalRangeUnknown;
		}
		else if (sourceSequence != prevSourceSequence)
		{
			s->drawFileNominalRange = FileFrameTiming::kNominalRangeUnknown;
		}
		s->publishedDrawFileNominalRange.store(s->drawFileNominalRange, std::memory_order_release);
		VpvLvrHelpers::PruneFrameMetaBeforeLocked(rs.m_queueFlight.frameMeta, sourceSequence);
		// Inspect next/ahead queued frames for de-judder B and C pairs.
		s->repeatNextQueued = !r.m_frameQueue.empty() &&
			r.m_frameQueue.front().cadenceRepeat &&
			r.m_frameQueue.front().sourceSequence == sourceSequence;
		s->dejudderNextConvertedPayload.reset();
		s->dejudderNextSourceSequence = 0;
		s->dejudderNextPts = 0.0;
		s->dejudderAheadPayload.reset();
		s->dejudderAheadPayloadSequence = 0;
		s->vpFillNextSequence = 0;
		s->vpFillGapFrames = 0;
		s->vpGapFillStandalone = false;

		auto metaOf = [&rs](uint64_t seq) -> const VpvQueuedFrameMeta* {
			const auto found = rs.m_queueFlight.frameMeta.find(seq);
			return found != rs.m_queueFlight.frameMeta.end() ? &found->second : nullptr;
		};
		if (!r.m_frameQueue.empty() && !dequeuedMeta.fileMotionOff)
		{
			const VpvQueuedFrameMeta* const frontMeta = metaOf(r.m_frameQueue.front().sourceSequence);
			const bool frontMotionOff = frontMeta && frontMeta->fileMotionOff;
			if (!frontMotionOff)
			{
				LARGE_INTEGER qpcFrequencyPair{};
				const bool qpcKnown =
					QueryPerformanceFrequency(&qpcFrequencyPair) && qpcFrequencyPair.QuadPart > 0;
				const double measuredHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
				const double pairRateHz = dequeuedMeta.filmHz > 0.0 ? dequeuedMeta.filmHz :
					measuredHz > 0.0 ? measuredHz :
					(state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0);
				auto frameTime = [&](uint64_t seq, double filmHz, bool isFileFrame,
					int64_t arrival, const VideoFrame& f) -> double {
					if ((filmHz > 0.0 || isFileFrame) && arrival > 0 && qpcKnown)
						return static_cast<double>(arrival) / static_cast<double>(qpcFrequencyPair.QuadPart);
					double hwSec = 0.0;
					if (r.m_timingClock && CaptureTimestampGap::TryHardwareTimestampSeconds(
						static_cast<long long>(f.GetTimingTimestamp()),
						static_cast<long long>(TIMING_CLOCK_TIME_INVALID),
						static_cast<long long>(r.m_timingClock->TimingClockTicksPerSecond()),
						hwSec))
					{
						return hwSec;
					}
					return pairRateHz > 0.0 ? static_cast<double>(seq) / pairRateHz : 0.0;
				};
				const bool interpolatingNow = s->interpolating;
				const bool frontFilmUpdate = !r.m_frameQueue.front().cadenceRepeat && frontMeta && frontMeta->filmUpdate;
				const bool frontGapBefore = frontMeta && frontMeta->gapBefore;
				const VpvQueuedFrameMeta* const secondMeta =
					r.m_frameQueue.size() >= 2 ? metaOf(r.m_frameQueue[1].sourceSequence) : nullptr;
				const bool secondFilmUpdate = secondMeta && secondMeta->filmUpdate;
				const bool skipUpdate = interpolatingNow && frontFilmUpdate &&
					r.m_frameQueue.size() >= 2 && !frontGapBefore && !secondFilmUpdate;
				const auto& next = skipUpdate ? r.m_frameQueue[1] : r.m_frameQueue.front();
				const VpvQueuedFrameMeta* const nextMeta = skipUpdate ? secondMeta : frontMeta;
				const double nextFilmHz = nextMeta ? nextMeta->filmHz : 0.0;
				const int64_t nextArrivalQpc = nextMeta ? nextMeta->arrivalQpc : 0;
				const bool nextFileFrame = nextMeta && nextMeta->fileFrame;
				const bool nextGapBefore = nextMeta && nextMeta->gapBefore;
				const uint32_t nextGapFrames = nextMeta ? nextMeta->gapFrames : 0;
				const bool nextFilmUpdate = nextMeta && nextMeta->filmUpdate;
				const bool nextFileMotionOff = nextMeta && nextMeta->fileMotionOff;

				const double timeA = frameTime(
					sourceSequence, dequeuedMeta.filmHz, dequeuedMeta.fileFrame,
					dequeuedMeta.arrivalQpc, frame);
				const double timeB = frameTime(
					next.sourceSequence, nextFilmHz, nextFileFrame, nextArrivalQpc, next.frame);
				const int maxSpan = InterpolationTimeline::MaxPairSpanFrames(
					pairRateHz, s->TimelineDisplayHz(), s->vpvSettings.generalRateFixes);
				const bool spanOk = pairRateHz > 0.0 && timeA > 0.0 && timeB > timeA &&
					timeB - timeA <= (maxSpan + 0.25) / pairRateHz;
				const bool fillGap = InterpolationTimeline::GapFillPair(
					nextGapBefore, s->vpvSettings.interpolationFillGaps, nextGapFrames, spanOk,
					s->lowLatencyQueueActive.load(std::memory_order_acquire), maxSpan);
				const bool gapFillStandalone =
					InterpolationTimeline::GapFillStandalone(fillGap, interpolatingNow);
				const bool timeAFromQpc = (dequeuedMeta.filmHz > 0.0 || dequeuedMeta.fileFrame) &&
					dequeuedMeta.arrivalQpc > 0 && qpcKnown;
				const bool timeBFromQpc = (nextFilmHz > 0.0 || nextFileFrame) &&
					nextArrivalQpc > 0 && qpcKnown;
				const bool adjacentOk = fillGap || !s->vpvSettings.timingContinuityFixes ||
					CaptureTimestampGap::AdjacentPairTimes(
						timeA, timeAFromQpc, timeB, timeBFromQpc, pairRateHz);

				// Native planar P010/P210 streams bypass Bill's ConversionLoop (formatter == nullptr),
				// so next.converted is null even when a contiguous next queued frame is ready in host RAM.
				// Publish dejudderNextSourceSequence / dejudderNextPts for such contiguous native planar
				// frames so VectorEngine::ServeStatistics(seq, seq+1) looks up ahead pairs normally,
				// while keeping dejudderNextConvertedPayload and gap-fill synthesis gated on next.converted.
				const bool nextNativePlanar = !next.converted && next.state &&
					!next.state->dolbyVisionTunnel && next.frame.GetData() != nullptr &&
					r.m_videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
					(next.state->videoFrameEncoding == VideoFrameEncoding::P010 ||
					 next.state->videoFrameEncoding == VideoFrameEncoding::P210);
				if (!nextFileMotionOff &&
					next.generation == frameGeneration && !next.cadenceRepeat &&
					(!nextGapBefore || fillGap) && !nextFilmUpdate &&
					(!skipUpdate || spanOk) && adjacentOk &&
					next.sourceSequence != sourceSequence &&
					(next.converted || (nextNativePlanar && !nextGapBefore)) &&
					VpvLvrUtil::SameDejudderVideoState(state, next.state))
				{
					s->dejudderNextSourceSequence = next.sourceSequence;
					s->dejudderNextPts = timeB;
					if (next.converted)
					{
						s->dejudderNextConvertedPayload = next.converted;
						s->vpFillNextSequence = (fillGap || skipUpdate) ? next.sourceSequence : 0;
						s->vpFillMaxSpan = maxSpan;
						s->vpFillGapFrames = fillGap ? nextGapFrames : 0;
						s->vpGapFillStandalone = gapFillStandalone;
						if (fillGap && ++s->vpGapPairs <= 20)
						{
							DebugLog::Log(
								"Interpolation: gap pair across %u missed frame(s) (interpolation_fill_gaps)",
								static_cast<unsigned>(nextGapFrames));
						}
					}
				}
				else if (nextGapBefore && s->vpvSettings.interpolationFillGaps &&
					++s->vpGapPairsRefused <= 20)
				{
					DebugLog::Log(
						"Interpolation: gap not paired (%u missed, span ok %d (%.1f ms at %.3f Hz), fill %d, "
						"generation %d, repeat %d, update %d, adjacent %d, converted %d, same state %d, low latency %d)",
						static_cast<unsigned>(nextGapFrames), spanOk ? 1 : 0, (timeB - timeA) * 1000.0, pairRateHz,
						fillGap ? 1 : 0, next.generation == frameGeneration ? 1 : 0, next.cadenceRepeat ? 1 : 0,
						nextFilmUpdate ? 1 : 0, adjacentOk ? 1 : 0, next.converted ? 1 : 0,
						VpvLvrUtil::SameDejudderVideoState(state, next.state) ? 1 : 0,
						s->lowLatencyQueueActive.load(std::memory_order_acquire) ? 1 : 0);
				}
			}
		}

		if (s->dejudderNextConvertedPayload && r.m_frameQueue.size() >= 2)
		{
			const auto& after = r.m_frameQueue[1];
			const VpvQueuedFrameMeta* const afterMeta = metaOf(after.sourceSequence);
			const bool afterGapBefore = afterMeta && afterMeta->gapBefore;
			const bool afterFilmUpdate = afterMeta && afterMeta->filmUpdate;
			const bool afterFileMotionOff = afterMeta && afterMeta->fileMotionOff;
			const bool historyFixes = s->vpvSettings.motionHistoryFixes;
			bool afterAdjacent = true;
			if (historyFixes && after.converted && s->dejudderNextConvertedPayload)
			{
				LARGE_INTEGER qpcFrequencyAfter{};
				const bool qpcKnownAfter =
					QueryPerformanceFrequency(&qpcFrequencyAfter) && qpcFrequencyAfter.QuadPart > 0;
				auto queuedTime = [&](
					const LibplaceboVideoRenderer::QueuedFrame& q,
					const VpvQueuedFrameMeta* m,
					double fallbackRateHz) -> double {
					if (m && (m->filmHz > 0.0 || m->fileFrame) && m->arrivalQpc > 0 && qpcKnownAfter)
						return static_cast<double>(m->arrivalQpc) / static_cast<double>(qpcFrequencyAfter.QuadPart);
					double hwSec = 0.0;
					if (r.m_timingClock && CaptureTimestampGap::TryHardwareTimestampSeconds(
						static_cast<long long>(q.frame.GetTimingTimestamp()),
						static_cast<long long>(TIMING_CLOCK_TIME_INVALID),
						static_cast<long long>(r.m_timingClock->TimingClockTicksPerSecond()),
						hwSec))
					{
						return hwSec;
					}
					return fallbackRateHz > 0.0 ? static_cast<double>(q.sourceSequence) / fallbackRateHz : 0.0;
				};
				const LibplaceboVideoRenderer::QueuedFrame* nextQueued = nullptr;
				const VpvQueuedFrameMeta* nextQueuedMeta = nullptr;
				for (size_t i = 0; i < r.m_frameQueue.size() && i < 2; ++i)
				{
					if (r.m_frameQueue[i].sourceSequence == s->dejudderNextSourceSequence)
					{
						nextQueued = &r.m_frameQueue[i];
						nextQueuedMeta = metaOf(r.m_frameQueue[i].sourceSequence);
					}
				}
				if (nextQueued && s->vpvSettings.timingContinuityFixes)
				{
					const double afterFilmHz = afterMeta ? afterMeta->filmHz : 0.0;
					const double measuredHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
					const double afterRateHz = afterFilmHz > 0.0 ? afterFilmHz :
						measuredHz > 0.0 ? measuredHz :
						(state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0);
					const bool nextFromQpc = nextQueuedMeta &&
						(nextQueuedMeta->filmHz > 0.0 || nextQueuedMeta->fileFrame) &&
						nextQueuedMeta->arrivalQpc > 0 && qpcKnownAfter;
					const bool afterFromQpc = afterMeta &&
						(afterFilmHz > 0.0 || afterMeta->fileFrame) &&
						afterMeta->arrivalQpc > 0 && qpcKnownAfter;
					afterAdjacent = CaptureTimestampGap::AdjacentPairTimes(
						queuedTime(*nextQueued, nextQueuedMeta, afterRateHz),
						nextFromQpc,
						queuedTime(after, afterMeta, afterRateHz),
						afterFromQpc,
						afterRateHz);
				}
				auto classifyDv = [&](const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& p) {
					const VideoFrameEncoding capEnc = Vpv::Capture::CaptureEncodingOf(p);
					const VideoFrameEncoding enc = capEnc != VideoFrameEncoding::UNKNOWN
						? capEnc
						: (state ? state->videoFrameEncoding : VideoFrameEncoding::UNKNOWN);
					const bool sdrFallbackRenders =
						enc == VideoFrameEncoding::R210 ||
						(s->vpvSettings.dvTunnelFixes &&
							(enc == VideoFrameEncoding::R10b || enc == VideoFrameEncoding::R10l));
					return DejudderPolicy::ClassifyDolbyVisionFrame(
						p.dolby.valid,
						p.dolby.requiresBlackFrame,
						p.dolby.allowSdrFallback,
						p.dolby.rgbBitAlignment == 1 || p.dolby.rgbBitAlignment == 2,
						sdrFallbackRenders);
				};
				afterAdjacent = afterAdjacent && DejudderPolicy::DolbyVisionPairTrusted(
					state && state->dolbyVisionTunnel,
					classifyDv(*s->dejudderNextConvertedPayload),
					classifyDv(*after.converted),
					DejudderPolicy::DolbyVisionMatricesOf(s->dejudderNextConvertedPayload->dolby),
					DejudderPolicy::DolbyVisionMatricesOf(after.converted->dolby),
					true);
			}
			if (!afterFileMotionOff &&
				after.generation == frameGeneration && !after.cadenceRepeat &&
				!afterGapBefore && !afterFilmUpdate &&
				after.sourceSequence != s->dejudderNextSourceSequence &&
				after.sourceSequence != sourceSequence &&
				after.converted && VpvLvrUtil::SameDejudderVideoState(state, after.state) &&
				afterAdjacent)
			{
				s->dejudderAheadPayload = after.converted;
				s->dejudderAheadPayloadSequence = after.sourceSequence;
			}
		}
		rs.m_currentFrameMeta = dequeuedMeta;
	}
	s->currentCallbackQpc = dequeuedMeta.callbackQpc;
	s->dejudderArrivalQpc = dequeuedMeta.arrivalQpc;
	s->dejudderArrivalIsFrameStart = dequeuedMeta.arrivalIsFrameStart;
	s->pulldownFilmHz = dequeuedMeta.filmHz;
	s->fileFrameSource = dequeuedMeta.fileFrame;

	// Fix soak-shader: finished warm-up blobs enter the shared cache BETWEEN windows, on the VP-V pathway only (this spot also runs on
	// the Original pathway; the blob stays published until the first VP-V frame after a return).
	const bool originalOnDequeue = s->pipelineSlots.OriginalPathway();
	// L2-A-M1: attach compile attribution to PassTimerHook on the VP-V pathway only so Original does zero extra pl_cache reads.
	s->passTimerHook.AttachCompileCounter(originalOnDequeue ? nullptr : &s->shaderCompile, originalOnDequeue ? nullptr : s->cache);
	if (!originalOnDequeue)
	{
		LoadTestShaderCacheOverrideOnce(*s);
		// Close any leaked open window BEFORE adopting worker warm-up blobs so adopted worker shaders can never
		// be billed to the leaked window as render compiles.
		ShaderCompileCounter::FrameResult leakedCompile = s->shaderCompile.CloseLeakedWindow(s->cache);
		s->rebaseWarmup.Adopt(s->shaderCompile, s->cache);
		s->motionWarmup.Adopt(s->shaderCompile, s->cache);
		s->contrastRecoveryWarmup.Adopt(s->shaderCompile, s->cache);
		s->SyncFallback(VpWarmupReaper::RetireFallbackDecision(s->warmupReaperOwnerId));
		// fix soak-shader: frame window opens. L2 stage A: growth since the previous frame end (the extras, the idle keeper) is named too.
		ShaderCompileCounter::FrameResult beginLeaked;
		const ShaderCompileCounter::FrameResult gapCompile = s->shaderCompile.FrameBegin(s->cache, &beginLeaked, sourceSequence);
		if (!leakedCompile.grew && beginLeaked.grew)
			leakedCompile = beginLeaked;
		if (leakedCompile.logLine)
			DebugLog::Log("%s", ShaderCompileCounter::FormatCompileLine(
				leakedCompile.added, static_cast<unsigned long long>(leakedCompile.sequence), leakedCompile.stages).c_str());
		if (leakedCompile.summaryLine)
			DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
				static_cast<unsigned long long>(s->shaderCompile.Snapshot().renderCompiles));
		if (gapCompile.logLine)
			DebugLog::Log("%s", ShaderCompileCounter::FormatGapLine(gapCompile.added, sourceSequence, gapCompile.stages).c_str());
		if (gapCompile.summaryLine)
			DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
				static_cast<unsigned long long>(s->shaderCompile.Snapshot().renderCompiles));
	}
	const int frameW = (state && state->displayMode) ? static_cast<int>(state->displayMode->FrameWidth()) : 0;
	const int frameH = (state && state->displayMode) ? static_cast<int>(state->displayMode->FrameHeight()) : 0;
	// On capture_path: gpu (fast queue pop racing OnConvertedPublished) and NativeRgb GPU ingest (which bypasses
	// ConversionLoop), OnConvertedPublished can miss delivering the CPU SourceFrameView before Begin/AnalyzeScene.
	// Deliver from the dequeued host-RAM VideoFrame synchronously only when the analysis lane is expected,
	// the tap wants frames, and seq is not yet present.
	if (!originalOnDequeue && sourceSequence > 0 && state && state->displayMode && !state->dolbyVisionTunnel &&
		frame.GetData() && VpFrameAnalysis::SourceFrameTap::Wants(s))
	{
		Vpv::Skeleton::IExternalDemand* const tapDemand = Vpv::Skeleton::Demand();
		if (tapDemand && tapDemand->LaneExpected(s) && !tapDemand->HasSourceFrame(s, sourceSequence))
		{
			try
			{
				const auto tmpCache = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::AnalysisPayload>();
				VpvTrackAnalysisCache(sHold, tmpCache, s->drawFileNominalRange);
				const int rawRangeOvr = s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
				const AnalysisLumaRange analysisRangeOvr =
					rawRangeOvr == 2 ? AnalysisLumaRange::Full :
					rawRangeOvr == 1 ? AnalysisLumaRange::Limited : AnalysisLumaRange::Unknown;
				VpvPreparedAnalysisFrame prepared = VpvHostAccess::ImplState::PrepareFrameAnalysis(
					frame,
					*state,
					nullptr,
					tmpCache,
					AnalysisSourceProfile::QueuedCapture,
					frameGeneration,
					false,
					false,
					nullptr,
					analysisRangeOvr);
				if (prepared.source.IsValid())
				{
					prepared.source.limitedDomain = s->vpvSettings.sourceCodingFixes;
					prepared.source.fullRangeYuv = prepared.source.limitedDomain &&
						prepared.source.range == AnalysisLumaRange::Full &&
						prepared.source.format != AnalysisLumaFormat::NativeRgb &&
						prepared.source.format != AnalysisLumaFormat::SdrTunnelRgb;
					VpSkeleton::SourceFrameView view;
					if (VpFrameAnalysis::SourceViewOf(prepared.source, view))
					{
						view.seq = sourceSequence;
						VpFrameAnalysis::SourceFrameTap::Deliver(s, view);
					}
					else
					{
						VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
					}
				}
			}
			catch (...)
			{
				VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
			}
		}
	}
	if (!originalOnDequeue)
	{
		// PROD-BUG-DEQUEUE-EPOCH-ORDERING: notify Gap / Discontinuity / FormatChange BEFORE FramePhase::Begin so
		// SkeletonMemo::BumpEpoch and MotionValidity invalidation take effect before Begin computes products for
		// sourceSequence; notifying after Begin bumped epoch_ between Begin and Entrance on the same frame and
		// forced duplicate U3/U6/acquire:p1_half_luma/acquire:p4_source_stats recomputation on Entrance.
		if (dequeuedMeta.gapBefore)
		{
			RendererExtension::NotifyQueue(
				RendererExtension::QueueEvent::Gap,
				s,
				-1,
				0,
				0,
				0,
				dequeuedMeta.gapCause);
		}
		if (dequeuedMeta.fileDiscontinuity || (discontinuity && !isRepeatDequeueOfSameFrame))
		{
			RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Discontinuity, s);
			s->vpv.sourceAnalysis.sourceMonitor.Discontinuity(
				dequeuedMeta.fileDiscontinuity ?
					"file discontinuity (seek, step or rate change)" :
					"source discontinuity");
		}
		if (s->motionLastStateReset.exchange(false, std::memory_order_acq_rel))
			rs.m_motionLastState = nullptr;
		const bool formatChanged = rs.m_motionLastState && state &&
			rs.m_motionLastState->valid && state->valid &&
			!VpvLvrUtil::SameDejudderVideoState(rs.m_motionLastState, state);
		if (!isRepeatDequeueOfSameFrame && VpvLvrUtil::DequeuedSourceTransitionBoundary(
			dequeuedMeta.stateTransitionBefore, rs.m_motionLastState, state))
		{
			ArmRenderSourceTransitionReset(*s);
		}
		if (formatChanged)
		{
			RendererExtension::NotifyQueue(RendererExtension::QueueEvent::FormatChange, s);
		}
		RendererExtension::NotifyFrame(
			RendererExtension::FramePhase::Begin,
			s,
			static_cast<int64_t>(sourceSequence),
			0,
			frameW,
			frameH);
		// On a 1-frame-ahead shallow queue (queueAheadCapacity == 1, e.g. queueSteadyPolicy = 2),
		// if the pre-Begin preview-ahead walk deferred frame N+1 because the skeleton lane's
		// ahead window was still anchored at the previous seal (lastSeal_ == sourceSequence - 1),
		// FramePhase::Begin just advanced lastSeal_ to sourceSequence so sourceSequence + 1 is now
		// admitted (AheadOfSeal == true). Retry only strictly-ahead queued frames here, and never
		// run this synchronous retry on deep queues (queueAheadCapacity > 1) where the background
		// lane worker produces P1 ahead of dequeue.
		if (s->queueAheadCapacity.load(std::memory_order_acquire) == 1 &&
			s->vectorEngine.motionAheadP1DeferStreak.load(std::memory_order_acquire) > 0)
		{
			const auto retryProducer = std::atomic_load(&s->vectorEngine.motionProducer);
			const int retryDepth = s->vectorEngine.motionAheadDepth.load(std::memory_order_acquire);
			if (retryProducer && retryProducer->Running() && retryDepth > 0)
			{
				std::vector<RendererState::VpvMotionAheadFrame> retryFrames;
				struct RetryFramesGuard
				{
					std::vector<RendererState::VpvMotionAheadFrame>& frames;
					~RetryFramesGuard() noexcept
					{
						for (auto& f : frames)
							f.frame.SourceBufferRelease();
					}
				} retryGuard{ retryFrames };

				const uint64_t lastSubmitted = (std::max)(
					retryProducer->LastSubmitted(),
					s->vectorEngine.motionAheadLastBypassedSeq);
				const uint64_t nextSkipSeq = (std::max)(lastSubmitted, sourceSequence);
				{
					std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
					const size_t retryLead = static_cast<size_t>(
						MotionAhead::LeadFor(retryDepth, r.m_frameQueue.size()));
					uint64_t retryBoundarySeq = 0;
					{
						VideoStateComPtr prevState = state;
						for (size_t index = 0; index < r.m_frameQueue.size(); ++index)
						{
							const auto& q = r.m_frameQueue[index];
							if (q.cadenceRepeat || !q.state)
								continue;
							const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
							const bool qGapBefore = metaIt != rs.m_queueFlight.frameMeta.end() && metaIt->second.gapBefore;
							const bool qFormatChange = prevState && prevState->valid && q.state->valid &&
								!VpvLvrUtil::SameDejudderVideoState(prevState, q.state);
							const bool qGenMismatch = s->currentFrameGeneration != 0 && q.generation != s->currentFrameGeneration;
							if (q.frame.IsSourceDiscontinuity() || qGapBefore || qFormatChange || qGenMismatch)
							{
								retryBoundarySeq = q.sourceSequence;
								break;
							}
							prevState = q.state;
						}
					}
					size_t taken = 0;
					for (size_t index = 0; index < r.m_frameQueue.size() && taken < retryLead; ++index)
					{
						const auto& q = r.m_frameQueue[index];
						if (q.cadenceRepeat || !q.state)
							continue;
						++taken;
						if (q.sourceSequence <= nextSkipSeq)
							continue;
						retryFrames.emplace_back(q);
						auto& ahead = retryFrames.back();
						ahead.frame.SourceBufferAddRef();
						const auto metaIt = rs.m_queueFlight.frameMeta.find(ahead.sourceSequence);
						if (metaIt != rs.m_queueFlight.frameMeta.end())
						{
							ahead.filmHz = metaIt->second.filmHz;
							ahead.arrivalQpc = metaIt->second.arrivalQpc;
							ahead.gapBefore = metaIt->second.gapBefore;
							ahead.filmUpdate = metaIt->second.filmUpdate;
						}
						ahead.pendingEpochBoundary = (retryBoundarySeq != 0 &&
							ahead.sourceSequence >= retryBoundarySeq);
						VideoFrameEncoding enc = ahead.converted
							? Vpv::Capture::CaptureEncodingOf(*ahead.converted)
							: VideoFrameEncoding::UNKNOWN;
						if (enc == VideoFrameEncoding::UNKNOWN && ahead.state)
							enc = ahead.state->videoFrameEncoding;
						ahead.payloadCaptureEncoding = enc;
					}
				}
				if (!retryFrames.empty())
				{
					MotionAhead::AheadView<
						ImplState,
						RendererState::VpvMotionAheadFrame,
						ITimingClock> retryView{
						*s,
						retryFrames,
						r.m_timingClock,
						r.m_measuredFrameRate
					};
					MotionAhead::RunQueueWalk(retryView);
				}
			}
		}
	}
	else if (s->motionLastStateReset.exchange(false, std::memory_order_acq_rel))
	{
		rs.m_motionLastState = nullptr;
	}
	if (state)
		rs.m_motionLastState = state;
	// Align the pre-5s startup backlog guard's render-start timestamp and measured-rate snapshot
	// with Bill's captureRateHz / renderCycleStart immediately after OnFrameDequeued returns
	// (LibplaceboVideoRenderer.cpp:26981-26983), so synchronous cold-frame OnFrameDequeued work
	// (PrepareFrameAnalysis + FramePhase::Begin) does not inflate elapsedRenderMs inside
	// TryResolveQueueTarget. WaitForDequeueLocked's initial stamp remains the fallback when s == nullptr.
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		rs.m_queueFlight.DisarmPostRenderBacklogCheckLocked();
		if (rs.m_queueFlight.dequeuedRenderInFlight)
		{
			rs.m_queueFlight.dequeuedRenderStartQpc = PerformanceCounterNow();
			rs.m_queueFlight.dequeuedMeasuredRateHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
		}
	}
}

// VPV-GATED
MotionConfig::Settings VpvHostAccess::ResolveMotionEngine(
	LibplaceboVideoRenderer& r,
	const MotionConfig::Settings& billMotion)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return billMotion;
	RendererState& rs = VpvHostStore::RendererOf(r);
	ImplState* s = rs.FindImpl();
	if (!s)
		return billMotion;
	s->ownerRenderer = &r;
	s->hasResolvedMotionSettings = false;
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(*s);
	if (s->pipelineSlots.OriginalPathway())
		return billMotion;
	s->resolvedMotionSettings = s->ResolveMotionEngine(rs.m_currentFrameMeta.fileMotionOff);
	s->hasResolvedMotionSettings = true;
	return s->resolvedMotionSettings;
}

// VPV-GATED
bool VpvHostAccess::TryResolvedMotionSettings(
	const LibplaceboVideoRenderer& r,
	MotionConfig::Settings& out)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	const ImplState* s = VpvHostStore::FindImpl(r.m_impl.get());
	if (!s || !s->hasResolvedMotionSettings)
		return false;
	out = s->resolvedMotionSettings;
	return true;
}

// VPV-GATED
void VpvHostAccess::PlanOutputs(
	LibplaceboVideoRenderer& r,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	double captureRateHz,
	const void* statePtr,
	const VideoFrame& frame,
	const void* convertedPayloadPtr,
	size_t queueDepthAfterDequeue,
	size_t desiredQueueDepth)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	const auto& state = *static_cast<const VideoStateComPtr*>(statePtr);
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	ImplState* s = rs.FindImpl();
	if (!s)
		return;
	s->ownerRenderer = &r;
	s->currentSourceSequence = sourceSequence;
	s->currentFrameGeneration = frameGeneration;
	s->publishedFrameGeneration.store(frameGeneration, std::memory_order_release);
	s->publishedFormatKey.store(state ? AlphaSourceFormatKey(*state) : 0u, std::memory_order_release);
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(*s);
	if (s->pipelineSlots.OriginalPathway())
		return;

	s->ReleaseFallback("display repeat");
	s->CheckRenderAheadChainDepthLocked();
	if (s->hdr10PlusResetPending.exchange(false, std::memory_order_acq_rel))
	{
		s->dvStage.ResetHdr10PlusState();
		s->drawHasHdr10Plus = false;
		s->drawHdr10Plus = Hdr10PlusMetadata{};
	}
	s->drawHasHdr10Plus = rs.m_currentFrameMeta.hasHdr10Plus;
	s->drawHdr10Plus = rs.m_currentFrameMeta.hasHdr10Plus ? rs.m_currentFrameMeta.hdr10Plus : Hdr10PlusMetadata{};
	const double signalHz = state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0;
	const double effectiveCaptureHz = captureRateHz > 0.0 ? captureRateHz : signalHz;
	const double contentHz = rs.m_currentFrameMeta.filmHz > 0.0 ?
		rs.m_currentFrameMeta.filmHz : effectiveCaptureHz;
	rs.UpdateQueueDelayHold(contentHz, signalHz > 0.0 ? signalHz : contentHz);
	s->ApplyResyncLibplaceboFlush(sourceSequence);
	s->currentFrameCounter = frame.GetCounter();
	s->dejudderExtras.vpPlanInterlaced =
		state && state->displayMode && state->displayMode->IsInterlaced();
	const bool rawRgb = state && !state->dolbyVisionTunnel &&
		s->vpvSettings.nativeRgbIngest &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	const bool billNativeRgb = state && !state->dolbyVisionTunnel &&
		r.m_videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
		AlphaCanUseNativeRgbUpload(state->videoFrameEncoding);
	const bool dvSdrFallback = state && state->dolbyVisionTunnel && convertedPayload &&
		(DolbyVisionTunnelSdrPassthrough(state->videoFrameEncoding, convertedPayload->dolby) ||
		 (s->vpvSettings.dvTunnelFixes &&
		  DolbyVisionTunnelR10SdrPassthrough(state->videoFrameEncoding, convertedPayload->dolby)));
	s->dejudderExtras.vpPlanNativeRgb = rawRgb || billNativeRgb || dvSdrFallback;
	// The one owner of the DV metadata rows: decided before Bill's black branch so a black tunnel picture is listed.
	const bool dvTunnelActive = state && state->dolbyVisionTunnel && !dvSdrFallback;
	const VpvDolbyVisionMetadata dvPlanMeta = convertedPayload ?
		Vpv::Capture::DvMetadataOf(*convertedPayload) : VpvDolbyVisionMetadata{};
	const bool dv12BitContainer = state && (state->videoFrameEncoding == VideoFrameEncoding::R12B ||
		state->videoFrameEncoding == VideoFrameEncoding::R12L);
	s->dvStage.OnTunnelState(dvTunnelActive, convertedPayload ? &dvPlanMeta : nullptr, dv12BitContainer);

	double rawPts = 0.0;
	bool hasHardwarePts = false;
	LARGE_INTEGER qpcFreqFile{};
	if (rs.m_currentFrameMeta.fileFrame && rs.m_currentFrameMeta.arrivalQpc > 0 &&
		QueryPerformanceFrequency(&qpcFreqFile) && qpcFreqFile.QuadPart > 0)
	{
		rawPts = static_cast<double>(rs.m_currentFrameMeta.arrivalQpc) /
			static_cast<double>(qpcFreqFile.QuadPart);
	}
	else if (r.m_timingClock && CaptureTimestampGap::TryHardwareTimestampSeconds(
		static_cast<long long>(frame.GetTimingTimestamp()),
		static_cast<long long>(TIMING_CLOCK_TIME_INVALID),
		static_cast<long long>(r.m_timingClock->TimingClockTicksPerSecond()),
		rawPts))
	{
		hasHardwarePts = true;
	}
	else if (effectiveCaptureHz > 0.0)
	{
		rawPts = static_cast<double>(sourceSequence) / effectiveCaptureHz;
	}

	std::vector<double> plannedOutputs = s->temporalRenderer.outputs;
	std::vector<double> plannedPhases;
	RendererExtension::OutputPlan plan;
	plan.seq = static_cast<int64_t>(sourceSequence);
	plan.nextSeq = static_cast<int64_t>(s->dejudderNextSourceSequence);
	plan.generation = static_cast<int64_t>(frameGeneration);
	plan.ptsA = rawPts;
	plan.ptsB = s->dejudderNextPts;
	plan.filmHz = rs.m_currentFrameMeta.filmHz;
	plan.captureHz = effectiveCaptureHz;
	plan.arrivalQpc = rs.m_currentFrameMeta.arrivalQpc;
	plan.discontinuity = frame.IsSourceDiscontinuity();
	plan.fileFrame = rs.m_currentFrameMeta.fileFrame;
	plan.queueDepthAfterDequeue = queueDepthAfterDequeue;
	plan.desiredDepth = desiredQueueDepth;
	plan.holdFraction = rs.CurrentQueueHoldFraction();
	plan.queueTimingFixes = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
	plan.outputs = &plannedOutputs;
	plan.phases = &plannedPhases;
	const bool planned = RendererExtension::PlanOutputs(s, plan);
	s->NoteTimelinePlanned(planned);
	if (s->vpTimelineActive)
		s->temporalRenderer.outputs = std::move(plannedOutputs);
	s->vpPlannedPhases = std::move(plannedPhases);
	s->vpPlannedDrawIndex = 0;
	s->vpOutputPhase = (s->vpTimelineActive && !s->vpPlannedPhases.empty())
		? s->vpPlannedPhases.front()
		: 0.0;
	// Wave B (T-A3): low-latency vsync scheduler & immediate counted slip strictly in Games / Competitive on VP-V
	// (Standard, AvrSafe, and Original pathways stay 100% untouched).
	const VpSkeleton::Admission::LatencyMode latencyMode = s->EffectiveLatencyMode();
	if (VpQueueTiming::IsLowLatencyMode(latencyMode))
	{
		const bool disc = s->lowLatencyDiscontinuityPending.exchange(false, std::memory_order_acq_rel) ||
			frame.IsSourceDiscontinuity() || rs.m_currentFrameMeta.fileDiscontinuity;
		if (disc)
		{
			s->lowLatencyScheduler.OnDiscontinuity();
			s->llHasPtsToQpcOffset = false;
			s->llPtsToQpcOffsetSec = 0.0;
			rs.m_queueFlight.pendingLowLatencyDrop.store(false, std::memory_order_release);
		}
		VpQueueTiming::LowLatency::FrameInput llin;
		LARGE_INTEGER llFreq{};
		const bool hasQpcFreq = QueryPerformanceFrequency(&llFreq) && llFreq.QuadPart > 0;
		const double qpcFreq = hasQpcFreq ? static_cast<double>(llFreq.QuadPart) : 0.0;
		const int64_t arrivalQpc = rs.m_currentFrameMeta.arrivalQpc;
		const bool hasArrivalQpc = hasQpcFreq && arrivalQpc > 0;
		const double arrivalSec = hasArrivalQpc ? (static_cast<double>(arrivalQpc) / qpcFreq) : 0.0;
		// Put sourceTimeSeconds and arrivalTimeSeconds strictly on the SAME monotonic QPC epoch:
		// for capture hardware PTS, capture the fixed (arrival0 - rawPts0) offset once per anchor so
		// sourceTimeSeconds(k) - sourceTimeSeconds(0) == rawPts(k) - rawPts(0) (zero arrival jitter
		// in vsync assignment) while targetVsyncTimeSeconds - arrivalTimeSeconds stays well-defined.
		if (rs.m_currentFrameMeta.fileFrame)
		{
			llin.sourceTimeSeconds = rawPts;
			llin.hasArrivalTime = hasArrivalQpc;
			llin.arrivalTimeSeconds = arrivalSec;
		}
		else
		{
			const CaptureTimestampGap::LowLatencyPtsMapping mapped =
				CaptureTimestampGap::MapCapturePtsToQpcEpoch(
					hasHardwarePts, rawPts, hasArrivalQpc, arrivalSec,
					s->llHasPtsToQpcOffset, s->llPtsToQpcOffsetSec);
			llin.sourceTimeSeconds = mapped.sourceTimeSeconds;
			llin.hasArrivalTime = mapped.hasArrivalTime;
			llin.arrivalTimeSeconds = mapped.arrivalTimeSeconds;
		}
		llin.sourceRateHz = contentHz;
		llin.displayRateHz = s->TimelineDisplayHz();
		llin.mode = latencyMode;
		llin.currentQueueDepth = queueDepthAfterDequeue;
		const VpQueueTiming::LowLatency::ScheduleDecision dec = s->lowLatencyScheduler.ScheduleFrame(llin);
		s->lastLowLatencyDecision = dec;
		// Publish anchored QPC grid for frame-K-specific bounded dequeue pacing in QueueDelayHold.inl.
		{
			ImplState::LowLatencyPaceAnchor nextAnchor;
			const double ticksPerSec = (r.m_timingClock && r.m_timingClock->TimingClockTicksPerSecond() > 0)
				? static_cast<double>(r.m_timingClock->TimingClockTicksPerSecond())
				: 0.0;
			if (dec.valid && hasArrivalQpc && hasHardwarePts && ticksPerSec > 0.0 && !rs.m_currentFrameMeta.fileFrame && s->llHasPtsToQpcOffset)
			{
				nextAnchor.valid = true;
				nextAnchor.anchorSourceQpcSec = llin.sourceTimeSeconds;
				nextAnchor.anchorVsyncQpcSec = dec.targetVsyncTimeSeconds;
				nextAnchor.ptsToQpcOffsetSec = s->llPtsToQpcOffsetSec;
				nextAnchor.hasPtsOffset = true;
				nextAnchor.maxHoldBoundSec = dec.maxHoldBoundSeconds;
				nextAnchor.ticksPerSec = ticksPerSec;
			}
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = nextAnchor;
		}
		// Wire repeatPriorVsyncs -> DXGI Present(1 + repeatPriorVsyncs) without tearing; NEVER Present(0).
		s->lastLowLatencyRepeatVsyncs.store(
			(dec.valid && !dec.dropFrame) ? dec.repeatPriorVsyncs : 0u,
			std::memory_order_release);
		// Wire immediate drop slip: drop 1 waiting source frame from m_frameQueue (or next enqueued frame in 0-depth Competitive).
		if (dec.valid && dec.dropFrame && !rs.m_currentFrameMeta.fileFrame)
		{
			bool droppedNow = false;
			{
				std::lock_guard<std::mutex> queueLock(r.m_queueMutex);
				droppedNow = rs.PopFrontWithMetaAndTransitionLocked();
			}
			if (droppedNow)
				rs.m_fileSlotGate.Notify();
			else
				rs.m_queueFlight.pendingLowLatencyDrop.store(true, std::memory_order_release);
		}
		const bool hiccupDisabled = s->vpvSettings.interpolationFillGaps;
		const bool tdDisabled = (latencyMode == VpSkeleton::Admission::LatencyMode::Competitive) ||
			!s->vpvSettings.tdGamesMode;
		const bool motionDisabled = (latencyMode == VpSkeleton::Admission::LatencyMode::Competitive);
		s->SyncFallback(VpQueueTiming::LowLatency::ModeFallbackDecision(
			latencyMode, hiccupDisabled, tdDisabled, motionDisabled));
		s->SyncFallback(s->lowLatencyScheduler.SlipFallback());
		const std::string ctrlLine = s->lowLatencyScheduler.CtrlILine(latencyMode);
		{
			std::lock_guard<std::mutex> guard(s->lowLatencyStatusMutex);
			s->lowLatencyStatus = ctrlLine;
		}
	}
}

// VPV-GATED
bool VpvHostAccess::KeepsDisplayRepeat(LibplaceboVideoRenderer& r, bool presentEveryVsync, bool mixing)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return true;
	// No side effects while Bill's rule rejects the repeat cadence anyway: the "display repeat" notice must not engage.
	if (!PresentationConfig::UseRepeatCadence(presentEveryVsync, mixing))
		return true;
	return !VpSchedulesRefreshes(r);
}

// VPV-GATED
bool VpvHostAccess::VpSchedulesRefreshes(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	ImplState* s = VpvHostStore::FindImpl(r.m_impl.get());
	if (!s)
		return false;
	const bool schedules = s->vpTimelineActive ||
		(s->dejudderReason == DejudderPolicy::Reason::Active && s->dejudderExtrasAllowed);
	if (schedules)
	{
		s->EngageFallback(
			"display repeat",
			"present_every_vsync paused: VP's per-refresh timeline / de-judder extras schedule the refreshes");
	}
	else
	{
		s->ReleaseFallback("display repeat");
	}
	return schedules;
}

// VPV-GATED
bool VpvHostAccess::TryPresentCalibrationPattern(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (rs)
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
	}
	ImplState* s = rs ? rs->FindImpl() : nullptr;
	if (!s || !CalibrationLutHost::IsTakingOver(rs->m_calibrationPatternActive))
		return false;
	const auto takeOver = CalibrationLutHost::TakeOverPresentation(
		rs->m_calibrationPatternActive,
		{ r.m_queueMutex, r.m_stopRequested, r.m_queueChanged, s->renderMutex,
		  [s]() { return s->PresentCalibrationPattern(); } });
	return takeOver != CalibrationLutHost::TakeOver::NotTaking;
}

// VPV-GATED
bool VpvHostAccess::WaitForDequeueLocked(
	LibplaceboVideoRenderer& r,
	std::unique_lock<std::mutex>& lock,
	bool alreadyReady,
	bool wakeOnCalibrationPattern)
{
	const bool originalPathway = OriginalPathwayOf(r);
	// Bill's own wait statements follow this call at both sites (the Original pathway runs exactly those).
	// A false return on the VP-V pathway leaves m_stopRequested || CanDequeueLocked() true under the same lock
	// (the checks at the end of this function), so Bill's wait predicate is already satisfied and never blocks.
	if (originalPathway)
		return false;
	RendererState& rs = VpvHostStore::RendererOf(r);
	// Clear in-flight render / Half-2 cadence-repeat guards before waiting / CanDequeueLocked() so
	// the next dequeue sees the unbumped queue target and drains any single-frame excursion naturally.
	rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::WaitForDequeue);
	static_cast<void>(alreadyReady);
	// RC4: honour HoldTicksUntilDueLocked() / FileHeadTicksUntilDueLocked() on both the preview
	// site (even when alreadyReady == true) and the dequeue site so delay-budget holds apply cleanly.
	rs.WaitForDequeueLocked(lock, wakeOnCalibrationPattern);
	if (r.m_stopRequested)
	{
		r.m_previewWaiting = false;
		return false;
	}
	if ((wakeOnCalibrationPattern &&
			CalibrationLutHost::IsTakingOver(rs.m_calibrationPatternActive)) ||
		!r.CanDequeueLocked())
	{
		r.m_previewWaiting = false;
		return true;
	}
	// Narrow test-only cadence-repeat injection seam (repeat_reuse_test / inject_cadence_repeats).
	// Runs right before dequeue while r.m_queueMutex is held and CanDequeueLocked() is true,
	// eliminating any race with ConversionLoop or RenderLoop wakeup.
	// Fast-path atomic load keeps production default (0) completely lock-free.
	// Defer consuming/injecting while size() > PrefillTargetLocked(): CanDequeueLocked() guarantees
	// size() >= target (so '<' would never fire); '<=' keeps post-insert size <= target + 1 (not
	// previewBacklog) and post-pop size <= target (so 1 arriving frame stays inside TryResolveQueueTarget's
	// +1 repeat excursion guard instead of triggering Alpha backlog recovery).
	if (rs.m_testInjectCadenceRepeats.load(std::memory_order_acquire) > 0u && !r.m_frameQueue.empty())
	{
		const auto& front = r.m_frameQueue.front();
		const bool alreadyRepeated = r.m_frameQueue.size() >= 2 &&
			r.m_frameQueue[1].cadenceRepeat &&
			r.m_frameQueue[1].sourceSequence == front.sourceSequence;
		const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
		const bool formatterActive = sHold && sHold->formatter != nullptr;
		if (!front.cadenceRepeat && (!formatterActive || front.converted != nullptr) && !alreadyRepeated &&
			r.m_frameQueue.size() <= r.PrefillTargetLocked())
		{
			uint32_t remaining = rs.m_testInjectCadenceRepeats.load(std::memory_order_acquire);
			while (remaining > 0 &&
				!rs.m_testInjectCadenceRepeats.compare_exchange_weak(
					remaining, remaining - 1u, std::memory_order_acq_rel, std::memory_order_acquire))
			{
			}
			if (remaining > 0)
			{
				const uint64_t insertedSourceSeq = front.sourceSequence;
				LibplaceboVideoRenderer::QueuedFrame repeatFrame;
				repeatFrame.frame = front.frame;
				repeatFrame.state = front.state;
				repeatFrame.converted = front.converted;
				repeatFrame.analysis = front.analysis;
				repeatFrame.generation = front.generation;
				repeatFrame.sourceSequence = insertedSourceSeq;
				repeatFrame.activePictureIdentity = front.activePictureIdentity;
				repeatFrame.callbackQpc = front.callbackQpc;
				repeatFrame.enqueueQpc = front.enqueueQpc;
				repeatFrame.cadenceRepeat = true;
				repeatFrame.frame.SourceBufferAddRef();
				bool inserted = false;
				try
				{
					r.m_frameQueue.insert(r.m_frameQueue.begin() + 1, std::move(repeatFrame));
					inserted = true;
				}
				catch (const std::exception& e)
				{
					if (!inserted)
						repeatFrame.frame.SourceBufferRelease();
					static std::atomic<uint64_t> s_repeatInsertFaults(0);
					const uint64_t n = s_repeatInsertFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
					try
					{
						DebugLog::Log("VP repeat reuse test: insert failed (count=%llu): %s",
							static_cast<unsigned long long>(n),
							e.what() ? e.what() : "unknown");
					}
					catch (...) {}
				}
				catch (...)
				{
					if (!inserted)
						repeatFrame.frame.SourceBufferRelease();
					static std::atomic<uint64_t> s_repeatInsertUnknownFaults(0);
					const uint64_t n = s_repeatInsertUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
					try
					{
						DebugLog::Log("VP repeat reuse test: insert failed with unknown exception (count=%llu)",
							static_cast<unsigned long long>(n));
					}
					catch (...) {}
				}
				if (inserted)
				{
					DebugLog::Log(
						"VP repeat reuse test: inserted cadence repeat source=%llu queue_size=%zu remaining=%u",
						static_cast<unsigned long long>(insertedSourceSeq),
						r.m_frameQueue.size(),
						static_cast<unsigned int>(remaining - 1u));
				}
			}
		}
	}
	// Record Half-2 cadence-repeat & in-flight render guards while r.m_queueMutex is still held and
	// CanDequeueLocked() is true, right before Bill pops front() (cleared on next WaitForDequeueLocked / flush / reset).
	rs.m_queueFlight.dequeuedCadenceRepeatInFlight = !r.m_frameQueue.empty() && r.m_frameQueue.front().cadenceRepeat;
	rs.m_queueFlight.dequeuedRenderInFlight = true;
	rs.m_queueFlight.dequeuedRenderStartQpc = PerformanceCounterNow();
	rs.m_queueFlight.dequeuedMeasuredRateHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
	rs.m_queueFlight.DisarmPostRenderBacklogCheckLocked();
	return false;
}

// VPV-GATED
bool VpvHostAccess::TryResolveQueueTarget(
	const LibplaceboVideoRenderer& r,
	size_t& out)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	// Re-entry guard: the nested PrefillTargetLocked() below returns Bill's own expression.
	if (g_resolvingQueueTarget)
		return false;
	size_t billTarget = 0;
	{
		const QueueTargetResolvingScope scope;
		billTarget = r.PrefillTargetLocked();
	}
	out = ResolveSteadyQueueTarget(&r, billTarget, r.m_frameQueueDesiredDepth, r.m_frameQueueMaxSize);
	// Preserve a single-frame cadence-repeat excursion at size == out + 1 across BOTH halves of a
	// cadence repeat: Half 1 (repeat queued at front()) and Half 2 (repeat popped & rendering so
	// 1 real arriving frame leaves size == out + 1 with non-repeat front()). Genuine multi-frame
	// backlogs (size > out + 1) still trim normally.
	const RendererState* const rs = VpvHostStore::FindRenderer(&r);
	// Consume the one-shot RenderLoop post-render arm unconditionally on the RenderLoop thread
	// (regardless of which branch executes) so it can never leak into CanRetireBefore on the next iteration.
	const RendererState::QueueFlightState::ConsumedPostRenderArm postRenderArm = rs
		? rs->m_queueFlight.TryConsumePostRenderBacklogCheckLocked(::GetCurrentThreadId(), r.m_queueGeneration)
		: RendererState::QueueFlightState::ConsumedPostRenderArm{};
	if (((!r.m_frameQueue.empty() && r.m_frameQueue.front().cadenceRepeat) ||
		 (rs && rs->m_queueFlight.dequeuedCadenceRepeatInFlight)) &&
		r.m_frameQueue.size() == out + 1)
	{
		++out;
	}
	else if (postRenderArm.matched && rs && rs->m_queueFlight.dequeuedRenderInFlight &&
		!rs->m_lowLatencyQueue.load(std::memory_order_acquire) &&
		!postRenderArm.lowLatency &&
		!r.m_frameQueue.empty() && r.m_frameQueue.size() > out)
	{
		// Derive max allowed phase-excursion slack from AlphaQueuePolicy's healthy band plus the
		// single arriving-frame margin (matches StaleBacklogAgeThresholdMs's `desiredDepth + 1.0`
		// contract). Overflow-safe delta check.
		constexpr size_t kArrivalPhaseSlack = 1u;
		const size_t healthyHigh = AlphaQueuePolicy::HealthyHighWater(out);
		const size_t healthyLow = AlphaQueuePolicy::HealthyLowWater(out);
		const size_t maxStartupSlack =
			(healthyHigh > healthyLow ? (healthyHigh - healthyLow) : 0u) + kArrivalPhaseSlack;
		const size_t qSize = r.m_frameQueue.size();
		const bool queueFixes = rs->m_queueTimingFixes.load(std::memory_order_relaxed);
		const double measuredHz = (rs->m_queueFlight.dequeuedMeasuredRateHz > 0.0)
			? rs->m_queueFlight.dequeuedMeasuredRateHz
			: r.m_measuredFrameRate.load(std::memory_order_relaxed);
		const bool preMeasured = (r.m_measuredFrameRate.load(std::memory_order_relaxed) <= 0.0 ||
			rs->m_queueFlight.dequeuedMeasuredRateHz <= 0.0);
		if ((qSize - out) <= maxStartupSlack && (queueFixes || preMeasured))
		{
			// On VP-V (non-low-latency) with queue_timing_fixes enabled, evaluate VP-V's own
			// VpQueueRules::ShouldRecoverBacklog (staleBeyondTarget=true: age measured beyond the
			// intentional target*T wait, keeping render-stall >= 2*T and >maxStartupSlack overflow drops
			// fully armed) using measured rate or nominal displayMode rate before 5s publish.
			// With queue_timing_fixes off, preserve the pre-5s nominal-rate guard only.
			const auto& front = r.m_frameQueue.front();
			const double nominalHz = (front.state && front.state->displayMode)
				? front.state->displayMode->RefreshRateHz()
				: 0.0;
			const double evalHz = (measuredHz > 0.0) ? measuredHz : nominalHz;
			const bool rateEligible = queueFixes
				? (evalHz >= CaptureRateBounds::kMinimumHz &&
					evalHz <= CaptureRateBounds::kMaximumHz)
				: (preMeasured && nominalHz >= CaptureRateBounds::kMinimumHz &&
					nominalHz < AlphaQueuePolicy::DEFAULT_FRAME_RATE_HZ);
			if (rateEligible)
			{
				LARGE_INTEGER qpcFreq{};
				const int64_t nowQpc = PerformanceCounterNow();
				if (nowQpc > 0 && rs->m_queueFlight.dequeuedRenderStartQpc > 0 && front.enqueueQpc > 0 &&
					QueryPerformanceFrequency(&qpcFreq) && qpcFreq.QuadPart > 0)
				{
					const double ticksToMs = 1000.0 / static_cast<double>(qpcFreq.QuadPart);
					const double oldestMs = nowQpc > front.enqueueQpc
						? static_cast<double>(nowQpc - front.enqueueQpc) * ticksToMs
						: 0.0;
					const double elapsedRenderMs = nowQpc > rs->m_queueFlight.dequeuedRenderStartQpc
						? static_cast<double>(nowQpc - rs->m_queueFlight.dequeuedRenderStartQpc) * ticksToMs
						: 0.0;
					const bool shouldRecover = queueFixes
						? VpQueueRules::ShouldRecoverBacklog(qSize, out, oldestMs, elapsedRenderMs, evalHz, /*staleBeyondTarget=*/true)
						: AlphaQueuePolicy::ShouldRecoverBacklog(qSize, out, oldestMs, elapsedRenderMs, nominalHz);
					if (!shouldRecover)
					{
						const uint64_t overrides =
							rs->m_queueFlight.startupSlackOverrideCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
						if (overrides == 1u || (overrides % 60u) == 0u)
						{
							DebugLog::Log(
								"VP queue slack override: count=%llu qSize=%zu target=%zu slack=%zu evalHz=%.3f queueFixes=%d oldestMs=%.2f renderMs=%.2f",
								static_cast<unsigned long long>(overrides), qSize, out, maxStartupSlack,
								evalHz, queueFixes ? 1 : 0, oldestMs, elapsedRenderMs);
						}
						out = qSize;
					}
				}
			}
		}
	}
	return true;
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
		rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::GenerationReset);
	}
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, s.get());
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
		s->grainSeparationHost.ForgetHistory(s.get());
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
		rs.m_queueFlight.ResetLocked(RendererState::QueueFlightState::ResetMode::GenerationReset);
	}
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::LiveQueueReset, s.get());
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
		s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->grainSeparationHost.ForgetHistory(s.get());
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

namespace
{
	struct VpvQueueFlightCycleOut
	{
		int32_t onStateAcceptedCompletedUnderStateLock = 0;
		int32_t onStateAcceptedSetPendingTransition = 0;
		int32_t onStateAcceptedClearedAllPostRender = 0;
		int32_t onStateAcceptedFalsePreservedAll = 0;
		int32_t onBacklogDropClearedAllPostRender = 0;
		int32_t onQueueFlushClearedAll = 0;
		int32_t beforeResetClearedAll = 0;
		int32_t beforeResetLiveQueueClearedAll = 0;
		int32_t beforeStopVpvClearedTeardownFields = 0;
		int32_t beforeStopPlainNoRendererState = 0;
		int32_t originalPathwayPreservedAllFiveHooks = 0;
	};

	struct QueueFlightNoopCallback final : IRendererCallback
	{
		void OnRendererState(RendererState, uint32_t) override {}
		void OnRendererDetailString(const CString&, uint32_t) override {}
	};
}

int VpvHostAccess::RendererState::RunQueueFlightCycleForTest(void* outVoid) noexcept
{
	VpvQueueFlightCycleOut* out = static_cast<VpvQueueFlightCycleOut*>(outVoid);
	if (!out)
		return -1;
	*out = VpvQueueFlightCycleOut{};
	try
	{
		QueueFlightNoopCallback callback;
		auto seedAll = [](RendererState& rs) {
			std::lock_guard<std::mutex> qg(rs.m_queueMutex);
			rs.m_queueFlight.frameMeta.clear();
			VpvQueuedFrameMeta m;
			m.stateTransitionBefore = true;
			m.filmHz = 25.5;
			rs.m_queueFlight.frameMeta[101u] = m;
			rs.m_queueFlight.backlogRun.heldExcessRun = 7u;
			rs.m_queueFlight.dequeuedCadenceRepeatInFlight = true;
			rs.m_queueFlight.dequeuedRenderInFlight = true;
			rs.m_queueFlight.dequeuedRenderStartQpc = 123456;
			rs.m_queueFlight.dequeuedMeasuredRateHz = 48.5;
			rs.m_queueFlight.pendingLowLatencyDrop.store(true, std::memory_order_release);
			rs.m_queueFlight.pendingDequeuedStateTransition.store(true, std::memory_order_release);
			rs.m_queueFlight.startupSlackOverrideCount.store(42u, std::memory_order_relaxed);
			rs.m_queueFlight.ArmPostRenderBacklogCheckLocked(true, 77u, 999u);
		};
		auto allPostRenderCleared = [](const RendererState& rs) -> bool {
			return !rs.m_queueFlight.postRenderBacklogCheckArmed &&
				rs.m_queueFlight.postRenderBacklogGeneration == 0u &&
				rs.m_queueFlight.postRenderBacklogThreadId == 0u &&
				!rs.m_queueFlight.postRenderBacklogLowLatency;
		};
		auto allSeededIntact = [](const RendererState& rs) -> bool {
			return rs.m_queueFlight.frameMeta.count(101u) == 1u &&
				rs.m_queueFlight.backlogRun.heldExcessRun == 7u &&
				rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
				rs.m_queueFlight.dequeuedRenderInFlight &&
				rs.m_queueFlight.dequeuedRenderStartQpc == 123456 &&
				rs.m_queueFlight.dequeuedMeasuredRateHz == 48.5 &&
				rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
				rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) &&
				rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 42u &&
				rs.m_queueFlight.postRenderBacklogCheckArmed &&
				rs.m_queueFlight.postRenderBacklogGeneration == 77u &&
				rs.m_queueFlight.postRenderBacklogThreadId == 999u &&
				rs.m_queueFlight.postRenderBacklogLowLatency;
		};

		// 1. Plain LibplaceboVideoRenderer BeforeStop creates no RendererState.
		{
			struct AlignedPlainStorage
			{
				alignas(LibplaceboVideoRenderer) unsigned char bytes[sizeof(LibplaceboVideoRenderer)];
			};
			std::unique_ptr<AlignedPlainStorage> storage(new AlignedPlainStorage());
			LibplaceboVideoRenderer* plain = new (storage->bytes) LibplaceboVideoRenderer(
				callback, 10, nullptr, nullptr, false, 0, VideoConversionOverride());
			VpvHostAccess::BeforeStop(*plain);
			out->beforeStopPlainNoRendererState = VpvHostAccess::HasRendererStateForTest(*plain) ? 0 : 1;
			plain->~LibplaceboVideoRenderer();
		}

		// 2. Vpv::Renderer hooks with bound scene test ImplState.
		struct ImplTag { int x = 0; } implHost;
		if (!VpvHostAccess::RegisterSceneTestHost(&implHost, 31.25))
			return -1;
		struct ScopedHost { const void* h; ~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); } } hostGuard{ &implHost };

		std::unique_ptr<Vpv::Renderer> vpv(new Vpv::Renderer(
			callback, 11, nullptr, nullptr, false, 0, VideoConversionOverride(), false));
		VpvHostAccess::SetUnattachedOriginalLock(*vpv, false);
		RendererState& rs = VpvHostStore::RendererOf(*vpv);

		// Temporarily bind m_testImplKey so FindImplShared() and OriginalPathwayOf() resolve the registered scene test ImplState.
		struct ScopedBindImpl
		{
			RendererState& rsRef;
			ScopedBindImpl(RendererState& rsr, const void* p) : rsRef(rsr)
			{
				rsRef.m_testImplKey = p;
			}
			~ScopedBindImpl()
			{
				rsRef.m_testImplKey = nullptr;
			}
		};

		// 2a..2h with bound ImplState.
		{
			ScopedBindImpl bindGuard(rs, &implHost);

			// 2a. OnBacklogDrop clears all 4 postRenderBacklog* fields + backlogRun while preserving in-flight fields.
			seedAll(rs);
			VpvHostAccess::OnBacklogDrop(*vpv, 1u);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->onBacklogDropClearedAllPostRender = (allPostRenderCleared(rs) &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 42u) ? 1 : 0;
			}

			// 2b. OnQueueFlush (called under r.m_queueMutex as Bill does).
			seedAll(rs);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				VpvHostAccess::OnQueueFlush(*vpv, 2u, "test");
				out->onQueueFlushClearedAll = (rs.m_queueFlight.frameMeta.empty() &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					!rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
					!rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.dequeuedRenderStartQpc == 0 &&
					rs.m_queueFlight.dequeuedMeasuredRateHz == 0.0 &&
					!rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
					!rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 0u &&
					allPostRenderCleared(rs)) ? 1 : 0;
			}

			// 2c. BeforeReset.
			seedAll(rs);
			VpvHostAccess::BeforeReset(*vpv);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->beforeResetClearedAll = (rs.m_queueFlight.frameMeta.count(101u) == 1u &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					!rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
					!rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.dequeuedRenderStartQpc == 0 &&
					rs.m_queueFlight.dequeuedMeasuredRateHz == 0.0 &&
					!rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
					!rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 0u &&
					allPostRenderCleared(rs)) ? 1 : 0;
			}

			// 2d. BeforeResetLiveQueue.
			seedAll(rs);
			VpvHostAccess::BeforeResetLiveQueue(*vpv);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->beforeResetLiveQueueClearedAll = (rs.m_queueFlight.frameMeta.count(101u) == 1u &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					!rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
					!rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.dequeuedRenderStartQpc == 0 &&
					rs.m_queueFlight.dequeuedMeasuredRateHz == 0.0 &&
					!rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
					!rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 0u &&
					allPostRenderCleared(rs)) ? 1 : 0;
			}

			// 2e. BeforeStop on Vpv::Renderer runs StopTeardown.
			seedAll(rs);
			VpvHostAccess::BeforeStop(*vpv);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->beforeStopVpvClearedTeardownFields = (rs.m_queueFlight.frameMeta.count(101u) == 1u &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					!rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
					!rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.dequeuedRenderStartQpc == 0 &&
					rs.m_queueFlight.dequeuedMeasuredRateHz == 0.0 &&
					rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
					rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 42u &&
					allPostRenderCleared(rs)) ? 1 : 0;
			}

			// 2f. OnStateAccepted(false) preserves all 13 fields under caller-held r.m_stateMutex.
			seedAll(rs);
			{
				std::lock_guard<std::mutex> sg(rs.m_stateMutex);
				VpvHostAccess::OnStateAccepted(*vpv, false);
			}
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->onStateAcceptedFalsePreservedAll = allSeededIntact(rs) ? 1 : 0;
			}

			// 2h. OnStateAccepted(true) under caller-held r.m_stateMutex (matching Bill's OnVideoState:22278).
			// Must NOT self-deadlock, must SET pendingDequeuedStateTransition = true, and clear all 4 postRenderBacklog*.
			seedAll(rs);
			rs.m_queueFlight.pendingDequeuedStateTransition.store(false, std::memory_order_release);
			{
				std::lock_guard<std::mutex> sg(rs.m_stateMutex);
				VpvHostAccess::OnStateAccepted(*vpv, true);
			}
			out->onStateAcceptedCompletedUnderStateLock = 1;
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->onStateAcceptedSetPendingTransition =
					rs.m_queueFlight.pendingDequeuedStateTransition.load(std::memory_order_acquire) ? 1 : 0;
				out->onStateAcceptedClearedAllPostRender = (allPostRenderCleared(rs) &&
					!rs.m_queueFlight.pendingLowLatencyDrop.load(std::memory_order_acquire) &&
					rs.m_queueFlight.backlogRun.heldExcessRun == 0u &&
					!rs.m_queueFlight.dequeuedCadenceRepeatInFlight &&
					!rs.m_queueFlight.dequeuedRenderInFlight &&
					rs.m_queueFlight.dequeuedRenderStartQpc == 0 &&
					rs.m_queueFlight.dequeuedMeasuredRateHz == 0.0 &&
					rs.m_queueFlight.startupSlackOverrideCount.load(std::memory_order_relaxed) == 42u &&
					rs.m_queueFlight.frameMeta.count(101u) == 1u) ? 1 : 0;
			}
		}

		// 2g. OriginalPathway preserves all 13 fields across all 5 VPV-GATED hooks even with bound ImplState.
		{
			ScopedBindImpl bindGuard(rs, &implHost);
			VpvHostAccess::SetUnattachedOriginalLock(*vpv, true);
			seedAll(rs);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				VpvHostAccess::OnQueueFlush(*vpv, 3u, "orig");
			}
			VpvHostAccess::OnBacklogDrop(*vpv, 1u);
			{
				std::lock_guard<std::mutex> sg(rs.m_stateMutex);
				VpvHostAccess::OnStateAccepted(*vpv, true);
			}
			VpvHostAccess::BeforeReset(*vpv);
			VpvHostAccess::BeforeResetLiveQueue(*vpv);
			{
				std::lock_guard<std::mutex> qg(rs.m_queueMutex);
				out->originalPathwayPreservedAllFiveHooks = allSeededIntact(rs) ? 1 : 0;
			}
			VpvHostAccess::SetUnattachedOriginalLock(*vpv, false);
		}
		return 1;
	}
	catch (...)
	{
		return -1;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboQueueFlightCycleForTest(VpvQueueFlightCycleOut* out)
{
	return VpvHostAccess::RendererState::RunQueueFlightCycleForTest(out);
}
