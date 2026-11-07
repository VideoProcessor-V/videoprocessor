// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// ChainLatch (SID-C2a): the per-field latch state machine of doc 78 section 5. ONE ChainLatch per axis (the estimator
// worker holds two). It turns the evidence of ChainEvidence (an accumulator: summary + the increments of the newest
// evaluation) into the field STATE and the two geometries of P14g: MEASURED (the current best, provisional) and APPLIED
// (the LATCHED, sticky values).
//
// MILESTONE SKELETON: this commit fixes the public types and the call API for SID-C2b (the ChainEstimator worker, the
// SourceFrameTap sink, the evidence log). Step() is a placeholder until the next commit of this branch (it reports UNKNOWN
// with reason NoEvidence); the types do not change.
//
// Usage (worker, one call per evaluation per axis):
//   FieldEvidence ev = MakeFieldEvidence(evidence.Summary(axis), update, axisLen, latchSettings, &verifyResult);
//   LatchOutput out = latch[axis].Step(ev, ctx);   // out.measured / out.applied fill Geometry::Record
//   if (out.resetEvidence) evidence.ResetAxis(axis);
// Terms (lead decision): LATCHED = the identity decision. CANDIDATE -> LATCHED when LLR >= c1 over >= 4 informative evaluations
// spanning >= 2 shots or >= 5 s. A visible re-base WAITS for the Monitor's engage moments; it is not a precondition of LATCHED.
//
// Header-only, standard library only, C++14, no clock (time = source time in EvalContext), deterministic.
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>

#include "ChainEvidence.h"
#include "KernelBank.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace SourceIdentity
{
	namespace Chain
	{
		using Geometry::LatchState;

		// All timers are derived from the evidence thresholds and these settings (hidden tuning, doc 78 section 7).
		struct LatchSettings
		{
			int dwellEvaluations = 4;              // informative evaluations the candidate must persist (doc 78 section 4)
			int dwellShots = 2;                    // ... spanning at least this many shots (cuts), or
			int64_t dwellUs = 5000000;             // ... at least this long (5 s)
			int64_t minHoldFloorUs = 10000000;     // T_min = max(2 x dwell, this floor)
			int contraryEvaluations = 3;           // T2: evaluations the contrary evidence must stay >= c2 ...
			int64_t contraryUs = 3000000;          // ... for at least this long (3 s)
			int regimeEvaluations = 3;             // informative evaluations of a hypothesis starting after a cut / blank / fade
			int64_t unstableWindowUs = 60000000;   // two sizes alternating within this = UNSTABLE
			double kernelConfMin = 0.5;            // a kernel is VERIFIED (re-base may use it) at or above this confidence
			double kernelMarginScale = 0.05;       // family margin (ln units) -> confidence 1 - exp(-margin / scale); placeholder until CAL
			double phaseTolerance = 0.25;          // measured phase moves smaller than this are no change (= VerifierSettings::phaseStep)

			int64_t TMinUs() const { return (std::max)(2 * dwellUs, minHoldFloorUs); }
		};

		// The three levels the latch needs, derived from ChainEvidence's thresholds: c1, c2 and the per-shot cap
		// (shotCapFraction x c1), which is also the bar of a regime switch (one shot cannot show more).
		struct LatchLevels
		{
			double c1 = 15.0, c2 = 18.0, shotCap = 7.5;
			static LatchLevels From(const Thresholds& t, const EvidenceSettings& e)
			{
				LatchLevels l;
				l.c1 = t.c1;
				l.c2 = t.c2;
				l.shotCap = e.shotCapFraction * t.c1;
				return l;
			}
		};

		// What the call site knows about THIS evaluation (all flags from the frame flags of the evaluated frame).
		struct EvalContext
		{
			uint64_t seq = 0;
			int64_t timeUs = 0;               // source time, non-decreasing
			bool cut = false, blank = false, fade = false;
			bool repeat = false;              // a cadence repeat of the previous frame: no evidence, no change
			bool discontinuity = false;       // Indicator FULL/era, format change, resync, seek: everything back to UNKNOWN
			bool activeAreaChanged = false;   // aspect / zoom toggle: the axis geometry changed, back to UNKNOWN
		};

		// The evidence of one evaluation of one axis, in the latch's own plain terms (built from ChainEvidence by
		// MakeFieldEvidence; tests build it directly).
		struct HypothesisIncrement
		{
			int n = 0;                        // the latent size this increment belongs to (exact, refined)
			double increment = 0.0;           // LLR increment of THIS evaluation, nats
			int kernelIndex = -1;             // best kernel at n (KernelBank index), -1 = none
			double kernelConf = 0.0;          // 0..1 (family margin)
			double phase = 0.0;
		};

		struct FieldEvidence
		{
			bool evaluated = false;           // an evaluation of this axis ran (false: nothing to do)
			bool informative = false;         // EvidenceUpdate::informative
			bool hold = false;                // EvidenceUpdate::hold: > 20% of the lines contradict (overlay / PiP / menu)
			uint32_t reason = 0;              // Chain::kReason* bits of the evaluation
			int axisLen = 0;                  // N of this axis (active area)
			// ChainEvidence's accumulated state after this evaluation (acquisition, shot-capped, two-axis prior included).
			bool hasBest = false;
			int bestN = 0;
			double bestLlr = 0.0;
			double nativeLlr = 0.0;
			int nativeEvals = 0;
			// This evaluation's increments (used against a latched value: contrary evidence, kernel).
			int incCount = 0;
			HypothesisIncrement inc[kMaxCandidates];
			bool nativeCounted = false;       // the native hypothesis earned evidence (the power probe SAW its injection)
			double nativeIncrement = 0.0;
		};

		enum class LatchReason : uint8_t
		{
			NoEvidence = 0,    // UNKNOWN: nothing informative yet
			Acquiring,         // PROVISIONAL: a best hypothesis below c1
			Candidate,         // CANDIDATE: >= c1, the dwell is not met yet
			Latched,           // the value was latched at this evaluation
			Agrees,            // LATCHED, the evidence agrees (or the contrary is below its bar)
			HeldNoEvidence,    // absence of evidence (dark / flat / soft / no power): the latched value stands
			HeldMixed,         // > 20% contradicting lines: HOLD, no transitions
			ContraryBuilding,  // LATCHED, contrary evidence building toward c2
			HeldMinHold,       // contrary evidence ready but T_min since the last change has not passed
			Reverted,          // LATCHED value changed on sustained contrary evidence
			RegimeNative,      // LATCHED value changed toward native at a regime boundary (T_min bypassed)
			Unstable,          // two sizes alternate: the higher n is applied
			Discontinuity,     // reset: discontinuity
			ActiveArea,        // reset: active-area change
			Repeat,            // a cadence repeat: nothing changed
			KernelAdopted,     // the applied kernel was set / changed (n holds)
			Count
		};

		inline const char* LatchReasonText(LatchReason r)
		{
			switch (r)
			{
			case LatchReason::NoEvidence: return "no evidence yet";
			case LatchReason::Acquiring: return "acquiring";
			case LatchReason::Candidate: return "candidate";
			case LatchReason::Latched: return "latched";
			case LatchReason::Agrees: return "agrees";
			case LatchReason::HeldNoEvidence: return "held: no evidence (dark, flat, soft or no power)";
			case LatchReason::HeldMixed: return "held: mixed picture (overlay)";
			case LatchReason::ContraryBuilding: return "held: contrary evidence building";
			case LatchReason::HeldMinHold: return "held: min hold";
			case LatchReason::Reverted: return "changed: contrary evidence";
			case LatchReason::RegimeNative: return "changed: regime boundary toward native";
			case LatchReason::Unstable: return "unstable: alternating sizes, higher size applied";
			case LatchReason::Discontinuity: return "reset: discontinuity";
			case LatchReason::ActiveArea: return "reset: active area changed";
			case LatchReason::Repeat: return "repeat";
			case LatchReason::KernelAdopted: return "kernel adopted";
			default: return "?";
			}
		}

		struct LatchOutput
		{
			LatchState state = LatchState::Unknown;   // the field state (HOLD / ABSTAIN overlay the core state while they last)
			Geometry::AxisGeom measured;              // the current best (provisional)
			Geometry::AxisGeom applied;               // the LATCHED values (sticky); state Unknown until the first latch
			bool stateChanged = false;
			bool measuredChanged = false;             // n / native / kernel / phase of the measured geometry moved (bumps geometryGen)
			bool appliedChanged = false;              // n / native / kernel of the applied geometry moved (bumps appliedGen)
			bool kernelChanged = false;               // ... of which the kernel part changed
			bool bypassedTMin = false;                // a regime boundary changed the value inside T_min
			bool resetEvidence = false;               // the worker must ChainEvidence::ResetAxis(axis) (discontinuity, active area)
			LatchReason reason = LatchReason::NoEvidence;
			uint32_t reasonBits = 0;                  // Chain::kReason* of the evaluation (for the status / log)
			int64_t timeUs = 0;
		};

		struct LatchStats
		{
			uint64_t evaluations = 0;
			uint64_t latches = 0;           // first latches
			uint64_t reverts = 0;           // applied value changed by contrary evidence (incl. regime switches)
			uint64_t regimeBypasses = 0;    // reverts that bypassed T_min at a regime boundary
			uint64_t tMinHolds = 0;         // evaluations in which contrary evidence was ready but T_min held it
			uint64_t holds = 0;             // HOLD (mixed) evaluations
			uint64_t abstains = 0;          // non-informative evaluations
			uint64_t unstableEntries = 0;
			uint64_t kernelChanges = 0;
			uint64_t discontinuities = 0;
		};

		inline double ConfFromLlr(double llr)
		{
			if (llr <= 0.0)
				return 0.0;
			if (llr > 40.0)
				return 1.0;
			return 1.0 / (1.0 + std::exp(-llr));
		}

		inline double KernelConfidence(double familyMargin, double scale)
		{
			if (!(familyMargin > 0.0) || !(scale > 0.0))
				return 0.0;
			return 1.0 - std::exp(-familyMargin / scale);
		}

		// Builds the latch's evidence from ChainEvidence's output for ONE axis after Submit. `verify` (optional) gives the sub-sample
		// phase of each candidate; without it the phase is 0.
		inline FieldEvidence MakeFieldEvidence(const AxisSummary& summary, const EvidenceUpdate& update, int axisLen,
			const LatchSettings& ls, const VerifyResult* verify = nullptr)
		{
			FieldEvidence e;
			e.evaluated = true;
			e.informative = update.informative;
			e.hold = update.hold;
			e.reason = update.reason;
			e.axisLen = axisLen;
			e.hasBest = summary.hasBest;
			e.bestN = summary.n;
			e.bestLlr = summary.llrWithPrior;
			e.nativeLlr = summary.nativeLlr;
			e.nativeEvals = summary.nativeEvals;
			for (int i = 0; i < update.candidateCount && e.incCount < kMaxCandidates; ++i)
			{
				const CandidateEvidence& c = update.cand[i];
				if (!c.informative)
					continue;
				HypothesisIncrement& h = e.inc[e.incCount++];
				h.n = c.n;
				h.increment = c.increment;
				h.kernelIndex = c.kernel;
				h.kernelConf = KernelConfidence(c.familyMargin, ls.kernelMarginScale);
				if (verify != nullptr)
					for (size_t k = 0; k < verify->candidates.size(); ++k)
						if (verify->candidates[k].exactDone && verify->candidates[k].n == c.n)
						{
							h.phase = verify->candidates[k].phase;
							break;
						}
			}
			e.nativeCounted = update.nativeCounted;
			e.nativeIncrement = update.nativeIncrement;
			return e;
		}

		class ChainLatch
		{
		public:
			ChainLatch() {}
			ChainLatch(const LatchSettings& s, const LatchLevels& l) : s_(s), lv_(l) {}

			const LatchSettings& Settings() const { return s_; }
			const LatchLevels& Levels() const { return lv_; }
			const LatchStats& Stats() const { return stats_; }
			const LatchOutput& Last() const { return last_; }

			// One evaluation of this axis. MILESTONE SKELETON: reports UNKNOWN; the state machine follows in the next commit.
			LatchOutput Step(const FieldEvidence& ev, const EvalContext& ctx)
			{
				++stats_.evaluations;
				last_ = LatchOutput();
				last_.reasonBits = ev.reason;
				last_.timeUs = ctx.timeUs;
				return last_;
			}

		private:
			LatchSettings s_;
			LatchLevels lv_;
			LatchStats stats_;
			LatchOutput last_;
		};
	}
}
