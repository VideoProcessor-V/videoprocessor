// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <DebugLog.h>
#include <QueueLatency.h>
#include <QueueLookahead.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VideoProcessorApp.h>

void CVideoProcessorDlg::ApplyUnifiedQueueTargetAndLookahead(
	const UnifiedProfileRuntime::Snapshot& snapshot,
	size_t queueCapacity,
	double sourceRateHz,
	bool capacityChanged,
	bool& policyChanged)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	// Stage 5: a time target becomes the frame count for this source rate;
	// the pacing below still works only in frames.
	s.queueTargetDecision = QueueLatency::ResolveTargetFrames(
		snapshot.queue.hasTargetLatencyMs, snapshot.queue.targetLatencyMs,
		snapshot.queue.hasTargetFrames, snapshot.queue.targetFrames,
		m_profileBaseTargetLatencyMs, m_profileBaseTargetFrames,
		sourceRateHz, snapshot.generalRateFixes);
	// r6 fix 2 (2026-10-24, look-ahead inventory item 41): no forced queue minimum for the
	// optical-flow look-ahead any more (it raised every de-judder/interpolation queue to 5 frames,
	// 208 ms at 24p). The target follows the configured depth (target_latency_ms / target_frames);
	// the look-ahead (time-based, 2 ahead at 24p) uses what is queued and the matcher covers the rest.
	s.queueTargetDecision = QueueLatency::ClampToCapacity(
		s.queueTargetDecision, queueCapacity);
	// VP-V delay budget (ADR-0020, barrier B2): a time target is ONE total delay, the same at
	// every frame rate; the VP renderer realises it as its queue hold (DelayBudget.h, padding
	// included) and overrides the frame count above. Same precedence as ResolveTargetFrames;
	// none in the low-latency path. Renderers without a budget ignore it.
	{
		const bool ownLatency = snapshot.queue.hasTargetLatencyMs && snapshot.queue.targetLatencyMs > 0;
		const bool inherited = !snapshot.queue.hasTargetLatencyMs && !snapshot.queue.hasTargetFrames &&
			m_profileBaseTargetLatencyMs > 0;
		const int delayBudgetMs = snapshot.queue.lowLatencyPath ? 0 :
			ownLatency ? snapshot.queue.targetLatencyMs : inherited ? m_profileBaseTargetLatencyMs : 0;
		VpvCalls::SetQueueDelayBudget(m_videoRenderer.get(), delayBudgetMs);
	}
	{
		static size_t s_loggedShortTarget = 0;
		const size_t lookAheadFrames = snapshot.queue.lowLatencyPath ? 0 : snapshot.lookAheadQueueFrames;
		const size_t shortTarget = lookAheadFrames > 0 && s.queueTargetDecision.frames > 0 &&
			s.queueTargetDecision.frames < lookAheadFrames ? s.queueTargetDecision.frames : 0;
		if (shortTarget != s_loggedShortTarget)
		{
			s_loggedShortTarget = shortTarget;
			if (shortTarget > 0)
				DebugLog::Log("Queue: target %zu frames < the motion look-ahead's %zu; it uses what is queued "
					"(no added delay; the matcher covers the rest)", shortTarget, lookAheadFrames);
		}
	}
	const size_t desiredTargetFrames = s.queueTargetDecision.frames;
	const size_t desiredStartupPreroll =
		snapshot.queue.hasStartupPrerollFrames ?
		snapshot.queue.startupPrerollFrames :
		m_profileBaseStartupPrerollFrames;
	// audit 2026-10-16: a capacity change re-sends the frame policy too - the
	// renderer re-clamps its target to the new capacity, so an unchanged
	// target must still reach it after the queue size moves.
	if (capacityChanged ||
		videoProcessorApp.GetQueueSteadyReserveFrames() != desiredTargetFrames ||
		videoProcessorApp.GetQueueStartupPrerollFrames() != desiredStartupPreroll)
	{
		videoProcessorApp.SetQueueSteadyReserveFrames(desiredTargetFrames);
		videoProcessorApp.SetQueueStartupPrerollFrames(desiredStartupPreroll);
		m_videoRenderer->SetQueueFramePolicy(
			desiredStartupPreroll, desiredTargetFrames, true);
		policyChanged = true;
	}
	// Owner 2026-10-17: absent from the profile and the default section, the
	// look-ahead follows the queue (QueueLookahead.h); an explicit value wins.
	const bool lookaheadConfigured = snapshot.queue.hasActivePictureLookaheadFrames ||
		videoProcessorApp.IsActivePictureLookaheadConfigured();
	const size_t desiredLookahead = QueueLookahead::ResolveActivePictureLookahead(lookaheadConfigured,
		snapshot.queue.hasActivePictureLookaheadFrames ?
		snapshot.queue.activePictureLookaheadFrames :
		m_profileBaseActivePictureLookaheadFrames,
		snapshot.queue.lowLatencyPath, desiredTargetFrames, queueCapacity);
	if (videoProcessorApp.GetActivePictureLookaheadFrames() != desiredLookahead ||
		lookaheadConfigured != s.activePictureLookaheadLoggedConfigured)
	{
		DebugLog::Log("Queue: active_picture_lookahead_frames=%zu (%s; profile=%s target=%zu queue_size=%zu low_latency=%d)",
			desiredLookahead, lookaheadConfigured ? "configured" : "auto", snapshot.queue.profile.c_str(),
			desiredTargetFrames, queueCapacity, snapshot.queue.lowLatencyPath ? 1 : 0);
		s.activePictureLookaheadLoggedConfigured = lookaheadConfigured;
	}
	if (s.activePictureLookaheadAutomatic == lookaheadConfigured)
	{
		s.activePictureLookaheadAutomatic = !lookaheadConfigured;
		VpvCalls::SetActivePictureLookaheadAutomatic(m_videoRenderer.get(), s.activePictureLookaheadAutomatic);
		policyChanged = true;
	}
	if (videoProcessorApp.GetActivePictureLookaheadFrames() != desiredLookahead)
	{
		videoProcessorApp.SetActivePictureLookaheadFrames(desiredLookahead);
		m_videoRenderer->SetActivePictureLookaheadFrames(desiredLookahead);
		policyChanged = true;
	}
}

void CVideoProcessorDlg::LogQueueTargetFromTimeIfNeeded(bool policyChanged) const
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (policyChanged && s.queueTargetDecision.fromLatency)
		DebugLog::Log(
			"Queue target from time: target_latency_ms=%d source_rate=%.3f "
			"target_frames=%zu effective_delay_ms=%.1f%s",
			s.queueTargetDecision.latencyMs, s.queueTargetDecision.rateHz,
			s.queueTargetDecision.frames, s.queueTargetDecision.effectiveMs, "");
}

void CVideoProcessorDlg::PopulateQueueTargetStats(StatsData& stats) const
{
	const auto& s = VpvGuiInternal::StateOf(m_extensionState);
	stats.queueTargetFromTime = s.queueTargetDecision.fromLatency;
	stats.queueTargetFrames = s.queueTargetDecision.frames;
	stats.queueTargetEffectiveMs = s.queueTargetDecision.effectiveMs;
	stats.queueTargetLatencyMs = s.queueTargetDecision.latencyMs;
}
