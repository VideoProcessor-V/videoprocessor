// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostQueueDispatch.cpp — S2 RenderLoop Dequeue, Plan & Queue Target
// =========================================================================
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <IRenderer.h>
#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/modules/control/renderer/VpvRenderer.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <vector>
#include <VP-V/core/RateBounds.h>

void VpvTrackAnalysisCache(
	const std::shared_ptr<VpvHostAccess::ImplState>& host,
	const std::shared_ptr<const void>& cache,
	uint8_t nominalRange) noexcept;

namespace
{
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ArmRenderSourceTransitionReset;
	using VpvHostInternal::DrainPendingDynamicDriveAttach;
	using VpvHostInternal::IsResolvingQueueTarget;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::QueueTargetResolvingScope;
	using VpvHostInternal::ResolveSteadyQueueTarget;
	using VpvHostInternal::SteadyClock;

	thread_local bool g_resolvingQueueTarget = false;
}

namespace VpvHostInternal
{
	bool IsResolvingQueueTarget() noexcept { return g_resolvingQueueTarget; }
	void SetResolvingQueueTarget(bool active) noexcept { g_resolvingQueueTarget = active; }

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
	try
	{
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
	bool hiccupUnavailableNow = false;
	uint64_t driftDropDelta = 0;
	std::vector<uint64_t> pendingDrops;
	uint64_t pendingDropOverflowCount = 0u;
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		// L15: observe any Bill cadence drift drops that completed before this dequeue so Resync/Skeleton
		// receive QueueEvent::Drop (kDropDriftDrop) ahead of FramePhase::Begin.
		const uint64_t observedSceneDrops = r.m_sceneCorrectionDropCount.load(std::memory_order_relaxed);
		if (observedSceneDrops > rs.m_lastObservedSceneCorrectionDrops)
		{
			if (sourceSequence != 0)
			{
				driftDropDelta = observedSceneDrops - rs.m_lastObservedSceneCorrectionDrops;
				rs.m_lastObservedSceneCorrectionDrops = observedSceneDrops;
			}
		}
		else if (observedSceneDrops < rs.m_lastObservedSceneCorrectionDrops)
		{
			rs.m_lastObservedSceneCorrectionDrops = observedSceneDrops;
		}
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
		pendingDrops = rs.m_queueFlight.TakePendingDropsBeforeLocked(sourceSequence);
		pendingDropOverflowCount = rs.m_queueFlight.pendingDropSeqsOverflowCount;
		rs.m_queueFlight.pendingDropSeqsOverflowCount = 0u;
		VpvLvrHelpers::PruneFrameMetaBeforeLocked(rs.m_queueFlight.frameMeta, sourceSequence, &pendingDrops);
		// Inspect next/ahead queued frames for de-judder B and C pairs.
		s->repeatNextQueued = !r.m_frameQueue.empty() &&
			r.m_frameQueue.front().cadenceRepeat &&
			r.m_frameQueue.front().sourceSequence == sourceSequence;
		if (isRepeatDequeueOfSameFrame)
		{
			VpDiagnostics::RecordCadenceRepeat(
				frame.GetCounter(),
				static_cast<int64_t>(dequeuedTimingTs),
				r.m_frameQueue.size(),
				r.m_sceneCorrectionRepeatCount.load(std::memory_order_relaxed),
				s->diagRendererGeneration);
		}
		s->dejudderNextConvertedPayload.reset();
		s->dejudderNextSourceSequence = 0;
		s->dejudderNextPts = 0.0;
		s->dejudderAheadPayload.reset();
		s->dejudderAheadPayloadSequence = 0;
		s->vpFillNextSequence = 0;
		s->vpFillGapFrames.store(0u, std::memory_order_release);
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
				bool fillGap = InterpolationTimeline::GapFillPair(
					nextGapBefore, s->vpvSettings.interpolationFillGaps, nextGapFrames, spanOk,
					s->lowLatencyQueueActive.load(std::memory_order_acquire), maxSpan);
				// F43: skip planned gap repair visibly (with planned/draw/budget time) when it does not fit
				// within the queue's recovery budget (activeTarget * T), using the resolved depth in force
				// (accounting for time-delay hold, pulldown scaling, and credit) rather than only raw desired depth.
				if (fillGap && nextGapFrames > 0u && rs.m_queueTimingFixes.load(std::memory_order_relaxed))
				{
					size_t billGapTarget = 0;
					{
						const QueueTargetResolvingScope scope;
						billGapTarget = r.PrefillTargetLocked();
					}
					const size_t gapTarget = VpQueueRules::NormalizeDesiredDepth(
						ResolveSteadyQueueTarget(&r, billGapTarget, r.m_frameQueueDesiredDepth, r.m_frameQueueMaxSize));
					const double measuredDrawMs = (std::isfinite(s->lastRenderMs) && s->lastRenderMs > 0.0)
						? s->lastRenderMs
						: 0.0;
					if (!VpQueueRules::CanAffordGapRepair(nextGapFrames, gapTarget, pairRateHz, measuredDrawMs))
					{
						const double plannedMs = VpQueueRules::PlannedGapRepairMs(nextGapFrames, pairRateHz);
						const double budgetMs = static_cast<double>(gapTarget) * (1000.0 / pairRateHz);
						const uint64_t skips =
							rs.m_unaffordableRecoverySkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
						if (skips == 1u || (skips % 30u) == 0u)
						{
							DebugLog::Log(
								"Interpolation: gap repair skipped as unaffordable (F43): count=%llu gapFrames=%u plannedMs=%.2f drawMs=%.2f budgetMs=%.2f target=%zu rateHz=%.3f",
								static_cast<unsigned long long>(skips),
								static_cast<unsigned>(nextGapFrames),
								plannedMs, measuredDrawMs, budgetMs, gapTarget, pairRateHz);
						}
						fillGap = false;
					}
				}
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
				// so next.converted is null (or a pixels-empty NativePlanarEarly handoff when early upload
				// is active) even when a contiguous next queued frame is ready in host RAM.
				// Publish dejudderNextSourceSequence / dejudderNextPts for such contiguous native planar
				// frames so VectorEngine::ServeStatistics(seq, seq+1) looks up ahead pairs normally,
				// while keeping dejudderNextConvertedPayload and gap-fill synthesis gated on a real
				// formatted or raw-unpack payload.
				const bool nextHasFormattedOrRaw = next.converted &&
					!Vpv::Capture::IsNativePlanarEarly(*next.converted);
				const bool nextNativePlanar = !nextHasFormattedOrRaw && next.state &&
					!next.state->dolbyVisionTunnel && next.frame.GetData() != nullptr &&
					r.m_videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
					(next.state->videoFrameEncoding == VideoFrameEncoding::P010 ||
					 next.state->videoFrameEncoding == VideoFrameEncoding::P210);
				if (!nextFileMotionOff &&
					next.generation == frameGeneration && !next.cadenceRepeat &&
					(!nextGapBefore || fillGap) && !nextFilmUpdate &&
					(!skipUpdate || spanOk) && adjacentOk &&
					next.sourceSequence != sourceSequence &&
					(nextHasFormattedOrRaw || (nextNativePlanar && !nextGapBefore)) &&
					VpvLvrUtil::SameDejudderVideoState(state, next.state))
				{
					s->dejudderNextSourceSequence = next.sourceSequence;
					s->dejudderNextPts = timeB;
					if (nextHasFormattedOrRaw)
					{
						s->dejudderNextConvertedPayload = next.converted;
						s->vpFillNextSequence = (fillGap || skipUpdate) ? next.sourceSequence : 0;
						s->vpFillMaxSpan = maxSpan;
						s->vpFillGapFrames.store(fillGap ? nextGapFrames : 0u, std::memory_order_release);
						s->vpGapFillStandalone = gapFillStandalone;
						if (fillGap && ++s->vpGapPairs <= 20)
						{
							DebugLog::Log(
								"Interpolation: gap pair across %u missed frame(s) (interpolation_fill_gaps)",
								static_cast<unsigned>(nextGapFrames));
						}
					}
				}
				else if (nextNativePlanar && fillGap && ++s->vpGapPairsRefused <= 20)
				{
					DebugLog::Log(
						"Interpolation: native planar P010/P210 gap across %u missed frame(s) awaiting raw unpack payload (F42)",
						static_cast<unsigned>(nextGapFrames));
				}
				else if (nextGapBefore && s->vpvSettings.interpolationFillGaps &&
					++s->vpGapPairsRefused <= 20)
				{
					DebugLog::Log(
						"Interpolation: gap not paired (%u missed, span ok %d (%.1f ms at %.3f Hz), fill %d, "
						"generation %d, repeat %d, update %d, adjacent %d, converted %d, planarEarly %d, same state %d, low latency %d)",
						static_cast<unsigned>(nextGapFrames), spanOk ? 1 : 0, (timeB - timeA) * 1000.0, pairRateHz,
						fillGap ? 1 : 0, next.generation == frameGeneration ? 1 : 0, next.cadenceRepeat ? 1 : 0,
						nextFilmUpdate ? 1 : 0, adjacentOk ? 1 : 0, nextHasFormattedOrRaw ? 1 : 0,
						nextNativePlanar ? 1 : 0,
						VpvLvrUtil::SameDejudderVideoState(state, next.state) ? 1 : 0,
						s->lowLatencyQueueActive.load(std::memory_order_acquire) ? 1 : 0);
				}
				// 2A.9 / S6: detect hiccup repair unavailable when a gap lands on native planar P010/P210;
				// held visibly for a bounded window below instead of clearing on the very next frame.
				hiccupUnavailableNow =
					nextGapBefore && s->vpvSettings.interpolationFillGaps &&
					nextNativePlanar && !nextHasFormattedOrRaw;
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
			const bool afterHasFormattedOrRaw = after.converted &&
				!Vpv::Capture::IsNativePlanarEarly(*after.converted);
			bool afterAdjacent = true;
			if (historyFixes && afterHasFormattedOrRaw && s->dejudderNextConvertedPayload)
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
				afterHasFormattedOrRaw && VpvLvrUtil::SameDejudderVideoState(state, after.state) &&
				afterAdjacent)
			{
				s->dejudderAheadPayload = after.converted;
				s->dejudderAheadPayloadSequence = after.sourceSequence;
			}
		}
		rs.m_currentFrameMeta = dequeuedMeta;
	}
	// S6: hold the hiccup-repair-unavailable notice for a bounded visible window (5 s monotonic clock)
	// or until reset / source transition / setting disabled, instead of clearing on the next frame.
	if (s->hiccupRepairNoticeResetPending.exchange(false, std::memory_order_acq_rel) ||
		!s->vpvSettings.interpolationFillGaps)
	{
		s->hiccupRepairNotice.Reset();
	}
	{
		static const LARGE_INTEGER kHiccupQpcFreq = []() {
			LARGE_INTEGER f{};
			QueryPerformanceFrequency(&f);
			return f;
		}();
		const int64_t nowQpc = PerformanceCounterNow();
		const int64_t qpcFreq = kHiccupQpcFreq.QuadPart;
		const unsigned long long nowMs = (qpcFreq > 0 && nowQpc > 0)
			? static_cast<unsigned long long>((nowQpc / qpcFreq) * 1000LL + ((nowQpc % qpcFreq) * 1000LL) / qpcFreq)
			: static_cast<unsigned long long>(GetTickCount64());
		s->SyncFallback(s->hiccupRepairNotice.Note(nowMs, hiccupUnavailableNow));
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
			const unsigned long long fallbackN =
				s->dequeueAnalysisFallbackCount.fetch_add(1, std::memory_order_relaxed) + 1;
			if (fallbackN == 1 || (fallbackN % 300) == 0)   // log-throttle cadence (first hit + every 300 occurrences; non-algorithmic)
			{
				// VPV-FALLBACK none: synchronous dequeue SourceFrameView recovery (tracked by dequeueAnalysisFallbackCount; failures call SourceFrameTap::NoteSkipped)
				DebugLog::Log(
					"SourceFrameTap: synchronous dequeue PrepareFrameAnalysis fallback fired (%llu total, seq %llu)",
					fallbackN,
					static_cast<unsigned long long>(sourceSequence));
			}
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
					VpFrameAnalysis::DecodeSharedLuma(prepared.source);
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
		// Emit exact QueueEvent::Drop (flags=0) for all un-dequeued frames evicted/popped/pruned before
		// sourceSequence (capture/file overflow, low-latency slip, held-backlog shed, empty-queue backlog flush,
		// resize purge, display-refresh drop) that are outside the cadence drift-drop suffix [driftStart, sourceSequence).
		// Chunk contiguous runs at <= 16 frames (SkeletonModule::kMaxDropsPerEvent) so dropsLost stays 0 and
		// SkeletonModule / AnalysisLane / SkeletonMemo / MotionFeed never wedge P1/P4 slots.
		bool emittedOverflowGap = false;
		if (pendingDropOverflowCount > 0u)
		{
			DebugLog::Log(
				"VP queue drop tracker overflow: %llu older drop seq(s) evicted before dequeue source=%llu (cap=%zu)",
				static_cast<unsigned long long>(pendingDropOverflowCount),
				static_cast<unsigned long long>(sourceSequence),
				VpvHostAccess::RendererState::QueueFlightState::kMaxPendingDropSeqs);
			// M1: Emit QueueEvent::Gap with explicit dropListOverflow=true before FramePhase::Begin
			// so SkeletonModule resets the AnalysisLane slot ring and NextExpectedRetire ONLY when
			// pendingDropSeqs actually overflowed (never on ordinary gaps).
			RendererExtension::NotifyQueue(
				RendererExtension::QueueEvent::Gap,
				s,
				-1,
				0,
				0,
				0,
				(dequeuedMeta.gapBefore && dequeuedMeta.gapCause != nullptr)
					? dequeuedMeta.gapCause
					: "queue drop tracker overflow",
				true);
			emittedOverflowGap = true;
		}
		if (!emittedOverflowGap && !pendingDrops.empty())
		{
			// Pending drops record only never-dequeued queue evictions (!dequeuedOnce), whereas Bill's
			// m_sceneCorrectionDropCount increments after OnFrameDequeued on an already-dequeued frame.
			// Never subtract driftDropDelta as a suffix from pendingDrops or adjacent queue drops are lost.
			const std::vector<Vpv::QueueFlight::PendingDropChunk> chunks =
				Vpv::QueueFlight::BuildPendingDropChunks(std::move(pendingDrops), sourceSequence, 0u);
			for (const Vpv::QueueFlight::PendingDropChunk& chunk : chunks)
			{
				RendererExtension::NotifyQueue(
					RendererExtension::QueueEvent::Drop,
					s,
					static_cast<int64_t>(chunk.survivorSeq),
					0,
					chunk.count,
					0u);
			}
		}
		if (!emittedOverflowGap && driftDropDelta > 0 && sourceSequence > 0)
		{
			const uint64_t driftSurvivor = (driftDropDelta == 1u &&
				prevFrameGeneration == frameGeneration &&
				prevSourceSequence > 0u &&
				prevSourceSequence < sourceSequence)
				? (prevSourceSequence + 1u)
				: sourceSequence;
			RendererExtension::NotifyQueue(
				RendererExtension::QueueEvent::Drop,
				s,
				static_cast<int64_t>(driftSurvivor),
				0,
				static_cast<uint32_t>((std::min<uint64_t>)(driftDropDelta, (std::numeric_limits<uint32_t>::max)())),
				Vpv::Resync::kDropDriftDrop);
		}
		if (dequeuedMeta.gapBefore && !emittedOverflowGap)
		{
			RendererExtension::NotifyQueue(
				RendererExtension::QueueEvent::Gap,
				s,
				-1,
				0,
				0,
				0,
				dequeuedMeta.gapCause,
				false);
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
		// Part D1 (DESIGN-4K-FEED.md section A): Signal 3 (Taken) — frame `sourceSequence` is now being shown
		// and Begin just sealed it. Drops entries <= sourceSequence (counting late) and pumps; never waits.
		s->vectorEngine.OnMotionFeedTaken(sourceSequence, s->motionValidity.StreamGeneration());
		{
			// Test seam (Part D1 T1): hold render thread per frame to prove P1-to-Submit runs independently off-thread.
			// Cache once per renderer instance/generation so steady-state Release playback performs zero env lookups.
			static thread_local const ImplState* tl_holdImpl = nullptr;
			static thread_local uint64_t tl_holdGen = 0;
			static thread_local DWORD tl_holdMs = 0;
			if (tl_holdImpl != s || tl_holdGen != frameGeneration ||
				sourceSequence < prevSourceSequence ||
				(sourceSequence <= 1u && !isRepeatDequeueOfSameFrame))
			{
				tl_holdImpl = s;
				tl_holdGen = frameGeneration;
				tl_holdMs = 0;
				char holdBuf[16] = {};
				if (GetEnvironmentVariableA("VP_TEST_RENDER_HOLD_MS", holdBuf, sizeof(holdBuf)) > 0)
				{
					const int parsed = std::atoi(holdBuf);
					if (parsed > 0 && parsed <= 100)
						tl_holdMs = static_cast<DWORD>(parsed);
				}
			}
			if (tl_holdMs > 0)
				Sleep(tl_holdMs);
		}
		// S4: On a 1-frame-ahead shallow queue (queueAheadCapacity == 1, e.g. Games target_frames = 2),
		// if the pre-Begin preview-ahead walk could not submit frame N+1 because the skeleton lane's
		// ahead window was still anchored at the previous seal (lastSeal_ == sourceSequence - 1) and
		// OnMotionFeedTaken above still left N+1 waiting for P1, FramePhase::Begin just advanced
		// lastSeal_ to sourceSequence so sourceSequence + 1 is now admitted (AheadOfSeal == true).
		// Retry only strictly-ahead unsubmitted queued frames here; never run on deep queues
		// (queueAheadCapacity > 1) where the background lane worker produces P1 ahead of dequeue.
		const auto retryFeed = s->vectorEngine.MotionFeedPtr();
		const uint64_t retryGen = s->motionValidity.StreamGeneration();
		if (s->queueAheadCapacity.load(std::memory_order_acquire) == 1 &&
			(s->vectorEngine.motionAheadP1DeferStreak.load(std::memory_order_acquire) > 0 ||
			 (retryFeed && retryFeed->HasWaitingAfter(sourceSequence, retryGen))))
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

				const uint64_t feedLastSubmitted = retryFeed
					? retryFeed->LastSubmittedSeq(retryGen)
					: retryProducer->LastSubmitted();
				const uint64_t lastSubmitted = (std::max)(
					feedLastSubmitted,
					s->vectorEngine.motionAheadLastBypassedSeq);
				const uint64_t nextSkipSeq = (std::max)(lastSubmitted, sourceSequence);
				{
					std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
					const size_t retryLead = static_cast<size_t>(
						MotionAhead::LeadFor(retryDepth, r.m_frameQueue.size()));
					uint64_t retryBoundarySeq = 0;
					bool retrySteadySubRate = false;
					{
						size_t nonRepeatValidCount = 0;
						size_t nonRepeatGapCount = 0;
						uint32_t commonGapFrames = 0;
						bool uniformSubRateGap = true;
						for (size_t index = 0; index < r.m_frameQueue.size(); ++index)
						{
							const auto& q = r.m_frameQueue[index];
							if (q.cadenceRepeat || !q.state)
								continue;
							++nonRepeatValidCount;
							const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
							if (metaIt == rs.m_queueFlight.frameMeta.end() || !metaIt->second.gapBefore)
							{
								uniformSubRateGap = false;
								continue;
							}
							const auto& m = metaIt->second;
							const bool isMissedFrameGap = m.gapFrames > 0u &&
								m.gapCause != nullptr &&
								std::strcmp(m.gapCause, "missed frames") == 0;
							if (!isMissedFrameGap)
							{
								uniformSubRateGap = false;
								continue;
							}
							if (commonGapFrames == 0u)
								commonGapFrames = m.gapFrames;
							else if (m.gapFrames != commonGapFrames)
								uniformSubRateGap = false;
							++nonRepeatGapCount;
						}
						retrySteadySubRate = (uniformSubRateGap &&
							nonRepeatValidCount >= 3u &&
							nonRepeatGapCount == nonRepeatValidCount);
						VideoStateComPtr prevState = state;
						for (size_t index = 0; index < r.m_frameQueue.size(); ++index)
						{
							const auto& q = r.m_frameQueue[index];
							if (q.cadenceRepeat || !q.state)
								continue;
							const auto metaIt = rs.m_queueFlight.frameMeta.find(q.sourceSequence);
							const bool qGapBefore = !retrySteadySubRate &&
								metaIt != rs.m_queueFlight.frameMeta.end() && metaIt->second.gapBefore;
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
						ahead.steadySubRateGap = retrySteadySubRate && ahead.gapBefore;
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
				else
				{
					s->vectorEngine.motionAheadP1DeferStreak.store(0, std::memory_order_relaxed);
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
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::OnFrameDequeued,
			"OnFrameDequeued",
			"host hook fault",
			"OnFrameDequeued repeated exception; skipping hook work",
			e.what());
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::OnFrameDequeued,
			"OnFrameDequeued",
			"host hook fault",
			"OnFrameDequeued repeated exception; skipping hook work",
			"unknown");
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
	// F11 / F141: normalize captureRateHz to locked filmHz via the single SourceRateHz helper
	// so PlanOutputs, TD, overload, and spare budgeting all run at film rate.
	const double filmHz = rs.m_currentFrameMeta.filmHz > 0.0
		? rs.m_currentFrameMeta.filmHz
		: s->pulldownFilmHz;
	const double effectiveCaptureHz = Vpv::MotionHost::SourceRateHz(
		filmHz, captureRateHz > 0.0 ? captureRateHz : signalHz);
	captureRateHz = effectiveCaptureHz;
	const double contentHz = effectiveCaptureHz;
	// L13 (hunt 2 13-timing M3 / r6 fix 3): maintain the rate-scaled look-ahead queue floor while
	// optical-flow look-ahead is active, and keep VpFixedBudgetPolicy's RaiseQueue switch coupled
	// to RenderAhead::Presenter::floorPolicy.
	const size_t lookaheadFloor = (s->vpvSettings.opticalFlow && s->vpvSettings.motionAheadFrames > 0)
		? MotionAhead::QueueFramesFor(MotionAhead::DepthAt(
			s->vpvSettings.motionAheadFrames, contentHz, s->vpvSettings.generalRateFixes))
		: 0u;
	rs.m_queueTargetFloor.store(lookaheadFloor, std::memory_order_release);
	rs.m_vpQueuePolicy.SetRaiseQueueForAnalysis(
		s->renderAheadPresenter.floorPolicy == RenderAhead::FloorPolicy::RaiseQueue);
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
	size_t holdTarget = 0;
	double holdFraction = 0.0;
	if (rs.CurrentQueueHoldTarget(holdTarget, holdFraction))
	{
		// F8: pass the real hold target (including 0 for 0-ahead padded holds) so the VP timeline
		// steers to target + holdFraction (e.g. 0.6) instead of normalized 1 + holdFraction (1.6).
		plan.desiredDepth = holdTarget;
		plan.holdFraction = holdFraction;
		plan.allowZeroDesiredDepth = (holdTarget == 0);
	}
	else
	{
		plan.desiredDepth = desiredQueueDepth;
		plan.holdFraction = 0.0;
		plan.allowZeroDesiredDepth = false;
	}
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
	if (!VpQueueTiming::IsLowLatencyMode(latencyMode))
	{
		// F45: sample U7 scene-cut verdict outside r.m_queueMutex into a lock-free atomic so
		// TryResolveQueueTarget never calls SkeletonModule::SceneOf / FillScene while holding m_queueMutex.
		bool plannedSceneCut = false;
		if (Vpv::Skeleton::IExternalDemand* const sceneDemand = Vpv::Skeleton::Demand())
		{
			const Vpv::Skeleton::SceneAnswer sa = sceneDemand->SceneOf(s, sourceSequence);
			plannedSceneCut = sa.known && sa.cut;
		}
		s->lastPlannedSceneCut.store(plannedSceneCut, std::memory_order_release);
	}
	else
	{
		s->lastPlannedSceneCut.store(false, std::memory_order_release);
	}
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
		else if (contentHz > 0.0)
		{
			// F13: consume any Competitive deferred drop recorded on the capture thread by advancing
			// one source period + one vsync while preserving phase and the PTS->QPC offset.
			s->lowLatencyScheduler.ConsumeDeferredDrops(1.0 / contentHz);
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
			{
				rs.m_fileSlotGate.Notify();
				// F13: dropping queued frame K+1 consumed one source frame period while the drop-triggering
				// frame K displays on the next vsync; advance the segment cleanly while preserving phase
				// (exact 216 drops / 0 repeats over 1h at 60.000 on 59.94 instead of ~390 via OnDiscontinuity).
				if (contentHz > 0.0)
					s->lowLatencyScheduler.OnDroppedSourceFrame(1.0 / contentHz);
			}
			else
			{
				rs.m_queueFlight.pendingLowLatencyDrop.store(true, std::memory_order_release);
			}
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
	try
	{
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (rs)
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		rs->m_queueFlight.DisarmPostRenderBacklogCheckLocked();
	}
	ImplState* s = rs ? rs->FindImpl() : nullptr;
	if (rs && !CalibrationLutHost::IsTakingOver(rs->m_calibrationPatternActive) &&
		rs->m_idleRepaintBridge &&
		rs->m_idleRepaintBridge->pending.exchange(false, std::memory_order_acq_rel))
	{
		if (s)
		{
			std::lock_guard<std::mutex> renderGuard(s->renderMutex);
			s->PresentNeutralIdleFrame();
			return true;
		}
		return false;
	}
	if (!s || !CalibrationLutHost::IsTakingOver(rs->m_calibrationPatternActive))
		return false;
	const auto takeOver = CalibrationLutHost::TakeOverPresentation(
		rs->m_calibrationPatternActive,
		{ r.m_queueMutex, r.m_stopRequested, r.m_queueChanged, s->renderMutex,
		  [s]() { return s->PresentCalibrationPattern(); } });
	return takeOver != CalibrationLutHost::TakeOver::NotTaking;
	}
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::TryPresentCalibrationPattern,
			"TryPresentCalibrationPattern",
			"host hook fault",
			"TryPresentCalibrationPattern repeated exception; skipping pattern",
			e.what());
		return false;
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::TryPresentCalibrationPattern,
			"TryPresentCalibrationPattern",
			"host hook fault",
			"TryPresentCalibrationPattern repeated exception; skipping pattern",
			"unknown");
		return false;
	}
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
	try
	{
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
	// Allow +1 arrival phase slack (matching kArrivalPhaseSlack = 1u and TryResolveQueueTarget's
	// +1 repeat excursion guard) so a steady 24p stream with 1 arriving frame queued at dequeue
	// still admits test-injected cadence repeats (repeat_reuse_test / GAP-07) while never injecting
	// into an actual backlog.
	if (rs.m_testInjectCadenceRepeats.load(std::memory_order_acquire) > 0u && !r.m_frameQueue.empty())
	{
		const auto& front = r.m_frameQueue.front();
		const bool alreadyRepeated = r.m_frameQueue.size() >= 2 &&
			r.m_frameQueue[1].cadenceRepeat &&
			r.m_frameQueue[1].sourceSequence == front.sourceSequence;
		const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
		const bool formatterActive = sHold && sHold->formatter != nullptr;
		const size_t prefillTarget = r.PrefillTargetLocked();
		const size_t injectMaxQueueSize = prefillTarget + 1u;
		if (!front.cadenceRepeat && (!formatterActive || front.converted != nullptr) && !alreadyRepeated &&
			r.m_frameQueue.size() <= injectMaxQueueSize)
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
		else
		{
			static std::atomic<uint64_t> s_repeatDeferLogCount{ 0 };
			const uint64_t n = s_repeatDeferLogCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n == 1u || (n % 30u) == 0u)
			{
				// VPV-FALLBACK none: test-only cadence-repeat injection deferral diagnostic
				DebugLog::Log(
					"VP repeat reuse test: deferred injection (n=%llu queue_size=%zu target=%zu max=%zu front_repeat=%d formatter=%d converted=%d already=%d)",
					static_cast<unsigned long long>(n),
					r.m_frameQueue.size(),
					prefillTarget,
					injectMaxQueueSize,
					front.cadenceRepeat ? 1 : 0,
					formatterActive ? 1 : 0,
					front.converted != nullptr ? 1 : 0,
					alreadyRepeated ? 1 : 0);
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
	catch (const std::exception& e)
	{
		// F63 contract: caller expects m_queueMutex held on return and false so Bill executes
		// m_queueChanged.wait(lock, ...) instead of spinning in a busy loop.
		if (!lock.owns_lock())
		{
			try { lock.lock(); } catch (...) {}
		}
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::WaitForDequeueLocked,
			"WaitForDequeueLocked",
			"host hook fault",
			"WaitForDequeueLocked repeated exception; falling back to Bill wait",
			e.what());
		return false;
	}
	catch (...)
	{
		if (!lock.owns_lock())
		{
			try { lock.lock(); } catch (...) {}
		}
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			&r,
			RendererState::HookFaultSlot::WaitForDequeueLocked,
			"WaitForDequeueLocked",
			"host hook fault",
			"WaitForDequeueLocked repeated exception; falling back to Bill wait",
			"unknown");
		return false;
	}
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
	if (IsResolvingQueueTarget())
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
		// With queue_timing_fixes enabled, align the slack window with VpQueueRules' staleBeyondTarget
		// contract (target + 3 frames of healthy age) so a transient arrival burst while rendering is
		// healthy (e.g. 7 vs target 4 at 23.976 Hz) is evaluated by VpQueueRules rather than cliff-flushed
		// by Bill's (target + 1)*T stale_age threshold; real render stalls (>= 2*T) and >= 4-frame
		// overflows still flush immediately.
		const size_t allowedSlack = queueFixes ? (maxStartupSlack + 1u) : maxStartupSlack;
		if ((qSize - out) <= allowedSlack && (queueFixes || preMeasured))
		{
			// On VP-V (non-low-latency) with queue_timing_fixes enabled, evaluate VP-V's own
			// VpQueueRules::ShouldRecoverBacklog (staleBeyondTarget=true: age measured beyond the
			// intentional target*T wait, keeping render-stall >= 2*T and >allowedSlack overflow drops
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
					// F43: subtract the active planned gap-repair drawing time from stall time so a planned
					// 2- or 3-frame gap repair at 24p does not falsely trigger a render_stall flush.
					uint32_t plannedGapFrames = 0u;
					if (queueFixes)
					{
						if (const std::shared_ptr<ImplState> sGap = rs->FindImplShared())
							plannedGapFrames = sGap->vpFillGapFrames.load(std::memory_order_acquire);
					}
					const double plannedRepairMs = VpQueueRules::PlannedGapRepairMs(plannedGapFrames, evalHz);
					const double stallElapsedMs = VpQueueRules::StallTimeWithoutPlannedRepairMs(elapsedRenderMs, plannedRepairMs);
					const bool shouldRecover = queueFixes
						? VpQueueRules::ShouldRecoverBacklog(qSize, out, oldestMs, stallElapsedMs, evalHz, /*staleBeyondTarget=*/true)
						: AlphaQueuePolicy::ShouldRecoverBacklog(qSize, out, oldestMs, elapsedRenderMs, nominalHz);
					// D-S5 (F45): single timer owner for driftDropCutWaitStartQpc:
					// - Timed delay hold active: AfterPresent (EvaluateBacklog) is the SOLE owner.
					// - Frame-count queue (!holdActive): TryResolveQueueTarget is the SOLE owner.
					const bool holdOwnsCutTimer = rs->CurrentQueueHold().active;
					if (!shouldRecover)
					{
						if (!holdOwnsCutTimer)
							rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
						const uint64_t overrides =
							rs->m_queueFlight.startupSlackOverrideCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
						if (overrides == 1u || (overrides % 60u) == 0u)
						{
							DebugLog::Log(
								"VP queue slack override: count=%llu qSize=%zu target=%zu slack=%zu evalHz=%.3f queueFixes=%d oldestMs=%.2f renderMs=%.2f",
								static_cast<unsigned long long>(overrides), qSize, out, allowedSlack,
								evalHz, queueFixes ? 1 : 0, oldestMs, elapsedRenderMs);
						}
						out = qSize;
					}
					else if (!holdOwnsCutTimer && queueFixes &&
						VpQueueRules::ShouldSkipUnaffordableRecovery(oldestMs, out, evalHz, stallElapsedMs))
					{
						// F43: stale backlog whose active draw already exceeds the recovery budget cannot afford
						// a cut-hide deferral; surface the skip visibly and proceed immediately to recovery.
						rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
						const uint64_t skips =
							rs->m_unaffordableRecoverySkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
						if (skips == 1u || (skips % 30u) == 0u)
						{
							DebugLog::Log(
								"VP queue unaffordable recovery skip (F43): count=%llu qSize=%zu target=%zu evalHz=%.3f oldestMs=%.2f renderMs=%.2f plannedRepairMs=%.2f stallMs=%.2f gapFrames=%u",
								static_cast<unsigned long long>(skips), qSize, out, evalHz, oldestMs, elapsedRenderMs,
								plannedRepairMs, stallElapsedMs, static_cast<unsigned>(plannedGapFrames));
						}
					}
					else if (!holdOwnsCutTimer && queueFixes && stallElapsedMs < VpQueueRules::RenderStallThresholdMs(evalHz))
					{
						// F45: bounded cut-hide wait on non-stall stale/drift backlog drops (frame-count mode;
						// Original returned above, LowLatency excluded, and timed-hold mode is owned by AfterPresent).
						// Reads the lock-free lastPlannedSceneCut sampled outside m_queueMutex in PlanOutputs so
						// m_queueMutex NEVER calls SkeletonModule::SceneOf / FillScene or acquires st.sceneMutex.
						// Defers up to kMaxCutHideWaitSeconds (1.0 s) without stalling rendering, then proceeds visibly.
						bool sceneCutDetected = false;
						if (const std::shared_ptr<ImplState> sCut = rs->FindImplShared())
							sceneCutDetected = sCut->lastPlannedSceneCut.load(std::memory_order_acquire);
						if (rs->m_queueFlight.driftDropCutWaitStartQpc <= 0)
							rs->m_queueFlight.driftDropCutWaitStartQpc = nowQpc;
						const double waitSeconds = (nowQpc > rs->m_queueFlight.driftDropCutWaitStartQpc)
							? (static_cast<double>(nowQpc - rs->m_queueFlight.driftDropCutWaitStartQpc) / static_cast<double>(qpcFreq.QuadPart))
							: 0.0;
						if (VpQueueTiming::ShouldDeferDropForSceneCut(sceneCutDetected, waitSeconds))
						{
							out = qSize;
						}
						else
						{
							rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
							if (!sceneCutDetected)
							{
								const uint64_t timeouts =
									rs->m_queueFlight.driftDropCutTimeoutCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
								if (timeouts == 1u || (timeouts % 30u) == 0u)
								{
									// VPV-FALLBACK none: bounded cut-hide drop wait expired; proceeding visibly with immediate drop (F45)
									DebugLog::Log(
										"VP drift drop cut-hide timeout (F45): count=%llu waited=%.3fs qSize=%zu target=%zu; proceeding with drop",
										static_cast<unsigned long long>(timeouts), waitSeconds, qSize, out);
								}
							}
						}
					}
					else if (!holdOwnsCutTimer)
					{
						rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
					}
				}
			}
		}
		else if (!rs->CurrentQueueHold().active)
		{
			rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
		}
	}
	else if (postRenderArm.matched && rs && !rs->CurrentQueueHold().active)
	{
		rs->m_queueFlight.driftDropCutWaitStartQpc = 0;
	}
	return true;
}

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

	struct VpvUnaffordableRecoveryOut
	{
		int32_t unaffordableSkipped = 0;
		int32_t unaffordableSkipCountDelta = 0;
		int32_t unaffordableCutTimerCleared = 0;
		int32_t affordableNotSkipped = 0;
		int32_t affordableDeferred = 0;
		int32_t affordableCutTimerArmed = 0;
		int32_t targetObserved = 0;
		int32_t qSizeObserved = 0;
		int32_t gap2NoFlush = 0;
		int32_t gap3NoFlush = 0;
		int32_t gap2NegControlFlushed = 0;
		int32_t gap3NegControlFlushed = 0;
		int32_t gap2RealStallStillFlushed = 0;
		int32_t gap3StaleNoFalseSkip = 0;
		int32_t gap3StaleSkipCountZero = 0;
		int32_t gap3StaleCutTimerArmed = 0;
		int32_t dequeueGap3WithDrawMsSkipped = 0;
		int32_t dequeueGap3ZeroDrawMsAllowed = 0;
		int32_t dequeueGap3At23976Allowed = 0;
		int32_t dequeueGap3HoldDepth4Allowed = 0;
		int32_t dequeueGap3HoldDepth2Skipped = 0;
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

int VpvHostAccess::RendererState::RunUnaffordableRecoveryForTest(void* outVoid) noexcept
{
	VpvUnaffordableRecoveryOut* out = static_cast<VpvUnaffordableRecoveryOut*>(outVoid);
	if (!out)
		return -1;
	*out = VpvUnaffordableRecoveryOut{};
	try
	{
		LARGE_INTEGER qpcFreq{};
		if (!QueryPerformanceFrequency(&qpcFreq) || qpcFreq.QuadPart <= 0)
			return -1;

		QueueFlightNoopCallback callback;
		struct ImplTag { int x = 0; } implHost;
		const double hz = 24000.0 / 1001.0;
		if (!VpvHostAccess::RegisterSceneTestHost(&implHost, hz))
			return -1;
		struct ScopedHost { const void* h; ~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); } } hostGuard{ &implHost };

		std::unique_ptr<Vpv::Renderer> vpv(new Vpv::Renderer(
			callback, 12, nullptr, nullptr, false, 0, VideoConversionOverride(), false));
		VpvHostAccess::SetUnattachedOriginalLock(*vpv, false);
		RendererState& rs = VpvHostStore::RendererOf(*vpv);

		struct ScopedBindImpl
		{
			RendererState& rsRef;
			ScopedBindImpl(RendererState& rsr, const void* p) : rsRef(rsr) { rsRef.m_testImplKey = p; }
			~ScopedBindImpl() { rsRef.m_testImplKey = nullptr; }
		};
		ScopedBindImpl bindGuard(rs, &implHost);

		std::unique_lock<std::mutex> qg(vpv->m_queueMutex);
		// QueuedFrame::frame is default-constructed with an uninitialized VideoFrame::m_sourceBuffer
		// (VideoFrame.h:28,85). Clear m_frameQueue before ~LibplaceboVideoRenderer() calls
		// ClearQueue("renderer destruction") -> SourceBufferRelease() -> m_sourceBuffer->Release().
		auto& testQueue = vpv->m_frameQueue;
		struct ScopedClearQueue
		{
			decltype(testQueue)& q;
			~ScopedClearQueue() { q.clear(); }
		} clearQueueGuard{ testQueue };
		vpv->m_useFrameQueue = true;
		vpv->m_frameQueueDesiredDepth = 3u;
		vpv->m_frameQueueMaxSize = 8u;
		vpv->m_measuredFrameRate.store(hz, std::memory_order_relaxed);
		rs.m_queueTimingFixes.store(true, std::memory_order_relaxed);
		rs.m_lowLatencyQueue.store(false, std::memory_order_release);
		const size_t target = VpvHostInternal::ResolveSteadyQueueTarget(vpv.get(), 3u, 3u, 8u);
		const size_t qSize = target + 1u;
		vpv->m_frameQueue.clear();
		for (size_t i = 0; i < qSize; ++i)
			vpv->m_frameQueue.emplace_back();
		out->targetObserved = static_cast<int32_t>(target);
		out->qSizeObserved = static_cast<int32_t>(qSize);

		const double periodMs = 1000.0 / hz;
		const double budgetMs = static_cast<double>(target) * periodMs;
		const double freqPerMs = static_cast<double>(qpcFreq.QuadPart) / 1000.0;

		// Case A: stale backlog (excess age = 4*T > 3*T) + unaffordable draw (budget + 50 ms)
		// must take the F43 ShouldSkipUnaffordableRecovery branch, clear the cut-hide timer,
		// increment m_unaffordableRecoverySkipCount, and keep out == target (no deferral).
		{
			const int64_t nowQpc = PerformanceCounterNow();
			if (nowQpc <= 0)
				return -1;
			vpv->m_frameQueue.front().enqueueQpc = nowQpc - static_cast<int64_t>((budgetMs + 4.0 * periodMs + 50.0) * freqPerMs + 0.5); // GENERAL-REF: synthetic stale-backlog test margin above budget + 4*T
			rs.m_queueFlight.dequeuedRenderInFlight = true;
			rs.m_queueFlight.dequeuedCadenceRepeatInFlight = false;
			rs.m_queueFlight.dequeuedMeasuredRateHz = hz;
			rs.m_queueFlight.dequeuedRenderStartQpc = nowQpc - static_cast<int64_t>((budgetMs + 50.0) * freqPerMs + 0.5);
			rs.m_queueFlight.driftDropCutWaitStartQpc = nowQpc;
			rs.m_queueFlight.ArmPostRenderBacklogCheckLocked(false, vpv->m_queueGeneration, ::GetCurrentThreadId());

			const uint64_t skipsBefore = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);
			size_t resolvedA = 0;
			const bool okA = VpvHostAccess::TryResolveQueueTarget(*vpv, resolvedA);
			const uint64_t skipsAfter = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);

			out->unaffordableSkipped = (okA && resolvedA == target) ? 1 : 0;
			out->unaffordableSkipCountDelta = (skipsAfter == skipsBefore + 1u) ? 1 : 0;
			out->unaffordableCutTimerCleared = (rs.m_queueFlight.driftDropCutWaitStartQpc == 0) ? 1 : 0;
		}

		// Case B (negative control): same stale backlog (excess age = 4*T) + affordable draw (5 ms)
		// must NOT increment m_unaffordableRecoverySkipCount and must defer via the cut-hide timer.
		{
			const int64_t nowQpc = PerformanceCounterNow();
			if (nowQpc <= 0)
				return -1;
			vpv->m_frameQueue.front().enqueueQpc = nowQpc - static_cast<int64_t>((budgetMs + 4.0 * periodMs + 50.0) * freqPerMs + 0.5); // GENERAL-REF: synthetic stale-backlog test margin above budget + 4*T
			rs.m_queueFlight.dequeuedRenderInFlight = true;
			rs.m_queueFlight.dequeuedCadenceRepeatInFlight = false;
			rs.m_queueFlight.dequeuedMeasuredRateHz = hz;
			rs.m_queueFlight.dequeuedRenderStartQpc = nowQpc - static_cast<int64_t>(5.0 * freqPerMs + 0.5);
			rs.m_queueFlight.driftDropCutWaitStartQpc = 0;
			rs.m_queueFlight.ArmPostRenderBacklogCheckLocked(false, vpv->m_queueGeneration, ::GetCurrentThreadId());

			const uint64_t skipsBefore = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);
			size_t resolvedB = 0;
			const bool okB = VpvHostAccess::TryResolveQueueTarget(*vpv, resolvedB);
			const uint64_t skipsAfter = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);

			out->affordableNotSkipped = (skipsAfter == skipsBefore) ? 1 : 0;
			out->affordableDeferred = (okB && resolvedB == qSize) ? 1 : 0;
			out->affordableCutTimerArmed = (rs.m_queueFlight.driftDropCutWaitStartQpc > 0) ? 1 : 0;
		}

		// Case C (F43): planned gap repair of 2 and 3 frames at 24p (target 3) must NOT cause a
		// render_stall flush once planned repair time is subtracted; negative controls with
		// vpFillGapFrames == 0 on the exact same elapsed render times MUST flush to target.
		if (const std::shared_ptr<ImplState> sGap = rs.FindImplShared())
		{
			struct ScopedResetGap
			{
				ImplState* s;
				~ScopedResetGap()
				{
					s->vpFillGapFrames.store(0u, std::memory_order_release);
					s->lastRenderMs = 0.0;
				}
			} gapGuard{ sGap.get() };
			auto runGapCase = [&](uint32_t gapFrames, double elapsedMs, double ageMs) -> size_t
			{
				const int64_t nowQpc = PerformanceCounterNow();
				sGap->vpFillGapFrames.store(gapFrames, std::memory_order_release);
				vpv->m_frameQueue.front().enqueueQpc = nowQpc - static_cast<int64_t>(ageMs * freqPerMs + 0.5);
				rs.m_queueFlight.dequeuedRenderInFlight = true;
				rs.m_queueFlight.dequeuedCadenceRepeatInFlight = false;
				rs.m_queueFlight.dequeuedMeasuredRateHz = hz;
				rs.m_queueFlight.dequeuedRenderStartQpc = nowQpc - static_cast<int64_t>(elapsedMs * freqPerMs + 0.5);
				rs.m_queueFlight.driftDropCutWaitStartQpc = 0;
				rs.m_queueFlight.ArmPostRenderBacklogCheckLocked(false, vpv->m_queueGeneration, ::GetCurrentThreadId());
				size_t resolved = 0;
				return VpvHostAccess::TryResolveQueueTarget(*vpv, resolved) ? resolved : 0u;
			};
			const double baseDrawMs = 15.0;
			const double elapsedGap2 = 2.0 * periodMs + baseDrawMs;
			const double elapsedGap3 = 3.0 * periodMs + baseDrawMs;
			const double nonStaleAgeMs = budgetMs + periodMs;
			out->gap2NoFlush = (runGapCase(2u, elapsedGap2, nonStaleAgeMs) == qSize) ? 1 : 0;
			out->gap2NegControlFlushed = (runGapCase(0u, elapsedGap2, nonStaleAgeMs) == target) ? 1 : 0;
			out->gap3NoFlush = (runGapCase(3u, elapsedGap3, nonStaleAgeMs) == qSize) ? 1 : 0;
			out->gap3NegControlFlushed = (runGapCase(0u, elapsedGap3, nonStaleAgeMs) == target) ? 1 : 0;
			out->gap2RealStallStillFlushed = (runGapCase(2u, 2.0 * periodMs + 100.0, nonStaleAgeMs) == target) ? 1 : 0;

			// Case D (F43 line 1490): stale backlog (oldestMs > budgetMs + 3*T) during a 3-frame gap
			// repair where raw elapsedRenderMs (3*T + 15 ms) > budgetMs, but stallElapsedMs (15 ms) < budgetMs.
			// Passing stallElapsedMs must NOT trigger ShouldSkipUnaffordableRecovery; it must defer via cut-hide.
			{
				const uint64_t skipsBefore = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);
				const double staleAgeMs = budgetMs + 4.0 * periodMs;
				const size_t resolvedD = runGapCase(3u, elapsedGap3, staleAgeMs);
				const uint64_t skipsAfter = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);
				out->gap3StaleNoFalseSkip = (resolvedD == qSize) ? 1 : 0;
				out->gap3StaleSkipCountZero = (skipsAfter == skipsBefore) ? 1 : 0;
				out->gap3StaleCutTimerArmed = (rs.m_queueFlight.driftDropCutWaitStartQpc > 0) ? 1 : 0;
			}

			// Case E (F43 lines 234-252): OnFrameDequeued visible skip with non-zero measured draw time.
			// At target=3 and gapFrames=3, plannedMs == 3*T == budgetMs; with lastRenderMs=15.0 ms,
			// plannedMs + 15.0 > budgetMs so gap repair must skip visibly. Negative control: lastRenderMs=0.0
			// fits within budgetMs and must keep vpFillGapFrames == 3 with zero skips.
			{
				VideoStateComPtr vs(new VideoState());
				vs->valid = true;
				vs->videoFrameEncoding = VideoFrameEncoding::V210;
				sGap->vpvSettings.interpolationFillGaps = true;
				sGap->vpvSettings.timingContinuityFixes = false;
				sGap->lowLatencyQueueActive.store(false, std::memory_order_release);
				const uint64_t gen = 1u;
				auto runDequeueGap = [&](double rateHz, double lastRenderMs, bool holdActive, size_t holdTarget,
					uint64_t& skipDeltaOut, uint32_t& gapFramesOut)
				{
					const double ratePeriodMs = 1000.0 / rateHz;
					{
						std::lock_guard<std::mutex> hg(rs.m_queueHoldMutex);
						rs.m_queueHold.active = holdActive;
						rs.m_queueHold.targetFrames = holdTarget;
						rs.m_queueHold.fraction = 0.0;
					}
					const int64_t baseQpc = PerformanceCounterNow();
					sGap->currentSourceSequence = 0u;
					sGap->currentFrameGeneration = gen;
					sGap->publishedFrameGeneration.store(gen, std::memory_order_release);
					sGap->lastRenderMs = lastRenderMs;
					sGap->vpFillGapFrames.store(0u, std::memory_order_release);
					vpv->m_measuredFrameRate.store(rateHz, std::memory_order_relaxed);
					vpv->m_frameQueue.clear();
					LibplaceboVideoRenderer::QueuedFrame qf;
					qf.sourceSequence = 2u;
					qf.generation = gen;
					qf.cadenceRepeat = false;
					qf.state = vs;
					qf.converted = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
					vpv->m_frameQueue.push_back(std::move(qf));
					rs.m_queueFlight.frameMeta.clear();
					VpvQueuedFrameMeta m1;
					m1.filmHz = rateHz;
					m1.fileFrame = true;
					m1.arrivalQpc = baseQpc;
					VpvQueuedFrameMeta m2;
					m2.filmHz = rateHz;
					m2.fileFrame = true;
					m2.arrivalQpc = baseQpc + static_cast<int64_t>(4.0 * ratePeriodMs * freqPerMs + 0.5);
					m2.gapBefore = true;
					m2.gapFrames = 3u;
					rs.m_queueFlight.frameMeta[1u] = m1;
					rs.m_queueFlight.frameMeta[2u] = m2;
					const uint64_t skipsBefore = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed);
					VideoFrame dqFrame(nullptr, 0, 0, nullptr);
					qg.unlock();
					VpvHostAccess::OnFrameDequeued(*vpv, static_cast<const void*>(&vs), dqFrame, 1u, gen);
					qg.lock();
					skipDeltaOut = rs.m_unaffordableRecoverySkipCount.load(std::memory_order_relaxed) - skipsBefore;
					gapFramesOut = sGap->vpFillGapFrames.load(std::memory_order_acquire);
				};
				uint64_t skipWithDraw = 0, skipZeroDraw = 0, skipAt23976 = 0, skipHold4 = 0, skipHold2 = 0;
				uint32_t gapWithDraw = 99u, gapZeroDraw = 0u, gapAt23976 = 0u, gapHold4 = 0u, gapHold2 = 99u;
				runDequeueGap(hz, 15.0, false, 0u, skipWithDraw, gapWithDraw);
				runDequeueGap(hz, 0.0, false, 0u, skipZeroDraw, gapZeroDraw);
				// Closing R2 follow-up: 23.976 Hz (measured rate) must also allow a 3-frame gap (MaxSpanFrames == 4).
				runDequeueGap(23.976, 0.0, false, 0u, skipAt23976, gapAt23976); // GENERAL-REF: NTSC film test fixture rate for F43 export
				// Closing R2 follow-up: active time-delay hold overrides configured m_frameQueueDesiredDepth=3:
				// hold target 4 allows gap=3 + 15 ms draw (budget 4*T), while hold target 2 skips gap=3 even at 0 ms draw.
				runDequeueGap(23.976, 15.0, true, 4u, skipHold4, gapHold4); // GENERAL-REF: NTSC film test fixture rate for F43 export
				runDequeueGap(23.976, 0.0, true, 2u, skipHold2, gapHold2); // GENERAL-REF: NTSC film test fixture rate for F43 export
				{
					std::lock_guard<std::mutex> hg(rs.m_queueHoldMutex);
					rs.m_queueHold = QueueHold{};
				}
				out->dequeueGap3WithDrawMsSkipped = (skipWithDraw == 1u && gapWithDraw == 0u) ? 1 : 0;
				out->dequeueGap3ZeroDrawMsAllowed = (skipZeroDraw == 0u && gapZeroDraw == 3u) ? 1 : 0;
				out->dequeueGap3At23976Allowed = (skipAt23976 == 0u && gapAt23976 == 3u) ? 1 : 0;
				out->dequeueGap3HoldDepth4Allowed = (skipHold4 == 0u && gapHold4 == 3u) ? 1 : 0;
				out->dequeueGap3HoldDepth2Skipped = (skipHold2 == 1u && gapHold2 == 0u) ? 1 : 0;
				vpv->m_frameQueue.clear();
				rs.m_queueFlight.frameMeta.clear();
			}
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

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboUnaffordableRecoveryForTest(VpvUnaffordableRecoveryOut* out)
{
	return VpvHostAccess::RendererState::RunUnaffordableRecoveryForTest(out);
}
