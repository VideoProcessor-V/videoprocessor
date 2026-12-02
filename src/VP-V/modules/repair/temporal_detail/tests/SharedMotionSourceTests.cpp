// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SK-MV MV5: TemporalDetail::SharedMotionSource (the IMotionSource over the vector engine's P2 view). CPU only. The adapter answers with
// exactly what the shared view holds for the pair, answers ABSENT (and counts and shows it) for a missing, stale or unfit pair, and leaves
// TemporalDetail's own sources untouched.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/repair/temporal_detail/SharedMotionSource.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetailModel.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(SharedMotionSourceTests)
	{
	public:
		// L-B6 (WAIVER-B6-TD-TRUST): the adapter reads its trust from the ENGINE memo, so the tests run over a real (producer-less) engine:
		// the P2 slot, the vectors-valid state and FlowOf are the engine's. `sourceW` = the source width the engine size is noted for.
		struct EngineRig
		{
			VpMotion::VectorEngine engine;
			explicit EngineRig(int sourceW)
			{
				engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
				engine.NoteFlowSourceWidth(sourceW);
			}
			std::shared_ptr<VpMotion::P2Slot> Slot() { return engine.p2Slot; }
			bool Publish(uint64_t from, uint64_t to, const MotionAhead::FlowPtr& flow) { return engine.p2Slot->Publish(from, to, engine.p2Slot->Generation(), flow); }
			VpMotion::P2View View() { return VpMotion::P2View(engine.p2Slot); }
			TemporalDetail::SharedMotionSource::FlowOfFn FlowOf()
			{
				VpMotion::VectorEngine* e = &engine;
				return [e](uint64_t seq, VpMotion::FlowView& out) { return e->FlowOf(seq, out); };
			}
		};

		static std::shared_ptr<MotionAhead::Flow> MakeFlow(int halfW, int halfH)
		{
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = halfW;
			flow->halfH = halfH;
			flow->gridW = (halfW + 3) / 4;
			flow->gridH = (halfH + 3) / 4;
			const size_t cells = static_cast<size_t>(flow->gridW) * flow->gridH;
			flow->forward.resize(cells * 2);
			flow->backward.resize(cells * 2);
			flow->forwardCost.resize(cells);
			flow->backwardCost.resize(cells);
			for (size_t i = 0; i < cells; ++i)
			{
				flow->forward[i * 2] = static_cast<int16_t>(64 + static_cast<int>(i % 7));       // 2.0 + k/32 producer pixels
				flow->forward[i * 2 + 1] = static_cast<int16_t>(-32);                              // -1.0
				flow->backward[i * 2] = static_cast<int16_t>(-64 - static_cast<int>(i % 5));
				flow->backward[i * 2 + 1] = static_cast<int16_t>(32);
				flow->forwardCost[i] = static_cast<uint8_t>(10 + i % 20);
				flow->backwardCost[i] = static_cast<uint8_t>(200);
			}
			return flow;
		}

		TEST_METHOD(ItReturnsTheSamePairAndVectorsTheSharedViewHoldsForThatPair)
		{
			EngineRig rig(192);   // the producer worked at half the source: the source is 192 wide, so a producer pixel is 2 source pixels
			const auto flow = MakeFlow(96, 48);
			MotionAhead::FlowExtras(*flow);   // the producer's worker does this: the de-judder's cost and consistency weights
			Assert::IsTrue(rig.Publish(4, 5, flow));
			rig.engine.motionValidity.NoteKept(4);
			rig.engine.motionValidity.NoteKept(5);
			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(192, 96);
			TemporalDetail::MotionPair fwd, bwd;
			Assert::IsTrue(source.Forward(5, fwd), L"Forward(seq) is the pair (seq - 1 -> seq)");
			Assert::IsTrue(source.Backward(5, bwd), L"Backward(seq) is the pair (seq -> seq - 1)");
			const MotionAhead::FlowPtr held = rig.View().Find(4, 5);   // what the shared view holds for the same pair
			Assert::IsTrue(held == flow);
			Assert::AreEqual(held->gridW, fwd.gridW);
			Assert::AreEqual(held->gridH, fwd.gridH);
			Assert::AreEqual(8.0, fwd.blockPx, 1e-9, L"an engine cell is 4 producer pixels = 8 source pixels");
			const size_t cells = static_cast<size_t>(held->gridW) * held->gridH;
			Assert::AreEqual(cells, fwd.vx.size());
			// Trust is the de-judder's engine-trust weighting (MV5 follow-up): the block cost weight Flow::costWeight times the engine's
			// forward/backward consistency weight from Flow::fbError (FallOff from the matcher's limit to twice it), per cell. Forward uses what the
			// producer worked out; backward the same maths on the backward fields.
			std::vector<float> backCost, backErr;
			const int perBlock = OpticalFlowTrust::CellsPerBlock(NvOpticalFlow::Engine::Grid, MotionAhead::Flow::kBlockPx);
			Assert::IsTrue(OpticalFlowTrust::CostWeights(held->backwardCost, held->gridW, held->gridH, NvOpticalFlow::Engine::Grid,
				MotionAhead::Flow::kBlockPx, held->blocksX, held->blocksY, backCost));
			Assert::IsTrue(OpticalFlowTrust::FbError(held->backward, held->forward, held->gridW, held->gridH, NvOpticalFlow::Engine::Grid, backErr));
			for (size_t i = 0; i < cells; ++i)
			{
				const int cx = static_cast<int>(i % static_cast<size_t>(held->gridW)), cy = static_cast<int>(i / static_cast<size_t>(held->gridW));
				const size_t block = static_cast<size_t>(cy / perBlock) * static_cast<size_t>(held->blocksX) + static_cast<size_t>(cx / perBlock);
				const double expectedFwd = held->costWeight[block] * OpticalFlowTrust::FallOff(source.ConsistencyPixels(), 2.0f * source.ConsistencyPixels(), held->fbError[i]);
				const double expectedBwd = backCost[block] * OpticalFlowTrust::FallOff(source.ConsistencyPixels(), 2.0f * source.ConsistencyPixels(), backErr[i]);
				Assert::AreEqual(expectedFwd, static_cast<double>(fwd.trust[i]), 1e-6, L"forward trust = cost weight x consistency weight");
				Assert::AreEqual(expectedBwd, static_cast<double>(bwd.trust[i]), 1e-6, L"backward trust = the same maths on the backward fields");
				Assert::IsTrue(fwd.trust[i] >= 0.0f && fwd.trust[i] <= 1.0f && bwd.trust[i] >= 0.0f && bwd.trust[i] <= 1.0f);
			}
			for (size_t i = 0; i < cells; ++i)
			{
				Assert::AreEqual(held->forward[i * 2] / 32.0 * 2.0, static_cast<double>(fwd.vx[i]), 1e-4);
				Assert::AreEqual(held->forward[i * 2 + 1] / 32.0 * 2.0, static_cast<double>(fwd.vy[i]), 1e-4);
				Assert::AreEqual(held->backward[i * 2] / 32.0 * 2.0, static_cast<double>(bwd.vx[i]), 1e-4);
			}
			Assert::AreEqual<uint64_t>(2, source.GetStats().hits);
			Assert::IsFalse(source.CurrentDecision().engaged, L"served: nothing to show");
			// TemporalDetail's own field source is untouched by this adapter's existence.
			TemporalDetail::FieldMotionSource own;
			TemporalDetail::MotionPair none;
			Assert::IsFalse(own.Forward(5, none));
		}

		// Plausibility of the weighting (not a copy of the formula): in a consistent pair an engine-unsure patch loses all its trust and the
		// rest keeps it; an inconsistent pair (forward and backward disagree by more than twice the limit) is not trusted anywhere.
		TEST_METHOD(AnUnsurePatchLosesTrustAndAnInconsistentPairIsNotTrusted)
		{
			EngineRig rig(128);
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = 64;
			flow->halfH = 64;
			flow->gridW = flow->gridH = 16;
			const size_t cells = 256;
			flow->forward.assign(cells * 2, 0);
			flow->backward.assign(cells * 2, 0);
			flow->forwardCost.assign(cells, 10);
			flow->backwardCost.assign(cells, 10);
			for (int cy = 0; cy < 4; ++cy)
				for (int cx = 0; cx < 4; ++cx)
					flow->forwardCost[static_cast<size_t>(cy) * 16 + cx] = 250;   // the top-left 4 x 4 cells (2 x 2 blocks): the engine is far less sure
			MotionAhead::FlowExtras(*flow);
			Assert::IsTrue(rig.Publish(1, 2, std::make_shared<MotionAhead::Flow>(*flow)));
			rig.engine.motionValidity.NoteKept(1);
			rig.engine.motionValidity.NoteKept(2);
			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(128, 128);
			TemporalDetail::MotionPair fwd;
			Assert::IsTrue(source.Forward(2, fwd));
			Assert::AreEqual(0.0, static_cast<double>(fwd.trust[0]), 1e-6, L"an engine-unsure block is not trusted");
			Assert::AreEqual(0.0, static_cast<double>(fwd.trust[3 * 16 + 3]), 1e-6);
			Assert::AreEqual(1.0, static_cast<double>(fwd.trust[8 * 16 + 8]), 1e-6, L"a sure, consistent cell keeps full trust");
			// Forward says +8 px, backward says +8 px too (not the inverse): |f + b| = 16 px >> twice the limit everywhere.
			for (size_t i = 0; i < cells; ++i)
			{
				flow->forward[i * 2] = static_cast<int16_t>(8 * 32);
				flow->backward[i * 2] = static_cast<int16_t>(8 * 32);
			}
			flow->forwardCost.assign(cells, 10);
			MotionAhead::FlowExtras(*flow);
			EngineRig rig2(128);   // a fresh engine: the lease and its trust memo belong to the pair as published
			Assert::IsTrue(rig2.Publish(1, 2, std::make_shared<MotionAhead::Flow>(*flow)));
			rig2.engine.motionValidity.NoteKept(1);
			rig2.engine.motionValidity.NoteKept(2);
			TemporalDetail::SharedMotionSource inconsistent(rig2.View(), &rig2.engine.motionValidity, rig2.FlowOf());
			inconsistent.SetSourceSize(128, 128);
			TemporalDetail::MotionPair bad;
			Assert::IsTrue(inconsistent.Forward(2, bad));
			for (size_t i = 0; i < cells; ++i)
				Assert::AreEqual(0.0, static_cast<double>(bad.trust[i]), 1e-6, L"forward and backward disagree: not trusted");
			// The matcher's own limit can be handed over: a larger limit accepts the same disagreement.
			inconsistent.SetConsistencyPixels(40.0f);
			TemporalDetail::MotionPair lenient;
			Assert::IsTrue(inconsistent.Forward(2, lenient));
			Assert::AreEqual(1.0, static_cast<double>(lenient.trust[0]), 1e-6, L"within the handed-over limit");
		}

		// Monotonicity, both directions: a higher engine cost, or a higher forward/backward inconsistency, never gives a higher trust.
		TEST_METHOD(HigherCostOrHigherInconsistencyNeverGivesHigherTrust)
		{
			auto trustAt = [](bool forward, uint8_t patchCost, float inconsistentPx, size_t cell) {
				EngineRig rig(128);
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = 64;
				flow->halfH = 64;
				flow->gridW = flow->gridH = 16;
				const size_t cells = 256;
				flow->forward.assign(cells * 2, 0);
				flow->backward.assign(cells * 2, 0);
				flow->forwardCost.assign(cells, 10);
				flow->backwardCost.assign(cells, 10);
				std::vector<uint8_t>& costs = forward ? flow->forwardCost : flow->backwardCost;
				std::vector<int16_t>& vectors = forward ? flow->forward : flow->backward;   // the other direction is zero: |f + b| = inconsistentPx
				for (int cy = 0; cy < 2; ++cy)
					for (int cx = 0; cx < 2; ++cx)
						costs[static_cast<size_t>(cy) * 16 + cx] = patchCost;   // one de-judder block (2 x 2 cells)
				vectors[(8 * 16 + 8) * 2] = static_cast<int16_t>(inconsistentPx * 32.0f);
				MotionAhead::FlowExtras(*flow);
				Assert::IsTrue(rig.Publish(1, 2, flow));
				rig.engine.motionValidity.NoteKept(1);
				rig.engine.motionValidity.NoteKept(2);
				TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
				source.SetSourceSize(128, 128);
				TemporalDetail::MotionPair out;
				Assert::IsTrue(forward ? source.Forward(2, out) : source.Backward(2, out));
				return static_cast<double>(out.trust[cell]);
			};
			const float limit = TemporalDetail::SharedMotionSource::DefaultConsistencyPixels();
			for (const bool forward : { true, false })
			{
				double previous = 2.0;
				for (const int cost : { 10, 20, 30, 40, 60, 120, 250 })
				{
					const double t = trustAt(forward, static_cast<uint8_t>(cost), 0.0f, 0);
					Assert::IsTrue(t >= 0.0 && t <= 1.0 && t <= previous + 1e-9, L"a higher cost never gives a higher trust");
					previous = t;
				}
				Assert::IsTrue(previous < 0.01 && trustAt(forward, 10, 0.0f, 0) > 0.99, L"(and the range is used: sure = 1, far less sure = 0)");
				previous = 2.0;
				for (const float factor : { 0.0f, 0.5f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 3.0f })
				{
					const double t = trustAt(forward, 10, factor * limit, 8 * 16 + 8);
					Assert::IsTrue(t >= 0.0 && t <= 1.0 && t <= previous + 1e-9, L"a higher inconsistency never gives a higher trust");
					previous = t;
				}
				Assert::IsTrue(previous < 0.01, L"inconsistent by more than twice the limit: not trusted");
			}
		}

		// The sustained-absent threshold is derived from the look-ahead depth the way the "motion" entry's NoPairTracker does, not a constant.
		TEST_METHOD(TheSustainedAbsentThresholdFollowsTheLookAheadDepth)
		{
			Assert::AreEqual(8u, TemporalDetail::SharedMotionSource::AbsentRun(0), L"the floor");
			Assert::AreEqual(8u, TemporalDetail::SharedMotionSource::AbsentRun(4), L"60p depth 4 + margin 4");
			Assert::AreEqual(20u, TemporalDetail::SharedMotionSource::AbsentRun(16), L"240p depth 16 + margin 4");
			TemporalDetail::SharedMotionSource shallow((VpMotion::P2View()), nullptr), deep((VpMotion::P2View()), nullptr);
			shallow.SetSourceSize(192, 96);
			deep.SetSourceSize(192, 96);
			deep.SetDepth(16);
			TemporalDetail::MotionPair out;
			for (unsigned i = 0; i < 19; ++i)
			{
				shallow.Forward(2, out);
				deep.Forward(2, out);
			}
			Assert::IsTrue(shallow.CurrentDecision().engaged, L"19 absent in a row is long past the shallow queue's threshold");
			Assert::IsFalse(deep.CurrentDecision().engaged, L"a refill of a deep queue is not yet a sustained loss");
			deep.Forward(2, out);
			Assert::IsTrue(deep.CurrentDecision().engaged, L"20 in a row shows");
		}

		// L-B6 MIGRATION IDENTITY (WAIVER-B6-TD-TRUST, rule 28 condition): TD held its own copy of the engine trust (CostWeights + FbError +
		// CellTrust per direction, the forward direction taking the producer's extras when present). That arithmetic is gone from the
		// adapter; HERE it is the TEST-SIDE REFERENCE (the old recompute, verbatim) and the engine memo the adapter now reads must equal it
		// bit for bit, in BOTH directions, with and without the producer's extras, at the default and a handed-over tolerance. Any
		// difference is a behaviour change (a registered fix with before/after), never a tolerance widening.
		static std::vector<float> OldTdRecompute(const MotionAhead::Flow& f, bool forward, float tolerance)
		{
			const std::vector<int16_t>& vec = forward ? f.forward : f.backward;
			const std::vector<uint8_t>& cost = forward ? f.forwardCost : f.backwardCost;
			const std::vector<int16_t>& other = forward ? f.backward : f.forward;
			const size_t cells = static_cast<size_t>(f.gridW) * f.gridH;
			std::vector<float> cellErrorLocal, blockCost, trust;
			const std::vector<float>* cellError = &cellErrorLocal;
			if (forward && f.fbError.size() == cells)
				cellError = &f.fbError;
			else
				Assert::IsTrue(OpticalFlowTrust::FbError(vec, other, f.gridW, f.gridH, NvOpticalFlow::Engine::Grid, cellErrorLocal));
			const int blocksX = (f.halfW + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
			const int blocksY = (f.halfH + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
			const std::vector<float>* costBlocks = nullptr;
			if (forward && f.blocksX == blocksX && f.blocksY == blocksY && f.costWeight.size() == static_cast<size_t>(blocksX) * blocksY)
				costBlocks = &f.costWeight;
			else
			{
				Assert::IsTrue(OpticalFlowTrust::CostWeights(cost, f.gridW, f.gridH, NvOpticalFlow::Engine::Grid, MotionAhead::Flow::kBlockPx, blocksX, blocksY, blockCost));
				costBlocks = &blockCost;
			}
			Assert::IsTrue(OpticalFlowTrust::CellTrust(*costBlocks, blocksX, blocksY, *cellError, f.gridW, f.gridH, NvOpticalFlow::Engine::Grid,
				MotionAhead::Flow::kBlockPx, tolerance, trust));
			return trust;
		}

		TEST_METHOD(TheEngineMemoTrustEqualsTheRetiredPrivateRecomputeBothDirections)
		{
			EngineRig rig(192);
			auto withExtras = MakeFlow(96, 48);
			// Some cells whose backward vector is NOT the forward one's return (3 px off, beyond twice the tolerance): the engine trust is then not all 1,
			// the equality with the retired recompute is not vacuous, and the two directions of the pair differ.
			for (size_t i = 0; i < withExtras->backward.size() / 2; i += 9) withExtras->backward[i * 2] = static_cast<int16_t>(96);
			MotionAhead::FlowExtras(*withExtras);
			Assert::IsFalse(withExtras->fbError.empty());
			auto without = std::make_shared<MotionAhead::Flow>(*withExtras);
			without->fbError.clear();
			without->costWeight.clear();
			without->blocksX = without->blocksY = 0;
			Assert::IsTrue(rig.Publish(4, 5, withExtras));
			Assert::IsTrue(rig.Publish(5, 6, without));
			rig.engine.motionValidity.NoteKept(4);
			rig.engine.motionValidity.NoteKept(5);
			rig.engine.motionValidity.NoteKept(6);
			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(192, 96);
			for (const float tolerance : { 2.0f, 1.5f })
			{
				source.SetConsistencyPixels(tolerance);
				for (const uint64_t seq : { uint64_t(5), uint64_t(6) })
				{
					const MotionAhead::FlowPtr held = rig.View().Find(seq - 1, seq);
					Assert::IsTrue(held != nullptr);
					for (const bool forward : { true, false })
					{
						TemporalDetail::MotionPair got;
						Assert::IsTrue(forward ? source.Forward(seq, got) : source.Backward(seq, got));
						const std::vector<float> reference = OldTdRecompute(*held, forward, tolerance);
						Assert::AreEqual(reference.size(), got.trust.size());
						for (size_t i = 0; i < reference.size(); ++i)
							Assert::AreEqual(reference[i], got.trust[i], 0.0f, L"the engine memo is bit-equal to the retired recompute");
					}
				}
			}
			// The producer's extras do not change the trust (forward), and the pair's two directions differ (the test is not vacuous).
			TemporalDetail::MotionPair a, b, back;
			source.SetConsistencyPixels(2.0f);
			// Engine-side successor of fbErrorComputed 0/1/2 (forward with the producer's extras: planes taken, 0 recomputed; forward without:
			// recomputed; backward: no producer extra, recomputed). The engine counts the planes it worked out itself (FlowReads()
			// fbErrorRecomputes / costWeightRecomputes: VectorEngine.cpp FlowLease::Trust). The engine memo is ONE lease at a time, so each of
			// these three asks is on another pair than the one before it: every ask is a compute after a lease switch (not a first ask of a
			// remembered pair); the repeat asks below are the memo hits.
			const VpMotion::VectorEngine::FlowReadCounters r0 = rig.engine.FlowReads();
			Assert::IsTrue(source.Forward(5, a));
			const VpMotion::VectorEngine::FlowReadCounters r1 = rig.engine.FlowReads();
			Assert::AreEqual<unsigned long long>(r0.trustComputes + 1, r1.trustComputes, L"forward, producer extras: one engine compute (after a lease switch)");
			Assert::AreEqual<unsigned long long>(r0.fbErrorRecomputes + 0, r1.fbErrorRecomputes, L"forward: the producer's error, not recomputed");
			Assert::AreEqual<unsigned long long>(r0.costWeightRecomputes + 0, r1.costWeightRecomputes, L"forward: the producer's cost weights, not recomputed");
			Assert::IsTrue(source.Forward(6, b));
			const VpMotion::VectorEngine::FlowReadCounters r2 = rig.engine.FlowReads();
			Assert::AreEqual<unsigned long long>(r1.trustComputes + 1, r2.trustComputes, L"forward, no producer extras: one engine compute (after a lease switch)");
			Assert::AreEqual<unsigned long long>(r1.fbErrorRecomputes + 1, r2.fbErrorRecomputes, L"no producer error: computed by the engine");
			Assert::AreEqual<unsigned long long>(r1.costWeightRecomputes + 1, r2.costWeightRecomputes, L"no producer cost weights: computed by the engine");
			Assert::AreEqual(a.trust.size(), b.trust.size());
			for (size_t i = 0; i < a.trust.size(); ++i)
				Assert::AreEqual(b.trust[i], a.trust[i], 0.0f, L"bit-equal to the recompute path");
			Assert::IsTrue(a.trust == b.trust);
			Assert::IsTrue(a.vx == b.vx && a.vy == b.vy, L"the vectors are the same pair's, whichever pair carried the extras");
			Assert::IsTrue(source.Backward(5, back));
			const VpMotion::VectorEngine::FlowReadCounters r3 = rig.engine.FlowReads();
			Assert::AreEqual<unsigned long long>(r2.trustComputes + 1, r3.trustComputes, L"backward: one engine compute (after a lease switch)");
			Assert::AreEqual<unsigned long long>(r2.fbErrorRecomputes + 1, r3.fbErrorRecomputes, L"backward: no producer extra, error computed");
			Assert::AreEqual<unsigned long long>(r2.costWeightRecomputes + 1, r3.costWeightRecomputes, L"backward: no producer extra, cost weights computed");
			Assert::IsTrue(back.trust != a.trust);
			// Computed once by the engine per direction and tolerance while the pair is the current lease, however often TD asked; none by the adapter.
			Assert::IsTrue(source.Forward(6, b));
			Assert::IsTrue(source.Backward(6, back));
			const unsigned long long before = rig.engine.FlowReads().trustComputes;
			for (int r = 0; r < 5; ++r)
			{
				Assert::IsTrue(source.Forward(6, b));
				Assert::IsTrue(source.Backward(6, back));
			}
			Assert::AreEqual(before, rig.engine.FlowReads().trustComputes, L"repeat asks are memo hits (the engine counts computes)");
			// No engine handle: no trust, absent (never guessed).
			TemporalDetail::SharedMotionSource noTrust(rig.View(), &rig.engine.motionValidity);
			noTrust.SetSourceSize(192, 96);
			TemporalDetail::MotionPair none;
			Assert::IsFalse(noTrust.Forward(5, none));
			Assert::AreEqual<uint64_t>(1, noTrust.GetStats().unfit);
		}

		// Fast deterministic CPU memo hit check (RP-14): 1 cold + 1 warm call proves single compute.
		TEST_METHOD(TakeColdAndWarmHitCounts)
		{
			EngineRig rig(192);
			auto flow = MakeFlow(96, 48);
			MotionAhead::FlowExtras(*flow);
			Assert::IsTrue(rig.Publish(4, 5, flow));
			rig.engine.motionValidity.NoteKept(4);
			rig.engine.motionValidity.NoteKept(5);
			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(192, 96);
			TemporalDetail::MotionPair out;
			Assert::IsTrue(source.Forward(5, out));
			Assert::AreEqual(1ull, rig.engine.FlowReads().trustComputes, L"cold call computes trust once");
			Assert::IsTrue(source.Forward(5, out));
			Assert::AreEqual(1ull, rig.engine.FlowReads().trustComputes, L"warm call hits memo without recompute");
		}

		// Cost line (RP-14 Bench lane): TD's per-pair Take (cold vs warm) at 1080p and 2160p grids.
		BEGIN_TEST_METHOD_ATTRIBUTE(CostLineTakeColdAndWarmFromTheEngineMemo)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CostLineTakeColdAndWarmFromTheEngineMemo)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"CostLineTakeColdAndWarmFromTheEngineMemo", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			const int sizes[2][2] = { { 960, 540 }, { 1920, 1080 } };
			for (int s = 0; s < 2; ++s)
			{
				EngineRig rig(sizes[s][0] * 2);
				auto flow = MakeFlow(sizes[s][0], sizes[s][1]);
				MotionAhead::FlowExtras(*flow);
				Assert::IsTrue(rig.Publish(4, 5, flow));
				rig.engine.motionValidity.NoteKept(4);
				rig.engine.motionValidity.NoteKept(5);
				TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
				source.SetSourceSize(sizes[s][0] * 2, sizes[s][1] * 2);
				const int reps = 20;
				TemporalDetail::MotionPair out;
				double sink = 0;
				const auto t0 = std::chrono::steady_clock::now();
				Assert::IsTrue(source.Forward(5, out));
				sink += out.trust[0];
				const auto t1 = std::chrono::steady_clock::now();
				for (int r = 0; r < reps; ++r) { source.Forward(5, out); sink += out.trust.empty() ? 0.0 : out.trust[0]; }
				const auto t2 = std::chrono::steady_clock::now();
				const double cold = std::chrono::duration<double, std::milli>(t1 - t0).count();
				const double warm = std::chrono::duration<double, std::milli>(t2 - t1).count() / reps;
				char line[256];
				std::snprintf(line, sizeof(line), "W1C3_COST td forward Take grid=%dx%d cold_ms=%.3f warm_ms=%.3f (sink %.1f)",
					flow->gridW, flow->gridH, cold, warm, sink);
				Logger::WriteMessage(line);
				Assert::AreEqual(1ull, rig.engine.FlowReads().trustComputes, L"one engine compute, however often TD asked");
			}
		}

		// C2a-F 2: once a frame is kept in the new epoch the epoch form of the gate no longer refuses the old pair; the pair's stream
		// generation does (resync_event off: the validity is unbound).
		TEST_METHOD(APairOfAnOlderStreamGenerationIsStaleAfterTheNextKeptFrame)
		{
			EngineRig rig(192);
			MotionValidity::State& validity = rig.engine.motionValidity;
			auto slot = rig.Slot();
			slot->SetGeneration(validity.StreamGeneration());
			validity.NoteKept(1);
			validity.NoteKept(2);
			Assert::IsTrue(slot->Publish(1, 2, slot->Generation(), MakeFlow(96, 48)));
			TemporalDetail::SharedMotionSource source(rig.View(), &validity, rig.FlowOf());
			source.SetSourceSize(192, 96);
			TemporalDetail::MotionPair out;
			Assert::IsTrue(source.Forward(2, out), L"control: served in its own stream generation");
			validity.Invalidate(MotionValidity::Cause::Seek);
			validity.NoteKept(3);
			Assert::IsTrue(validity.PairServes(1, 2, validity.EpochOfLastKept(), validity.Epoch()),
				L"premise: the epoch form alone no longer refuses the pair");
			const uint64_t staleBefore = source.GetStats().stale;
			Assert::IsFalse(source.Forward(2, out), L"the pair of the older stream generation is refused");
			Assert::IsFalse(source.Backward(2, out), L"in both directions");
			Assert::AreEqual<uint64_t>(staleBefore + 2, source.GetStats().stale, L"counted stale");
			// Once the producer re-keys the slot and publishes again, the new pair is served.
			slot->SetGeneration(validity.StreamGeneration());
			Assert::IsTrue(slot->Publish(1, 2, slot->Generation(), MakeFlow(96, 48)));
			Assert::IsTrue(source.Forward(2, out), L"a pair of the current stream generation is served");
		}

		TEST_METHOD(AMissingStaleOrUnfitPairIsAbsentCountedAndVisible)
		{
			EngineRig rig(192);
			auto slot = rig.Slot();
			MotionValidity::State& validity = rig.engine.motionValidity;
			validity.NoteKept(1);
			validity.NoteKept(2);
			TemporalDetail::SharedMotionSource source(rig.View(), &validity, rig.FlowOf());
			TemporalDetail::MotionPair out;
			// Missing: no pair in the slot.
			source.SetSourceSize(192, 96);
			Assert::IsFalse(source.Forward(2, out), L"no pair computed ahead: absent");
			Assert::AreEqual<uint64_t>(1, source.GetStats().absent);
			Assert::IsFalse(out.valid);
			// Unfit: a pair exists but the source size is not known.
			Assert::IsTrue(slot->Publish(1, 2, slot->Generation(), MakeFlow(96, 48)));
			TemporalDetail::SharedMotionSource unknownSize(rig.View(), &validity, rig.FlowOf());
			Assert::IsFalse(unknownSize.Forward(2, out), L"the source size is not known: absent, not guessed");
			Assert::AreEqual<uint64_t>(1, unknownSize.GetStats().unfit);
			// Served, then the vectors-valid state moves (a resync): the same pair is STALE.
			Assert::IsTrue(source.Forward(2, out));
			validity.Invalidate(MotionValidity::Cause::Resync);
			Assert::IsFalse(source.Forward(2, out), L"stale after a resync");
			Assert::AreEqual<uint64_t>(1, source.GetStats().stale);
			// A sustained run is a visible entry with the reason; a served pair releases it.
			for (unsigned i = 0; i < TemporalDetail::SharedMotionSource::AbsentRun(0); ++i)
				Assert::IsFalse(source.Forward(2, out));
			const FallbackCatalog::Decision shown = source.CurrentDecision();
			Assert::IsTrue(shown.engaged && shown.id == "td motion");
			Assert::IsTrue(shown.reason.find("vectors-valid state moved") != std::string::npos, L"with the plain reason");
			// No vector engine at all (an unbound view): sustained run engages fallback with its own words.
			TemporalDetail::SharedMotionSource noEngine((VpMotion::P2View()), nullptr);
			noEngine.SetSourceSize(192, 96);
			for (unsigned i = 0; i < TemporalDetail::SharedMotionSource::AbsentRun(0); ++i)
				Assert::IsFalse(noEngine.Backward(3, out));
			const FallbackCatalog::Decision unbound = noEngine.CurrentDecision();
			Assert::IsTrue(unbound.engaged && unbound.id == "td motion", L"unbound view fallback must engage after AbsentRun");
			Assert::IsTrue(unbound.reason.find("no vector engine") != std::string::npos,
				L"unbound view fallback must name 'no vector engine'");
			Assert::IsFalse(noEngine.Forward(0, out), L"sequence 0 has no previous frame");
		}

		TEST_METHOD(VerticalVectorsUsePerAxisHeightRatioUnderAnisotropicScaling)
		{
			// Anisotropic scaling: source 384x300 over engine 96x100 => scaleX = 4.0, scaleY = 3.0 (distinct axes).
			const int sourceW = 384;
			const int sourceH = 300;
			const int halfW = 96;
			const int halfH = 100;
			EngineRig rig(sourceW);
			rig.engine.NoteFlowSourceSize(sourceW, sourceH);

			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = halfW;
			flow->halfH = halfH;
			flow->gridW = (halfW + 3) / 4;
			flow->gridH = (halfH + 3) / 4;
			const size_t cells = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH);
			flow->forward.resize(cells * 2);
			flow->backward.resize(cells * 2);
			flow->forwardCost.assign(cells, 10);
			flow->backwardCost.assign(cells, 10);
			for (size_t i = 0; i < cells; ++i)
			{
				flow->forward[i * 2] = static_cast<int16_t>(64);      // +2.0 engine px -> +8.0 source px
				flow->forward[i * 2 + 1] = static_cast<int16_t>(-96); // -3.0 engine px -> -9.0 source px (naive scaleX = -12.0)
				flow->backward[i * 2] = static_cast<int16_t>(-64);    // -2.0 engine px -> -8.0 source px
				flow->backward[i * 2 + 1] = static_cast<int16_t>(96); // +3.0 engine px -> +9.0 source px (naive scaleX = +12.0)
			}
			MotionAhead::FlowExtras(*flow);
			Assert::IsTrue(rig.Publish(4, 5, flow));
			rig.engine.motionValidity.NoteKept(4);
			rig.engine.motionValidity.NoteKept(5);

			VpMotion::FlowView view;
			Assert::IsTrue(rig.engine.FlowOf(5, view), L"engine serves FlowView for anisotropic pair");
			Assert::AreEqual(4.0, view.enginePxToSource, 1e-9, L"horizontal scaleX = 384 / 96 = 4.0");
			Assert::AreEqual(3.0, view.enginePxToSourceY, 1e-9, L"vertical scaleY = 300 / 100 = 3.0");

			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(sourceW, sourceH);
			TemporalDetail::MotionPair fwd, bwd;
			Assert::IsTrue(source.Forward(5, fwd), L"Forward(5) served");
			Assert::IsTrue(source.Backward(5, bwd), L"Backward(5) served");
			Assert::AreEqual(cells, fwd.vx.size());
			Assert::AreEqual(cells, fwd.vy.size());
			Assert::AreEqual(cells, bwd.vx.size());
			Assert::AreEqual(cells, bwd.vy.size());

			for (size_t i = 0; i < cells; ++i)
			{
				const double expectedFwdX = flow->forward[i * 2] / 32.0 * view.enginePxToSource;
				const double expectedFwdY = flow->forward[i * 2 + 1] / 32.0 * view.enginePxToSourceY;
				const double expectedBwdX = flow->backward[i * 2] / 32.0 * view.enginePxToSource;
				const double expectedBwdY = flow->backward[i * 2 + 1] / 32.0 * view.enginePxToSourceY;
				Assert::AreEqual(expectedFwdX, static_cast<double>(fwd.vx[i]), 1e-4, L"forward vx uses scaleX");
				Assert::AreEqual(expectedFwdY, static_cast<double>(fwd.vy[i]), 1e-4, L"forward vy uses per-axis scaleY");
				Assert::AreEqual(expectedBwdX, static_cast<double>(bwd.vx[i]), 1e-4, L"backward vx uses scaleX");
				Assert::AreEqual(expectedBwdY, static_cast<double>(bwd.vy[i]), 1e-4, L"backward vy uses per-axis scaleY");
			}

			// In-test negative control on the exact same cell: pre-fix isotropic bug scaled vy by scaleX (-12.0 / +12.0 vs -9.0 / +9.0).
			const double vyFwdNaive = flow->forward[1] / 32.0 * view.enginePxToSource;
			const double vyBwdNaive = flow->backward[1] / 32.0 * view.enginePxToSource;
			Assert::IsTrue(std::fabs(static_cast<double>(fwd.vy[0]) - vyFwdNaive) >= 2.5,
				L"negative control: forward vy differs from naive isotropic scaleX by 3.0 source px");
			Assert::IsTrue(std::fabs(static_cast<double>(bwd.vy[0]) - vyBwdNaive) >= 2.5,
				L"negative control: backward vy differs from naive isotropic scaleX by 3.0 source px");
		}

		// MED-1: anisotropic engine grid populates blockPxY = 4 * scaleY and TemporalDetail::Detail::PairAt
		// samples vertical grid coordinate using blockPxY instead of blockPx.
		TEST_METHOD(AnisotropicBlockPxYPropagatesToPairAt)
		{
			EngineRig rig(256);
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = 64;   // scaleX = 256 / 64 = 4.0 -> blockPx = 16.0
			flow->halfH = 64;   // scaleY = 128 / 64 = 2.0 -> blockPxY = 8.0
			flow->gridW = 16;
			flow->gridH = 16;
			const size_t cells = static_cast<size_t>(flow->gridW) * flow->gridH;
			flow->forward.assign(cells * 2, 0);
			flow->backward.assign(cells * 2, 0);
			flow->forwardCost.assign(cells, 0);
			flow->backwardCost.assign(cells, 0);
			// Put distinct vx ramp per row j so row mismatch is unmistakable.
			for (int j = 0; j < flow->gridH; ++j)
				for (int i = 0; i < flow->gridW; ++i)
					flow->forward[(static_cast<size_t>(j) * flow->gridW + i) * 2] = static_cast<int16_t>(j * 32);
			MotionAhead::FlowExtras(*flow);
			Assert::IsTrue(rig.Publish(1, 2, flow));
			rig.engine.motionValidity.NoteKept(1);
			rig.engine.motionValidity.NoteKept(2);

			TemporalDetail::SharedMotionSource source(rig.View(), &rig.engine.motionValidity, rig.FlowOf());
			source.SetSourceSize(256, 128);
			TemporalDetail::MotionPair fwd;
			Assert::IsTrue(source.Forward(2, fwd));
			Assert::AreEqual(16.0, fwd.blockPx, 1e-9, L"horizontal blockPx = 4 * scaleX");
			Assert::AreEqual(8.0, fwd.blockPxY, 1e-9, L"vertical blockPxY = 4 * scaleY");

			// Sample at y = 35.5 (centre of row j = 4 when blockPxY = 8.0 -> expected vx = 4 * scaleX = 16.0).
			const double sampledAniso = TemporalDetail::Detail::PairAt(fwd, fwd.vx, 7.5, 35.5);
			Assert::AreEqual(16.0, sampledAniso, 1e-6, L"PairAt uses blockPxY = 8.0 for row j = 4");

			// Negative control on the exact same input: forcing isotropic blockPxY = 0 reads row ~1.75 (~7.0), off by >8 px!
			TemporalDetail::MotionPair isoNc = fwd;
			isoNc.blockPxY = 0.0;
			const double sampledIsoNc = TemporalDetail::Detail::PairAt(isoNc, isoNc.vx, 7.5, 35.5);
			Assert::IsTrue(std::fabs(sampledIsoNc - sampledAniso) > 6.0,
				L"negative control: isotropic PairAt without blockPxY samples the wrong row");
		}
	};
}
