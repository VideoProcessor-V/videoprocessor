// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-4 (owner 2026-12-05, OD:1176): the long pair runs on the vector engine's ONE NVOF session. This is the seam between the
// long-pair service (queue, results, epoch refusal, seeded-search fallback: LongPairService.h) and the session's owner (the
// look-ahead producer, MotionAheadProducer.h, which runs a long pair as its THIRD job class: core pair > on-demand > long pair).
// Header-only, pure C++14 (no Windows headers), so the producer and the service stay free of each other's headers.
#pragma once

#include "LongPairTypes.h"

#include <cstdint>
#include <string>
#include <vector>

namespace VpLongPair
{
	// One long pair as the session's owner needs it: two 8-bit luma planes of the pair's size and the hint already resampled to the
	// session's 4x4 grid (S10.5, x then y, ceil(w/4) x ceil(h/4) cells; null = no hint for this pair).
	struct NvofJob
	{
		const uint8_t* lumaA = nullptr; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		const uint8_t* lumaB = nullptr; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		int w = 0, h = 0;
		const std::vector<int16_t>* hint = nullptr;
	};

	class INvofExecutor
	{
	public:
		virtual ~INvofExecutor() {}
		// Runs the pair on the session and returns the finished field, or false with the visible reason (`why`: no session, size differs
		// from the session's, no hint support, execute failure, stopping ...). Blocks the calling thread (never the owner's worker) until
		// the owner has run it; called from the service's own thread only. hintBound: the pair ran with its hint.
		virtual bool RunNvofLongPair(const NvofJob& job, Field& out, std::string& why, bool& hintBound) = 0;
	};
}
