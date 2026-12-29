// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-7a (doc 59 section 5.1 item l): the renderer's timed file frames (ABI 37, the VP
// Renderer DirectShow filter), defined on VpvHostAccess::RendererState (included once by
// LvrHostAccess.inl). Threads: file thread (OnTimedVideoFrame, WaitForFileFrameSlot), any
// thread (CancelFileFrameWait), render loop under m_queueMutex (FileFrameSlotFreeLocked,
// FileHeadTicksUntilDueLocked).
#pragma once

// ABI 37 (VP Renderer DirectShow filter): a file frame. Capture timing is not used (no
// UpdateFrameRateAndPPM, no pulldown detection or cadence): the film clock is filled from
// the frame's own timing - source rate times playback rate, on the frame's due time.
void VpvHostAccess::RendererState::OnTimedVideoFrame(
	VideoFrame& videoFrame,
	const FileFrameTiming& timing)
{
	// Consume any pending per-frame HDR10+ side data immediately at entry so no
	// early return can leak sample N's dynamic metadata onto sample N+1.
	Hdr10PlusMetadata sampleHdr10Plus;
	const bool sampleHasHdr10Plus = ConsumePendingHdr10Plus(sampleHdr10Plus);
	// Any timed frame re-arms the slot wait (CancelFileFrameWait is sticky until here).
	m_fileSlotGate.Arm();
	const int64_t callbackQpc = PerformanceCounterNow();
	const Vpv::Ingress::CallbackGate::Use ingressUse(m_ingressGate);
	if (!ingressUse)
		return;
	if (m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
		return;

	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if (impl)
	{
		Vpv::Ingress::SyncHostFromImpl(
			&bill, impl, *this, m_queueTimingFixes, m_motionHistoryFixes);
	}
	if (!FileFrameClock::TimingUsable(timing))
	{
		const uint64_t total =
			m_timedFile.rejected.fetch_add(1, std::memory_order_relaxed) + 1;
		m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
		if ((total & (total - 1)) == 0)
		{
			DebugLog::Log(
				"File frame refused: timing block of %u bytes, this renderer needs %u (total %llu)",
				static_cast<unsigned>(timing.structSize),
				static_cast<unsigned>(sizeof(FileFrameTiming)),
				static_cast<unsigned long long>(total));
		}
		return;
	}

	uint64_t enqueueGeneration = 0;
	{
		std::lock_guard<std::mutex> guard(m_queueMutex);
		if (m_stopRequested)
			return;
		enqueueGeneration = m_queueGeneration;
	}
	m_frameCounter.fetch_add(1, std::memory_order_relaxed);

	VideoStateComPtr frameState;
	{
		std::lock_guard<std::mutex> guard(m_stateMutex);
		frameState = m_videoState;
	}
	if (!frameState)
	{
		const uint64_t droppedTotal =
			m_droppedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
		const uint64_t reasonTotal =
			m_missingFrameStateDrops.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((reasonTotal & (reasonTotal - 1)) == 0)
		{
			DebugLog::Log(
				"Alpha dropped file frame: reason=video_state_unavailable "
				"reason_total=%llu dropped_total=%llu",
				static_cast<unsigned long long>(reasonTotal),
				static_cast<unsigned long long>(droppedTotal));
		}
		return;
	}

	const double filmHz = FileFrameClock::FilmHz(timing);
	const bool motionOff = !FileFrameClock::MotionAllowed(timing);
	if (filmHz != m_timedFile.loggedFilmHz || motionOff != m_timedFile.loggedMotionOff)
	{
		m_timedFile.loggedFilmHz = filmHz;
		m_timedFile.loggedMotionOff = motionOff;
		DebugLog::Log(
			"File frames: film clock %.6f Hz (source %u/%u = %.6f Hz, measured %.6f Hz, "
			"playback rate %.3f)%s, motion %s%s",
			filmHz,
			timing.sourceRateNumerator,
			timing.sourceRateDenominator,
			FileFrameClock::SourceRateHz(timing),
			timing.sourceRateHz,
			timing.playbackRate,
			filmHz > 0.0 ? "" : " (rate unknown: the signal's nominal rate)",
			motionOff ? "off" : "allowed",
			timing.paused ? " (paused: shown and held)" : "");
	}

	// A discontinuity breaks active-picture timeline, smooth motion and vector validity.
	if (timing.discontinuity)
		videoFrame.SetSourceDiscontinuity(true);

	const int64_t arrivalQpc = FileFrameClock::ArrivalQpc(timing, callbackQpc);
	const bool queueTimingFixes = m_queueTimingFixes.load(std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> guard(m_queueMutex);
		if (m_stopRequested || enqueueGeneration != m_queueGeneration)
			return;

		const size_t queueLimit = m_useFrameQueue ? m_frameQueueMaxSize : 1;
		uint64_t resyncOverflowSeq = 0;
		bool droppedBeforeNew = false;
		const char* droppedBeforeNewCause = nullptr;
		while (m_frameQueue.size() >= queueLimit)
		{
			const auto dropCandidate = std::find_if(
				m_frameQueue.begin(),
				m_frameQueue.end(),
				[](const QueuedFrame& queuedFrame)
				{
					return !queuedFrame.cadenceRepeat;
				});
			if (dropCandidate == m_frameQueue.end())
			{
				DebugLog::Log(
					"Alpha queue pressure: generation=%llu depth=%zu capacity=%zu "
					"pending_repeat_action_id=%llu; dropping incoming frame to preserve "
					"authorized repeat",
					static_cast<unsigned long long>(m_queueGeneration),
					m_frameQueue.size(),
					queueLimit,
					static_cast<unsigned long long>(m_frameQueue.front().cadenceActionId));
				m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
				if (m_motionHistoryFixes.load(std::memory_order_relaxed))
					++m_repeatPreservingDrops;
				return;
			}

			const uint64_t droppedSeq = dropCandidate->sourceSequence;
			const auto dropMetaIt = m_queueFlight.frameMeta.find(droppedSeq);
			const bool droppedHadGap =
				dropMetaIt != m_queueFlight.frameMeta.end() && dropMetaIt->second.gapBefore;
			const bool droppedWasUndequeued =
				dropMetaIt != m_queueFlight.frameMeta.end() && !dropMetaIt->second.dequeuedOnce;
			const char* const droppedGapCause =
				droppedHadGap ? dropMetaIt->second.gapCause : nullptr;
			const auto nextIt = std::next(dropCandidate);
			if (nextIt != m_frameQueue.end())
			{
				resyncOverflowSeq = nextIt->sourceSequence;
				VpvQueuedFrameMeta& nextMeta = m_queueFlight.frameMeta[nextIt->sourceSequence];
				if (!nextMeta.gapBefore)
				{
					nextMeta.gapBefore = true;
					nextMeta.gapFrames = 0;
					nextMeta.gapCause =
						(queueTimingFixes && droppedHadGap && droppedGapCause)
							? droppedGapCause
							: "queue overflow drop";
				}
			}
			else
			{
				droppedBeforeNew = true;
				if (queueTimingFixes && droppedHadGap && droppedGapCause &&
					!droppedBeforeNewCause)
				{
					droppedBeforeNewCause = droppedGapCause;
				}
			}
			// Re-lookup after frameMeta[nextIt->sourceSequence] above in case insertion rehashed the map.
			const auto dropMetaEraseIt = m_queueFlight.frameMeta.find(droppedSeq);
			if (dropMetaEraseIt != m_queueFlight.frameMeta.end())
			{
				bool sameSeqRemaining = false;
				for (auto qIt = m_frameQueue.begin(); qIt != m_frameQueue.end(); ++qIt)
				{
					if (qIt != dropCandidate && qIt->sourceSequence == droppedSeq)
					{
						sameSeqRemaining = true;
						break;
					}
				}
				if (!sameSeqRemaining)
				{
					if (droppedWasUndequeued)
						m_queueFlight.RecordPendingDropLocked(droppedSeq);
					m_queueFlight.frameMeta.erase(dropMetaEraseIt);
				}
			}

			const uint64_t capacityDrops =
				bill.m_queueCapacityDrops.fetch_add(1, std::memory_order_relaxed) + 1;
			m_lastObservedCapacityDrops = capacityDrops;
			const uint64_t droppedTotal =
				m_droppedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
			if (bill.m_overflowLoggedGeneration != m_queueGeneration)
			{
				DebugLog::Log(
					"Alpha queue hard overflow: generation=%llu depth=%zu capacity=%zu "
					"source=%llu source_frame=%llu capacity_drops=%llu renderer_dropped=%llu; "
					"dropping oldest source frame",
					static_cast<unsigned long long>(m_queueGeneration),
					m_frameQueue.size(),
					queueLimit,
					static_cast<unsigned long long>(dropCandidate->sourceSequence),
					static_cast<unsigned long long>(dropCandidate->frame.GetCounter()),
					static_cast<unsigned long long>(capacityDrops),
					static_cast<unsigned long long>(droppedTotal));
				bill.m_overflowLoggedGeneration = m_queueGeneration;
			}
			bill.m_activePictureTimeline.MarkDiscarded(
				dropCandidate->activePictureIdentity,
				dropCandidate->frame.GetCounter(),
				ActivePictureDiscardReason::QueueCapacityOverflow);
			dropCandidate->frame.SourceBufferRelease();
			m_frameQueue.erase(dropCandidate);
			bill.ObservePreviewEligibilityLocked("overflow-eviction");
		}

		const bool repeatDropGap = m_repeatPreservingDrops > 0;
		if (repeatDropGap)
			m_repeatPreservingDrops = 0;

		videoFrame.SourceBufferAddRef();
		uint64_t insertedMetaSequence = 0;
		bool pushed = false;
		try
		{
			const uint64_t sourceSequence =
				bill.m_sourceSequence.fetch_add(1, std::memory_order_relaxed) + 1;
			ActivePictureFrameIdentity activePictureIdentity;
			activePictureIdentity.transportGeneration = enqueueGeneration;
			activePictureIdentity.acceptedSequence = sourceSequence;
			activePictureIdentity.sourceFrameNumber = videoFrame.GetCounter();
			activePictureIdentity.captureTimestamp =
				static_cast<uint64_t>(videoFrame.GetTimingTimestamp());
			activePictureIdentity.sourceFormatGeneration =
				AlphaSourceFormatKey(*frameState);
			activePictureIdentity.viewportGeneration =
				bill.m_viewportRequestSerial.load(std::memory_order_acquire);
			activePictureIdentity.rendererGeneration = enqueueGeneration;
			if (videoFrame.IsSourceDiscontinuity())
				bill.m_activePictureTimeline.BreakContinuity(videoFrame.GetCounter());
			if (!bill.m_activePictureTimeline.TrackAcceptedFrame(activePictureIdentity))
			{
				m_queueFlight.RecordPendingDropLocked(sourceSequence);
				videoFrame.SourceBufferRelease();
				m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
				DebugLog::Log(
					"Alpha active-picture identity rejected: generation=%llu source=%llu counter=%llu",
					static_cast<unsigned long long>(enqueueGeneration),
					static_cast<unsigned long long>(sourceSequence),
					static_cast<unsigned long long>(videoFrame.GetCounter()));
				return;
			}

			QueuedFrame queuedFrame;
			queuedFrame.frame = videoFrame;
			queuedFrame.state = frameState;
			queuedFrame.generation = enqueueGeneration;
			queuedFrame.sourceSequence = sourceSequence;
			queuedFrame.activePictureIdentity = activePictureIdentity;
			queuedFrame.callbackQpc = callbackQpc;
			queuedFrame.enqueueQpc = PerformanceCounterNow();

			NativeRgbEarlyUploadJob uploadJob;
			if (!queuedFrame.converted && impl && !impl->pipelineSlots.OriginalPathway() &&
				queuedFrame.state && !queuedFrame.state->dolbyVisionTunnel &&
				queuedFrame.frame.GetData() &&
				IsNativeRgbUpload(queuedFrame.state->videoFrameEncoding, bill.m_videoConversionOverride, queuedFrame.state->dolbyVisionTunnel) &&
				GpuRgbUnpack::Supports(queuedFrame.state->videoFrameEncoding) &&
				impl->rgbGpuWanted.load(std::memory_order_acquire) &&
				!impl->rgbGpuFailed.load(std::memory_order_acquire))
			{
				auto raw = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
				auto capture = std::make_shared<Vpv::Capture::PayloadExtension>();
				std::shared_ptr<std::atomic<int>> heldCounter = impl->rawBuffersHeld;
				std::unique_ptr<VideoFrame> frameCopy(new VideoFrame(queuedFrame.frame));
				queuedFrame.frame.SourceBufferAddRef();
				const int held = ++*heldCounter;
				int peak = impl->rawBuffersPeak.load(std::memory_order_relaxed);
				while (held > peak && !impl->rawBuffersPeak.compare_exchange_weak(peak, held))
				{
				}
				capture->rawFrame = std::shared_ptr<VideoFrame>(
					frameCopy.release(),
					[heldCounter](VideoFrame* f)
					{
						f->SourceBufferRelease();
						delete f;
						--*heldCounter;
					});
				capture->rawRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*queuedFrame.state));
				capture->rawBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*queuedFrame.state));
				capture->rawEncoding = queuedFrame.state->videoFrameEncoding;
				capture->captureEncoding = queuedFrame.state->videoFrameEncoding;
				raw->contract = GpuRgbUnpack::Contract(queuedFrame.state->videoFrameEncoding);
				const int rangeOverride =
					impl->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
				const bool defaultFullRange =
					(timing.fileNominalRange == FileFrameTiming::kNominalRangeFull) ? true :
					(timing.fileNominalRange == FileFrameTiming::kNominalRangeLimited) ? false :
					(raw->contract.sampleRange == VideoFrameSampleRange::FULL);
				capture->rawFullRange = Vpv::Capture::ResolveRawFullRange(defaultFullRange, rangeOverride);
				capture->rawBt2020 = queuedFrame.state->colorspace == ColorSpace::BT_2020;
				capture->rawBt601 = (queuedFrame.state->colorspace == ColorSpace::REC_601_525 ||
					queuedFrame.state->colorspace == ColorSpace::REC_601_576 ||
					queuedFrame.state->colorspace == ColorSpace::REC_601_625);
				if (impl->EarlyActive() && impl->earlyUpload && impl->earlyUpload->IsOpen() &&
					queuedFrame.state->displayMode)
				{
					capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
					capture->earlyHeight = static_cast<int>(queuedFrame.state->displayMode->FrameHeight());
					uploadJob.impl = implHold;
					uploadJob.handoff = capture->earlyHandoff;
					uploadJob.frame = capture->rawFrame;
					uploadJob.rowBytes = capture->rawRowBytes;
					uploadJob.height = capture->earlyHeight;
				}
				raw->extension = std::move(capture);
				queuedFrame.converted = std::move(raw);
			}
			else if (!queuedFrame.converted && impl && !impl->pipelineSlots.OriginalPathway() &&
				queuedFrame.state && !queuedFrame.state->dolbyVisionTunnel &&
				queuedFrame.state->displayMode && queuedFrame.frame.GetData() &&
				IsNativePlanarUpload(queuedFrame.state->videoFrameEncoding, bill.m_videoConversionOverride, queuedFrame.state->dolbyVisionTunnel) &&
				impl->EarlyActive() && impl->earlyUpload && impl->earlyUpload->IsOpen())
			{
				const int frameH = static_cast<int>(queuedFrame.state->displayMode->FrameHeight());
				const size_t rowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*queuedFrame.state));
				const size_t frameBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*queuedFrame.state));
				const int uploadRows = Vpv::Capture::EarlyUploadRowsBounded(
					queuedFrame.state->videoFrameEncoding, frameH, rowBytes, frameBytes);
				if (frameH > 0 && rowBytes > 0 && (rowBytes % 4u) == 0u && uploadRows > 0 &&
					frameBytes >= rowBytes * static_cast<size_t>(uploadRows))
				{
					auto raw = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
					auto capture = std::make_shared<Vpv::Capture::PayloadExtension>();
					std::shared_ptr<std::atomic<int>> heldCounter = impl->rawBuffersHeld;
					std::unique_ptr<VideoFrame> frameCopy(new VideoFrame(queuedFrame.frame));
					queuedFrame.frame.SourceBufferAddRef();
					const int held = ++*heldCounter;
					int peak = impl->rawBuffersPeak.load(std::memory_order_relaxed);
					while (held > peak && !impl->rawBuffersPeak.compare_exchange_weak(peak, held))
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
						impl->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
					bool resolvedFullRange = false;
					if (!Vpv::Capture::ApplyNativePlanarEarlyContract(
						queuedFrame.state->videoFrameEncoding,
						timing.fileNominalRange,
						rangeOverride,
						VideoFrameSampleRange::FULL,
						VideoFrameSampleRange::LIMITED,
						resolvedFullRange,
						raw->contract))
					{
						DebugLog::Log(
							"NativePlanarEarly (file): rejected unsupported encoding %d (skipping early-upload shell)",
							static_cast<int>(queuedFrame.state->videoFrameEncoding));
					}
					else
					{
						capture->nativePlanarEarly = true;
						capture->rawRowBytes = rowBytes;
						capture->rawBytes = frameBytes;
						capture->rawEncoding = queuedFrame.state->videoFrameEncoding;
						capture->captureEncoding = queuedFrame.state->videoFrameEncoding;
						capture->rawFullRange = resolvedFullRange;
						raw->completedQpc = queuedFrame.enqueueQpc;
						capture->rawBt2020 = queuedFrame.state->colorspace == ColorSpace::BT_2020;
						capture->rawBt601 = (queuedFrame.state->colorspace == ColorSpace::REC_601_525 ||
							queuedFrame.state->colorspace == ColorSpace::REC_601_576 ||
							queuedFrame.state->colorspace == ColorSpace::REC_601_625);
						capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
						capture->earlyHeight = frameH;
						capture->earlyUploadRows = uploadRows;
						uploadJob.impl = implHold;
						uploadJob.handoff = capture->earlyHandoff;
						uploadJob.frame = std::move(heldFrame);
						uploadJob.rowBytes = rowBytes;
						uploadJob.height = uploadRows;
						raw->extension = std::move(capture);
						queuedFrame.converted = std::move(raw);
					}
				}
			}

			VpvQueuedFrameMeta meta;
			meta.callbackQpc = callbackQpc;
			meta.arrivalQpc = arrivalQpc;
			meta.arrivalIsFrameStart = false;
			meta.gapBefore = timing.discontinuity || droppedBeforeNew || repeatDropGap;
			if (timing.discontinuity)
				meta.gapCause = "file discontinuity (seek, step or rate change)";
			else if (droppedBeforeNew)
				meta.gapCause = droppedBeforeNewCause ? droppedBeforeNewCause : "queue overflow drop";
			else if (repeatDropGap)
				meta.gapCause = "repeat-preserving queue drop";
			meta.gapFrames = 0;
			meta.filmHz = filmHz;
			meta.filmUpdate = false;
			meta.fileFrame = true;
			meta.filePresentationQpc = timing.presentationQpc;
			meta.filePaused = timing.paused;
			meta.fileMotionOff = motionOff;
			meta.fileDiscontinuity = timing.discontinuity;
			meta.hasHdr10Plus = sampleHasHdr10Plus;
			meta.hdr10Plus = sampleHdr10Plus;
			meta.fileNominalRange = timing.fileNominalRange;
			meta.stateTransitionBefore = m_queueFlight.pendingDequeuedStateTransition.exchange(false, std::memory_order_acq_rel);

			// Insert metadata before push_back; track `pushed` so any subsequent throw pops the
			// dangling queue entry before SourceBufferRelease() runs in catch.
			m_queueFlight.frameMeta[sourceSequence] = meta;
			insertedMetaSequence = sourceSequence;
			m_frameQueue.push_back(std::move(queuedFrame));
			pushed = true;
			if (uploadJob.handoff)
				EnqueueNativeRgbEarlyUpload(std::move(uploadJob));

			if (impl)
			{
				const QueuedFrame& queued = m_frameQueue.back();
				RendererExtension::IngressContext ic;
				ic.host = impl;
				ic.seq = static_cast<int64_t>(queued.sourceSequence);
				ic.queueGeneration = static_cast<int64_t>(queued.generation);
				ic.stateKey = reinterpret_cast<uintptr_t>(queued.state.p);
				ic.formatKey = queued.activePictureIdentity.sourceFormatGeneration;
				ic.frameCounter = static_cast<int64_t>(queued.frame.GetCounter());
				ic.timestamp = static_cast<int64_t>(queued.frame.GetTimingTimestamp());
				ic.ticksPerSecond = m_timingClock
					? static_cast<int64_t>(m_timingClock->TimingClockTicksPerSecond())
					: 0;
				ic.gapBefore = meta.gapBefore;
				ic.gapFrames = meta.gapFrames;
				ic.gapCause = meta.gapCause;
				ic.discontinuity =
					queued.frame.IsSourceDiscontinuity() || timing.discontinuity;
				ic.fromFile = true;
				ic.measuredRateHz = 0.0;
				ic.overflowSuccessor = static_cast<int64_t>(resyncOverflowSeq);
				RendererExtension::Ingress(ic);
				SubmitBypassedIngressFrameAnalysis(impl, queued, meta, bill.m_videoConversionOverride);
			}

			bill.ObservePreviewEligibilityLocked("enqueue");
		}
		catch (const std::exception& e)
		{
			if (pushed && !m_frameQueue.empty())
				m_frameQueue.pop_back();
			if (insertedMetaSequence != 0)
			{
				m_queueFlight.frameMeta.erase(insertedMetaSequence);
				try { m_queueFlight.RecordPendingDropLocked(insertedMetaSequence); } catch (...) {}
			}
			videoFrame.SourceBufferRelease();
			m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
			DebugLog::Log("libplacebo file frame enqueue failed: %s", e.what());
			return;
		}
	}
	m_queueChanged.notify_all();
}

bool VpvHostAccess::RendererState::FileFrameSlotFreeLocked() const
{
	if (m_stopRequested ||
		m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
	{
		return false;
	}
	const size_t queueLimit = m_useFrameQueue ? m_frameQueueMaxSize : 1;
	return m_frameQueue.size() < queueLimit;
}

bool VpvHostAccess::RendererState::WaitForFileFrameSlot(uint32_t timeoutMs)
{
	// The gate sleeps on its own mutex; the queue mutex is taken only to read the depth,
	// so the render thread is never blocked by a waiter.
	return m_fileSlotGate.Wait(timeoutMs, [this]()
	{
		std::lock_guard<std::mutex> guard(m_queueMutex);
		return FileFrameSlotFreeLocked();
	});
}

void VpvHostAccess::RendererState::CancelFileFrameWait()
{
	m_fileSlotGate.Cancel();
}

int64_t VpvHostAccess::RendererState::FileHeadTicksUntilDueLocked() const
{
	if (m_frameQueue.empty())
		return 0;
	const QueuedFrame& head = m_frameQueue.front();
	const auto metaIt = m_queueFlight.frameMeta.find(head.sourceSequence);
	if (metaIt == m_queueFlight.frameMeta.end() || !metaIt->second.fileFrame)
		return 0;
	const VpvQueuedFrameMeta& meta = metaIt->second;
	LARGE_INTEGER frequency{};
	if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
		return 0;
	// The measured lead from submission to the display's target refresh: the frame is
	// submitted that much before it is due on screen.
	int64_t leadQpc = 0;
	// F98: keep the existing 1000.0 ms sanity bound unchanged until Bill's timing hook in
	// BILL-FILE-REQUESTS-BATCH6.md lands at the Move (1.5-refresh filtering is not active yet).
	if (m_presentationTargetTimingKnown.load(std::memory_order_acquire))
	{
		const double leadMs = m_presentationTargetLeadMs.load(std::memory_order_relaxed);
		const double maxHealthyLeadMs = 1000.0;
		if (std::isfinite(leadMs) && leadMs > 0.0 && leadMs < maxHealthyLeadMs)
		{
			leadQpc = static_cast<int64_t>(
				leadMs * static_cast<double>(frequency.QuadPart) / 1000.0);
		}
	}
	return FileFrameClock::TicksUntilDue(
		PerformanceCounterNow(),
		meta.filePresentationQpc,
		leadQpc,
		meta.filePaused);
}
