/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Source-ID consensus (input.source_analysis (identity/)): agreement latches after the dwell, disagreement
// holds, flapping votes do not flap the state, stale votes are ignored, the safety veto is
// immediate, the Indicator port is the only stamp path (per axis), the net's trust profile,
// minHold, the ABR dwell, discontinuity, and determinism.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/SourceIdConsensus.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdVote.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SourceIdCons
	{
		using SourceIdentity::Consensus;
		using SourceIdentity::Field;
		using SourceIdentity::Result;
		using SourceIdentity::Vote;
		using SourceIdentity::VoterId;

		struct MockPort : SourceIdentity::IndicatorPort
		{
			std::vector<std::pair<int, uint64_t>> calls;
			std::vector<std::string> causes;
			void AdvanceRebase(int axis, uint64_t fromSeq, const char* cause) override
			{
				calls.push_back(std::make_pair(axis, fromSeq));
				causes.push_back(cause);
			}
			int Count(int axis) const
			{
				int n = 0;
				for (size_t i = 0; i < calls.size(); ++i)
					if (calls[i].first == axis)
						++n;
				return n;
			}
		};

		inline Vote AxisVote(VoterId voter, double rH, double rV, double conf, int64_t t, bool veto = false)
		{
			Vote v;
			v.voter = voter;
			v.h.ratioH = rH;
			v.h.ratioV = rV;
			SourceIdentity::SetField(v, Field::AxisH, conf);
			SourceIdentity::SetField(v, Field::AxisV, conf);
			v.evidenceTimeUs = t;
			v.evidenceSeq = static_cast<uint64_t>(t / 1000);
			v.safetyVeto = veto;
			return v;
		}

		inline Vote KernelVote(int kernel, double conf, int64_t t)
		{
			Vote v;
			v.voter = VoterId::ClassicalKernel;
			v.h.kernel = kernel;
			SourceIdentity::SetField(v, Field::Kernel, conf);
			v.evidenceTimeUs = t;
			return v;
		}

		inline bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

		// A scripted run whose votes are submitted in forward or reverse order within each tick.
		inline std::string RunScript(bool reverse)
		{
			Consensus c;
			MockPort port;
			std::string trace;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 30000000; t += 500000)
			{
				std::vector<Vote> votes;
				votes.push_back(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				votes.push_back(AxisVote(VoterId::IdNet, t < 8000000 ? 0.75 : 0.5, t < 8000000 ? 0.75 : 0.5, 0.9, t));
				if (t >= 5000000)
					votes.push_back(KernelVote(2, 0.8, t));
				SourceIdentity::ClassicalReading rd;
				rd.reading = true;
				rd.bitrateQuality = 0.6;
				rd.timeUs = t;
				votes.push_back(SourceIdentity::BitrateQualityVote(rd, SourceIdentity::VoteSettings()));
				if (reverse)
					std::reverse(votes.begin(), votes.end());
				for (size_t i = 0; i < votes.size(); ++i)
					c.Submit(votes[i]);
				trace += c.Evaluate(++seq, t, &port).Serialize();
				trace += '\n';
			}
			for (size_t i = 0; i < port.calls.size(); ++i)
				trace += std::to_string(port.calls[i].first) + ":" + std::to_string(port.calls[i].second) + ":" + port.causes[i] + ";";
			return trace;
		}
	}

	TEST_CLASS(SourceIdConsensusTests)
	{
	public:
		TEST_METHOD(AgreeingVotesLatchAfterDwellNotBefore)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			int64_t changeAt = -1;
			for (int64_t t = 0; t <= 6000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				const Result r = c.Evaluate(++seq, t, &port);
				if (r.Changed(Field::AxisH) && changeAt < 0)
					changeAt = t;
			}
			Assert::IsTrue(changeAt == 3000000, L"the change latches exactly when the dwell has elapsed");
			Assert::IsTrue(c.Current().ratioH == 0.5 && c.Current().ratioV == 0.5, L"both axes took the ratio");
			Assert::AreEqual(1, port.Count(0));
			Assert::AreEqual(1, port.Count(1));
		}

		TEST_METHOD(DisagreementHoldsTheCurrentValue)
		{
			using namespace SourceIdCons;
			Consensus c;
			uint64_t seq = 0;
			Result last;
			for (int64_t t = 0; t <= 10000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				c.Submit(AxisVote(VoterId::IdNet, 0.75, 0.75, 0.9, t));
				last = c.Evaluate(++seq, t);
				Assert::IsTrue(last.changedMask == 0, L"no change while the voters disagree");
			}
			Assert::IsTrue(c.Current().ratioH == 1.0, L"still native");
			Assert::IsTrue(Has(last.field[0].reason, "disagreement"), L"held for disagreement");
			Assert::IsTrue(last.field[0].held);
		}

		TEST_METHOD(FlappingVoteProducesAtMostOneChange)
		{
			using namespace SourceIdCons;
			Consensus c;
			uint64_t seq = 0;
			int changes = 0;
			for (int64_t t = 0; t <= 60000000; t += 500000)
			{
				const double ratio = ((t / 1000000) % 2 == 0) ? 0.5 : 0.75;
				c.Submit(AxisVote(VoterId::ClassicalResolution, ratio, ratio, 0.9, t));
				if (c.Evaluate(++seq, t).Changed(Field::AxisH))
					++changes;
			}
			Assert::IsTrue(changes <= 1, L"a flapping voter does not flap the state");
		}

		TEST_METHOD(StaleVotesAreIgnored)
		{
			using namespace SourceIdCons;
			Consensus c;
			c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, 0));
			c.Evaluate(1, 0);
			// Not refreshed: at 10 s the vote is older than the classical voter's maximum evidence age.
			const Result r = c.Evaluate(2, 10000000);
			Assert::IsTrue(r.changedMask == 0, L"a stale vote cannot change the state");
			Assert::IsTrue(r.field[0].reason == "held: stale");
			Assert::IsTrue(r.field[0].stale == 1);
			Assert::IsTrue(c.Current().ratioH == 1.0);
		}

		TEST_METHOD(SafetyVetoSetsNativeAtOnceBypassingDwellAndHold)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 3000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			Assert::IsTrue(c.Current().ratioH == 0.5, L"re-based state established");
			// 0.5 s later, well inside the 10 s minimum hold: detail above the re-based size.
			c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, 3500000, true));
			const Result r = c.Evaluate(++seq, 3500000, &port);
			Assert::IsTrue(c.Current().ratioH == 1.0 && c.Current().ratioV == 1.0, L"native at once");
			Assert::IsTrue(r.Changed(Field::AxisH) && r.Changed(Field::AxisV));
			Assert::IsTrue(Has(r.field[0].reason, "safety veto"));
			Assert::AreEqual(2, port.Count(0));
			Assert::AreEqual(2, port.Count(1));
			Assert::IsTrue(c.GetStats().vetoes == 2);
		}

		TEST_METHOD(SafetyVetoFromAnotherVoterIsIgnored)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			// Converge to 0.5 first so a real veto would visibly revert the ratio to 1.0.
			for (int64_t t = 0; t <= 6000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			Assert::IsTrue(c.Current().ratioH == 0.5 && c.Current().ratioV == 0.5, L"precondition: locked at 0.5");
			// The net must not be able to veto the locked ratio.
			c.Submit(AxisVote(VoterId::IdNet, 0.5, 0.5, 0.9, 6500000, true));
			const Result r = c.Evaluate(++seq, 6500000, &port);
			Assert::IsTrue(c.Current().ratioH == 0.5 && c.Current().ratioV == 0.5, L"non-safety voter must not veto 0.5");
			Assert::IsTrue(!Has(r.field[0].reason, "safety veto"));
			Assert::AreEqual(uint64_t(0), c.GetStats().vetoes, L"veto count must stay 0");
		}

		TEST_METHOD(AnHOnlyChangeRebasesAxisZeroOnceAndNeverAxisOne)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 6000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 1.0, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			Assert::IsTrue(c.Current().ratioH == 0.5 && c.Current().ratioV == 1.0);
			Assert::AreEqual(1, port.Count(0));
			Assert::AreEqual(0, port.Count(1));
			Assert::IsTrue(port.causes.size() == 1 && port.causes[0] == "ratio");
		}

		TEST_METHOD(AKernelChangeRebasesItsAxis)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 8000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 1.0, 0.9, t));
				if (t >= 4000000)
					c.Submit(KernelVote(2, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			Assert::IsTrue(c.Current().kernel == 2, L"kernel latched");
			Assert::AreEqual(2, port.Count(0));       // the ratio change, then the kernel change
			Assert::AreEqual(0, port.Count(1));       // the native axis has no kernel to undo
			Assert::IsTrue(port.causes.back() == "kernel");
		}

		TEST_METHOD(NetKernelBelowItsMinimumConfidenceAbstains)
		{
			using namespace SourceIdCons;
			SourceIdentity::NetReading n;
			n.valid = true;
			n.kernel = 3;
			n.kernelConf = 0.8;
			const SourceIdentity::VoteSettings s;
			Assert::IsTrue((SourceIdentity::IdNetVote(n, s).fieldMask & SourceIdentity::FieldBit(Field::Kernel)) == 0u);
			n.kernelConf = 0.95;
			const Vote v = SourceIdentity::IdNetVote(n, s);
			Assert::IsTrue((v.fieldMask & SourceIdentity::FieldBit(Field::Kernel)) != 0u);
			Assert::IsTrue(v.h.kernel == 3);
		}

		TEST_METHOD(NetQualityTierIgnoredAndCodecTrustCapped)
		{
			using namespace SourceIdCons;
			SourceIdentity::NetReading n;
			n.valid = true;
			n.qualityTier = 2;
			n.qualityConf = 0.95;
			n.codec = SourceIdentity::CodecClass::Av1;
			n.codecConf = 0.9;
			const Vote v = SourceIdentity::IdNetVote(n, SourceIdentity::VoteSettings());
			Assert::IsTrue((v.fieldMask & SourceIdentity::FieldBit(Field::Quality)) == 0u, L"bitrate-tier head abstains by default");
			Assert::IsTrue((v.fieldMask & SourceIdentity::FieldBit(Field::Codec)) != 0u);
			Assert::IsTrue(v.confidence[static_cast<int>(Field::Codec)] <= 0.25 + 1e-12, L"codec trust is capped");
		}

		TEST_METHOD(MinHoldAfterChangeBlocksASecondChange)
		{
			using namespace SourceIdCons;
			Consensus c;
			uint64_t seq = 0;
			int64_t secondAt = -1;
			std::string reasonAt12;
			for (int64_t t = 0; t <= 14000000; t += 500000)
			{
				const double ratio = t < 3500000 ? 0.5 : 0.75;
				c.Submit(AxisVote(VoterId::ClassicalResolution, ratio, ratio, 0.9, t));
				const Result r = c.Evaluate(++seq, t);
				if (t == 12500000)
					reasonAt12 = r.field[0].reason;
				if (t > 3000000 && r.Changed(Field::AxisH) && secondAt < 0)
					secondAt = t;
			}
			Assert::IsTrue(reasonAt12 == "held: min hold", L"dwell is over but the minimum hold still blocks");
			Assert::IsTrue(secondAt == 13000000, L"the second change waits for the minimum hold after the first (3 s + 10 s)");
			Assert::IsTrue(c.Current().ratioH == 0.75);
		}

		TEST_METHOD(AnAbrBoundaryShortensTheDwell)
		{
			using namespace SourceIdCons;
			SourceIdentity::AbrEvent e;
			e.timeUs = 0;
			Consensus withAbr;
			withAbr.NoteAbrBoundary(e);
			Consensus without;
			int64_t abrAt = -1, plainAt = -1;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 4000000; t += 500000)
			{
				const Vote v = AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t);
				withAbr.Submit(v);
				without.Submit(v);
				++seq;
				if (withAbr.Evaluate(seq, t).Changed(Field::AxisH) && abrAt < 0) abrAt = t;
				if (without.Evaluate(seq, t).Changed(Field::AxisH) && plainAt < 0) plainAt = t;
			}
			Assert::IsTrue(abrAt == 500000, L"a rendition switch is sudden: the short dwell applies");
			Assert::IsTrue(plainAt == 3000000, L"without a boundary the normal dwell applies");
		}

		TEST_METHOD(DiscontinuityResetsWithoutEmittingStamps)
		{
			using namespace SourceIdCons;
			Consensus c;
			MockPort port;
			uint64_t seq = 0;
			for (int64_t t = 0; t <= 3000000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			const size_t before = port.calls.size();
			Assert::IsTrue(before == 2);
			c.Discontinuity(99);
			Assert::IsTrue(c.Current().ratioH == 1.0 && c.Current().ratioV == 1.0, L"back to native");
			const Result r = c.Evaluate(100, 3500000, &port);
			Assert::IsTrue(r.field[0].reason == "no votes", L"the old votes were dropped");
			Assert::IsTrue(port.calls.size() == before, L"consensus emits no stamp for a discontinuity");
			Assert::IsTrue(c.LastDiscontinuitySeq() == 99);
			Assert::IsTrue(c.GetStats().discontinuities == 1);
		}

		TEST_METHOD(SameVotesTwiceGiveTheSameTrace)
		{
			using namespace SourceIdCons;
			const std::string a = RunScript(false);
			const std::string b = RunScript(false);
			Assert::IsTrue(a == b);
			Assert::IsTrue(Has(a, "rebase(0,"), L"the script exercises a real change");
		}

		TEST_METHOD(VoteSubmissionOrderWithinATickDoesNotMatter)
		{
			using namespace SourceIdCons;
			Assert::IsTrue(RunScript(false) == RunScript(true));
		}

		// M2 Red-Team proving test: blockClassicalAloneEntry = true MUST also block classical-only steps
		// LOWER from an already-latched upscaled state (e.g. 0.5 -> 0.25, the harmful re-base direction),
		// while NEVER blocking classical-only steps HIGHER / releases (0.5 -> 0.75 -> 1.0), and ALWAYS
		// allowing 0.5 -> 0.25 when corroborated by a Chain witness — with a same-input negative control
		// (blockClassicalAloneEntry = false) proving the exact same vote sequence DOES step 0.5 -> 0.25!
		TEST_METHOD(M2BlockClassicalAloneAlsoHoldsStepLowerAndAllowsStepHigherOrChainWitness)
		{
			using namespace SourceIdCons;

			auto runLatchThenTarget = [](bool blockClassicalAlone, double targetRatio, bool includeChainOnSecondLeg,
				double& outRatioH, double& outRatioV, uint64_t& outBlocked, Result& outLast) {
				SourceIdentity::Settings s;
				s.blockClassicalAloneEntry = blockClassicalAlone;
				Consensus c(s);
				MockPort port;
				uint64_t seq = 0;

				// Leg 1 (t = 0..4.0 s): Joint Classical + Chain establishes latched 0.5 x 0.5.
				for (int64_t t = 0; t <= 4000000; t += 500000)
				{
					c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
					c.Submit(AxisVote(VoterId::Chain, 0.5, 0.5, 0.9, t));
					c.Evaluate(++seq, t, &port);
				}
				Assert::AreEqual(0.5, c.Current().ratioH, 1e-9, L"fixture: leg 1 latched H=0.5");
				Assert::AreEqual(0.5, c.Current().ratioV, 1e-9, L"fixture: leg 1 latched V=0.5");

				// Capture cumulative counter after Leg 1 (tick 0 of Leg 1 legitimately blocks classical-only while
				// Chain builds its N4 chainMinDistinctEvaluations = 2 streak) so Leg 2 counts are isolated cleanly.
				const uint64_t blockedBeforeLeg2 = c.GetStats().classicalOnlyBlocked;

				// When Chain corroborates Leg 2, prime its 1st distinct evaluation at t = 14.5 s so its 2nd distinct
				// evaluation at t = 15.0 s satisfies N4 (chainMinDistinctEvaluations = 2) on the first Leg 2 tick.
				if (includeChainOnSecondLeg)
				{
					c.Submit(AxisVote(VoterId::Chain, targetRatio, targetRatio, 0.9, 14500000));
					c.Evaluate(++seq, 14500000, &port);
				}

				// Leg 2 (t = 15.0..22.0 s): past minHoldAfterChangeUs (10 s) and past old Chain maxEvidenceAgeUs (10 s).
				for (int64_t t = 15000000; t <= 22000000; t += 500000)
				{
					c.Submit(AxisVote(VoterId::ClassicalResolution, targetRatio, targetRatio, 0.9, t));
					if (includeChainOnSecondLeg)
						c.Submit(AxisVote(VoterId::Chain, targetRatio, targetRatio, 0.9, t));
					outLast = c.Evaluate(++seq, t, &port);
				}
				outRatioH = c.Current().ratioH;
				outRatioV = c.Current().ratioV;
				outBlocked = c.GetStats().classicalOnlyBlocked - blockedBeforeLeg2;
			};

			// 1. Protected (blockClassicalAloneEntry = true): classical-only step LOWER (0.5 -> 0.25) MUST BE HELD!
			double protH = 0.0, protV = 0.0;
			uint64_t protBlocked = 0;
			Result protLast;
			runLatchThenTarget(true, 0.25, false, protH, protV, protBlocked, protLast);
			Assert::AreEqual(0.5, protH, 1e-9, L"M2: classical-only step lower 0.5 -> 0.25 must stay held at 0.5 on H");
			Assert::AreEqual(0.5, protV, 1e-9, L"M2: classical-only step lower 0.5 -> 0.25 must stay held at 0.5 on V");
			Assert::IsTrue(protBlocked > 0, L"M2: classicalOnlyBlocked counter incremented visibly");
			Assert::IsTrue(protLast.field[0].held, L"M2: H field explicitly marked held");
			Assert::IsTrue(Has(protLast.field[0].reason, "classical only"), L"M2: reason visibly reports classical only");

			// 2. Mandatory Rule 3 Negative Control on EXACT SAME vote sequence (blockClassicalAloneEntry = false):
			//    classical-only DOES step lower from 0.5 to 0.25!
			double naiveH = 0.0, naiveV = 0.0;
			uint64_t naiveBlocked = 0;
			Result naiveLast;
			runLatchThenTarget(false, 0.25, false, naiveH, naiveV, naiveBlocked, naiveLast);
			Assert::AreEqual(0.25, naiveH, 1e-9, L"negative control: unprotected consensus steps lower 0.5 -> 0.25 on classical-only");
			Assert::AreEqual(0.25, naiveV, 1e-9, L"negative control: unprotected consensus steps lower 0.5 -> 0.25 on V");
			Assert::AreEqual(uint64_t(0), naiveBlocked);

			// 3. Contrast control (a): classical-only step HIGHER (0.5 -> 0.75) and release to native (0.5 -> 1.0)
			//    are NEVER blocked even when blockClassicalAloneEntry = true!
			double upH = 0.0, upV = 0.0;
			uint64_t upBlocked = 0;
			Result upLast;
			runLatchThenTarget(true, 0.75, false, upH, upV, upBlocked, upLast);
			Assert::AreEqual(0.75, upH, 1e-9, L"contrast control: classical-only step higher 0.5 -> 0.75 is never blocked");
			Assert::AreEqual(0.75, upV, 1e-9);
			Assert::AreEqual(uint64_t(0), upBlocked);

			double natH = 0.0, natV = 0.0;
			uint64_t natBlocked = 0;
			Result natLast;
			runLatchThenTarget(true, 1.0, false, natH, natV, natBlocked, natLast);
			Assert::AreEqual(1.0, natH, 1e-9, L"contrast control: classical-only release to native 0.5 -> 1.0 is never blocked");
			Assert::AreEqual(1.0, natV, 1e-9);
			Assert::AreEqual(uint64_t(0), natBlocked);

			// 4. Contrast control (b): stepping LOWER (0.5 -> 0.25) WITH a Chain witness IS allowed!
			double chainH = 0.0, chainV = 0.0;
			uint64_t chainBlocked = 0;
			Result chainLast;
			runLatchThenTarget(true, 0.25, true, chainH, chainV, chainBlocked, chainLast);
			Assert::AreEqual(0.25, chainH, 1e-9, L"contrast control: 0.5 -> 0.25 WITH Chain witness is allowed");
			Assert::AreEqual(0.25, chainV, 1e-9);
			Assert::AreEqual(uint64_t(0), chainBlocked);
		}

		// AUD02-G09: Backwards timestamp jump invalidates future-timestamped votes, clears abrSeen_,
		// and resets minHoldAfterChangeUs / candSinceUs so fresh votes promote without deadlock.
		BEGIN_TEST_METHOD_ATTRIBUTE(BackwardsTimestampJumpClearsStaleAbrAndMinHoldDeadlock)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BackwardsTimestampJumpClearsStaleAbrAndMinHoldDeadlock)
		{
			using namespace SourceIdCons;

			Consensus c;
			MockPort port;
			uint64_t seq = 0;

			// Latch 0.5 at t = 103.5 s (dwell = 3.0 s from t = 100.5 s).
			for (int64_t t = 100500000; t <= 103500000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				c.Evaluate(++seq, t, &port);
			}
			Assert::AreEqual(0.5, c.Current().ratioH, 1e-9, L"fixture: latched 0.5 at t = 103.5 s");

			// Record an ABR boundary at t = 104 s and seed candidate 0.75 at t = 114 s.
			SourceIdentity::AbrEvent abr;
			abr.direction = SourceIdentity::AbrDirection::Drop;
			abr.timeUs = 104000000;
			c.NoteAbrBoundary(abr);
			c.Submit(AxisVote(VoterId::ClassicalResolution, 0.75, 0.75, 0.9, 114000000));
			const Result rSeed = c.Evaluate(++seq, 114000000, &port);
			Assert::IsTrue(rSeed.field[0].held, L"fixture: candidate 0.75 is pending dwell at 114 s");

			// Jump backwards to t = 5.0 s: the 114 s vote must be treated as non-fresh (stale) and abrSeen_ cleared.
			const Result rBack = c.Evaluate(++seq, 5000000, &port);
			Assert::AreEqual(1, rBack.field[0].stale, L"114 s vote is non-fresh after backwards jump to 5.0 s");
			Assert::IsTrue(Has(rBack.field[0].reason, "stale"), L"stale hold reported on backwards jump");

			// Submit fresh 0.667 votes from t = 5.0 s..8.1 s:
			// At t = 6.0 s (1.0 s > abrDwellUs 0.5 s), abrSeen_ was cleared so it must NOT fast-promote.
			for (int64_t t = 5000000; t <= 7500000; t += 500000)
			{
				c.Submit(AxisVote(VoterId::ClassicalResolution, 0.667, 0.667, 0.9, t));
				const Result rMid = c.Evaluate(++seq, t, &port);
				if (t == 6000000)
				{
					Assert::AreEqual(0.5, c.Current().ratioH, 1e-9,
						L"abrSeen_ cleared on backwards jump: t = 6.0 s does not fast-promote");
					Assert::IsTrue(Has(rMid.field[0].reason, "dwell"), L"normal dwell applies at t = 6.0 s");
				}
			}
			// At t = 8.1 s (3.1 s >= dwellUs 3.0 s), 0.667 promotes cleanly without 115 s minHold/candSinceUs deadlock.
			c.Submit(AxisVote(VoterId::ClassicalResolution, 0.667, 0.667, 0.9, 8100000));
			const Result rProm = c.Evaluate(++seq, 8100000, &port);
			Assert::IsTrue(rProm.Changed(Field::AxisH), L"fresh 0.667 votes promote at t = 8.1 s without deadlock");
			Assert::AreEqual(0.667, c.Current().ratioH, 1e-9);
			Assert::AreEqual(0.667, c.Current().ratioV, 1e-9);

			// Negative control (monotonic time): identical latch at t = 103.5 s, submitting 0.667 monotonically
			// at t = 104.5..107.6 s (< 103.5 s + 10 s minHoldAfterChangeUs) is blocked by minHold.
			Consensus cMono;
			MockPort portMono;
			uint64_t seqMono = 0;
			for (int64_t t = 100500000; t <= 103500000; t += 500000)
			{
				cMono.Submit(AxisVote(VoterId::ClassicalResolution, 0.5, 0.5, 0.9, t));
				cMono.Evaluate(++seqMono, t, &portMono);
			}
			Assert::AreEqual(0.5, cMono.Current().ratioH, 1e-9);
			Result rMono;
			for (int64_t t = 104500000; t <= 107600000; t += 500000)
			{
				cMono.Submit(AxisVote(VoterId::ClassicalResolution, 0.667, 0.667, 0.9, t));
				rMono = cMono.Evaluate(++seqMono, t, &portMono);
			}
			cMono.Submit(AxisVote(VoterId::ClassicalResolution, 0.667, 0.667, 0.9, 107600000));
			rMono = cMono.Evaluate(++seqMono, 107600000, &portMono);
			Assert::AreEqual(0.5, cMono.Current().ratioH, 1e-9,
				L"negative control: monotonic t = 104.5..107.6 s is blocked by minHoldAfterChangeUs");
			Assert::IsTrue(Has(rMono.field[0].reason, "min hold"), L"monotonic control reports held: min hold");
		}
	};
}
