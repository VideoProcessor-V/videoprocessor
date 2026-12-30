// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-6a (doc 59 section 5.1 item m): the VP-V delay budget's queue hold (ADR-0020),
// defined on VpvHostAccess::RendererState (included once by LvrHostAccess.inl).
// Threads: SetQueueDelayBudget from GUI (vpv.presentation_ctl.v1), UpdateQueueDelayHold from
// render loop, CurrentQueueHold under m_queueHoldMutex from any thread,
// HoldTicksUntilDueLocked / WaitForDequeueLocked from render loop holding m_queueMutex.
#pragma once

void VpvHostAccess::RendererState::SetQueueDelayBudget(int totalMs)
{
	// A5 / F100: signed tri-state (-1 = not set / mode default, 0 = explicit off, > 0 = ms).
	int clamped = 0;
	bool configured = false;
	VpQueueTiming::DecodeQueueDelayBudgetSetting(totalMs, clamped, configured);
	const bool wasConfigured = m_queueDelayBudgetConfigured.exchange(configured, std::memory_order_acq_rel);
	const int previous = m_queueDelayBudgetMs.exchange(clamped, std::memory_order_acq_rel);
	if (wasConfigured != configured || previous != clamped)
	{
		// VPV-FALLBACK info-only: user delay-budget setting change log (-1 = unset/default, 0 = frame-count mode), not a runtime fallback
		if (!configured)
			DebugLog::Log("Delay budget: unset (mode default)");
		else
			DebugLog::Log("Delay budget: %d ms total (0 = frame-count queue)", clamped);
	}
	m_queueChanged.notify_all();
}

VpvHostAccess::RendererState::QueueHold
VpvHostAccess::RendererState::CurrentQueueHold() const
{
	std::lock_guard<std::mutex> guard(m_queueHoldMutex);
	return m_queueHold;
}

const QueueTimingPolicy::IQueueTimingPolicy&
VpvHostAccess::RendererState::QueuePolicy() const
{
	// Either/or (owner 2026-10-25): the Original pathway and input.queue_timing switched off
	// run Bill's queue policy; otherwise VP's fixed total delay.
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	const bool original = impl && impl->pipelineSlots.OriginalPathway();
	const bool slotOff = impl && !impl->pipelineSlots.Runs(PipelineSlots::Id::InputQueueTiming);
	if (VpQueueTiming::Select(slotOff, original, true) == VpQueueTiming::Selection::Upstream)
		return m_upstreamQueuePolicy;
	const bool lowLatency = impl && impl->EffectiveLowLatency();
	const VpSkeleton::Admission::LatencyMode latencyMode = impl
		? impl->EffectiveLatencyMode()
		: VpSkeleton::Admission::LatencyMode::Standard;
	const bool latencyModeActive = impl != nullptr && !original;
	const double cadenceLeadMs = (!original && m_pulldownFixes.load(std::memory_order_relaxed))
		? m_pulldownCadenceLatenessMaxMs.load(std::memory_order_relaxed)
		: 0.0;
	const_cast<VpQueueTiming::VpFixedBudgetPolicy&>(m_vpQueuePolicy).SetOptions({
		original,
		m_queueTimingFixes.load(std::memory_order_relaxed),
		lowLatency,
		cadenceLeadMs,
		latencyMode,
		latencyModeActive });
	return m_vpQueuePolicy;
}

void VpvHostAccess::RendererState::UpdateQueueDelayHold(
	double sourceRateHz,
	double signalRateHz)
{
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	const bool original = impl && impl->pipelineSlots.OriginalPathway();
	const int budgetMs = m_queueDelayBudgetMs.load(std::memory_order_acquire);
	const bool budgetConfigured = m_queueDelayBudgetConfigured.load(std::memory_order_acquire);
	const int effectiveBudgetMs = (impl && !original)
		? VpQueueTiming::EffectiveBudgetMsForMode(impl->EffectiveLatencyMode(), budgetMs, false, budgetConfigured)
		: 0;
	const bool lowLatency = impl && impl->EffectiveLowLatency();
	QueueTimingPolicy::HoldContext context;
	context.budgetMs = (impl && !original) ? budgetMs : 0;
	context.hasExplicitBudget = (impl && !original) && budgetConfigured;
	context.sourceRateHz = sourceRateHz;
	context.signalRateHz = signalRateHz;
	context.lowLatency = lowLatency;
	context.maxQueueDepth = (impl && !original) ? impl->EffectiveTdLookaheadFrames() : DelayBudget::kDesignDepth;
	if (impl)
	{
		context.displayHz = impl->TimelineDisplayHz();
		context.renderAheadActive = impl->RenderAheadActive();
		if (context.renderAheadActive && context.displayHz > 0.0 && sourceRateHz > 0.0)
		{
			context.renderAheadLeadSeconds =
				RenderAhead::PlannedLead(1.0 / sourceRateHz, 1.0 / context.displayHz);
		}
		context.renderAheadCreditFrames =
			impl->renderAheadPresenter.creditFrames.load(std::memory_order_acquire);
		// Owner decision 2: swapchain frames of whichever owner presents, never a fixed 2.
		context.presentationFrames =
			impl->delaySwapchainFrames.load(std::memory_order_acquire);
	}
	bool useFrameQueue = false;
	size_t configuredDesiredDepth = 0;
	{
		std::lock_guard<std::mutex> guard(m_queueMutex);
		useFrameQueue = m_useFrameQueue;
		configuredDesiredDepth = m_frameQueueDesiredDepth;
		context.queueCapacity = useFrameQueue ? m_frameQueueMaxSize : 1;
	}
	const QueueTimingPolicy::HoldPlan plan = QueuePolicy().PlanHold(context);
	const std::string& budgetNote = plan.note;
	QueueHold next = plan;
	bool wasActive = false;
	{
		std::lock_guard<std::mutex> guard(m_queueHoldMutex);
		wasActive = m_queueHold.active;
		m_queueHold = next;
	}
	if (impl)
	{
		const size_t clampedConfigured = AlphaQueuePolicy::ClampDesiredDepthToCapacity(
			configuredDesiredDepth, context.queueCapacity);
		QueueTimingPolicy::TargetContext targetCtx;
		targetCtx.useFrameQueue = useFrameQueue;
		targetCtx.configuredDepth = configuredDesiredDepth;
		targetCtx.capacity = context.queueCapacity;
		targetCtx.cadenceScaledDepth = LockedFilmQueueTarget(clampedConfigured);
		targetCtx.hold = next;
		targetCtx.lookaheadFloor = m_queueTargetFloor.load(std::memory_order_acquire);
		// F179: compute and publish uncredited target before applying renderAheadCreditFrames so credit never oscillates 4->3->4.
		targetCtx.renderAheadCreditFrames = 0;
		const size_t preCreditTarget = QueuePolicy().QueueTarget(targetCtx);
		impl->renderAheadPresenter.preCreditQueueTarget.store(
			preCreditTarget, std::memory_order_release);
		targetCtx.renderAheadCreditFrames = context.renderAheadCreditFrames;
		const size_t activeTarget = QueuePolicy().QueueTarget(targetCtx);
		impl->renderAheadPresenter.activeQueueTarget.store(
			activeTarget, std::memory_order_release);
		// Owner 2026-12-25 (F34 point 5) + BH1-7 + L1: follow the active delay budget target directly
		// (capped to queueCapacity), including reverting back to baseline depth when hold turns off.
		if (next.active && activeTarget > 0)
		{
			const size_t wantEarly = (std::min)(
				context.queueCapacity > 0 ? context.queueCapacity : (activeTarget + 1),
				activeTarget + 1);
			impl->earlyUploadQueueTarget.store(wantEarly, std::memory_order_release);
		}
		else if (!next.active)
		{
			const size_t baseDepth = activeTarget > 0 ? (activeTarget + 1) : (AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH + 1);
			const size_t wantEarly = context.queueCapacity > 0
				? (std::min)(context.queueCapacity, baseDepth)
				: baseDepth;
			impl->earlyUploadQueueTarget.store(wantEarly, std::memory_order_release);
		}
		if (budgetNote.empty())
			impl->ReleaseFallback("delay budget");
		else
			impl->EngageFallback("delay budget", budgetNote);
		// WP-23 + W23-DV-L2: size store ring from actual reachable queue/lookahead depth.
		const size_t lookaheadFloor = m_queueTargetFloor.load(std::memory_order_acquire);
		const size_t fallbackDepth = (std::min)(
			context.queueCapacity,
			(std::max)(
				configuredDesiredDepth,
				(std::max)(lookaheadFloor, AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH)));
		const int analysisQueue = next.active
			? (std::max)(plan.queueFrames, static_cast<int>(plan.targetFrames))
			: static_cast<int>(fallbackDepth);
		const int analysisLookahead =
			(std::max)(analysisQueue, static_cast<int>(lookaheadFloor));
		if (!original)
			impl->frameAnalysis.SetRingDepth(analysisQueue, analysisLookahead);
		// Frame fallback ladder: below design depth, look-ahead degrades visibly, not silently.
		if (next.active && plan.degraded)
		{
			const int targetDepth = context.maxQueueDepth > 0 ? context.maxQueueDepth : DelayBudget::kDesignDepth;
			impl->EngageFallback(
				"look-ahead",
				std::to_string(plan.queueFrames) + " of " +
				std::to_string(targetDepth) +
				" queued frames (delay budget " + std::to_string(effectiveBudgetMs) + " ms)");
		}
		else
		{
			impl->ReleaseFallback("look-ahead");
		}
	}
	std::string state;
	if (next.active)
	{
		char text[192] = {};
		sprintf_s(
			text,
			"%d ms at %.3f Hz (signal %.3f Hz): %d look-ahead frames, hold %.1f ms = "
			"target %zu + %.2f frames, padding %.1f ms",
			effectiveBudgetMs,
			sourceRateHz,
			signalRateHz > 0.0 ? signalRateHz : sourceRateHz,
			plan.queueFrames,
			plan.holdMs,
			plan.targetFrames,
			plan.fraction,
			plan.paddingMs);
		state = text;
	}
	if (state != m_queueHoldLogged)
	{
		m_queueHoldLogged = state;
		if (next.active)
		{
			DebugLog::Log("Delay budget: %s", state.c_str());
		}
		else if (wasActive)
		{
			const char* const reason = (effectiveBudgetMs <= 0 || original)
				? "no budget"
				: (lowLatency ? "low latency" : "not feasible");
			DebugLog::Log("Delay budget: hold off (%s)", reason);
		}
	}
	if (next.active != wasActive)
		m_queueChanged.notify_all();
}

int64_t VpvHostAccess::RendererState::HoldTicksUntilDueLocked() const
{
	// Plain per-refresh path only (VP timeline steers by target + holdFraction).
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if (m_frameQueue.empty() || !impl || impl->pipelineSlots.OriginalPathway())
		return 0;
	QueueTimingPolicy::DueContext context;
	context.hold = CurrentQueueHold();
	const QueuedFrame& head = m_frameQueue.front();
	const auto metaIt = m_queueFlight.frameMeta.find(head.sourceSequence);
	const VpvQueuedFrameMeta* const meta =
		metaIt != m_queueFlight.frameMeta.end() ? &metaIt->second : nullptr;
	if (!context.hold.active)
	{
		// Wave B (T-A3): bounded low-latency pacing in Games / Competitive derived directly from
		// frame K's own source timestamp mapped onto the anchored QPC grid (never frame K-1's relative hold).
		const VpSkeleton::Admission::LatencyMode mode = impl->EffectiveLatencyMode();
		if (!VpQueueTiming::IsLowLatencyMode(mode) || impl->vpTimelineActive || (meta && meta->fileFrame))
			return 0;
		ImplState::LowLatencyPaceAnchor anchor;
		{
			std::lock_guard<std::mutex> guard(impl->llPaceMutex);
			anchor = impl->llPaceAnchor;
		}
		if (!anchor.valid || !(anchor.maxHoldBoundSec > 0.0) || !(anchor.ticksPerSec > 0.0))
			return 0;
		const int64_t arrivalQpc = (meta && meta->arrivalQpc != 0) ? meta->arrivalQpc : head.enqueueQpc;
		if (arrivalQpc == 0)
			return 0;
		LARGE_INTEGER frequency{};
		if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
			return 0;
		const double qpcFreq = static_cast<double>(frequency.QuadPart);
		const double arrivalSec = static_cast<double>(arrivalQpc) / qpcFreq;
		const int64_t headTicks = head.frame.GetTimingTimestamp();
		if (headTicks <= 0)
			return 0;
		const double headRawPts = static_cast<double>(headTicks) / anchor.ticksPerSec;
		const double headSourceQpcSec = anchor.hasPtsOffset ? (headRawPts + anchor.ptsToQpcOffsetSec) : arrivalSec;
		if (!std::isfinite(headSourceQpcSec))
			return 0;
		const double rawDueQpcSec = anchor.anchorVsyncQpcSec + (headSourceQpcSec - anchor.anchorSourceQpcSec);
		if (!std::isfinite(rawDueQpcSec) || rawDueQpcSec <= arrivalSec)
			return 0;
		const double boundedDueQpcSec = (std::min)(rawDueQpcSec, arrivalSec + anchor.maxHoldBoundSec);
		const int64_t dueQpc = static_cast<int64_t>(boundedDueQpcSec * qpcFreq);
		const int64_t nowQpc = PerformanceCounterNow();
		return dueQpc > nowQpc ? dueQpc - nowQpc : 0;
	}
	context.timelineActive = impl->vpTimelineActive;
	context.fileFrame = meta && meta->fileFrame;
	context.arrivalQpc = meta ? meta->arrivalQpc : 0;
	context.enqueueQpc = head.enqueueQpc;
	context.arrivalIsFrameStart = meta && meta->arrivalIsFrameStart;
	LARGE_INTEGER frequency{};
	context.qpcFrequency = QueryPerformanceFrequency(&frequency) ? frequency.QuadPart : 0;
	context.nowQpc = PerformanceCounterNow();
	return QueuePolicy().TicksUntilDue(context);
}

// A timed dequeue wait (file head due time or delay budget hold) re-checks at least this
// often, so a changed presentation lead or budget is followed promptly.
static constexpr int64_t kDueWaitRecheckMicros = 100000;

void VpvHostAccess::RendererState::WaitForDequeueLocked(
	std::unique_lock<std::mutex>& lock,
	bool wakeOnCalibrationPattern)
{
	const auto calibrationActive = [this, wakeOnCalibrationPattern]()
	{
		return wakeOnCalibrationPattern &&
			CalibrationLutHost::IsTakingOver(m_calibrationPatternActive);
	};
	const auto idleRepaintPending = [this, wakeOnCalibrationPattern, &calibrationActive]()
	{
		return wakeOnCalibrationPattern && !calibrationActive() &&
			m_idleRepaintBridge &&
			m_idleRepaintBridge->pending.load(std::memory_order_acquire);
	};
	uint64_t lastArrivalWalkedSeq = 0;
	size_t lastArrivalWalkedReady = 0;
	// F20 S4 + C-S4: shared arrival-walk helper usable both inside the hold wait (guarded by
	// motion + LED measured walk time) and outside it while blocked waiting for CanDequeueLocked().
	const auto tryRunArrivalWalk = [&](int64_t timeLeftMicros, bool requireMargin) -> bool
	{
		if (m_frameQueue.empty())
		{
			// BH1-5: clear high-water marks on queue drain/reset so new stream seqs walk immediately.
			lastArrivalWalkedSeq = 0;
			lastArrivalWalkedReady = 0;
			return false;
		}
		const std::shared_ptr<ImplState> implHold = FindImplShared();
		ImplState* const impl = implHold.get();
		if (!impl || impl->pipelineSlots.OriginalPathway())
			return false;
		const auto producer = std::atomic_load(&impl->vectorEngine.motionProducer);
		const bool motionRunning = producer && producer->Running();
		const size_t ledWantedFrames = impl->dynamicDrive.WantedLookaheadFrames();
		const bool ledWanted = ledWantedFrames > 0;
		if (!motionRunning && !ledWanted)
			return false;
		uint64_t newestSeq = 0;
		size_t convertedReadyCount = 0;
		for (const auto& qf : m_frameQueue)
		{
			if (qf.cadenceRepeat || !qf.state)
				continue;
			if (qf.sourceSequence > newestSeq)
				newestSeq = qf.sourceSequence;
			// Count converted payloads separately from raw GetData() so ConversionLoop completion
			// increments convertedReadyCount and immediately triggers an arrival walk.
			if (qf.converted != nullptr)
				++convertedReadyCount;
		}
		// BH1-5: queue reset/seek within one WaitForDequeueLocked lowers newestSeq below the
		// previous high-water mark; reset tracking so arrival walks are not suppressed.
		if (newestSeq < lastArrivalWalkedSeq)
		{
			lastArrivalWalkedSeq = 0;
			lastArrivalWalkedReady = 0;
		}
		VpQueueTiming::ArrivalWalkMarginInput walkIn;
		walkIn.timeLeftMicros = timeLeftMicros;
		walkIn.requireMargin = requireMargin;
		walkIn.motionRunning = motionRunning;
		const uint64_t curFrameGen = impl->publishedFrameGeneration.load(std::memory_order_acquire);
		VpQueueTiming::ArrivalWalkEwmaState motionSnap;
		VpQueueTiming::ArrivalWalkEwmaState ledSnap;
		if (motionRunning || ledWanted)
		{
			std::lock_guard<std::mutex> ewmaLock(impl->arrivalWalkEwmaMutex);
			motionSnap = impl->motionWalkEwma;
			ledSnap = impl->ledWalkEwma;
		}
		if (motionRunning)
		{
			const VpQueueTiming::ArrivalWalkEwmaEpoch motionEpoch =
				VpQueueTiming::MakeMotionWalkEpoch(curFrameGen, static_cast<uint64_t>(impl->EffectiveLatencyMode()));
			const bool valid = motionSnap.valid && motionSnap.epoch == motionEpoch;
			walkIn.motionWalkCount = valid ? 1u : 0u;
			walkIn.motionWalkTotalMs = valid ? motionSnap.ms : 0.0;
			walkIn.producerLastSubmitted = producer->LastSubmitted();
		}
		walkIn.ledWanted = ledWanted;
		if (ledWanted)
		{
			const VpQueueTiming::ArrivalWalkEwmaEpoch ledEpoch =
				VpQueueTiming::MakeLedWalkEpoch(curFrameGen, static_cast<uint64_t>(ledWantedFrames));
			const bool valid = ledSnap.valid && ledSnap.epoch == ledEpoch;
			walkIn.ledWalkCount = valid ? 1u : 0u;
			walkIn.ledWalkTotalMs = valid ? ledSnap.ms : 0.0;
		}
		walkIn.newestSeq = newestSeq;
		walkIn.convertedReadyCount = convertedReadyCount;
		walkIn.lastArrivalWalkedSeq = lastArrivalWalkedSeq;
		walkIn.lastArrivalWalkedReady = lastArrivalWalkedReady;
		const VpQueueTiming::ArrivalWalkDecision walkDecision =
			VpQueueTiming::EvaluateArrivalWalk(walkIn);
		if (!walkDecision.shouldWalk)
			return false;
		const uint64_t prevArrivalWalkedSeq = lastArrivalWalkedSeq;
		const size_t prevArrivalWalkedReady = lastArrivalWalkedReady;
		lastArrivalWalkedSeq = newestSeq;
		lastArrivalWalkedReady = convertedReadyCount;
		VpvHostAccess::CollectPreviewAheadForArrival(bill);
		if (!m_motionAheadFrames.empty() || !m_sourceAheadFrames.empty() ||
			!m_pendingBypassedAnalysis.items.empty() || ledWanted)
		{
			{
				struct RelockGuard
				{
					std::unique_lock<std::mutex>& lk;
					~RelockGuard() noexcept
					{
						if (!lk.owns_lock())
							lk.lock();
					}
				} relock{ lock };
				lock.unlock();
				VpvHostAccess::RunPreviewAheadWalks(bill);
			}
			return true;
		}
		ReleasePreviewAheadFrames();
		m_pendingBypassedAnalysis.Release();
		lastArrivalWalkedSeq = prevArrivalWalkedSeq;
		lastArrivalWalkedReady = prevArrivalWalkedReady;
		return false;
	};
	for (;;)
	{
		// C-S4: when blocked waiting for CanDequeueLocked() (outside the hold wait), run the
		// arrival walk as new frames/conversions arrive so predictions are never starved.
		if (!m_stopRequested && !calibrationActive() && !idleRepaintPending() &&
			!bill.CanDequeueLocked() && !m_frameQueue.empty())
		{
			if (tryRunArrivalWalk(0, false))
			{
				if (m_stopRequested || calibrationActive() || idleRepaintPending())
					return;
				continue;
			}
		}
		m_queueChanged.wait(lock, [this, &calibrationActive, &idleRepaintPending]()
		{
			return m_stopRequested || bill.CanDequeueLocked() || calibrationActive() || idleRepaintPending();
		});
		if (m_stopRequested || calibrationActive() || idleRepaintPending())
			return;
		const int64_t fileTicks = FileHeadTicksUntilDueLocked();
		const int64_t ticks = fileTicks > 0 ? fileTicks : HoldTicksUntilDueLocked();
		if (ticks <= 0)
			return;
		LARGE_INTEGER frequency{};
		QueryPerformanceFrequency(&frequency);
		const int64_t micros = frequency.QuadPart > 0
			? static_cast<int64_t>(
				static_cast<double>(ticks) * 1000000.0 /
				static_cast<double>(frequency.QuadPart))
			: 1000;
		// Owner 2026-12-25 (F34 point 4) + D-S7 + F20 S4: While waiting for the head frame's delay hold,
		// start motion/LED look-ahead work as soon as a newer frame arrives or finishes conversion — ONLY
		// when time remaining until due exceeds the measured motion + LED walk time.
		if (tryRunArrivalWalk(micros, true))
		{
			if (m_stopRequested || calibrationActive() || idleRepaintPending())
				return;
			// Re-check CanDequeueLocked() and recompute fresh ticks instead of sleeping on stale ticks.
			continue;
		}
		const int64_t waitMicros =
			(std::max)(int64_t{ 1 }, (std::min)(micros, kDueWaitRecheckMicros));
		m_queueChanged.wait_for(lock, std::chrono::microseconds(waitMicros));
	}
}

// GRANT-CONVERSION-WINDOW (AUDIT-3-8-C-PROD1.md:75): called under r.m_queueMutex from
// LibplaceboVideoRenderer::HasConversionWorkLocked and ConversionLoop. Never throws.
size_t VpvHostAccess::ConversionWindowTarget( // VPV-GATED
	const LibplaceboVideoRenderer& r,
	size_t billTarget) noexcept
{
	try
	{
		const RendererState* const rs = VpvHostStore::FindRenderer(&r);
		if (!rs || OriginalPathwayOf(r))
			return billTarget;
		const RendererState::QueueHold hold = rs->CurrentQueueHold();
		return VpQueueTiming::ConversionWindowTargetFor(
			false,
			hold.active,
			billTarget,
			r.m_frameQueue.size());
	}
	catch (...)
	{
		return billTarget;
	}
}
