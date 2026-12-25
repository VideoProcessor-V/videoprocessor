// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-6 (doc 59 section 5.1 item q, R19): the VP-V queue target, defined on
// VpvHostAccess::RendererState (included once by LvrHostAccess.inl).
// Any thread holding m_queueMutex.
#pragma once

size_t VpvHostAccess::RendererState::QueueTargetVp() const
{
	if (!m_useFrameQueue)
	{
		// F179: clear cached targets when the frame queue is disabled so stale values cannot linger.
		if (const std::shared_ptr<ImplState> implHold = FindImplShared())
		{
			implHold->renderAheadPresenter.preCreditQueueTarget.store(0, std::memory_order_release);
			implHold->renderAheadPresenter.activeQueueTarget.store(0, std::memory_order_release);
		}
		return 1;
	}
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if (impl && impl->pipelineSlots.OriginalPathway())
	{
		return AlphaQueuePolicy::ClampDesiredDepthToCapacity(
			m_frameQueueDesiredDepth, m_frameQueueMaxSize);
	}

	// VP-V delay budget (ADR-0020): with a budget the queue target is the hold's whole
	// frames at this rate (time-based already, so no film-lock scaling); else frame-count.
	QueueTimingPolicy::TargetContext context;
	context.useFrameQueue = m_useFrameQueue;
	context.configuredDepth = m_frameQueueDesiredDepth;
	context.capacity = m_frameQueueMaxSize;
	context.hold = CurrentQueueHold();
	// Host-side cadence scaling (hunt 2 06-interp M3); evaluated only when hold is inactive.
	const size_t clampedConfigured = AlphaQueuePolicy::ClampDesiredDepthToCapacity(
		m_frameQueueDesiredDepth, m_frameQueueMaxSize);
	context.cadenceScaledDepth =
		context.hold.active ? 0 : LockedFilmQueueTarget(clampedConfigured);
	// render_ahead_queue_credit and look-ahead floor (AlphaQueuePolicy::CombineQueueTarget).
	// F179: compute and publish uncredited target before applying renderAheadCreditFrames so credit never oscillates 4->3->4.
	context.lookaheadFloor = m_queueTargetFloor.load(std::memory_order_acquire);
	context.renderAheadCreditFrames = 0;
	const size_t preCreditTarget = QueuePolicy().QueueTarget(context);
	context.renderAheadCreditFrames = impl
		? impl->renderAheadPresenter.creditFrames.load(std::memory_order_acquire)
		: 0;
	const size_t activeTarget = QueuePolicy().QueueTarget(context);
	// Publish analysis floor, capacity, and pre-credit/active targets to RenderAhead::Presenter.
	if (impl)
	{
		impl->renderAheadPresenter.analysisFloor.store(
			VpQueueRules::AnalysisFloorFrames(context.lookaheadFloor, 0),
			std::memory_order_release);
		impl->renderAheadPresenter.queueCapacity.store(
			m_frameQueueMaxSize, std::memory_order_release);
		impl->renderAheadPresenter.preCreditQueueTarget.store(
			preCreditTarget, std::memory_order_release);
		impl->renderAheadPresenter.activeQueueTarget.store(
			activeTarget, std::memory_order_release);
	}
	return activeTarget;
}

// Hunt 2 (cadence_class_fixes, 06-interp M3: pulldown D2 wired). While a pulldown lock
// holds, scale target_frames by unique / cycle so latency does not step across lock changes;
// never below look-ahead users' minimum (kLockedQueuePairFrames, motion ahead, active picture).
size_t VpvHostAccess::RendererState::LockedFilmQueueTarget(size_t desired) const
{
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if (impl && impl->pipelineSlots.OriginalPathway())
		return desired;
	if (!m_cadenceClassFixes.load(std::memory_order_relaxed))
		return desired;
	const int cadence = m_pulldownCadence.load(std::memory_order_relaxed);
	if (cadence == 0)
		return desired;
	size_t minimum = Pulldown::kLockedQueuePairFrames;
	if (impl)
	{
		const int motionDepth =
			impl->vectorEngine.motionAheadDepth.load(std::memory_order_acquire);
		if (motionDepth > 0)
			minimum = (std::max)(minimum, MotionAhead::QueueFramesFor(motionDepth));
	}
	// Explicit look-ahead floor only; automatic look-ahead follows the scaled queue.
	minimum = (std::max)(
		minimum,
		QueueLookahead::LockedFilmLookaheadFloor(
			m_activePictureLookaheadFrames.load(std::memory_order_acquire),
			m_activePictureLookaheadAutomatic.load(std::memory_order_acquire)));
	return Pulldown::LockedQueueTarget(
		desired,
		Pulldown::FilmToSignalRatio(cadence >> 16, cadence & 0xffff),
		minimum);
}

void VpvHostAccess::RendererState::QueueTargetThunk(
	const void* self,
	RendererExtension::QueueTargetContext& qc)
{
	const auto* const renderer = static_cast<const VpvHostAccess::RendererState*>(self);
	const std::shared_ptr<ImplState> implHold = renderer->FindImplShared();
	ImplState* const impl = implHold.get();
	if (impl)
		Vpv::Ingress::BindImplHost(&renderer->bill, impl);
	uint32_t fixBits = 0;
	const bool implOriginal = impl && impl->pipelineSlots.OriginalPathway();
	const bool hubOriginal = impl &&
		Vpv::Hub::ExtensionHub::Instance().FixSwitchBits(impl, fixBits) &&
		FixSwitchesFromBits(fixBits).originalPathway;
	if (implOriginal || hubOriginal)
	{
		Vpv::Ingress::NoteOriginalPathway(&renderer->bill, true);
		qc.target = qc.billTarget;
		return;
	}
	qc.target = renderer->QueueTargetVp();
}
