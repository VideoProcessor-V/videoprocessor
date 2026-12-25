// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-5 (doc 59 section 5.1 item j): OnVideoFrame's VP ingress, defined on
// VpvHostAccess::RendererState (included once by LvrHostAccess.inl).
// Capture thread; no lock taken here (m_queueChanged.notify_all only).
#pragma once

#include <VP-V/modules/input/queue_timing/IngressPulldownStep.h>

// Block 1 (before the queue generation read): syncs ingress switches from ImplState's
// published hub word and records hardware arrival age when not on Original pathway.
void VpvHostAccess::RendererState::IngressHardwareArrival(VideoFrame& videoFrame)
{
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if (impl)
	{
		Vpv::Ingress::SyncHostFromImpl(
			&bill, impl, *this, m_queueTimingFixes, m_motionHistoryFixes);
	}
	m_ingressArrivalQpc = 0;
	m_ingressHardwareQpc = 0;
	m_ingressHardwareAgeKnown = false;
	if ((impl && impl->pipelineSlots.OriginalPathway()) ||
		m_originalPathway.load(std::memory_order_acquire))
	{
		return;
	}

	const timingclocktime_t frameTicks = videoFrame.GetTimingTimestamp();
	if (!m_timingClock || frameTicks <= 0)
		return;
	try
	{
		const timingclocktime_t nowTicks = m_timingClock->TimingClockNow();
		const int64_t nowQpc = PerformanceCounterNow();
		const timingclocktime_t ticksPerSecond = m_timingClock->TimingClockTicksPerSecond();
		LARGE_INTEGER frequency{};
		QueryPerformanceFrequency(&frequency);
		const timingclocktime_t age = nowTicks - frameTicks;
		if (ticksPerSecond > 0 && frequency.QuadPart > 0 && age >= 0)
		{
			m_ingressHardwareQpc = nowQpc - static_cast<int64_t>(
				static_cast<double>(age) *
				static_cast<double>(frequency.QuadPart) /
				static_cast<double>(ticksPerSecond));
			m_ingressHardwareAgeKnown = true;
		}
	}
	catch (const std::exception&)
	{
		m_ingressHardwareAgeKnown = false;
	}
}

// Block 2a (right before CaptureTimestampGap classification / Bill's UpdateFrameRateAndPPM):
// snapshot missed / break counters.
void VpvHostAccess::RendererState::IngressCountersBefore()
{
	m_ingressMissedBefore = m_captureMissedFrames.load(std::memory_order_relaxed);
	m_ingressBreaksBefore = m_captureTimestampBreaks.load(std::memory_order_relaxed);
}

// RC3 & RC5 (VP-V pathway only; capture thread, serial callbacks):
// Classifies inter-frame capture timestamp steps via CaptureTimestampGap::Classify so bounded
// missed-frame runs increment m_captureMissedFrames (keeping Bill's cumulative PPM cadence estimate
// intact) while larger breaks increment m_captureTimestampBreaks, and seeds m_measuredFrameRate
// early after a continuous non-gap window (>= 12 frames and >= 0.5 s) while it is still 0.0.
void VpvHostAccess::RendererState::IngressClassifyTimestamp(
	const VideoFrame& videoFrame,
	uint64_t currentGeneration,
	bool beforeUpdateRate)
{
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if ((impl && impl->pipelineSlots.OriginalPathway()) ||
		m_originalPathway.load(std::memory_order_acquire))
	{
		m_ingressSourceDiscontinuity = false;
		return;
	}

	const bool sourceDiscontinuity = videoFrame.IsSourceDiscontinuity();
	m_ingressSourceDiscontinuity = sourceDiscontinuity;
	const timingclocktime_t frameTimestamp = videoFrame.GetTimingTimestamp();
	if (!m_timingClock || frameTimestamp <= 0)
	{
		if (sourceDiscontinuity)
		{
			if (m_prevIngressTimestamp > 0)
				m_captureTimestampBreaks.fetch_add(1, std::memory_order_relaxed);
			m_prevIngressTimestamp = 0;
			m_earlyRateFirstTimestamp = 0;
			m_earlyRateFrameCount = 0;
		}
		return;
	}

	const timingclocktime_t ticksPerSecond = m_timingClock->TimingClockTicksPerSecond();
	const timingclocktime_t billExpectedTicks =
		bill.m_expectedPpmFrameTicks.load(std::memory_order_acquire);
	const double measuredHz = m_measuredFrameRate.load(std::memory_order_relaxed);
	timingclocktime_t expectedFrameTicks = 0;
	if (measuredHz > 0.0 && ticksPerSecond > 0)
	{
		expectedFrameTicks = static_cast<timingclocktime_t>(
			std::llround(static_cast<double>(ticksPerSecond) / measuredHz));
	}
	if (expectedFrameTicks <= 0)
		expectedFrameTicks = billExpectedTicks;
	if (expectedFrameTicks <= 0 && ticksPerSecond > 0)
	{
		double nominalHz = 0.0;
		{
			std::lock_guard<std::mutex> guard(m_stateMutex);
			if (m_videoState && m_videoState->displayMode)
				nominalHz = m_videoState->displayMode->RefreshRateHz();
		}
		if (nominalHz > 0.0)
		{
			expectedFrameTicks = static_cast<timingclocktime_t>(
				std::llround(static_cast<double>(ticksPerSecond) / nominalHz));
		}
	}

	const uint64_t resetEpoch = m_ingressTimestampResetEpoch.load(std::memory_order_acquire);
	if (resetEpoch != m_seenIngressTimestampResetEpoch ||
		currentGeneration != m_prevIngressGeneration ||
		sourceDiscontinuity)
	{
		// D2 #3: an explicit source discontinuity is a real no-fill break even when we reset
		// m_prevIngressTimestamp; count the break before zeroing previous timestamp state.
		if (sourceDiscontinuity && m_prevIngressTimestamp > 0)
			m_captureTimestampBreaks.fetch_add(1, std::memory_order_relaxed);
		m_seenIngressTimestampResetEpoch = resetEpoch;
		m_prevIngressGeneration = currentGeneration;
		m_prevIngressTimestamp = 0;
		m_earlyRateFirstTimestamp = 0;
		m_earlyRateFrameCount = 0;
	}

	const timingclocktime_t previousTimestamp = m_prevIngressTimestamp;
	m_prevIngressTimestamp = frameTimestamp;

	if (previousTimestamp > 0 && expectedFrameTicks > 0)
	{
		const timingclocktime_t observedTicks = frameTimestamp - previousTimestamp;
		const CaptureTimestampGap::Step step = CaptureTimestampGap::Classify(
			static_cast<long long>(observedTicks),
			static_cast<long long>(expectedFrameTicks),
			static_cast<long long>(ticksPerSecond));
		if (step.kind == CaptureTimestampGap::Kind::Missed && step.missed > 0)
		{
			const uint64_t missedCount = static_cast<uint64_t>(step.missed);
			const uint64_t totalMissed =
				m_captureMissedFrames.fetch_add(missedCount, std::memory_order_relaxed) + missedCount;
			const ULONGLONG nowTick = GetTickCount64();
			const ULONGLONG prevTick = m_captureMissedLogTick.load(std::memory_order_relaxed);
			if (m_captureMissedLogCount < 20 || prevTick == 0 || nowTick - prevTick >= 2000)
			{
				++m_captureMissedLogCount;
				m_captureMissedLogTick.store(nowTick, std::memory_order_relaxed);
				DebugLog::Log(
					"Capture: capture missed %lld frame(s) (%lld ticks; expected %lld; total %llu)",
					step.missed,
					static_cast<long long>(observedTicks),
					static_cast<long long>(expectedFrameTicks),
					static_cast<unsigned long long>(totalMissed));
			}
			// Keep Bill's cumulative PPM cadence estimate intact across bounded missed frames
			// (CaptureTimestampGap.h: Missed counts missed frames without resetting the rate).
			// Only adjust Bill's PPM timestamps/count when invoked BEFORE Bill's UpdateFrameRateAndPPM.
			const timingclocktime_t adjustExpected =
				billExpectedTicks > 0 ? billExpectedTicks : expectedFrameTicks;
			if (beforeUpdateRate && adjustExpected > 0 &&
				bill.m_firstPpmFrameTimestamp.load(std::memory_order_acquire) != 0)
			{
				bill.m_lastPpmFrameTimestamp.store(
					frameTimestamp - adjustExpected,
					std::memory_order_release);
				bill.m_ppmFrameCount.fetch_add(missedCount, std::memory_order_relaxed);
			}
			m_earlyRateFirstTimestamp = frameTimestamp;
			m_earlyRateFrameCount = 1;
			return;
		}
		if (step.kind == CaptureTimestampGap::Kind::Break)
		{
			m_captureTimestampBreaks.fetch_add(1, std::memory_order_relaxed);
			m_earlyRateFirstTimestamp = frameTimestamp;
			m_earlyRateFrameCount = 1;
			return;
		}
	}

	// RC5: track a short continuous non-gap window (>= 12 frames and >= 0.5 s) and seed
	// m_measuredFrameRate while it is still 0.0; Bill's UpdateFrameRateAndPPM overwrites at 5 s.
	if (m_earlyRateFirstTimestamp <= 0 || m_earlyRateFrameCount == 0 || frameTimestamp <= m_earlyRateFirstTimestamp)
	{
		m_earlyRateFirstTimestamp = frameTimestamp;
		m_earlyRateFrameCount = 1;
		return;
	}
	++m_earlyRateFrameCount;
	if (ticksPerSecond > 0 && m_earlyRateFrameCount >= 12)
	{
		const timingclocktime_t elapsedTicks = frameTimestamp - m_earlyRateFirstTimestamp;
		if (elapsedTicks > 0 && elapsedTicks >= (ticksPerSecond + 1) / 2 &&
			m_measuredFrameRate.load(std::memory_order_relaxed) <= 0.0)
		{
			const double elapsedSeconds =
				static_cast<double>(elapsedTicks) / static_cast<double>(ticksPerSecond);
			const double earlyRate =
				static_cast<double>(m_earlyRateFrameCount - 1) / elapsedSeconds;
			if (std::isfinite(earlyRate) && earlyRate > 0.0)
			{
				double expectedZero = 0.0;
				m_measuredFrameRate.compare_exchange_strong(
					expectedZero, earlyRate, std::memory_order_relaxed);
			}
		}
	}
}

// Block 2b (right after Bill's UpdateFrameRateAndPPM): missed frames and timestamp breaks
// as gaps, plus Q1 CaptureArrival stale-delivery tracking (skipped on Original pathway).
void VpvHostAccess::RendererState::IngressAfterRate(int64_t callbackQpc)
{
	m_ingressCallbackQpc = callbackQpc;
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if ((impl && impl->pipelineSlots.OriginalPathway()) ||
		m_originalPathway.load(std::memory_order_acquire))
	{
		m_ingressArrivalQpc = 0;
		m_ingressGapBefore = false;
		m_ingressGapCause = nullptr;
		m_ingressGapFrames = 0;
		m_ingressTimingFixes = false;
		m_enqueueArrivalIsFrameStart = false;
		m_captureStaleGapPending = false;
		m_ingressSourceDiscontinuity = false;
		return;
	}

	const uint64_t missedBefore = m_ingressMissedBefore;
	const uint64_t breaksBefore = m_ingressBreaksBefore;
	int64_t& arrivalQpc = m_ingressArrivalQpc;
	const int64_t hardwareQpc = m_ingressHardwareQpc;
	const bool hardwareAgeKnown = m_ingressHardwareAgeKnown;
	bool& gapBefore = m_ingressGapBefore;
	const char*& gapCause = m_ingressGapCause;
	uint32_t& gapFrames = m_ingressGapFrames;
	bool& timingFixes = m_ingressTimingFixes;

	const uint64_t missedNow = m_captureMissedFrames.load(std::memory_order_relaxed);
	gapBefore = missedNow != missedBefore;
	gapCause = gapBefore ? "missed frames" : nullptr;
	gapFrames = gapBefore
		? static_cast<uint32_t>((std::min)(missedNow - missedBefore, uint64_t{ 1000 }))
		: 0;

	// Bug hunt 2026-10-17 (timing_continuity_fixes) & D2 #3: explicit source discontinuity
	// and timestamp breaks are no-fill gaps and break CaptureArrival continuity.
	timingFixes = m_timingContinuityFixes.load(std::memory_order_relaxed);
	const bool sourceDiscontinuity = m_ingressSourceDiscontinuity;
	m_ingressSourceDiscontinuity = false;
	const bool timestampBreak =
		m_captureTimestampBreaks.load(std::memory_order_relaxed) != breaksBefore;
	if (sourceDiscontinuity)
	{
		gapBefore = true;
		gapFrames = 0;
		gapCause = "source discontinuity";
	}
	else if (timingFixes && timestampBreak)
	{
		gapBefore = true;
		gapFrames = 0;
		gapCause = "capture timestamp discontinuity";
	}

	// Q1 (queue_timing_fixes): stale capture delivery keeps hardware time when plausible.
	LARGE_INTEGER arrivalFrequency{};
	QueryPerformanceFrequency(&arrivalFrequency);
	const double qpcPerSecond = static_cast<double>(arrivalFrequency.QuadPart);
	const bool queueFixes = m_queueTimingFixes.load(std::memory_order_relaxed);
	if (qpcPerSecond > 0.0)
	{
		const bool continuous = !timestampBreak && !sourceDiscontinuity;
		const CaptureArrival::Result arrival = m_captureArrival.Next(
			static_cast<double>(callbackQpc) / qpcPerSecond,
			hardwareAgeKnown,
			static_cast<double>(hardwareQpc) / qpcPerSecond,
			continuous,
			queueFixes);
		arrivalQpc = arrival.Hardware() ? hardwareQpc : 0;
		m_enqueueArrivalIsFrameStart = arrivalQpc != 0;
		if (arrival.staleStart || arrival.staleEnd)
		{
			m_captureStaleGapPending = true;
			m_captureStaleGapCause = arrival.staleStart
				? "stale capture delivery"
				: "stale capture delivery ended";
			const uint64_t stale = ++m_captureStaleRuns;
			if ((stale & (stale - 1)) == 0)
			{
				DebugLog::Log(
					"Capture: %s (age %.0f ms, %s time; runs %llu, stale frames on "
					"hardware time %llu, on callback time %llu)",
					m_captureStaleGapCause,
					static_cast<double>(callbackQpc - hardwareQpc) * 1000.0 / qpcPerSecond,
					arrival.Hardware() ? "hardware" : "callback",
					static_cast<unsigned long long>(stale),
					m_captureArrival.StaleHardware(),
					m_captureArrival.StaleCallback());
			}
		}
	}
	else
	{
		arrivalQpc = 0;
		m_enqueueArrivalIsFrameStart = false;
	}
	if (!queueFixes)
		m_captureStaleGapPending = false;
}

// Block 3 = R15 DecideIngress: pulldown detection, film clock and stale-delivery gap.
// Fast-returns false immediately on Original pathway (zero Pulldown::Signature work).
bool VpvHostAccess::RendererState::IngressPulldown(RendererExtension::IngressContext& ic)
{
	const std::shared_ptr<ImplState> implHold = FindImplShared();
	ImplState* const impl = implHold.get();
	if ((impl && impl->pipelineSlots.OriginalPathway()) ||
		m_originalPathway.load(std::memory_order_acquire))
	{
		return false;
	}

	VideoFrame& videoFrame = *static_cast<VideoFrame*>(const_cast<void*>(ic.frame));
	const VideoStateComPtr& frameState =
		*static_cast<const VideoStateComPtr*>(ic.state);
	const int64_t callbackQpc = m_ingressCallbackQpc;
	const uint64_t missedBefore = m_ingressMissedBefore;
	const bool timingFixes = m_ingressTimingFixes;
	bool& gapBefore = ic.gapBefore;
	const char*& gapCause = ic.gapCause;
	uint32_t& gapFrames = ic.gapFrames;
	int64_t& arrivalQpc = ic.arrivalQpc;
	double& filmHz = ic.filmHz;
	bool& filmUpdate = ic.filmUpdate;

	filmHz = 0.0;
	filmUpdate = false;
	m_pulldownFrameFacts = Vpv::Ingress::CadenceFacts{};

	const bool hasMode = frameState->displayMode != nullptr;
	const bool pulldownOn =
		hasMode && m_pulldownDetection.load(std::memory_order_relaxed);
	const bool wasLocked = m_pulldown.Locked();
	const int previousCycle = m_pulldown.Cycle();
	const int previousUnique = m_pulldown.Unique();
	Vpv::Resync::PulldownStep pulldownResync{};
	if (pulldownOn)
	{
		const bool resetReq = m_pulldownResetRequested.exchange(false, std::memory_order_acq_rel);
		const bool liveResetReq = m_pulldownLiveResetRequested.exchange(false, std::memory_order_acq_rel);
		pulldownResync = Vpv::Resync::PulldownResyncStep(
			impl,
			resetReq,
			liveResetReq,
			static_cast<uint64_t>(ic.queueGeneration > 0 ? ic.queueGeneration : 0));
		m_pulldown.SetTimingRelatch(pulldownResync.driving);
		const bool keepFilmLockOnLiveReset = Vpv::Ingress::ResolveKeepFilmLockOnLiveReset(
			pulldownResync.driving, liveResetReq, resetReq, m_pulldown.Locked(), pulldownResync.absorb);
		if (pulldownResync.reset && !keepFilmLockOnLiveReset)
		{
			ResetPulldown();
		}
		else if (pulldownResync.absorb || keepFilmLockOnLiveReset)
		{
			if (!m_pulldown.Locked())
			{
				ResetPulldown();
				pulldownResync.absorb = false;
			}
			else
			{
				// A seek-class FULL: keep the lock, re-phase in place (P6-PULLDOWN).
				// Also absorbs a concurrent timestamp gap (detectorGap = gapBefore && !pulldownResync.absorb).
				pulldownResync.absorb = true;
				m_pulldownSignature = 0;
				m_pulldownFilmQpc = 0;
				m_pulldownFilmIsFrameStart = false;
				m_pulldownClock.Reanchor();
				m_pulldown.MarkDiscontinuity();
				m_pulldownForceGap = true;
			}
		}
	}

	uint64_t frameSignature = 0;
	bool repeat = false;
	// CP-1: the signature is a sampled-row hash, so "repeat" means a near-exact repeat (a thin change between the sampled rows
	// is not seen; on an expected-repeat slot of a lock that frame can be dropped).
	if (hasMode)
	{
		frameSignature = Pulldown::Signature(
			videoFrame.GetData(),
			static_cast<size_t>(frameState->BytesPerRow()),
			static_cast<size_t>(frameState->displayMode->FrameHeight()));
		repeat = Vpv::Ingress::StepSignatureAndPulldown(
			frameSignature,
			m_captureSignature,
			m_pulldownSignature,
			pulldownOn,
			m_pulldownFrameFacts);
	}

	if (pulldownOn)
	{
		const double measuredRateHz =
			m_measuredFrameRate.load(std::memory_order_relaxed);
		const double baseSignalHz = measuredRateHz > 0.0
			? measuredRateHz
			: frameState->displayMode->RefreshRateHz();
		const double signalHz = RendererExtension::ResolveFor(
			RendererExtension::Resolve::SourceSignalRate, impl, baseSignalHz);
		const bool fixes = m_pulldownFixes.load(std::memory_order_relaxed);
		const bool classFixes = m_cadenceClassFixes.load(std::memory_order_relaxed);
		Vpv::Ingress::ApplyPulldownSettingsIfChanged(*this, fixes, classFixes);

		if (m_pulldownClock.SetRobustAnchor(classFixes))
		{
			m_pulldown.MarkDiscontinuity();
			m_pulldownForceGap = true;
		}
		if (m_pulldownClock.SetRebaseOnRateChange(timingFixes))
		{
			m_pulldown.MarkDiscontinuity();
			m_pulldownForceGap = true;
			DebugLog::Log(
				"Pulldown: film clock re-basing %s (timing_continuity_fixes); clock restarted",
				timingFixes ? "on" : "off");
		}
		m_pulldownClock.SetLateGuard(fixes);
		if (pulldownResync.relatchTiming && m_pulldown.RelatchSignalHz(signalHz))
		{
			Vpv::Resync::NotePulldownLockDrop(impl);
			DebugLog::Log(
				"Pulldown: signal rate moved to %.3f Hz beyond the lock's resolution "
				"(resync timing); lock dropped",
				signalHz);
		}

		const uint64_t missed =
			m_captureMissedFrames.load(std::memory_order_relaxed) - missedBefore;
		GeneralRate::NoteFallback(
			m_pulldownRateFallback, signalHz > 0.0, "pulldown contradiction window", GeneralRate::kFrameCountReferenceHz);
		const bool detectorGap = gapBefore && !pulldownResync.absorb;
		const int missedArg = detectorGap && fixes
			? static_cast<int>((std::min)(missed, uint64_t{ 1000 }))
			: -1;
		const Pulldown::Decision decision =
			m_pulldown.Next(repeat, detectorGap, signalHz, missedArg);
		if (decision.locked != wasLocked || decision.relocked)
		{
			if (!gapBefore)
				gapCause = "pulldown lock change";
			gapBefore = true;
			gapFrames = 0;
			m_pulldownClock.Reset();
			const std::string lockText = decision.locked
				? Pulldown::Describe(
					decision.filmHz, signalHz, decision.unique, decision.cycle)
				: std::string("lost");
			const std::string before = wasLocked && previousUnique > 0
				? Pulldown::Describe(
					signalHz * previousUnique / previousCycle,
					signalHz,
					previousUnique,
					previousCycle)
				: std::string("none");
			DebugLog::Log(
				"Pulldown: %s (was %s)", lockText.c_str(), before.c_str());
		}

		const int cadence =
			decision.locked ? ((decision.cycle << 16) | decision.unique) : 0;
		m_pulldownFrameFacts = Vpv::Ingress::FactsOf(decision, m_pulldownFrameFacts);
		m_pulldownAcquiring.store(
			!decision.locked && m_pulldown.Acquiring(signalHz),
			std::memory_order_relaxed);
		if (m_pulldownCadence.exchange(cadence, std::memory_order_relaxed) != cadence &&
			classFixes)
		{
			m_queueChanged.notify_all();
		}
		if (decision.drop)
		{
			if (gapBefore && fixes)
				m_pulldown.MarkDiscontinuity();
			m_pulldownSkipped.fetch_add(1, std::memory_order_relaxed);
			ic.drop = true;
			return true;
		}

		const bool forcedGap = m_pulldownForceGap;
		m_pulldownForceGap = false;
		if (forcedGap && classFixes)
		{
			if (!gapBefore)
			{
				gapCause = "pulldown film clock restarted (switch toggled)";
				gapBefore = true;
			}
			gapFrames = 0;
		}
		if (m_pulldown.ConsumeDiscontinuity() && fixes)
		{
			if (!gapBefore)
			{
				gapCause = decision.rephased
					? "pulldown re-phase"
					: "pulldown lock change (on a skipped repeat)";
				gapBefore = true;
			}
			gapFrames = 0;
		}
		if (decision.rephased)
		{
			gapFrames = 0;
			if (classFixes)
				m_pulldownClock.Reanchor();
			DebugLog::Log("Pulldown: re-phased in place (lock kept)");
		}
		if (decision.locked)
		{
			filmHz = decision.filmHz;
			m_pulldownCadenceLatenessMaxMs.store(
				fixes ? decision.cadenceLatenessMax * 1000.0 : 0.0,
				std::memory_order_relaxed);
			if (decision.update && m_pulldownFilmQpc > 0)
			{
				filmUpdate = true;
				arrivalQpc = m_pulldownFilmQpc;
				m_enqueueArrivalIsFrameStart = m_pulldownFilmIsFrameStart;
			}
			else
			{
				LARGE_INTEGER frequency{};
				QueryPerformanceFrequency(&frequency);
				const double qpcPerSecond = static_cast<double>(frequency.QuadPart);
				const int64_t arrived = arrivalQpc > 0 ? arrivalQpc : callbackQpc;
				m_enqueueArrivalIsFrameStart = arrivalQpc > 0;
				m_pulldownFilmIsFrameStart = m_enqueueArrivalIsFrameStart;
				const double arrivedSec = static_cast<double>(arrived) / qpcPerSecond;
				const double filmSec = fixes
					? m_pulldownClock.Time(
						decision.filmIndex,
						arrivedSec,
						filmHz,
						decision.cadenceLateness,
						decision.cadenceLatenessMax)
					: m_pulldownClock.Time(decision.filmIndex, arrivedSec, filmHz);
				arrivalQpc = static_cast<int64_t>(filmSec * qpcPerSecond);
				m_pulldownFilmQpc = arrivalQpc;
			}
		}
		else
		{
			m_pulldownFilmQpc = 0;
			m_pulldownFilmIsFrameStart = false;
			m_pulldownCadenceLatenessMaxMs.store(0.0, std::memory_order_relaxed);
		}
	}
	else if (ClearPulldownWhenOff())
	{
		if (!gapBefore)
			gapCause = "pulldown off";
		gapBefore = true;
		gapFrames = 0;
	}

	// Q1 (queue_timing_fixes): stale delivery gap kept across dropped pulldown repeats.
	if (m_captureStaleGapPending)
	{
		m_captureStaleGapPending = false;
		if (!gapBefore)
			gapCause = m_captureStaleGapCause;
		gapBefore = true;
		gapFrames = 0;
	}
	return true;
}

bool VpvHostAccess::RendererState::IngressDecideThunk(
	void* self,
	RendererExtension::IngressContext& ic)
{
	return static_cast<VpvHostAccess::RendererState*>(self)->IngressPulldown(ic);
}

// Audit slice 3 F1: after a contained throw in IngressPulldown, restart detector & film clock.
void VpvHostAccess::RendererState::IngressFaultThunk(void* self)
{
	static_cast<VpvHostAccess::RendererState*>(self)->RequestPulldownResetAfterFault();
}
