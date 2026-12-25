// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <CppUnitTest.h>

#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmup.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Batch2bTests
{
	uint16_t Code8ToQ6(double code8)
	{
		const double clamped = (std::max)(0.0, (std::min)(255.0, code8));
		const long v = std::lround(clamped * 256.0);
		return static_cast<uint16_t>((std::max)(0L, (std::min)(65535L, v)));
	}

	template <class PixelFn>
	VpUnit::SourceStats::Record BuildStatsRecord(uint32_t hw, uint32_t hh, PixelFn fn)
	{
		std::vector<uint16_t> half(static_cast<size_t>(hw) * static_cast<size_t>(hh), 0);
		for (uint32_t y = 0; y < hh; ++y)
			for (uint32_t x = 0; x < hw; ++x)
				half[static_cast<size_t>(y) * hw + x] = Code8ToQ6(fn(x, y));
		VpUnit::SourceStats::Accumulator acc;
		acc.Reset(hw, hh);
		acc.AddRows(half.data(), 0, hh);
		VpUnit::SourceStats::Record rec;
		acc.Finish(&rec);
		return rec;
	}

	// 320x180 half-plane (10x10 px per 32x18 grid cell) with 4-sided pillarbox + letterbox black bars
	// outside active cells [6, 26) x [4, 14) => active pixels [60, 260) x [40, 140).
	VpUnit::SourceStats::Record MakePillarLetterboxRecord(bool sceneB, int shiftCellX, int shiftCellY)
	{
		constexpr uint32_t kHW = 320;
		constexpr uint32_t kHH = 180;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			if (x < 60u || x >= 260u || y < 40u || y >= 140u)
				return 16.0;   // pure black pillarbox + letterbox bar
			const double gx = static_cast<double>(x) / 10.0 - static_cast<double>(shiftCellX);
			const double gy = static_cast<double>(y) / 10.0 - static_cast<double>(shiftCellY);
			if (!sceneB)
				return 130.0 + 40.0 * std::sin(0.70 * gx + 0.60 * gy);
			return 130.0 + 40.0 * std::sin(1.30 * gx - 1.10 * gy);
		});
	}

	double BaseShotA(double gx, double gy)
	{
		return 16.0 + 140.0 * (0.50 + 0.22 * std::sin(0.65 * gx + 0.55 * gy) + 0.18 * std::cos(0.45 * gx - 0.80 * gy));
	}

	double BaseShotB(double gx, double gy)
	{
		return 16.0 + 140.0 * (0.50 + 0.22 * std::cos(1.15 * gx - 0.70 * gy) - 0.18 * std::sin(0.35 * gx + 1.05 * gy));
	}

	VpUnit::SourceStats::Record MakeFadeRecord(bool useB, double alpha)
	{
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0;
			const double gy = static_cast<double>(y) / 5.0;
			const double base = useB ? BaseShotB(gx, gy) : BaseShotA(gx, gy);
			return 16.0 + alpha * (base - 16.0);
		});
	}

	VpUnit::SourceStats::Record MakeFlashSceneRecord(int kind)
	{
		// kind 0: Shot A ([40, 100]), kind 1: non-flat flash on Shot A ([160, 220]), kind 2: Shot B ([40, 100]).
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0;
			const double gy = static_cast<double>(y) / 5.0;
			if (kind == 2)
			{
				return 40.0
					+ 35.0 * (0.5 + 0.5 * std::cos(1.15 * gx - 0.70 * gy))
					+ 25.0 * (0.5 + 0.5 * std::sin(0.35 * gx + 1.05 * gy));
			}
			const double shotA = 40.0
				+ 35.0 * (0.5 + 0.5 * std::sin(0.65 * gx + 0.55 * gy))
				+ 25.0 * (0.5 + 0.5 * std::cos(0.45 * gx - 0.80 * gy));
			return kind == 1 ? (shotA + 120.0) : shotA;
		});
	}

	VpUnit::SourceStats::Record MakeContrastLosingPanRecord(double shiftCells, double contrastScale)
	{
		// Contrast drops around mid-gray 120.0 (implied black = 120 >= kFadeMaxBlack 48), preserving spatial structure.
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0 - shiftCells;
			const double gy = static_cast<double>(y) / 5.0;
			const double detail = 48.0 * std::sin(0.35 * gx + 0.25 * gy) + 20.0 * std::cos(0.55 * gx - 0.40 * gy);
			return 120.0 + contrastScale * detail;
		});
	}

	TEST_CLASS(Batch2bRegressionTests)
	{
	public:
		TEST_METHOD(Batch2b_SID23_RebaseWarmupGateHoldsWithinTwoSecondsAndReleasesVisibly)
		{
			const double rebaseBudget = VpRebaseWarmup::Gate::kHoldBudgetSeconds;
			const double motionBudget = VpMotionWarmup::Gate::kHoldBudgetSeconds;
			Assert::AreEqual(2.0, rebaseBudget, 1e-9,
				L"SID-23: Rebase warm-up hold budget must be 2.0 s.");
			Assert::IsTrue(rebaseBudget < motionBudget,
				L"SID-23: Rebase hold budget must stay strictly below Motion warm-up budget.");

			VpRebaseWarmup::Gate gate;
			// Initial wanted frame at t = 0.0: must hold on current path.
			const VpRebaseWarmup::Step s0 = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Missing, 0.0);
			Assert::IsFalse(s0.allow, L"SID-23: Rebase gate must hold at t = 0.0 s.");
			Assert::IsFalse(s0.bypass, L"SID-23: Rebase gate must not bypass at t = 0.0 s.");

			// Candidate key churn (keyA -> keyB) inside the 2.0 s epoch at t = 1.5 s: must still hold.
			const VpRebaseWarmup::Step s1 = gate.Evaluate(true, "keyB", "1280x720", VpRebaseWarmup::Status::Pending, 1.5);
			Assert::IsFalse(s1.allow, L"SID-23: Rebase gate must continue holding at t = 1.5 s across key churn.");
			Assert::IsFalse(s1.bypass, L"SID-23: Rebase gate must not bypass inside the 2.0 s hold budget.");

			// Past the 2.0 s epoch budget at t = 2.1 s: must visibly release on demand.
			const VpRebaseWarmup::Step s2 = gate.Evaluate(true, "keyB", "1280x720", VpRebaseWarmup::Status::Pending, 2.1);
			Assert::IsTrue(s2.allow, L"SID-23: Rebase gate must release once nowSeconds - epochStart > 2.0 s.");
			Assert::IsTrue(s2.bypass, L"SID-23: Post-budget release must be flagged as a visible bypass.");
			Assert::IsFalse(s2.status.empty(), L"SID-23: Visible bypass must populate status text.");
			Assert::IsFalse(s2.log.empty(), L"SID-23: First visible bypass frame must emit a log line.");

			// Contrast with VpMotionWarmup::Gate on the same timeline: still holds at t = 2.1 s.
			VpMotionWarmup::Gate motionGate;
			(void)motionGate.Evaluate(true, "mKeyA", "1920x1080", VpMotionWarmup::Status::Missing, 0.0);
			const VpMotionWarmup::Step ms2 = motionGate.Evaluate(true, "mKeyB", "1280x720", VpMotionWarmup::Status::Pending, 2.1);
			Assert::IsFalse(ms2.allow, L"Motion warm-up gate must still hold at t = 2.1 s.");
			Assert::IsFalse(ms2.bypass);
		}

		TEST_METHOD(Batch2b_RP19_SceneRestartIgnoresVectorVetoWhileRawResolverVetoes)
		{
			constexpr uint64_t kSeq = 42u;
			auto cutSceneReader = [](uint64_t, FrameAnalysis::Scene& scene) -> bool {
				scene = FrameAnalysis::Scene{};
				scene.cut = true;
				scene.cutHere = true;
				scene.confirmed = true;
				scene.cutStrength = 1.0f;
				scene.origin = FrameAnalysis::SceneOrigin::Vp;
				return true;
			};
			auto fullTrustReader = [](uint64_t, double* trustOut) -> bool {
				if (trustOut)
					*trustOut = 1.0;
				return true;
			};

			// Negative control on exact same (seq, trustReader): raw ResolveSceneVectorVeto would veto the cut.
			bool naiveVetoed = false;
			const bool naiveCut = VpUnit::CutFadeJudge::ResolveSceneVectorVeto(kSeq, true, fullTrustReader, nullptr, &naiveVetoed);
			Assert::IsFalse(naiveCut, L"Negative control: raw ResolveSceneVectorVeto must veto cut under full vector trust.");
			Assert::IsTrue(naiveVetoed, L"Negative control: naiveVetoed must be true when ResolveSceneVectorVeto overrules cut.");

			// RP-19 protected behavior: SceneRestartOf must NOT allow matcher vector trust to overrule U7 cut.
			const VpDetailRestore::SceneRestartAnswer ans = VpDetailRestore::SceneRestartOf(
				kSeq, cutSceneReader, /*softReset=*/false, /*vectorVeto=*/true, fullTrustReader, nullptr);
			Assert::IsTrue(ans.fromRecord, L"RP-19: SceneRestartOf must read the provided scene record.");
			Assert::IsTrue(ans.restart, L"RP-19: U7 cut must still trigger full restart even when vectorVeto=true.");
			Assert::AreEqual(0.0f, ans.historyKeep, 1e-6f, L"RP-19: Restart must zero historyKeep.");
			Assert::IsFalse(ans.vectorVetoed, L"RP-19: vectorVetoed must remain false.");
		}

		TEST_METHOD(Batch2b_F1_GridOfAndScorePairMaskPillarLetterboxAndRecoverAllUnitShifts)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			const VpUnit::SourceStats::Record recA = MakePillarLetterboxRecord(false, 0, 0);
			const VpUnit::SourceStats::Record recB = MakePillarLetterboxRecord(true, 0, 0);
			Assert::AreEqual(1u, recA.rectFound, L"Accumulator must detect 4-sided pillarbox+letterbox active rect.");
			Assert::AreEqual(1u, recB.rectFound);

			CFJ::Grid gridA{}, gridB{};
			CFJ::GridOf(recA, &gridA);
			CFJ::GridOf(recB, &gridB);
			Assert::IsTrue(gridA.rectFound, L"GridOf must preserve active cell rect for pillarbox+letterbox.");
			Assert::AreEqual(6, gridA.cellX0);
			Assert::AreEqual(26, gridA.cellX1);
			Assert::AreEqual(4, gridA.cellY0);
			Assert::AreEqual(14, gridA.cellY1);

			const CFJ::PairScore maskedCut = CFJ::ScorePair(gridA, gridB);

			// 1. All four +-1 cell shifts (horizontal and vertical) must recover S > 0.90 via ScorePair
			// and keep local residual L far below a genuine cut (unaligned OLS slope a ~ cos(0.60) = 0.825).
			const int shifts[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
			for (const auto& sh : shifts)
			{
				const VpUnit::SourceStats::Record recShifted = MakePillarLetterboxRecord(false, sh[0], sh[1]);
				CFJ::Grid gridShifted{};
				CFJ::GridOf(recShifted, &gridShifted);
				Assert::IsTrue(gridShifted.rectFound);
				const CFJ::PairScore scoreShift = CFJ::ScorePair(gridA, gridShifted);
				Assert::IsTrue(scoreShift.S > 0.90,
					L"F1: ScorePair must recover S > 0.90 across +1/-1 horizontal and vertical shifts inside active rect.");
				Assert::IsTrue(scoreShift.L < maskedCut.L * 0.5,
					L"F1: ScorePair local residual L across unit shifts must stay well below an unrelated-scene cut.");
			}

			// 2. Unrelated active scenes sharing identical 4-sided black bars:
			// Masked ScorePair keeps S < 0.35 and full active-picture G/L, whereas unmasked negative control
			// (rectFound = 0) has S strongly inflated by the identical bar boundaries and G diluted by zero-diff bars.
			VpUnit::SourceStats::Record unmaskedRecA = recA;
			VpUnit::SourceStats::Record unmaskedRecB = recB;
			unmaskedRecA.rectFound = 0;
			unmaskedRecB.rectFound = 0;
			CFJ::Grid unmaskedGridA{}, unmaskedGridB{};
			CFJ::GridOf(unmaskedRecA, &unmaskedGridA);
			CFJ::GridOf(unmaskedRecB, &unmaskedGridB);
			Assert::IsFalse(unmaskedGridA.rectFound);
			Assert::IsFalse(unmaskedGridB.rectFound);

			const CFJ::PairScore unmaskedCut = CFJ::ScorePair(unmaskedGridA, unmaskedGridB);

			Assert::IsTrue(maskedCut.S < 0.35,
				L"F1: Masked ScorePair.S across unrelated active scenes with identical bars must stay < 0.35.");
			Assert::IsTrue(unmaskedCut.S > maskedCut.S + 0.30,
				L"Negative control: unmasked rectFound=0 bars must inflate ScorePair.S above masked active correlation.");
			Assert::IsTrue(maskedCut.G > unmaskedCut.G * 1.5,
				L"F1: Masked ScorePair.G must reflect active picture difference without bar dilution.");
			Assert::IsTrue(maskedCut.L > unmaskedCut.L,
				L"F1: Masked ScorePair.L must not be diluted by zero-residual black-bar cells.");
		}

		TEST_METHOD(Batch2b_F38_CutAfterNonFlatFlashEmitsCutOnPersistentNewShotNotOnReturn)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			const VpUnit::SourceStats::Record shotA = MakeFlashSceneRecord(0);
			const VpUnit::SourceStats::Record flash = MakeFlashSceneRecord(1);
			const VpUnit::SourceStats::Record shotB = MakeFlashSceneRecord(2);

			// Verify the flash frame is genuinely non-flat (Flatness >= kFlatF) so F38's non-flat branch is exercised.
			CFJ::Grid flashGrid{};
			CFJ::GridOf(flash, &flashGrid);
			Assert::IsTrue(CFJ::Flatness(flashGrid) >= CFJ::kFlatF,
				L"F38 precondition: flash frame must be non-flat (Flatness >= kFlatF).");

			// Protected case: [Shot A -> non-flat flash -> persistent Shot B at k=5 and k+1=6].
			CFJ::CutTracker trackerCut;
			(void)trackerCut.Push(1, shotA);
			(void)trackerCut.Push(2, shotA);
			(void)trackerCut.Push(3, shotA);
			(void)trackerCut.Push(4, flash);
			const CFJ::CutVerdict flashVerdictCut = trackerCut.Push(5, shotB);   // confirms seq 4 (flash)
			const CFJ::CutVerdict kVerdictCut = trackerCut.Push(6, shotB);       // confirms seq 5 (Shot B)

			Assert::AreEqual(static_cast<uint64_t>(4u), flashVerdictCut.seq);
			Assert::IsTrue(flashVerdictCut.confirmed);
			Assert::IsTrue(flashVerdictCut.flash, L"Frame 4 must be judged as a non-flat flash.");
			Assert::IsFalse(flashVerdictCut.cut);

			Assert::AreEqual(static_cast<uint64_t>(5u), kVerdictCut.seq);
			Assert::IsTrue(kVerdictCut.confirmed);
			Assert::IsTrue(kVerdictCut.cut,
				L"F38: Persistent Shot B after a non-flat flash must confirm cut == true at k.");

			// Same-prefix negative control: [Shot A -> non-flat flash -> return to Shot A at k=5 and k+1=6].
			CFJ::CutTracker trackerReturn;
			(void)trackerReturn.Push(1, shotA);
			(void)trackerReturn.Push(2, shotA);
			(void)trackerReturn.Push(3, shotA);
			(void)trackerReturn.Push(4, flash);
			const CFJ::CutVerdict flashVerdictRet = trackerReturn.Push(5, shotA);   // confirms seq 4 (flash)
			const CFJ::CutVerdict kVerdictRet = trackerReturn.Push(6, shotA);       // confirms seq 5 (return to Shot A)

			Assert::AreEqual(static_cast<uint64_t>(4u), flashVerdictRet.seq);
			Assert::IsTrue(flashVerdictRet.confirmed);
			Assert::IsTrue(flashVerdictRet.flash, L"Negative control: frame 4 must share the exact same flash verdict.");
			Assert::IsFalse(flashVerdictRet.cut);

			Assert::AreEqual(static_cast<uint64_t>(5u), kVerdictRet.seq);
			Assert::IsTrue(kVerdictRet.confirmed);
			Assert::IsFalse(kVerdictRet.cut,
				L"Negative control: returning to Shot A after a non-flat flash must NOT emit a cut.");
		}

		TEST_METHOD(Batch2b_F39_ContrastLosingPanDoesNotCompleteFadeBoundaryWhileRealFadeDoes)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			// 1. Contrast-losing pan: spatial structure preserved across 1-cell steps, spread shrinks slightly
			// around mid-gray 120 (failing 576-cell FitGridFadeAligned), then settles on a shifted view differing
			// from the initial frame. Must produce ZERO cuts and ZERO fade boundaries.
			CFJ::CutTracker panTracker;
			struct PanStep { double shift; double contrast; };
			const PanStep panSteps[] = {
				{ 0.0, 1.00 },
				{ 1.0, 0.94 },
				{ 2.0, 0.88 },
				{ 3.0, 0.82 },
				{ 4.0, 0.76 },
				{ 5.0, 0.76 },
				{ 5.0, 0.76 },
				{ 5.0, 0.76 },
			};
			uint64_t seq = 1;
			int panCuts = 0;
			for (const PanStep& st : panSteps)
			{
				const CFJ::CutVerdict v = panTracker.Push(seq++, MakeContrastLosingPanRecord(st.shift, st.contrast));
				if (v.known && v.cut)
					++panCuts;
			}
			Assert::AreEqual(0, panCuts,
				L"Contrast-losing pan must stay non-cut so F39 tests the fade-boundary path cleanly.");
			Assert::AreEqual(static_cast<uint64_t>(0u), panTracker.FadeBoundariesCompleted(),
				L"F39: Contrast-losing pan failing 576-cell FitGridFadeAligned must NOT complete a fade boundary.");

			// 2. Positive control: genuine 576-cell affine fade-out of Shot A -> black -> fade-in of Shot B
			// must complete at least one fade boundary without hard-cutting.
			CFJ::CutTracker fadeTracker;
			uint64_t fadeSeq = 1;
			int fadeCuts = 0;
			auto pushFade = [&](bool useB, double alpha) {
				const CFJ::CutVerdict v = fadeTracker.Push(fadeSeq++, MakeFadeRecord(useB, alpha));
				if (v.known && v.cut)
					++fadeCuts;
			};

			pushFade(false, 1.00);
			pushFade(false, 1.00);
			for (int step = 1; step <= 15; ++step)
			{
				const double alpha = 1.00 - 0.06 * static_cast<double>(step);   // 0.94 down to 0.10
				pushFade(false, alpha);
			}
			pushFade(false, 0.00);
			pushFade(false, 0.00);
			for (int step = 0; step <= 15; ++step)
			{
				const double alpha = 0.10 + 0.06 * static_cast<double>(step);   // 0.10 up to 1.00
				pushFade(true, alpha);
			}
			pushFade(true, 1.00);
			pushFade(true, 1.00);

			Assert::AreEqual(0, fadeCuts,
				L"Positive control: genuine affine fade-out/in should complete as a fade boundary, not a hard cut.");
			Assert::IsTrue(fadeTracker.FadeBoundariesCompleted() >= 1u,
				L"Positive control: genuine 576-cell affine fade-out/in must complete FadeBoundariesCompleted() >= 1.");
		}
	};
}
