// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Unified queue target-latency and active-picture look-ahead policy bridge in
// namespace VpvGui (zero out-of-line Bill methods).

#include <pch.h>

#include "VpvGuiController.h"
#include "VideoProcessorApp.h"

#include <DebugLog.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/abi/VpvHostCalls.h>

namespace VpvGui
{
void ApplyUnifiedQueueTargetAndLookahead(
	VpvGuiInternal::DialogState& s,
	CVideoProcessorApp& app,
	IVideoRenderer* renderer,
	const UnifiedProfileRuntime::Snapshot& snapshot,
	const QueuePolicyRequest& request,
	bool& policyChanged)
{
	// Stage 5: a time target becomes the frame count for this source rate.
	// Low-latency path never converts a time target into frames.
	const bool effectiveHasLatency = !request.lowLatencyPath && request.hasTargetLatencyMs;
	const int effectiveLatencyMs = request.lowLatencyPath ? 0 : request.targetLatencyMs;
	const int effectiveBaseLatencyMs = request.lowLatencyPath ? 0 : s.profileBaseTargetLatencyMs;
	const QueueLatency::Rounding rounding = !Vpv::RunningPathway::Original()
		? QueueLatency::Rounding::Floor
		: QueueLatency::Rounding::Ceil;
	s.queueTargetDecision = QueueLatency::ResolveTargetFrames(
		effectiveHasLatency, effectiveLatencyMs,
		snapshot.queue.hasTargetFrames, snapshot.queue.targetFrames,
		effectiveBaseLatencyMs, request.profileBaseTargetFrames,
		request.sourceRateHz, request.generalRateFixes,
		rounding);
	s.queueTargetDecision = QueueLatency::ClampToCapacity(
		s.queueTargetDecision, request.queueCapacity);

	// VP-V delay budget (ADR-0020, barrier B2, A5/F100): signed tri-state across every sender:
	//   -1 = not set (renderer applies LatencyMode default: 250 ms Standard / 200 ms AvrSafe)
	//    0 = explicit off (low-latency path, explicit target_latency_ms = 0, or explicit target_frames)
	//  > 0 = explicit total delay in ms (same at every frame rate)
	// Original pathway sends -1 (never poisons the renderer with explicit 0).
	{
		const int delayBudgetMs = VpQueueTiming::ResolveQueuePolicyBridgeBudgetMs(
			Vpv::RunningPathway::Original(),
			request.lowLatencyPath,
			request.hasTargetLatencyMs,
			request.targetLatencyMs,
			snapshot.queue.hasTargetFrames,
			s.profileBaseTargetLatencyMs);
		VpvCalls::SetQueueDelayBudget(renderer, delayBudgetMs);
	}
	{
		static size_t s_loggedShortTarget = 0;
		const size_t lookAheadFrames =
			request.lowLatencyPath ? 0 : request.lookAheadQueueFrames;
		const size_t shortTarget =
			lookAheadFrames > 0 && s.queueTargetDecision.frames > 0 &&
			s.queueTargetDecision.frames < lookAheadFrames
				? s.queueTargetDecision.frames
				: 0;
		if (shortTarget != s_loggedShortTarget)
		{
			s_loggedShortTarget = shortTarget;
			if (shortTarget > 0)
			{
				DebugLog::Log(
					"Queue: target %zu frames < the motion look-ahead's %zu; it uses what is queued (no added delay; the matcher covers the rest)",
					shortTarget, lookAheadFrames);
			}
		}
	}
	const size_t desiredTargetFrames = s.queueTargetDecision.frames;
	const size_t desiredStartupPreroll = snapshot.queue.hasStartupPrerollFrames
		? snapshot.queue.startupPrerollFrames
		: request.profileBaseStartupPrerollFrames;
	if (request.capacityChanged ||
		app.GetQueueSteadyReserveFrames() != desiredTargetFrames ||
		app.GetQueueStartupPrerollFrames() != desiredStartupPreroll)
	{
		app.SetQueueSteadyReserveFrames(desiredTargetFrames);
		app.SetQueueStartupPrerollFrames(desiredStartupPreroll);
		if (renderer)
		{
			renderer->SetQueueFramePolicy(
				desiredStartupPreroll, desiredTargetFrames, true);
		}
		policyChanged = true;
	}
	// Owner 2026-10-17: absent from the profile and the default section, the
	// look-ahead follows the queue; an explicit value wins.
	const bool lookaheadConfigured = request.hasExplicitLookahead
		? request.explicitLookaheadConfigured
		: (snapshot.queue.hasActivePictureLookaheadFrames || s.activePictureLookaheadConfigured);
	const size_t configuredLookaheadFrames = request.hasExplicitLookahead
		? request.explicitLookaheadFrames
		: (snapshot.queue.hasActivePictureLookaheadFrames
			? snapshot.queue.activePictureLookaheadFrames
			: request.profileBaseActivePictureLookaheadFrames);
	const size_t desiredLookahead = QueueLookahead::ResolveActivePictureLookahead(
		lookaheadConfigured,
		configuredLookaheadFrames,
		request.lowLatencyPath, desiredTargetFrames, request.queueCapacity);
	if (app.GetActivePictureLookaheadFrames() != desiredLookahead ||
		lookaheadConfigured != s.activePictureLookaheadLoggedConfigured)
	{
		DebugLog::Log(
			"Queue: active_picture_lookahead_frames=%zu (%s; profile=%s target=%zu queue_size=%zu low_latency=%d)",
			desiredLookahead,
			lookaheadConfigured ? "configured" : "auto",
			snapshot.queue.profile.c_str(),
			desiredTargetFrames,
			request.queueCapacity,
			request.lowLatencyPath ? 1 : 0);
		s.activePictureLookaheadLoggedConfigured = lookaheadConfigured;
	}
	if (request.capacityChanged || s.activePictureLookaheadAutomatic == lookaheadConfigured)
	{
		s.activePictureLookaheadAutomatic = !lookaheadConfigured;
		VpvCalls::SetActivePictureLookaheadAutomatic(
			renderer, s.activePictureLookaheadAutomatic);
		policyChanged = true;
	}
	if (request.capacityChanged || app.GetActivePictureLookaheadFrames() != desiredLookahead)
	{
		app.SetActivePictureLookaheadFrames(desiredLookahead);
		if (renderer)
			renderer->SetActivePictureLookaheadFrames(desiredLookahead);
		policyChanged = true;
	}
}

void LogQueueTargetFromTimeIfNeeded(const VpvGuiInternal::DialogState& s,
	bool policyChanged)
{
	if (policyChanged && s.queueTargetDecision.fromLatency)
	{
		DebugLog::Log(
			"Queue target from time: target_latency_ms=%d source_rate=%.3f "
			"target_frames=%zu effective_delay_ms=%.1f",
			s.queueTargetDecision.latencyMs, s.queueTargetDecision.rateHz,
			s.queueTargetDecision.frames, s.queueTargetDecision.effectiveMs);
	}
}

void PopulateQueueTargetStats(const VpvGuiInternal::DialogState& s,
	QueueTargetStats& stats)
{
	stats.fromTime = s.queueTargetDecision.fromLatency;
	stats.frames = s.queueTargetDecision.frames;
	stats.effectiveMs = s.queueTargetDecision.effectiveMs;
	stats.latencyMs = s.queueTargetDecision.latencyMs;
}
} // namespace VpvGui
