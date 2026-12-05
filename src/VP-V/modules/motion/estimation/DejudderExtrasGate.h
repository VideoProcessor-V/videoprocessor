// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LS-MO-VEC (MOA-9 / N-22): the de-judder extras' per-frame gate on the motion estimate as pure predicates, so the test binary can
// ask them without a renderer. DejudderExtrasPresent asks them in this order and holds the extras for the first that is true
// (render_ahead may keep the timing and take the next one): no estimate for this frame, the NLS hook redrew the frame, the
// estimate's epoch is over, a stamp changed inside its span. A stamp (the estimate's epoch) in the SAME epoch as now is still served.
#pragma once

#include <VP-V/modules/motion/estimation/MotionValidity.h>

#include <cstdint>

namespace DejudderExtrasGate
{
	inline bool NoEstimateForFrame(uint64_t estimatedSequence, uint64_t sourceSequence)
	{
		return estimatedSequence != sourceSequence;
	}
	inline bool NlsRecoveryRedrew(uint64_t nlsRetrySequence, uint64_t sourceSequence)
	{
		return nlsRetrySequence != 0 && nlsRetrySequence == sourceSequence;
	}
	inline bool EpochOver(const MotionValidity::State& validity, uint64_t estimatedEpoch)
	{
		return !validity.Current(estimatedEpoch);
	}
	// The stamp form (MotionValidity PairServes: epoch, Indicator stamps across the pair, confirmed-cut veto) no longer accepts the
	// estimate's pair (estimated, estimated + 1): a settings[motion] / FULL / continuity change stamped inside the span, or a confirmed
	// cut, even in the SAME epoch. True = the pair no longer serves. (Unbound: stamps never refuse; the epoch form decides.)
	inline bool SpanStampChanged(const MotionValidity::State& validity, uint64_t estimatedSequence, uint64_t estimatedEpoch)
	{
		return !validity.PairServes(estimatedSequence, estimatedSequence + 1u, estimatedEpoch, validity.Epoch());
	}
	// True when none of the four holds applies: the estimate of this frame, made in the current epoch, with no stamp change across
	// its span, is served.
	inline bool PairStillServes(const MotionValidity::State& validity, uint64_t estimatedSequence, uint64_t estimatedEpoch,
		uint64_t nlsRetrySequence, uint64_t sourceSequence)
	{
		return !NoEstimateForFrame(estimatedSequence, sourceSequence) && !NlsRecoveryRedrew(nlsRetrySequence, sourceSequence) &&
			!EpochOver(validity, estimatedEpoch) && !SpanStampChanged(validity, estimatedSequence, estimatedEpoch);
	}
}
