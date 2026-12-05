// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/RateBounds.h>
#include <VP-V/core/lib/GeneralRateLog.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

// The frame-bound lead (SR-7, owner ruling: a FIXED TIME), shared by FrameQuiet.h and the monitor's held ring
// (SourceResolutionMonitor.h), which is sized from the lead at the highest source rate the code accepts.
//
// Design rate: the lead of 8 frames was set for 24p film. refs/121-fx-dv-unpack-fix-plan.md D-2: "a fixed count of frames
// (8 frames: about 1/3 s at 24p)". 8 frames at 24000/1001 Hz = 0.3340 s = kLeadSeconds. At another rate the lead is the same
// time: lead = max(1, round(kLeadSeconds * rateHz)): 23.976 -> 8, 30 -> 10, 60 -> 20, 120 -> 40, 240 -> 80.
namespace FrameQuiet
{
	constexpr uint32_t kDesignLeadFrames = 8;
	constexpr double kDesignRateHz = 24000.0 / 1001.0;
	constexpr double kLeadSeconds = static_cast<double>(kDesignLeadFrames) / kDesignRateHz;

	// The lead at a rate, no side effects (constexpr-friendly integer rounding).
	inline uint32_t LeadFramesAt(double rateHz)
	{
		const double frames = std::floor(kLeadSeconds * rateHz + 0.5);
		return frames < 1.0 ? 1u : static_cast<uint32_t>(frames);
	}

	// The most frames the lead can take: at the highest capture (source) rate the code accepts, CaptureRateBounds::kMaximumHz.
	// The monitor's held ring is this size, so the lead fits the ring at every accepted rate; a rate beyond the bound would
	// overflow the ring, and that overflow is counted and shown (heldDropped), never silently capped.
	constexpr size_t MaxLeadFrames()
	{
		return static_cast<size_t>(kLeadSeconds * CaptureRateBounds::kMaximumHz + 0.5);
	}
}
