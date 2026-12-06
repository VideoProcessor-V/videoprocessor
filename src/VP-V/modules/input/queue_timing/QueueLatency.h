// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/lib/GeneralRate.h>

// Stage 5: a queue target expressed as time. target_latency_ms is turned into
// the existing frame count (target_frames) for the current source rate and
// handed to the unchanged frame-count pacing; nothing here is a presentation
// policy. Profiles without the key behave exactly as before.
namespace QueueLatency
{
	// Same ceiling as target_frames in the configuration grammar.
	constexpr size_t MaxTargetFrames = 16;
	constexpr int MaxTargetLatencyMs = 1000;

	// CR:IN-L2 (115 INPUT 3, 5; ADR-0020): rounding policy when turning a latency
	// target (ms) into whole source frames:
	//  - Ceil  : legacy non-budget conversion (preserved for existing non-budget contracts).
	//  - Floor : budget/ceiling conversion (rounds DOWN so EffectiveLatencyMs(frames, rateHz)
	//            never exceeds latencyMs, matching DelayBudget::Compute).
	enum class Rounding : uint8_t
	{
		Ceil = 0,
		Floor = 1,
	};

	// Fixed-constant batch B3 (2026-10-18, sweep #6, general_rate_fixes): the ceiling of a time
	// target. MaxTargetFrames at and below 60 Hz (unchanged); above it the same time (16 frames at
	// 60 Hz = 267 ms: 32 at 120 Hz, 64 at 240 Hz), so a 120p time target is not silently cut to a
	// quarter of the 24p one. The queue capacity still bounds it (ClampToCapacity). Off: 16.
	inline size_t MaxFramesForLatency(double rateHz, bool general = true)
	{
		return GeneralRate::FramesWithFloor(MaxTargetFrames, rateHz, general);
	}

	// Converts latencyMs at rateHz into whole source frames, bounded by MaxFramesForLatency.
	// - Rounding::Ceil (legacy non-budget path): ceil(ms x rate / 1000 - 1e-6), at least 1 frame.
	// - Rounding::Floor (CR:IN-L2 budget/ceiling path): floor(ms x rate / 1000 + kExactFitTolerance),
	//   returning 0 when budget < 1 frame so EffectiveLatencyMs(frames, rateHz) <= latencyMs strictly.
	inline size_t FramesForLatency(int latencyMs, double rateHz, bool general = true, Rounding rounding = Rounding::Ceil)
	{
		if (rounding == Rounding::Floor)
		{
			if (latencyMs <= 0 || !(rateHz > 0.0) || !std::isfinite(rateHz))
				return 0;
			const double exact = static_cast<double>(latencyMs) * rateHz / 1000.0;
			double frames = std::floor(exact + DelayBudget::kExactFitTolerance);
			if (frames < 0.0)
				frames = 0.0;
			const double ceiling = static_cast<double>(MaxFramesForLatency(rateHz, general));
			if (frames > ceiling)
				frames = ceiling;
			return static_cast<size_t>(frames);
		}
		if (latencyMs <= 0 || !(rateHz > 0.0) || !std::isfinite(rateHz))
			return 1;
		const double exact = static_cast<double>(latencyMs) * rateHz / 1000.0;
		double frames = std::ceil(exact - 1e-6);
		if (frames < 1.0) frames = 1.0;
		const double ceiling = static_cast<double>(MaxFramesForLatency(rateHz, general));
		if (frames > ceiling)
			frames = ceiling;
		return static_cast<size_t>(frames);
	}

	// CR:IN-L2 explicit floor-rounding budget helper (guarantees EffectiveLatencyMs <= budgetMs).
	inline size_t FramesForBudget(int budgetMs, double rateHz, bool general = true)
	{
		return FramesForLatency(budgetMs, rateHz, general, Rounding::Floor);
	}

	// The delay that frame count really gives (whole source frames).
	inline double EffectiveLatencyMs(size_t frames, double rateHz)
	{
		return rateHz > 0.0 ? static_cast<double>(frames) * 1000.0 / rateHz : 0.0;
	}

	struct TargetDecision
	{
		size_t frames = 0;
		bool fromLatency = false;   // derived from target_latency_ms
		int latencyMs = 0;          // the configured time target when derived
		double rateHz = 0.0;        // the source rate it was derived for
		double effectiveMs = 0.0;   // frames as time (0 when the rate is unknown)
		Rounding rounding = Rounding::Ceil;   // rounding policy applied when fromLatency == true
	};

	// Precedence, most specific first:
	//   1. the profile's own target_latency_ms (> 0);
	//   2. the profile's own target_frames - also when the profile says
	//      target_latency_ms: 0, which switches an inherited time target off;
	//   3. the default queue's target_latency_ms (> 0), inherited;
	//   4. the default queue's target_frames.
	// So Low_Latency's own "target_frames: 1" beats a time target it would
	// otherwise inherit from the default queue. (Queue variants copy the
	// default's settings; the profile model drops an inherited
	// target_latency_ms from a variant with its own target_frames, so the
	// "own" values here are already resolved.) Until the source rate is known
	// a time target falls back to the frame count it would otherwise use.
	inline TargetDecision ResolveTargetFrames(
		bool ownHasLatency, int ownLatencyMs,
		bool ownHasFrames, size_t ownFrames,
		int baseLatencyMs, size_t baseFrames, double rateHz, bool general = true,
		Rounding rounding = Rounding::Ceil)
	{
		TargetDecision decision;
		decision.rateHz = rateHz;
		decision.rounding = rounding;
		int latency = 0;
		size_t frames = baseFrames;
		if (ownHasLatency && ownLatencyMs > 0)
			latency = ownLatencyMs;
		else if (ownHasFrames)
			frames = ownFrames;
		else if (!ownHasLatency && baseLatencyMs > 0)
			latency = baseLatencyMs;
		if (latency > 0 && rateHz > 0.0)
		{
			decision.frames = FramesForLatency(latency, rateHz, general, rounding);
			decision.fromLatency = true;
			decision.latencyMs = latency;
		}
		else
		{
			// An unknown rate keeps the frame count this profile would use
			// without the time target.
			decision.frames = latency > 0 && ownHasFrames ? ownFrames : frames;
		}
		decision.effectiveMs = EffectiveLatencyMs(decision.frames, rateHz);
		return decision;
	}

	// r6 fix 2 (2026-10-24): ApplyFrameMinimum (the forced 5-frame look-ahead minimum) is gone;
	// the target is the configured depth and the look-ahead degrades on a short queue.
	// audit 2026-10-16: the target can never exceed the queue capacity. capacity 0 (unknown)
	// leaves the target alone.
	inline TargetDecision ClampToCapacity(TargetDecision decision, size_t capacity, bool* clamped = nullptr)
	{
		const bool over = capacity > 0 && decision.frames > capacity;
		if (over)
		{
			decision.frames = capacity;
			decision.effectiveMs = EffectiveLatencyMs(decision.frames, decision.rateHz);
		}
		if (clamped)
			*clamped = over;
		return decision;
	}
}
