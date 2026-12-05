// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Test-only helpers shared by SourceIdStageS2Tests.cpp and SourceIdStageS3Tests.cpp (LS-IN-SIDT1):
//   - A14: the W1 (bfd055d1f) DescaleVerifier / PowerProbe parity block that both default-OFF tests carried as a verbatim copy
//     (S2 test 1, S3 test 7). One implementation, the same asserts, called once per snapshot by each test.
//   - A7: inside it, the old "1-ULP negative control" is relabelled as what it is (a fixture check that MemEq resolves one ULP; it
//     touches no production code) and a real negative control is added: the W1 reference run on a copy of the SAME lines with one
//     code added to one sample per line no longer matches the live result, so the parity asserts can see a one-code input change.
//   - A10: an independent reference of the empirical-floor estimate (written from the ChainEdgeStats.h contract with std::sort, not
//     by calling production), so the estimator's reported floor is checked exactly instead of inside a +-30 % band.
#include "CppUnitTest.h"

#include "W1DescaleRef.h"

#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainCommon.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainLines.h>
#include <VP-V/modules/input/source_analysis/identity/chain/DescaleVerifier.h>
#include <VP-V/modules/input/source_analysis/identity/chain/PowerProbe.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace Tests
{
	namespace SidStageSupport
	{
		namespace C = SourceIdentity::Chain;
		using Microsoft::VisualStudio::CppUnitTestFramework::Assert;

		// ---- A10: independent empirical-floor reference -----------------------------------------------------------------------
		// Contract (ChainEdgeStats.h EstimateEmpiricalFloor, default EdgeStatsSettings): per line, consecutive kSegPx-sample segments
		// from the line start (a tail shorter than 5 samples is skipped); per segment the second differences d_i = y[i-1] - 2 y[i] +
		// y[i+1] for i = start+1 .. end-2; sigma_seg = 1.4826 * MAD(d) / sqrt(6) with the mean-of-middle median for even counts;
		// segments with MAD == 0 (exactly flat) are skipped; the floor is the interpolated 1/4 quantile of sigma_seg over all
		// segments of all lines, clamped below at the theoretical step / sqrt(12) (also returned when no segment survives).
		inline double MedianMeanOfMiddleSorted(std::vector<double>& v)
		{
			std::sort(v.begin(), v.end());
			const size_t n = v.size();
			if (n % 2 == 1)
				return v[n / 2];
			return 0.5 * (v[n / 2 - 1] + v[n / 2]);
		}

		inline double EmpiricalFloorReference(const C::LineSet& ls, double stepCodes)
		{
			const double theo = stepCodes / std::sqrt(12.0);
			const int segLen = C::kSegPx;
			std::vector<double> sigmas;
			std::vector<double> d;
			for (int li = 0; li < ls.count; ++li)
			{
				const double* y = ls.Line(li);
				for (int start = 0; start < ls.length; start += segLen)
				{
					const int end = (std::min)(start + segLen, ls.length);
					if (end - start < 5)
						continue;
					d.clear();
					for (int i = start + 1; i + 1 < end; ++i)
						d.push_back(y[i - 1] - 2.0 * y[i] + y[i + 1]);
					if (d.size() < 3)
						continue;
					const double med = MedianMeanOfMiddleSorted(d);
					for (size_t k = 0; k < d.size(); ++k)
						d[k] = std::fabs(d[k] - med);
					const double mad = MedianMeanOfMiddleSorted(d);
					if (!(mad > 0.0))
						continue;
					sigmas.push_back((RobustStats::kMadToSigma * mad) / std::sqrt(6.0));
				}
			}
			if (sigmas.empty())
				return theo;
			std::sort(sigmas.begin(), sigmas.end());
			const double pos = 0.25 * static_cast<double>(sigmas.size() - 1);
			const size_t lo = static_cast<size_t>(std::floor(pos));
			const size_t hi = lo + 1 < sigmas.size() ? lo + 1 : lo;
			const double f = pos - static_cast<double>(lo);
			const double quiet = sigmas[lo] + f * (sigmas[hi] - sigmas[lo]);
			return quiet < theo ? theo : quiet;
		}

		// The reference on one axis of a snapshot.
		inline double EmpiricalFloorReferenceOf(const C::LineSnapshot& snap, int axis, double stepCodes)
		{
			C::LineSet ls;
			Assert::IsTrue(C::ToLineSet(snap, axis, ls), L"fixture: snapshot converts to a LineSet");
			return EmpiricalFloorReference(ls, stepCodes);
		}

		// Physical bracket for a floor measured on integer codes carrying Gaussian noise of per-sample sigma `trueSigma` (generator
		// sigma combined with the 1/12 rounding variance). The second differences have sd sqrt(6) * trueSigma, so their continuous
		// MAD is m = sqrt(6) * trueSigma / 1.4826; on integer codes the segment MAD sits on the integer lattice around m, so the
		// estimate lies between the lattice points floor(m) and ceil(m) mapped back through 1.4826 / sqrt(6).
		inline void IntegerCodeFloorBracket(double trueSigma, double& lo, double& hi)
		{
			const double unit = RobustStats::kMadToSigma / std::sqrt(6.0);
			const double m = std::sqrt(6.0) * trueSigma / RobustStats::kMadToSigma;
			lo = std::floor(m) * unit - 1e-9;
			hi = std::ceil(m) * unit + 1e-9;
		}

		// ---- A14 / A7: live vs frozen-W1 DescaleVerifier + PowerProbe parity on one snapshot --------------------------------
		// The verifiers persist across snapshots (the live ones carry SID-OPT scratch / workspace caches, which is what the parity
		// check exercises), so a test keeps ONE rig for its whole sequence.
		struct W1ParityRig
		{
			C::DescaleVerifier liveVerifier;
			W1DescaleRef::DescaleVerifierW1 w1Verifier;
			C::DescaleVerifier liveProbeVerifier;
			W1DescaleRef::DescaleVerifierW1 w1ProbeVerifier;
			C::PowerProbe::Workspace probeWs[2];
			bool checkedControls = false;   // the A7 fixture check + input-perturbation control ran (once per rig)
		};

		inline void AssertCandidateMatchesW1(const C::CandidateResult& a, const C::CandidateResult& b)
		{
			Assert::AreEqual(b.valid, a.valid);
			Assert::AreEqual(b.exactDone, a.exactDone);
			Assert::IsTrue(W1DescaleRef::MemEq(a.reason, b.reason));
			Assert::IsTrue(W1DescaleRef::MemEq(a.nProposed, b.nProposed));
			Assert::IsTrue(W1DescaleRef::MemEq(a.n, b.n));
			Assert::IsTrue(W1DescaleRef::MemEq(a.kernel, b.kernel));
			Assert::IsTrue(W1DescaleRef::MemEq(a.family, b.family));
			Assert::IsTrue(W1DescaleRef::MemEq(a.phase, b.phase));
			Assert::IsTrue(W1DescaleRef::MemEq(a.stat, b.stat));
			Assert::IsTrue(W1DescaleRef::MemEq(a.coarseStat, b.coarseStat));
			Assert::IsTrue(W1DescaleRef::MemEq(a.kernelMargin, b.kernelMargin));
			Assert::IsTrue(W1DescaleRef::MemEq(a.familyMargin, b.familyMargin));
			Assert::IsTrue(W1DescaleRef::MemEq(a.kernelMask, b.kernelMask));
			for (int ki = 0; ki < C::kKernelCount; ++ki)
				Assert::IsTrue(W1DescaleRef::MemEq(a.kernelT[ki], b.kernelT[ki]));
			Assert::IsTrue(W1DescaleRef::MemEq(a.floorCodes, b.floorCodes));
			Assert::IsTrue(W1DescaleRef::MemEq(a.baselineMedian, b.baselineMedian));
			Assert::IsTrue(W1DescaleRef::MemEq(a.lineCount, b.lineCount));
			Assert::IsTrue(W1DescaleRef::MemEq(a.segCount, b.segCount));
			Assert::AreEqual(b.lineStat.size(), a.lineStat.size());
			Assert::AreEqual(b.lineBase.size(), a.lineBase.size());
			Assert::AreEqual(b.lineRms.size(), a.lineRms.size());
			Assert::AreEqual(b.segSum.size(), a.segSum.size());
			Assert::AreEqual(b.segRows.size(), a.segRows.size());
			Assert::AreEqual(b.segStat.size(), a.segStat.size());
			Assert::AreEqual(b.segBase.size(), a.segBase.size());
			for (size_t li = 0; li < a.lineStat.size(); ++li)
			{
				Assert::IsTrue(W1DescaleRef::MemEq(a.lineStat[li], b.lineStat[li]));
				Assert::IsTrue(W1DescaleRef::MemEq(a.lineBase[li], b.lineBase[li]));
				Assert::IsTrue(W1DescaleRef::MemEq(a.lineRms[li], b.lineRms[li]));
			}
			for (size_t si = 0; si < a.segStat.size(); ++si)
			{
				Assert::IsTrue(W1DescaleRef::MemEq(a.segSum[si], b.segSum[si]));
				Assert::IsTrue(W1DescaleRef::MemEq(a.segRows[si], b.segRows[si]));
				Assert::IsTrue(W1DescaleRef::MemEq(a.segStat[si], b.segStat[si]));
				Assert::IsTrue(W1DescaleRef::MemEq(a.segBase[si], b.segBase[si]));
			}
		}

		// A7 controls, run once per rig on the first axis with an exact candidate.
		inline void RunW1ParityControls(const C::LineSet& ls, const int* cands, const C::VerifyOptions& opt,
			const C::VerifyResult& vrLive, const C::ProbeResult& prLive)
		{
			size_t exactIdx = vrLive.candidates.size();
			for (size_t ci = 0; ci < vrLive.candidates.size(); ++ci)
			{
				if (vrLive.candidates[ci].exactDone)
				{
					exactIdx = ci;
					break;
				}
			}
			Assert::IsTrue(exactIdx < vrLive.candidates.size(), L"fixture: an exact candidate exists for the controls");
			const C::CandidateResult& ex = vrLive.candidates[exactIdx];

			// FIXTURE CHECK (relabelled, A7): MemEq resolves a single ULP. It compares the live values with their own nextafter, so it
			// proves only that the comparison operator is bit-exact; it is not a production negative control.
			Assert::IsFalse(W1DescaleRef::MemEq(ex.stat, std::nextafter(ex.stat, ex.stat + 1.0)), L"fixture: MemEq resolves 1 ULP (stat)");
			Assert::IsFalse(W1DescaleRef::MemEq(ex.floorCodes, std::nextafter(ex.floorCodes, ex.floorCodes + 1.0)),
				L"fixture: MemEq resolves 1 ULP (floorCodes)");
			Assert::IsFalse(W1DescaleRef::MemEq(prLive.stat, std::nextafter(prLive.stat, prLive.stat + 1.0)),
				L"fixture: MemEq resolves 1 ULP (probe stat)");

			// NEGATIVE CONTROL (A7): the frozen W1 verifier on the SAME lines with one code added to the middle sample of every line.
			// A production change that moved the verifier's output by as much as a one-code input change would be caught: the parity
			// asserts above compare exactly this candidate list. A fresh W1 instance keeps the rig's caches untouched.
			C::LineSet bumped = ls;
			for (int li = 0; li < bumped.count; ++li)
				bumped.Line(li)[bumped.length / 2] += 1.0;
			W1DescaleRef::DescaleVerifierW1 w1Bumped;
			C::VerifyResult vrBumped;
			Assert::IsTrue(w1Bumped.Evaluate(bumped, cands, 3, opt, vrBumped));
			Assert::AreEqual(vrLive.candidates.size(), vrBumped.candidates.size());
			int statDiffers = 0;
			for (size_t ci = 0; ci < vrLive.candidates.size(); ++ci)
			{
				if (vrLive.candidates[ci].exactDone && vrBumped.candidates[ci].exactDone &&
					!W1DescaleRef::MemEq(vrLive.candidates[ci].stat, vrBumped.candidates[ci].stat))
					++statDiffers;
			}
			Assert::IsTrue(statDiffers > 0, L"negative control: a one-code change per line breaks the live-vs-W1 stat match");
		}

		// One snapshot, both axes: live DescaleVerifier / PowerProbe (with workspace) against the verbatim W1 copies, byte for byte.
		inline void AssertLiveMatchesW1OnSnapshot(W1ParityRig& rig, const C::LineSnapshot& snap, const int candsAxis[2][3])
		{
			const C::VerifyOptions defVerifyOpt; // all S3/SID-OPT switches OFF by default
			Assert::IsFalse(defVerifyOpt.p3TwoPass);
			const C::ProbeSettings defProbeSet;
			const int step = C::DetectStepCodes(snap);
			const double floorCodes = static_cast<double>(step) / std::sqrt(12.0);
			for (int axis = 0; axis < 2; ++axis)
			{
				C::LineSet ls;
				Assert::IsTrue(C::ToLineSet(snap, axis, ls));

				C::VerifyResult vrLive, vrW1;
				Assert::IsTrue(rig.liveVerifier.Evaluate(ls, candsAxis[axis], 3, defVerifyOpt, vrLive));
				Assert::IsTrue(rig.w1Verifier.Evaluate(ls, candsAxis[axis], 3, defVerifyOpt, vrW1));
				Assert::IsTrue(W1DescaleRef::MemEq(vrLive.reason, vrW1.reason),
					L"MED-2: VerifyResult::reason must match verbatim bfd055d1f W1 byte-for-byte");
				Assert::AreEqual(vrW1.candidates.size(), vrLive.candidates.size());

				int exactCount = 0;
				for (size_t ci = 0; ci < vrLive.candidates.size(); ++ci)
				{
					const C::CandidateResult& a = vrLive.candidates[ci];
					AssertCandidateMatchesW1(a, vrW1.candidates[ci]);
					if (a.exactDone)
					{
						++exactCount;
						Assert::IsTrue(!a.lineStat.empty() && !a.segStat.empty());
					}
				}
				Assert::IsTrue(exactCount >= 1, L"MED-2: at least one candidate must complete exact stage");

				C::ProbeResult prLive, prW1;
				const double stepD = static_cast<double>(step);
				Assert::IsTrue(C::PowerProbe::Run(rig.liveProbeVerifier, ls, floorCodes, stepD, defProbeSet, prLive, &rig.probeWs[axis]));
				Assert::IsTrue(W1DescaleRef::PowerProbeW1::Run(rig.w1ProbeVerifier, ls, floorCodes, stepD, defProbeSet, prW1));
				Assert::AreEqual(prW1.ran, prLive.ran);
				Assert::AreEqual(prW1.seen, prLive.seen);
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.stat, prW1.stat));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.gatedLines, prW1.gatedLines));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.reason, prW1.reason));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.meanCode, prW1.meanCode));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.medianLineStd, prW1.medianLineStd));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.syntheticAxisLen, prW1.syntheticAxisLen));
				Assert::IsTrue(W1DescaleRef::MemEq(prLive.syntheticLength, prW1.syntheticLength));

				if (!rig.checkedControls)
				{
					RunW1ParityControls(ls, candsAxis[axis], defVerifyOpt, vrLive, prLive);
					rig.checkedControls = true;
				}
			}
		}
	}
}
