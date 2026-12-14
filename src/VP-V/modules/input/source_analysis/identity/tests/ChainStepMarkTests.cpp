/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Proving unit tests for ChainStepMark (SID Stage S1, doc 100 s2.5, FM-6).
// CPU only, synthetic only, deterministic.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"
#include "SidSynthSnapshot.h"

#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainStepMark.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace StepMarkFx
	{
		using namespace SourceIdentity::Chain;

		constexpr int kRasterW = 3840;
		constexpr int kRasterH = 2160;

		inline StepMarkSettings Enabled()
		{
			StepMarkSettings s;
			s.enabled = true;
			return s;
		}

		inline StepMarkLatchContext Latched1080()
		{
			StepMarkLatchContext ctx;
			ctx.latched = true;
			ctx.nx = 1920; ctx.Nx = kRasterW;
			ctx.ny = 1080; ctx.Ny = kRasterH;
			return ctx;
		}

		inline StepMarkLatchContext Latched540()
		{
			StepMarkLatchContext ctx;
			ctx.latched = true;
			ctx.nx = 960; ctx.Nx = kRasterW;
			ctx.ny = 540; ctx.Ny = kRasterH;
			return ctx;
		}

		inline TentativeEvalRecord EvalRec(int64_t sec, uint64_t seq, int nx, int ny, double credit, bool contradicts = false, bool native = false)
		{
			TentativeEvalRecord r;
			r.timeUs = sec * 1000000;
			r.evalSeq = seq;
			r.nx = nx; r.Nx = kRasterW;
			r.ny = ny; r.Ny = kRasterH;
			r.creditX = credit;
			r.creditY = credit;
			r.chainContradicts = contradicts;
			r.chainSeesNative = native;
			r.hasChainPair = (nx > 0 && ny > 0);
			r.rasterW = kRasterW;
			r.rasterH = kRasterH;
			return r;
		}

		inline StepMarkClassicalFrame ClassicalFrame(int64_t sec, int nx, int ny, bool informative = true, bool voided = false, bool native = false)
		{
			StepMarkClassicalFrame f;
			f.timeUs = sec * 1000000;
			f.informative = informative;
			f.voided = voided;
			f.nativeReading = native;
			f.hasPair = (nx > 0 && ny > 0);
			f.nx = nx; f.Nx = kRasterW;
			f.ny = ny; f.Ny = kRasterH;
			f.rasterW = kRasterW;
			f.rasterH = kRasterH;
			return f;
		}
	}

	TEST_CLASS(ChainStepMarkTests)
	{
	public:
		TEST_METHOD(DefaultSettingsAreOffAndVisiblyDisabled)
		{
			using namespace StepMarkFx;
			ChainStepMark sm; // default settings: enabled == false
			Assert::IsFalse(sm.Settings().enabled);
			Assert::IsFalse(sm.BlocksEntryOrMove());
			Assert::IsFalse(sm.PullNextEval());

			const auto o1 = sm.OnAbrStep(10 * 1000000, 0.25);
			Assert::IsTrue(o1.action == StepMarkAction::None);
			Assert::IsTrue(o1.reason == StepMarkReason::Disabled);
			Assert::IsFalse(sm.IsPending());
			Assert::AreEqual(uint64_t(0), sm.Counters().marksRaised);

			const auto o2 = sm.OnChainEvaluation(EvalRec(11, 1, 1920, 1080, 4.0, true), Latched540());
			Assert::IsTrue(o2.reason == StepMarkReason::Disabled);

			const auto o3 = sm.OnClassicalFrame(ClassicalFrame(11, 1920, 1080), Latched540());
			Assert::IsTrue(o3.reason == StepMarkReason::Disabled);

			const auto o4 = sm.Reset(StepMarkReason::ResetOnCut);
			Assert::IsTrue(o4.reason == StepMarkReason::Disabled);
			Assert::IsTrue(std::string(StepMarkReasonText(StepMarkReason::Disabled)).find("disabled") != std::string::npos);
		}

		TEST_METHOD(BelowRatioStepAndInvalidInputRejectedVisibly)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());

			// Below minRatioStep (0.10): ignored visibly, not silent.
			const auto oSmall = sm.OnAbrStep(5 * 1000000, 0.05);
			Assert::IsTrue(oSmall.action == StepMarkAction::None);
			Assert::IsTrue(oSmall.reason == StepMarkReason::BelowRatioStep);
			Assert::AreEqual(uint64_t(1), sm.Counters().ignoredBelowRatioStep);
			Assert::IsFalse(sm.IsPending());

			// Invalid negative timeUs & NaN ratioStep: rejected visibly.
			const auto oNegT = sm.OnAbrStep(-1, 0.25);
			Assert::IsTrue(oNegT.reason == StepMarkReason::InvalidInput);
			const auto oNan = sm.OnAbrStep(5 * 1000000, std::numeric_limits<double>::quiet_NaN());
			Assert::IsTrue(oNan.reason == StepMarkReason::InvalidInput);
			Assert::AreEqual(uint64_t(2), sm.Counters().rejectedInvalidInput);
		}

		TEST_METHOD(PendingMarkBlocksEntryMoveAndCoalescesDuplicates)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());

			const auto o1 = sm.OnAbrStep(10 * 1000000, 0.25);
			Assert::IsTrue(o1.action == StepMarkAction::MarkPending);
			Assert::IsTrue(o1.reason == StepMarkReason::MarkRaised);
			Assert::IsTrue(o1.blocksEntryOrMove);
			Assert::IsTrue(o1.pullNextEval);
			Assert::IsTrue(sm.BlocksEntryOrMove());
			Assert::IsTrue(sm.PullNextEval());
			Assert::AreEqual(int64_t(10 * 1000000), o1.actionFromTimeUs);
			Assert::AreEqual(uint64_t(1), sm.Counters().marksRaised);

			// Duplicate ABR step while pending is coalesced visibly (never resets t0).
			const auto o2 = sm.OnAbrStep(11 * 1000000, -0.25);
			Assert::IsTrue(o2.action == StepMarkAction::None);
			Assert::IsTrue(o2.reason == StepMarkReason::AlreadyPending);
			Assert::AreEqual(int64_t(10 * 1000000), sm.MarkTimeUs());
			Assert::AreEqual(uint64_t(1), sm.Counters().coalescedWhilePending);
		}

		TEST_METHOD(UnconfirmedSteadyMarksMergeBucketByteIdenticallyToNoMark)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());
			const StepMarkLatchContext ctx = Latched1080();

			// Compare a reference accumulator (no marks) against a mark-guarded accumulator subjected to
			// 80 false steady-state ABR marks over a simulated hour (~80/h noise rate).
			double refCreditX = 0.0, refCreditY = 0.0;
			uint64_t refCount = 0;

			double guardedCreditX = 0.0, guardedCreditY = 0.0;
			uint64_t guardedCount = 0;
			uint64_t falseReleases = 0;

			// LS-IN-SIDT3 C7: the former "naive blind ABR-reset baseline" control was deleted. It counted its own increments and zeroed its own
			// sum, so it could not fail whatever ChainStepMark did. The production-facing discriminators are the asserts below: a mark that
			// released or voided on an unconfirmed step makes falseReleases > 0 or the merged-bucket sums differ from the reference path.
			uint64_t seq = 1;
			for (int m = 0; m < 80; ++m)
			{
				const int64_t tBase = static_cast<int64_t>(m) * 45;
				const auto raised = sm.OnAbrStep(tBase * 1000000, 0.15);
				Assert::IsTrue(raised.action == StepMarkAction::MarkPending);

				// Two non-contradicting post-t0 evaluations agreeing with 1920x1080.
				for (int e = 0; e < 2; ++e)
				{
					const double cr = 1.25 + 0.1 * static_cast<double>((m + e) % 5);
					const TentativeEvalRecord rec = EvalRec(tBase + e + 1, seq++, 1920, 1080, cr, false, false);

					// Reference path commits directly.
					refCreditX += rec.creditX;
					refCreditY += rec.creditY;
					++refCount;

					// Guarded path routes through StepMark tentative bucket.
					const auto out = sm.OnChainEvaluation(rec, ctx);
					if (out.action == StepMarkAction::ConfirmVoidAndRelease || out.action == StepMarkAction::ChallengeExpiredRelease)
						++falseReleases;

					if (e == 0)
					{
						Assert::IsTrue(sm.IsPending());
						Assert::IsTrue(out.blocksEntryOrMove);
					}
					else
					{
						Assert::IsTrue(out.action == StepMarkAction::CancelAndMergeBucket);
						Assert::IsTrue(out.reason == StepMarkReason::UnconfirmedTimeout);
						Assert::AreEqual(size_t(2), out.bucket.size());
						for (const auto& b : out.bucket)
						{
							guardedCreditX += b.creditX;
							guardedCreditY += b.creditY;
							++guardedCount;
						}
					}
				}
			}

			Assert::AreEqual(uint64_t(0), falseReleases);
			Assert::AreEqual(uint64_t(80), sm.Counters().unconfirmedTimeouts);
			Assert::AreEqual(refCount, guardedCount);
			// Exact bit-for-bit equality (same summation order in bucket merge as direct path).
			Assert::AreEqual(refCreditX, guardedCreditX);
			Assert::AreEqual(refCreditY, guardedCreditY);
		}

		TEST_METHOD(ConfirmedMarkVoidsPreStepCreditAndPreservesOnlyPostBucket)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());

			const int64_t t0 = 10 * 1000000;
			sm.OnAbrStep(t0, 0.25);

			// Eval at t = 11 s contradicts pre-step 540p -> confirms mark.
			const auto out = sm.OnChainEvaluation(EvalRec(11, 10, 1920, 1080, 3.5, true), Latched540());
			Assert::IsTrue(out.action == StepMarkAction::ConfirmVoidAndRelease);
			Assert::IsTrue(out.reason == StepMarkReason::ConfirmedByChainContradiction);
			Assert::AreEqual(t0, out.actionFromTimeUs);
			Assert::AreEqual(size_t(1), out.bucket.size());
			Assert::AreEqual(int64_t(11 * 1000000), out.bucket[0].timeUs);
			Assert::AreEqual(3.5, out.bucket[0].creditX, L"the post-t0 record is kept as delivered");
			// LS-IN-SIDT3 C7 / C8: the former "naive unvoided total" control and the test's own std::remove_if "void" were deleted (they
			// summed and erased the test's own vector, so they could not fail on any production change). The void is applied by the
			// estimator: ConfirmedMarkVoidsPreStepEvidenceInsideTheRealChainEstimator below drives ChainEstimator itself.
		}

		// LS-IN-SIDT3 C8: the backward void of a confirmed mark is applied by ChainEstimator (evidence.VoidBefore(actionFromTimeUs) in the
		// step-mark stage), not by the test. Fixture: SourceIdStageS2Tests::High1AbrStepUpConfirmedByChainAloneWhenClassicalSilentWithNegativeControl
		// part (a), sample for sample (SidSynthSnapshot.h reproduces S2Fx::MakeSynthSnapshot): chain-alone 1920x1080-in-4K latch over two shots,
		// a spurious mark that times out, then a real step to native 4K that the chain confirms (immediate release). Classical A is silent.
		// Observable: the latest evaluation's MEASURED hypothesis of the H axis (StatusInput().last.axis[0].measuredN / measuredLlr: ChainEvidence's
		// best hypothesis with the two-axis prior, read AFTER the step-mark stage of the same evaluation).
		// Bar (derived from ChainEvidence.h accumulation, defaults read from EvidenceSettings, not fitted): one shot adds at most
		// shotCapFraction x c1 to a hypothesis and the pair prior adds at most agreementBonus, so evidence that starts at t0 (one shot here) can
		// carry the 1920 hypothesis to at most ceiling = shotCapFraction x c1 + agreementBonus (0.5 x 14.87 + 2 = 9.44 nats). Before the step the
		// 1920 hypothesis latched chain-alone, which needs >= c1 over two capped shots, so without the void it stays above the ceiling (the OFF twin).
		// Fails if: the estimator stops calling evidence.VoidBefore on a confirmed mark (the ON run then keeps the OFF twin's evidence), or
		// VoidBefore keeps closed shots / the open shot older than t0.
		TEST_METHOD(ConfirmedMarkVoidsPreStepEvidenceInsideTheRealChainEstimator)
		{
			namespace C = SourceIdentity::Chain;
			namespace Syn = SidSynth;
			struct RunOut
			{
				int latchAfterStep = -1;
				int measuredN = 0;
				double measuredLlr = 0.0;
				double c1 = 0.0;
				C::EstimatorCounters counters;
			};
			auto run = [](bool enableStepMark) {
				RunOut out;
				ChainFx::ManualClock clk;
				C::EstimatorSettings cfg;
				cfg.safetyRules = true;
				cfg.jointLatch.enabled = true;
				cfg.stepMark.enabled = enableStepMark;
				cfg.conventionDrivenProposals = true;
				C::ChainEstimator est(cfg, clk.Fn());
				est.SetSynchronous(true);
				est.SetMode(C::EstimatorMode::On);
				est.SetClassicalFresh(false, 1.0, 1.0, false);
				uint64_t seq = 10;
				int s = 0;
				for (int shot = 0; shot < 2; ++shot)
				{
					for (int k = 0; k < 5; ++k, ++s, ++seq)
					{
						clk.Set(static_cast<double>(s) * 1500.0);
						const C::LineSnapshot up = Syn::MakeSynthSnapshot(Syn::kUhdW, Syn::kUhdH, 1920, 1080, Syn::kBilinear, 1, seq,
							static_cast<int64_t>(s) * 1000000, 8001u + seq, k == 0);
						Assert::IsTrue(est.SubmitLines(up));
					}
				}
				Assert::AreEqual(1920, est.StatusInput().latchNx, L"fixture: latched 1920x1080 chain-alone (S2 High1 (a))");
				const int64_t tSpuriousUs = static_cast<int64_t>(s) * 1000000;
				est.NoteAbrStepEvent(tSpuriousUs, +0.25, seq);
				for (int k = 0; k < 2; ++k, ++s, ++seq)
				{
					clk.Set(static_cast<double>(s) * 1500.0);
					const C::LineSnapshot staticUp = Syn::MakeSynthSnapshot(Syn::kUhdW, Syn::kUhdH, 1920, 1080, Syn::kBilinear, 1, seq,
						static_cast<int64_t>(s) * 1000000, 8101u + seq, false);
					Assert::IsTrue(est.SubmitLines(staticUp));
				}
				const int64_t tStepUs = static_cast<int64_t>(s) * 1000000;
				est.SetClassicalFresh(false, 1.0, 1.0, false);
				est.NoteAbrStepEvent(tStepUs, +0.50, seq);
				for (int k = 0; k < 2; ++k, ++s, ++seq)
				{
					clk.Set(static_cast<double>(s) * 1500.0);
					const C::LineSnapshot nat = Syn::MakeSynthSnapshot(Syn::kUhdW, Syn::kUhdH, Syn::kUhdW, Syn::kUhdH, Syn::kBilinear, 1, seq,
						static_cast<int64_t>(s) * 1000000, 8201u + seq, false);
					Assert::IsTrue(est.SubmitLines(nat));
				}
				const C::ChainStatusInput st = est.StatusInput();
				Assert::IsTrue(st.haveEval, L"fixture: the last evaluation is reported");
				out.latchAfterStep = st.latchNx;
				out.measuredN = st.last.axis[0].measuredN;
				out.measuredLlr = st.last.axis[0].measuredLlr;
				out.c1 = st.last.c1;
				out.counters = est.GetCounters();
				return out;
			};

			const C::EvidenceSettings ev;
			const RunOut on = run(true);
			const double ceiling = ev.shotCapFraction * on.c1 + ev.agreementBonus;
			Assert::IsTrue(on.c1 > 0.0, L"fixture: c1 reported");
			Assert::IsTrue(on.counters.stepMark.confirmedByChain >= 1, L"fixture: the step to native was confirmed by the chain");
			Assert::AreEqual(0, on.latchAfterStep, L"fixture: the confirmed step-up released the latch (S2 High1 (a))");
			Assert::IsFalse(std::abs(on.measuredN - 1920) <= 1 && on.measuredLlr > ceiling,
				L"after the confirmed mark no pre-step 1920 evidence is left: the measured ~1920 hypothesis carries at most one post-t0 shot");

			// Negative control (the estimator without the step mark = the evidence a non-voiding estimator keeps): the same stream leaves the
			// pre-step 1920 latch holding and the raw ~1920 hypothesis (1919..1921) as the measured best, above the one-shot ceiling.
			const RunOut off = run(false);
			Assert::AreEqual(uint64_t(0), off.counters.stepMark.confirmedByChain, L"control: no mark, nothing confirmed");
			Assert::AreEqual(1920, off.latchAfterStep, L"control: without the void the snapped 1920 latch still holds");
			Assert::IsTrue(std::abs(off.measuredN - 1920) <= 1, L"control: without the void the stale ~1920 hypothesis is still the measured best");
			Assert::IsTrue(off.measuredLlr > ceiling, L"control: without the void the stale 1920 evidence exceeds what one post-t0 shot can earn");
		}

		TEST_METHOD(ConfirmedStepToLargerTruthReleasesImmediatelyByClassicalOrChain)
		{
			using namespace StepMarkFx;
			// (a) Confirmed by 2 consecutive fresh informative classical frames at 1920x1080 (larger than 960x540).
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched540();
				sm.OnAbrStep(20 * 1000000, 0.25);

				// Pre-t0 frame and voided frame must NOT count toward confirmation.
				const auto oPre = sm.OnClassicalFrame(ClassicalFrame(19, 1920, 1080), ctx);
				Assert::IsTrue(oPre.action == StepMarkAction::None);
				const auto oVoid = sm.OnClassicalFrame(ClassicalFrame(21, 1920, 1080, true, true), ctx);
				Assert::IsTrue(oVoid.action == StepMarkAction::None);

				// 1st valid post-t0 frame: still pending (needs 2 consecutive).
				const auto oF1 = sm.OnClassicalFrame(ClassicalFrame(21, 1920, 1080), ctx);
				Assert::IsTrue(oF1.action == StepMarkAction::None);
				Assert::IsTrue(sm.IsPending());

				// SID fix H2 (E1c criterion 4): the 2nd consecutive classical frame no longer confirms (closed E1c gate); the
				// mark stays pending and the chain contradiction confirms the step to the larger truth with an immediate release.
				const auto oF2 = sm.OnClassicalFrame(ClassicalFrame(22, 1920, 1080), ctx);
				Assert::IsTrue(oF2.action == StepMarkAction::None);
				// Review M1: the confirm logic still runs behind the gate; its decision is reported (classicalWouldConfirm / action).
				Assert::IsFalse(oPre.classicalWouldConfirm || oVoid.classicalWouldConfirm || oF1.classicalWouldConfirm,
					L"pre-t0, voided and single frames never reach a confirmation");
				Assert::IsTrue(oF2.classicalWouldConfirm && oF2.classicalWouldAction == StepMarkAction::ConfirmVoidAndRelease,
					L"2 consecutive post-t0 frames at the larger 1920x1080 reach a confirm-and-release decision");
				Assert::AreEqual(uint64_t(1), sm.Counters().classicalWouldConfirm);
				Assert::IsTrue(oF2.reason != StepMarkReason::ConfirmedByClassicalPair);
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
				Assert::IsTrue(sm.IsPending());
				const auto oChain = sm.OnChainEvaluation(EvalRec(23, 1, 1920, 1080, 1.0, true), ctx);
				Assert::IsTrue(oChain.action == StepMarkAction::ConfirmVoidAndRelease);
				Assert::IsTrue(oChain.reason == StepMarkReason::ConfirmedByChainContradiction);
				Assert::IsTrue((oChain.reasonBits & kReasonLatchRelease) != 0u);
				Assert::AreEqual(uint64_t(1), sm.Counters().immediateReleases);
				Assert::IsFalse(sm.IsPending());
			}

			// (b) Confirmed step-up to native 4K (larger than 1920x1080) via chain native reading.
			{
				ChainStepMark sm(Enabled());
				sm.OnAbrStep(30 * 1000000, 0.50);
				const auto out = sm.OnChainEvaluation(EvalRec(31, 1, 0, 0, 0.0, false, true), Latched1080());
				Assert::IsTrue(out.action == StepMarkAction::ConfirmVoidAndRelease);
				Assert::AreEqual(uint64_t(1), sm.Counters().immediateReleases);
			}
		}

		TEST_METHOD(ConfirmedStepToSmallerTruthChallengesForDwellPlusEvalThenReleases)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());
			const StepMarkLatchContext ctx = Latched1080();

			sm.OnAbrStep(10 * 1000000, -0.25);
			// Step-down from 1920x1080 -> 960x540: opens challenge instead of immediate mid-shot release.
			const auto oConf = sm.OnChainEvaluation(EvalRec(11, 1, 960, 540, 2.0, true), ctx);
			Assert::IsTrue(oConf.action == StepMarkAction::ConfirmVoidAndChallenge);
			Assert::IsTrue(sm.IsChallenging());
			Assert::AreEqual(uint64_t(1), sm.Counters().challengesOpened);

			// Before 3 s dwell (t = 13 s, elapsed 2 s): still challenging.
			const auto oWait1 = sm.OnChainEvaluation(EvalRec(13, 2, 960, 540, 2.0), ctx, false);
			Assert::IsTrue(oWait1.action == StepMarkAction::None);
			Assert::IsTrue(sm.IsChallenging());

			// At dwell end (t = 14 s, elapsed 3 s): 1 extra evaluation allowed (N2 rule).
			const auto oExtra = sm.OnChainEvaluation(EvalRec(14, 3, 960, 540, 2.0), ctx, false);
			Assert::IsTrue(oExtra.action == StepMarkAction::None);
			Assert::IsTrue(sm.IsChallenging());

			// Next eval past dwell (t = 15 s): ChallengeExpiredRelease fires!
			const auto oRel = sm.OnChainEvaluation(EvalRec(15, 4, 960, 540, 2.0), ctx, false);
			Assert::IsTrue(oRel.action == StepMarkAction::ChallengeExpiredRelease);
			Assert::IsTrue(oRel.reason == StepMarkReason::ChallengeExpired);
			Assert::IsTrue((oRel.reasonBits & kReasonLatchRelease) != 0u);
			Assert::IsFalse(sm.IsChallenging());
			Assert::AreEqual(uint64_t(1), sm.Counters().challengeReleases);

			// Verify re-confirmation during challenge clears challenge without releasing.
			sm.OnAbrStep(30 * 1000000, -0.25);
			sm.OnChainEvaluation(EvalRec(31, 5, 960, 540, 2.0, true), ctx);
			Assert::IsTrue(sm.IsChallenging());
			const auto oClr = sm.OnChainEvaluation(EvalRec(32, 6, 1920, 1080, 4.0), ctx, true);
			Assert::IsTrue(oClr.action == StepMarkAction::None);
			Assert::IsTrue(oClr.reason == StepMarkReason::ChallengeClearedByReconfirm);
			Assert::IsFalse(sm.IsChallenging());
			Assert::AreEqual(uint64_t(1), sm.Counters().challengesCleared);
		}

		TEST_METHOD(MarksOnNativeStreamAddZeroFalseEntriesAndNeverRelease)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());
			StepMarkLatchContext unlatched; // latched == false

			// Unconfirmed mark on native: merges bucket back, no release.
			sm.OnAbrStep(10 * 1000000, -0.20);
			sm.OnChainEvaluation(EvalRec(11, 1, 0, 0, 0.0, false, false), unlatched);
			const auto oUnconf = sm.OnChainEvaluation(EvalRec(12, 2, 0, 0, 0.0, false, false), unlatched);
			Assert::IsTrue(oUnconf.action == StepMarkAction::CancelAndMergeBucket);
			Assert::AreEqual(uint64_t(0), sm.Counters().immediateReleases);

			// Confirmed mark on native: ConfirmVoidOnly (voids stale pre-t0, never enters/releases).
			sm.OnAbrStep(20 * 1000000, 0.25);
			const auto oConf = sm.OnChainEvaluation(EvalRec(21, 3, 1920, 1080, 1.0, true, false), unlatched);
			Assert::IsTrue(oConf.action == StepMarkAction::ConfirmVoidOnly);
			Assert::AreEqual(uint64_t(0), sm.Counters().immediateReleases);
			Assert::AreEqual(uint64_t(0), sm.Counters().challengesOpened);
		}

		TEST_METHOD(ResetOnCutDiscontinuityAndBackwardTimeIsCleanAndVisible)
		{
			using namespace StepMarkFx;
			ChainStepMark sm(Enabled());

			sm.OnAbrStep(50 * 1000000, 0.25);
			Assert::IsTrue(sm.IsPending());
			const auto oCut = sm.Reset(StepMarkReason::ResetOnCut);
			Assert::IsTrue(oCut.reason == StepMarkReason::ResetOnCut);
			Assert::IsFalse(sm.IsPending());
			Assert::AreEqual(uint64_t(1), sm.Counters().resetsOnCut);

			sm.OnAbrStep(60 * 1000000, 0.25);
			const auto oDisc = sm.Reset(StepMarkReason::ResetDiscontinuity);
			Assert::IsTrue(oDisc.reason == StepMarkReason::ResetDiscontinuity);
			Assert::IsFalse(sm.IsPending());
			Assert::AreEqual(uint64_t(1), sm.Counters().resetsDiscontinuity);

			// Backward source time while pending triggers explicit BackwardTimeReset.
			sm.OnAbrStep(100 * 1000000, 0.25);
			const auto oBack = sm.OnChainEvaluation(EvalRec(90, 1, 1920, 1080, 1.0), Latched1080());
			Assert::IsTrue(oBack.reason == StepMarkReason::BackwardTimeReset);
			Assert::IsFalse(sm.IsPending());
			Assert::AreEqual(uint64_t(1), sm.Counters().resetsBackwardTime);
		}

		TEST_METHOD(SteadyNativeStreamWithChainSeesNativeNeverFalselyConfirmsAbrMark)
		{
			using namespace StepMarkFx;
			// HIGH-1 regression: steady native stream (!ctx.latched) with chainSeesNative == true MUST cancel
			// unconfirmed after confirmWindowEvals rather than falsely confirming every ABR mark.
			ChainStepMark sm(Enabled());
			StepMarkLatchContext unlatched;

			sm.OnAbrStep(10 * 1000000, -0.20);
			const auto o1 = sm.OnChainEvaluation(EvalRec(11, 1, 0, 0, 0.0, false, true), unlatched);
			Assert::IsTrue(sm.IsPending());
			Assert::IsTrue(o1.action == StepMarkAction::None);

			const auto o2 = sm.OnChainEvaluation(EvalRec(12, 2, 0, 0, 0.0, false, true), unlatched);
			Assert::IsTrue(o2.action == StepMarkAction::CancelAndMergeBucket);
			Assert::IsTrue(o2.reason == StepMarkReason::UnconfirmedTimeout);
			Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByChain);
			Assert::AreEqual(uint64_t(1), sm.Counters().unconfirmedTimeouts);
		}

		TEST_METHOD(SpuriousAbrMarkDuringActiveChallengePreservesAndResumesChallenge)
		{
			using namespace StepMarkFx;
			// HIGH-2 regression: spurious OnAbrStep during Challenging must NOT wipe or reset the active challenge;
			// when the spurious mark times out unconfirmed, the original challenge resumes with its original deadline.
			ChainStepMark sm(Enabled());
			const StepMarkLatchContext ctx = Latched1080();

			sm.OnAbrStep(10 * 1000000, -0.25);
			const auto oConf = sm.OnChainEvaluation(EvalRec(11, 1, 960, 540, 2.0, true), ctx);
			Assert::IsTrue(oConf.action == StepMarkAction::ConfirmVoidAndChallenge);
			Assert::IsTrue(sm.IsChallenging());

			// Spurious ABR mark interrupts at t = 12 s.
			const auto oSpur = sm.OnAbrStep(12 * 1000000, 0.15);
			Assert::IsTrue(oSpur.action == StepMarkAction::MarkPending);
			Assert::IsTrue(sm.IsPending());

			// Two non-contradicting evals at t = 13 s, 14 s -> cancels spurious mark & resumes original challenge!
			sm.OnChainEvaluation(EvalRec(13, 2, 1920, 1080, 1.0, false), ctx);
			const auto oResume = sm.OnChainEvaluation(EvalRec(14, 3, 1920, 1080, 1.0, false), ctx);
			Assert::IsTrue(oResume.action == StepMarkAction::CancelAndMergeBucket);
			Assert::IsTrue(oResume.state == StepMarkState::Challenging);
			Assert::IsTrue(sm.IsChallenging());
			Assert::AreEqual(uint64_t(1), sm.Counters().challengesResumedAfterUnconfirmed);

			// Because original challengeStartUs_ (11 s) was preserved, at t = 15 s (elapsed 4 s >= 3 s) it consumes
			// its 1 extra eval and releases on t = 16 s!
			const auto oExtra = sm.OnChainEvaluation(EvalRec(15, 4, 960, 540, 1.0, false), ctx);
			Assert::IsTrue(oExtra.action == StepMarkAction::None);
			Assert::IsTrue(sm.IsChallenging());
			const auto oRel = sm.OnChainEvaluation(EvalRec(16, 5, 960, 540, 1.0, false), ctx);
			Assert::IsTrue(oRel.action == StepMarkAction::ChallengeExpiredRelease);
			Assert::AreEqual(uint64_t(1), sm.Counters().challengeReleases);
		}

		TEST_METHOD(VoidedFrameResetsClassicalStreakAndUnlatchedSteady1080pDoesNotSelfVoid)
		{
			using namespace StepMarkFx;
			// MEDIUM-2a: a voided classical frame between two valid frames resets the consecutive streak.
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched540();
				sm.OnAbrStep(10 * 1000000, 0.25);

				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(11, 1920, 1080), ctx).action == StepMarkAction::None);
				// Voided frame breaks streak!
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(12, 1920, 1080, true, true), ctx).action == StepMarkAction::None);
				// Next single valid frame must be streak == 1 (NOT confirm yet).
				const auto o13 = sm.OnClassicalFrame(ClassicalFrame(13, 1920, 1080), ctx);
				Assert::IsTrue(o13.action == StepMarkAction::None);
				Assert::IsFalse(o13.classicalWouldConfirm, L"the voided frame reset the streak: one frame does not reach a decision");
				Assert::IsTrue(sm.IsPending());
				// SID fix H2 (E1c criterion 4): a second consecutive valid frame no longer confirms (closed E1c gate).
				const auto oConf = sm.OnClassicalFrame(ClassicalFrame(14, 1920, 1080), ctx);
				Assert::IsTrue(oConf.action == StepMarkAction::None);
				// Review M1: the confirm logic still runs behind the gate; its decision is reported (classicalWouldConfirm / action).
				Assert::IsTrue(oConf.classicalWouldConfirm && oConf.classicalWouldAction == StepMarkAction::ConfirmVoidAndRelease);
				Assert::IsTrue(sm.IsPending());
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
			}

			// MEDIUM-2b: unlatched acquiring steady 1080p stream does NOT self-void on false ABR mark.
			{
				ChainStepMark sm(Enabled());
				StepMarkLatchContext unlatched; // no latched pair
				sm.OnAbrStep(20 * 1000000, 0.20);
				// C1 (P6-SID-GATE): with the E1c gate closed OnClassicalFrame never acts, so action/confirmedByClassical cannot fail; the asserts
				// below read the rule's own decision (classicalWouldConfirm), which a deleted MEDIUM-2 guard would flip.
				const auto o21 = sm.OnClassicalFrame(ClassicalFrame(21, 1920, 1080), unlatched);
				const auto o22 = sm.OnClassicalFrame(ClassicalFrame(22, 1920, 1080), unlatched);
				Assert::IsTrue(o21.action == StepMarkAction::None && o22.action == StepMarkAction::None);
				Assert::IsFalse(o21.classicalWouldConfirm || o22.classicalWouldConfirm,
					L"MEDIUM-2b: an unlatched steady 1080p reading never reaches a (would-be) confirmation");
				Assert::AreEqual(uint64_t(0), sm.Counters().classicalWouldConfirm);
				Assert::IsTrue(sm.IsPending());
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);

				// Positive twin: the SAME two frames under a latched 960x540 context reach the would-be release decision.
				ChainStepMark twin(Enabled());
				twin.OnAbrStep(20 * 1000000, 0.20);
				const StepMarkLatchContext latched = Latched540();
				const auto t21 = twin.OnClassicalFrame(ClassicalFrame(21, 1920, 1080), latched);
				const auto t22 = twin.OnClassicalFrame(ClassicalFrame(22, 1920, 1080), latched);
				Assert::IsFalse(t21.classicalWouldConfirm, L"twin: one frame is not a streak");
				Assert::IsTrue(t22.classicalWouldConfirm, L"twin: latched, the same readings reach the would-be confirmation");
				Assert::AreEqual(uint64_t(1), twin.Counters().classicalWouldConfirm);
			}
		}

		TEST_METHOD(AdversarialClassicalNonConventionalMismatchInfAndBucketOverflowCap)
		{
			using namespace StepMarkFx;
			const double inf = std::numeric_limits<double>::infinity();

			// 1. +Inf / -Inf ratioStep rejected visibly without raising a mark.
			{
				ChainStepMark sm(Enabled());
				Assert::IsTrue(sm.OnAbrStep(10 * 1000000, inf).reason == StepMarkReason::InvalidInput);
				Assert::IsTrue(sm.OnAbrStep(10 * 1000000, -inf).reason == StepMarkReason::InvalidInput);
				Assert::IsFalse(sm.IsPending());
				Assert::AreEqual(uint64_t(2), sm.Counters().rejectedInvalidInput);
			}

			// 2. Non-conventional (1600x900) and parked anamorphic (1440x1080) classical frames MUST NEVER confirm.
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched540();
				sm.OnAbrStep(10 * 1000000, 0.25);
				// C1 (P6-SID-GATE): with the E1c gate closed OnClassicalFrame never acts, so action/confirmedByClassical cannot fail; the asserts
				// read the rule's own decision (classicalWouldConfirm), which a deleted AgreeingPair check would flip.
				const int frameW[4] = { 1600, 1600, 1440, 1440 };
				const int frameH[4] = { 900, 900, 1080, 1080 };
				for (int i = 0; i < 4; ++i)
				{
					const auto o = sm.OnClassicalFrame(ClassicalFrame(11 + i, frameW[i], frameH[i]), ctx);
					Assert::IsTrue(o.action == StepMarkAction::None);
					Assert::IsFalse(o.classicalWouldConfirm, L"non-conventional / parked anamorphic pairs never reach a decision");
				}
				Assert::IsTrue(sm.IsPending());
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
				Assert::AreEqual(uint64_t(0), sm.Counters().classicalWouldConfirm);

				// Positive twin on the same pending mark: two conventional 1920x1080 frames reach the would-be confirmation.
				Assert::IsFalse(sm.OnClassicalFrame(ClassicalFrame(15, 1920, 1080), ctx).classicalWouldConfirm);
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(16, 1920, 1080), ctx).classicalWouldConfirm,
					L"twin: a conventional pair under the same latch reaches the would-be confirmation");
				Assert::AreEqual(uint64_t(1), sm.Counters().classicalWouldConfirm);
			}

			// 3. Classical reading matching latched pair OR alternating different pairs must NOT confirm until 2 matching consecutive frames.
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched1080();
				sm.OnAbrStep(10 * 1000000, -0.25);
				// Same as latched (1920x1080): never confirms.
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(11, 1920, 1080), ctx).action == StepMarkAction::None);
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(12, 1920, 1080), ctx).action == StepMarkAction::None);
				// Alternating 1280x720 then 960x540: streak resets to 1, does NOT confirm.
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(13, 1280, 720), ctx).action == StepMarkAction::None);
				Assert::IsTrue(sm.OnClassicalFrame(ClassicalFrame(14, 960, 540), ctx).action == StepMarkAction::None);
				Assert::IsTrue(sm.IsPending());
				// SID fix H2 (E1c criterion 4): a second consecutive 960x540 no longer confirms (closed E1c gate).
				const auto oConf = sm.OnClassicalFrame(ClassicalFrame(15, 960, 540), ctx);
				Assert::IsTrue(oConf.action == StepMarkAction::None);
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
				// Review M1: the confirm logic still runs behind the gate; its decision is reported (classicalWouldConfirm / action).
				Assert::IsTrue(oConf.classicalWouldConfirm && oConf.classicalWouldAction == StepMarkAction::ConfirmVoidAndChallenge,
					L"2 consecutive 960x540 under a 1920x1080 latch reach the step-down challenge decision");
				Assert::AreEqual(uint64_t(1), sm.Counters().classicalWouldConfirm, L"non-conventional, same-as-latched and alternating frames never did");
			}

			// 4. Bounded tentative bucket enforces maxBucketRecords visibly (Rule 2 + Rule 4).
			{
				StepMarkSettings cfg = Enabled();
				cfg.maxBucketRecords = 4;
				cfg.confirmWindowEvals = 6;
				ChainStepMark sm(cfg);
				const StepMarkLatchContext ctx = Latched1080();
				sm.OnAbrStep(10 * 1000000, 0.20);
				for (int e = 1; e <= 5; ++e)
					Assert::IsTrue(sm.OnChainEvaluation(EvalRec(10 + e, static_cast<uint64_t>(e), 1920, 1080, 1.0, false), ctx).action == StepMarkAction::None);
				const auto oEnd = sm.OnChainEvaluation(EvalRec(16, 6, 1920, 1080, 1.0, false), ctx);
				Assert::IsTrue(oEnd.action == StepMarkAction::CancelAndMergeBucket);
				Assert::AreEqual(size_t(4), oEnd.bucket.size());
				Assert::AreEqual(uint64_t(3), oEnd.bucket.front().evalSeq, L"oldest 2 records evicted FIFO");
				Assert::AreEqual(uint64_t(6), oEnd.bucket.back().evalSeq);
				Assert::AreEqual(uint64_t(2), sm.Counters().bucketOverflowDrops);
			}
		}

		// H1 Red-Team proving test: blind-classical native reading (nativeReading == true, positiveDetailAbove == false)
		// MUST NEVER confirm a pending ABR step mark (0 false releases across 10 spurious marks while latched),
		// with a same-input negative control proving genuine positiveDetailAbove == true on 2 consecutive fresh frames
		// DOES confirm and immediately release!
		TEST_METHOD(H1BlindClassicalNativeWithoutPositiveDetailAboveNeverConfirmsStepMark)
		{
			using namespace StepMarkFx;

			// Contract default check: StepMarkClassicalFrame::positiveDetailAbove defaults to false.
			const StepMarkClassicalFrame defFrame;
			Assert::IsFalse(defFrame.positiveDetailAbove, L"H1: StepMarkClassicalFrame::positiveDetailAbove must default to false");

			// 1. Latched 1920x1080 + 10 spurious ABR marks + steady blind-classical native (positiveDetailAbove = false):
			//    MUST produce 0 confirmations and 0 false releases!
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched1080();
				uint64_t seq = 1;
				for (int m = 0; m < 10; ++m)
				{
					const int64_t t0 = static_cast<int64_t>(10 + m * 20);
					const auto raised = sm.OnAbrStep(t0 * 1000000, +0.50);
					Assert::IsTrue(raised.action == StepMarkAction::MarkPending);

					for (int f = 1; f <= 2; ++f)
					{
						StepMarkClassicalFrame blindNative = ClassicalFrame(t0 + f, 0, 0, true, false, true);
						blindNative.positiveDetailAbove = false; // blind classical reading native with NO positive above-band detail
						const auto oCf = sm.OnClassicalFrame(blindNative, ctx);
						Assert::IsTrue(oCf.action == StepMarkAction::None,
							L"H1: blind-classical native (positiveDetailAbove=false) must never confirm pending ABR mark");
						// C1 (P6-SID-GATE): action is None for any frame while the E1c gate is closed; the rule's own decision is
						// classicalWouldConfirm (positive twin: part 2 below, the same frames with positiveDetailAbove = true).
						Assert::IsFalse(oCf.classicalWouldConfirm,
							L"H1: blind-classical native never reaches a (would-be) confirmation");
						Assert::IsTrue(sm.IsPending());
					}

					// Two steady non-contradicting chain evals at 1920x1080 -> unconfirmed timeout, bucket merged!
					Assert::IsTrue(sm.OnChainEvaluation(EvalRec(t0 + 1, seq++, 1920, 1080, 1.5, false, false), ctx).action == StepMarkAction::None);
					const auto oEnd = sm.OnChainEvaluation(EvalRec(t0 + 2, seq++, 1920, 1080, 1.5, false, false), ctx);
					Assert::IsTrue(oEnd.action == StepMarkAction::CancelAndMergeBucket);
					Assert::IsTrue(oEnd.reason == StepMarkReason::UnconfirmedTimeout);
				}

				Assert::AreEqual(uint64_t(10), sm.Counters().marksRaised);
				Assert::AreEqual(uint64_t(10), sm.Counters().unconfirmedTimeouts);
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
				Assert::AreEqual(uint64_t(0), sm.Counters().classicalWouldConfirm, L"C1: 20 blind-native frames, no would-be confirmation");
				Assert::AreEqual(uint64_t(0), sm.Counters().immediateReleases);
			}

			// 2. Mandatory Rule 3 Negative Control on EXACT SAME latched context & native frames:
			//    setting positiveDetailAbove = true (genuine above-band detail measured) on 2 consecutive fresh frames
			//    DOES confirm via ConfirmedByClassicalPair and immediately releases!
			{
				ChainStepMark sm(Enabled());
				const StepMarkLatchContext ctx = Latched1080();
				Assert::IsTrue(sm.OnAbrStep(10 * 1000000, +0.50).action == StepMarkAction::MarkPending);

				StepMarkClassicalFrame det1 = ClassicalFrame(11, 0, 0, true, false, true);
				det1.positiveDetailAbove = true;
				const auto o1 = sm.OnClassicalFrame(det1, ctx);
				Assert::IsTrue(o1.action == StepMarkAction::None, L"1st positiveDetailAbove native frame waits for 2nd consecutive frame");
				Assert::IsTrue(sm.IsPending());

				StepMarkClassicalFrame det2 = ClassicalFrame(12, 0, 0, true, false, true);
				det2.positiveDetailAbove = true;
				// SID fix H2 (E1c criterion 4): even positive per-frame detail above no longer confirms from classical frames
				// (closed E1c gate); the frames are counted, the mark stays pending.
				const auto o2 = sm.OnClassicalFrame(det2, ctx);
				Assert::IsTrue(o2.action == StepMarkAction::None,
					L"classical frames never confirm while the E1c gate is closed (SidGates.h)");
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
				Assert::AreEqual(uint64_t(2), sm.Counters().classicalFramesIgnoredByGate);
				Assert::IsTrue(sm.IsPending());
				// Review M1: the confirm logic still runs behind the gate; its decision is reported (classicalWouldConfirm / action).
				Assert::IsTrue(o2.classicalWouldConfirm && o2.classicalWouldAction == StepMarkAction::ConfirmVoidAndRelease,
					L"positive detail-above native frames reach the native-release decision (blind native frames never do)");
			}

			// 3. Unlatched context (!ctx.latched): even nativeReading=true + positiveDetailAbove=true does NOT falsely confirm.
			{
				ChainStepMark sm(Enabled());
				StepMarkLatchContext unlatched;
				Assert::IsTrue(sm.OnAbrStep(50 * 1000000, +0.50).action == StepMarkAction::MarkPending);

				StepMarkClassicalFrame det1 = ClassicalFrame(51, 0, 0, true, false, true);
				det1.positiveDetailAbove = true;
				StepMarkClassicalFrame det2 = ClassicalFrame(52, 0, 0, true, false, true);
				det2.positiveDetailAbove = true;
				// C1 (P6-SID-GATE): action is None for any frame while the E1c gate is closed; the rule's own decision is
				// classicalWouldConfirm (positive twin: part 2 above, the same frames under a latched context reach it).
				const auto u1 = sm.OnClassicalFrame(det1, unlatched);
				const auto u2 = sm.OnClassicalFrame(det2, unlatched);
				Assert::IsTrue(u1.action == StepMarkAction::None && u2.action == StepMarkAction::None);
				Assert::IsFalse(u1.classicalWouldConfirm || u2.classicalWouldConfirm,
					L"unlatched: native + positive detail above never reaches a (would-be) confirmation");
				Assert::AreEqual(uint64_t(0), sm.Counters().classicalWouldConfirm);
				Assert::IsTrue(sm.IsPending());
				Assert::AreEqual(uint64_t(0), sm.Counters().confirmedByClassical);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ChainEvidenceVoidBeforeMidOpenShotSplitAndMaxOpenSamplesCoalescing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChainEvidenceVoidBeforeMidOpenShotSplitAndMaxOpenSamplesCoalescing)
		{
			using namespace SourceIdentity::Chain;

			auto makeVr = [](int n, double stat, double baseCodes) {
				VerifyResult vr;
				CandidateResult cr;
				cr.nProposed = n;
				cr.n = n;
				cr.valid = true;
				cr.exactDone = true;
				cr.kernel = 5;
				cr.family = 2;
				cr.stat = stat;
				cr.coarseStat = stat;
				cr.floorCodes = 0.3;
				cr.baselineMedian = baseCodes;
				cr.lineCount = 16;
				cr.lineStat.assign(16u, stat);
				cr.lineBase.assign(16u, baseCodes);
				cr.lineRms.assign(16u, 0.3);
				vr.candidates.push_back(cr);
				return vr;
			};

			auto submitSample = [&](ChainEvidence& ev, int n, int64_t timeUs, uint32_t shotId) {
				const VerifyResult vr = makeVr(n, -1.2, 8.0);
				AxisObservation obs;
				obs.verify = &vr;
				obs.axisLen = 1920;
				obs.floorCodes = 0.3;
				obs.probeRan = true;
				obs.probeSeen = true;
				obs.shotId = shotId;
				obs.timeUs = timeUs;
				obs.rasterW = 1920;
				obs.rasterH = 1080;
				EvidenceUpdate u;
				Assert::IsTrue(ev.Submit(0, obs, u));
				return u;
			};

			// Part 1: Mid-open-shot VoidBefore split -> requeueToPending when post-cutoff dwell < minShotDwellSec.
			{
				EvidenceSettings s;
				s.minShotDwellSec = 1.0;
				s.incrementMax = 3.0;
				s.shotCapFraction = 2.0; // cap > 25 nats so shot cap does not mask exact sums
				s.windowMinSec = 60.0;
				ChainEvidence ev(s);

				// Open shot 1 at 0.0 s, accumulate n=720 through 1.2 s (dwell met).
				submitSample(ev, 720, 0, 1u);
				submitSample(ev, 720, 600000, 1u);
				submitSample(ev, 720, 1200000, 1u);
				Assert::IsTrue(ev.ShotDiagAtN(0, 720).shotMet);
				Assert::AreEqual(9.0, ev.LlrAtN(0, 720), 1e-6);

				// Same open shot 1: add n=960 at 2.0 s and 2.4 s (post-cutoff span 0.4 s < 1.0 s).
				submitSample(ev, 960, 2000000, 1u);
				submitSample(ev, 960, 2400000, 1u);
				Assert::AreEqual(6.0, ev.LlrAtN(0, 960), 1e-6);

				// Void everything strictly before 2.0 s: n=720 purged, n=960 requeued to pending until dwell is re-met.
				ev.VoidBefore(2000000);
				const auto d720 = ev.ShotDiagAtN(0, 720);
				const auto d960 = ev.ShotDiagAtN(0, 960);
				Assert::IsFalse(d720.haveSlot, L"Pre-cutoff n=720 must be purged completely");
				Assert::AreEqual(0.0, d720.open, 1e-9);
				Assert::IsFalse(d960.haveSlot, L"Post-cutoff n=960 (< 1.0 s dwell) must be requeued to pending");
				Assert::AreEqual(0.0, d960.open, 1e-9);
				Assert::AreEqual(6.0, d960.pending, 1e-6);
				Assert::IsFalse(d960.shotMet);
				Assert::IsTrue(ev.LlrAtN(0, 720) < -1e8);
				Assert::IsTrue(ev.LlrAtN(0, 960) < -1e8);

				// At t = 3.1 s (1.1 s >= 1.0 s since 2.0 s cutoff), dwell is met and pending promotes to 9.0.
				submitSample(ev, 960, 3100000, 1u);
				const auto d960After = ev.ShotDiagAtN(0, 960);
				Assert::IsTrue(d960After.shotMet);
				Assert::AreEqual(0.0, d960After.pending, 1e-9);
				Assert::AreEqual(9.0, d960After.open, 1e-6);
				Assert::AreEqual(9.0, ev.LlrAtN(0, 960), 1e-6);
			}

			// Part 2: Continuous shot > kMaxOpenSamples (64) coalescing + postCutoffMetDwell == true vs un-voided control.
			{
				EvidenceSettings s;
				s.minShotDwellSec = 1.0;
				s.incrementMax = 1.0;
				s.shotCapFraction = 10.0; // cap > 100 nats so exact open-shot sums are directly observable
				s.windowMinSec = 60.0;

				ChainEvidence evVoided(s);
				ChainEvidence evControl(s);

				// Push 70 pre-cutoff n=720 samples (0.1..7.0 s, exercising > 64 coalescing) + 15 post-cutoff (8.0..9.4 s).
				for (int i = 1; i <= 70; ++i)
				{
					const int64_t tUs = static_cast<int64_t>(i) * 100000;
					submitSample(evVoided, 720, tUs, 1u);
					submitSample(evControl, 720, tUs, 1u);
				}
				for (int i = 0; i < 15; ++i)
				{
					const int64_t tUs = 8000000 + static_cast<int64_t>(i) * 100000;
					submitSample(evVoided, 720, tUs, 1u);
					submitSample(evControl, 720, tUs, 1u);
				}

				evVoided.VoidBefore(8000000);
				Assert::IsTrue(evVoided.ShotDiagAtN(0, 720).shotMet, L"Post-cutoff 1.4 s >= 1.0 s keeps shotMet true");
				Assert::AreEqual(15.0, evVoided.LlrAtN(0, 720), 1e-6, L"VoidBefore retains exact 15 post-cutoff samples after >64 coalescing");
				Assert::AreEqual(85.0, evControl.LlrAtN(0, 720), 1e-6, L"Un-voided control retains all 85 samples");
			}
		}
	};
}
