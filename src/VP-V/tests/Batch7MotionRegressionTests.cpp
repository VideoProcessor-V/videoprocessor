// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Batch 7 Motion regression tests (real production calls + in-test negative controls):
//   - F166: GapSeed::Make accepts pre-bump epoch when lastCauseIsGap == true (negative controls: non-Gap, double jump)
//   - F83:  DejudderWarp SMOOTH_BODY photometric match check preserves valid outlier block (negative control: panning surround)
//   - F84:  DejudderWarp REFINE_BODY / REFINE_BODY_SERIAL holds still flat plate beside still lettering (negative control: global pan surround + serial/parallel parity)
//   - F85:  DejudderWarp REFINE_BODY / REFINE_BODY_SERIAL half-pel noise-drop guard keeps noisy static block locked at integer zero (negative control: true half-pel pan)
//   - F86:  DejudderWarp LowResSearch halves consistencyPixels on the inner matcher (negative control: full-res outer keeps unhalved consistencyPixels)
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/GapSeed.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(Batch7MotionRegressionTests)
	{
	public:
		TEST_METHOD(GapSeedAcceptsPreBumpEpochWhenLastCauseIsGapF166)
		{
			const float pairGlobal[2][4] = {
				{ 2.0f, -0.5f, 0.2f, 1.0f },
				{ -2.0f, 0.5f, 0.2f, 1.0f }
			};

			// Positive (F166): gap active on the same epoch (before epoch bump) produces a valid scaled seed.
			const VpMotion::GapSeed sameEpoch = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 12, 5, 5, true);
			Assert::IsTrue(sameEpoch.valid, L"F166: same-epoch gap with lastCauseIsGap=true must produce a valid seed");
			Assert::AreEqual(4.0f, sameEpoch.global[0][0], 1e-5f, L"F166: forward dx scaled by 2 gap periods");
			Assert::AreEqual(-1.0f, sameEpoch.global[0][1], 1e-5f, L"F166: forward dy scaled by 2 gap periods");
			Assert::AreEqual(-4.0f, sameEpoch.global[1][0], 1e-5f, L"F166: backward dx scaled by 2 gap periods");
			Assert::AreEqual(0.5f, sameEpoch.global[0][2], 1e-5f, L"F166: seed ambiguity fixed at 0.5");

			// Positive: gap stepped by exactly one epoch continues to produce a valid seed.
			const VpMotion::GapSeed nextEpoch = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 12, 5, 6, true);
			Assert::IsTrue(nextEpoch.valid, L"F166: single-stepped gap epoch must remain valid");

			// Negative controls on the exact same pairGlobal:
			// (a) Non-Gap invalidation (e.g. SceneCut / resync) on the same epoch MUST still be rejected.
			const VpMotion::GapSeed nonGapSame = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 12, 5, 5, false);
			Assert::IsFalse(nonGapSame.valid, L"F166 negative control: non-Gap invalidation on same epoch must be rejected");

			// (b) Non-Gap invalidation on stepped epoch MUST still be rejected.
			const VpMotion::GapSeed nonGapNext = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 12, 5, 6, false);
			Assert::IsFalse(nonGapNext.valid, L"F166 negative control: non-Gap invalidation on stepped epoch must be rejected");

			// (c) Epoch jumped by more than 1 (additional invalidation beyond the gap) MUST still be rejected.
			const VpMotion::GapSeed doubleJump = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 12, 5, 7, true);
			Assert::IsFalse(doubleJump.valid, L"F166 negative control: double epoch jump must be rejected");

			// (d) Contiguous pair (no dropped frames) MUST still be rejected.
			const VpMotion::GapSeed noGap = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 11, 5, 5, true);
			Assert::IsFalse(noGap.valid, L"F166 negative control: non-gap pair (10 -> 11) must be rejected");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderWarpSmoothPhotometricGuardPreservesStationaryObjectF83)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderWarpSmoothPhotometricGuardPreservesStationaryObjectF83)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP/GPU test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			// 256 x 192 (16 x 12 blocks): panning textured background (+8 source px) surrounding a single
			// stationary high-contrast block at (bx=7, by=5), x in [110, 130), y in [78, 98).
			const int W = 256;
			const int H = 192;
			const int panDx = 8;

			auto sampleScene = [&](int x, int y, int shiftX) -> uint16_t {
				if (x >= 110 && x < 130 && y >= 78 && y < 98)
				{
					const bool hi = (((x / 4) + (y / 4)) & 1) != 0;
					return hi ? static_cast<uint16_t>(52000u) : static_cast<uint16_t>(12000u);
				}
				return DejudderTexture(x - shiftX, y, 71u);
			};
			auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return sampleScene(x, y, 0); }, flatChroma), pa);
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return sampleScene(x, y, panDx); }, flatChroma), pb);

			Dejudder::Settings s = DejudderTestSettings();
			s.globalPrior = true;
			s.estCandidates = false;
			s.vectorSmooth = true;
			s.matchTolerance = 50.0f;
			s.hostReadable = true;

			Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
			Assert::IsTrue(warp.Estimate(pa.planes, pb.planes), L"F83: MotionWarp::Estimate must succeed");
			const DejudderField field = DownloadField(gpu, warp);

			// Negative control (same frame): all 8 surrounding blocks must be trusted and track the +8 px pan
			// so SMOOTH_BODY genuinely sees n >= 5 and med = (+8, 0) with length(f.xy - med) > 1.0.
			int panningNeighbors = 0;
			for (int dy = -1; dy <= 1; ++dy)
			{
				for (int dx = -1; dx <= 1; ++dx)
				{
					if (dx == 0 && dy == 0)
						continue;
					const int nx = 7 + dx;
					const int ny = 5 + dy;
					if (field.trusted(nx, ny) && std::fabs(field.vx(nx, ny) - static_cast<float>(panDx)) <= 1.5f)
						++panningNeighbors;
				}
			}
			Assert::IsTrue(panningNeighbors >= 6,
				L"F83 negative control: >= 6 of 8 neighbor blocks must be trusted at +8 px pan so median is +8");

			// Positive (F83): center stationary block (7, 5) has e_cur << e_med, so SMOOTH_BODY must NOT overwrite it with med (+8).
			Assert::IsTrue(field.trusted(7, 5), L"F83: stationary textured block (7, 5) must remain trusted");
			Assert::IsTrue(std::fabs(field.vx(7, 5)) <= 1.5f && std::fabs(field.vy(7, 5)) <= 1.5f,
				L"F83: photometric match check must prevent SMOOTH_BODY from overwriting stationary block with +8 px neighbor median");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderWarpFlatPlateBesideStillLetteringHoldsStillF84)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderWarpFlatPlateBesideStillLetteringHoldsStillF84)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP/GPU test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			// 256 x 192 (16 x 12 blocks): 75% textured surround panning +8 px horizontally; center still flat plate
			// [64, 192) x [48, 144) with still lettering strips above [60, 74) and below [102, 116) row by=5 [80, 96).
			// Row by=5 (bx in [6..9]) has a pure 0D flat 24x24 SAD window [92, 164) x [76, 100) (flat0d == true,
			// gv_sad == best_sad == 0), while 6 of its 8 neighbors (by=4 and by=6) overlap still lettering so sweep 1
			// anchors med == (0, 0) and best == (0, 0).
			const int W = 256;
			const int H = 192;
			const int panDx = 8;

			auto sampleScene = [&](int x, int y, int shiftX) -> uint16_t {
				if (x >= 64 && x < 192 && y >= 48 && y < 144)
				{
					const bool upperLettering = (x >= 80 && x < 176 && y >= 60 && y < 74);
					const bool lowerLettering = (x >= 80 && x < 176 && y >= 102 && y < 116);
					if (upperLettering || lowerLettering)
					{
						// Aperiodic high-contrast still lettering (cannot alias under panDx == +8).
						return DejudderTexture(x, y, 999u);
					}
					return 24000u; // Pure 0D flat plate
				}
				return DejudderTexture(x - shiftX, y, 84u);
			};
			auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return sampleScene(x, y, 0); }, flatChroma), pa);
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return sampleScene(x, y, panDx); }, flatChroma), pb);

			Dejudder::Settings s = DejudderTestSettings();
			s.globalPrior = true;
			s.estCandidates = true;
			s.vectorSmooth = false;
			s.hostReadable = true;

			Dejudder::MotionWarp parallelWarp(fixture.Log(), gpu, s);
			parallelWarp.SetSerialSearchForTest(false);
			Assert::IsTrue(parallelWarp.Estimate(pa.planes, pb.planes), L"F84: parallel MotionWarp::Estimate must succeed");
			const DejudderField parField = DownloadField(gpu, parallelWarp);

			// Sibling parity check: REFINE_BODY (parallel) and REFINE_BODY_SERIAL must match bit-identically.
			Dejudder::MotionWarp serialWarp(fixture.Log(), gpu, s);
			serialWarp.SetSerialSearchForTest(true);
			Assert::IsTrue(serialWarp.Estimate(pa.planes, pb.planes), L"F84: serial MotionWarp::Estimate must succeed");
			const DejudderField serField = DownloadField(gpu, serialWarp);

			for (int by = 0; by < parField.blocksY; ++by)
			{
				for (int bx = 0; bx < parField.blocksX; ++bx)
				{
					Assert::AreEqual(serField.vx(bx, by), parField.vx(bx, by), 1e-3f,
						L"F84 sibling parity: parallel REFINE_BODY vx must match REFINE_BODY_SERIAL");
					Assert::AreEqual(serField.vy(bx, by), parField.vy(bx, by), 1e-3f,
						L"F84 sibling parity: parallel REFINE_BODY vy must match REFINE_BODY_SERIAL");
				}
			}

			// Negative control (same frame): panning surround blocks (by=1, 12+ px outside flat plate) must track the +8 px global pan.
			int surroundTracked = 0;
			for (int bx = 2; bx <= 7; ++bx)
				if (std::fabs(parField.vx(bx, 1) - static_cast<float>(panDx)) <= 1.5f)
					++surroundTracked;
			Assert::IsTrue(surroundTracked >= 5,
				L"F84 negative control: textured surround must genuinely track the +8 px global pan");

			// Precondition (same frame): still lettering strips above (by=4) and below (by=6) must lock stationary at (0, 0).
			int letteringStill = 0;
			for (int bx = 6; bx <= 9; ++bx)
			{
				if (std::fabs(parField.vx(bx, 4)) <= 0.5f && std::fabs(parField.vy(bx, 4)) <= 0.5f)
					++letteringStill;
				if (std::fabs(parField.vx(bx, 6)) <= 0.5f && std::fabs(parField.vy(bx, 6)) <= 0.5f)
					++letteringStill;
			}
			Assert::IsTrue(letteringStill >= 6,
				L"F84 precondition: aperiodic still lettering above/below flat plate must lock at (0, 0)");

			// Positive (F84): flat plate blocks right beneath the still lettering (by=5, bx in [6..9]) stay stationary
			// instead of being forced onto the +8 px global pan.
			int stillFlatBlocks = 0;
			for (int bx = 6; bx <= 9; ++bx)
			{
				if (std::fabs(parField.vx(bx, 5)) <= 1.0f && std::fabs(parField.vy(bx, 5)) <= 1.0f)
					++stillFlatBlocks;
			}
			Assert::IsTrue(stillFlatBlocks >= 3,
				L"F84: flat plate blocks beside still lettering must hold stationary instead of adopting global pan");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderWarpHalfPelNoiseGuardAndLowResConsistencyF85F86)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderWarpHalfPelNoiseGuardAndLowResConsistencyF85F86)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP/GPU test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			// ---- Part A (F85): Half-pel noise-drop guard vs true half-pel pan ----
			{
				const int W = 160;
				const int H = 128;
				auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

				// Build a static textured surface anchored at integer (0, 0) with independent zero-mean grain
				// in A and B (zero true motion): integer shifts increase SAD (+23% RMS), while bilinear half-pel
				// smoothing lowers raw SAD (-13% RMS on uncorrelated grain), creating the real pre-fix F85 hazard.
				std::mt19937 rngA(8501u);
				std::mt19937 rngB(8502u);
				std::uniform_int_distribution<int> grainDist(-2200, 2200);
				std::vector<uint16_t> lumaA(static_cast<size_t>(W) * H);
				std::vector<uint16_t> lumaB(static_cast<size_t>(W) * H);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const int base = 30000
							+ static_cast<int>(3000.0 * std::sin(0.15 * x) * std::cos(0.15 * y))
							+ static_cast<int>(3000.0 * std::cos(0.11 * x - 0.13 * y));
						const int va = (std::max)(4096, (std::min)(60000, base + grainDist(rngA)));
						const int vb = (std::max)(4096, (std::min)(60000, base + grainDist(rngB)));
						lumaA[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(va);
						lumaB[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(vb);
					}
				}

				DejudderGpuPlanes paNoisy, pbNoisy;
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaA[static_cast<size_t>(y) * W + x]; }, flatChroma), paNoisy);
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaB[static_cast<size_t>(y) * W + x]; }, flatChroma), pbNoisy);

				Dejudder::Settings s = DejudderTestSettings();
				s.estCandidates = true;
				s.estStillZero = false;
				s.vectorSmooth = false;
				s.matchTolerance = 20.0f;
				s.hostReadable = true;

				Dejudder::MotionWarp warpNoisy(fixture.Log(), gpu, s);
				warpNoisy.SetSerialSearchForTest(false);
				Assert::IsTrue(warpNoisy.Estimate(paNoisy.planes, pbNoisy.planes), L"F85: noisy static parallel Estimate must succeed");
				const DejudderField fNoisy = DownloadField(gpu, warpNoisy);

				// F85 sibling parity: REFINE_BODY (parallel) and REFINE_BODY_SERIAL must agree bit-identically on noisy static input.
				Dejudder::MotionWarp warpNoisySerial(fixture.Log(), gpu, s);
				warpNoisySerial.SetSerialSearchForTest(true);
				Assert::IsTrue(warpNoisySerial.Estimate(paNoisy.planes, pbNoisy.planes), L"F85: noisy static serial Estimate must succeed");
				const DejudderField fNoisySerial = DownloadField(gpu, warpNoisySerial);
				for (int by = 0; by < fNoisy.blocksY; ++by)
				{
					for (int bx = 0; bx < fNoisy.blocksX; ++bx)
					{
						Assert::AreEqual(fNoisySerial.vx(bx, by), fNoisy.vx(bx, by), 1e-3f,
							L"F85 parity (noisy static): parallel REFINE_BODY vx must match REFINE_BODY_SERIAL");
						Assert::AreEqual(fNoisySerial.vy(bx, by), fNoisy.vy(bx, by), 1e-3f,
							L"F85 parity (noisy static): parallel REFINE_BODY vy must match REFINE_BODY_SERIAL");
					}
				}

				int totalInterior = 0;
				int exactZeroLocked = 0;
				for (int by = 1; by < fNoisy.blocksY - 1; ++by)
				{
					for (int bx = 1; bx < fNoisy.blocksX - 1; ++bx)
					{
						++totalInterior;
						if (std::fabs(fNoisy.vx(bx, by)) < 0.01f && std::fabs(fNoisy.vy(bx, by)) < 0.01f)
							++exactZeroLocked;
					}
				}
				Assert::IsTrue(totalInterior > 0 && exactZeroLocked * 4 >= totalInterior * 3,
					L"F85: >= 75% of noisy static interior blocks must remain locked at integer (0, 0) instead of drifting half-pel");

				// Negative control (F85): clean smooth texture with a real +1 source px (= +0.5 half-res px) shift
				// MUST still be refined to ~+1.0 source px (proving the 0.8660254 guard does not block true sub-pel motion).
				auto smoothPattern = [](double x, double y) -> uint16_t {
					const double v = 32768.0
						+ 10000.0 * std::sin(0.25 * x) * std::cos(0.20 * y)
						+ 6000.0 * std::cos(0.13 * x + 0.17 * y);
					return static_cast<uint16_t>((std::max)(4096.0, (std::min)(60000.0, v)));
				};
				DejudderGpuPlanes paPan, pbPan;
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return smoothPattern(static_cast<double>(x), static_cast<double>(y)); }, flatChroma), paPan);
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return smoothPattern(static_cast<double>(x - 1), static_cast<double>(y)); }, flatChroma), pbPan);

				Dejudder::MotionWarp warpPan(fixture.Log(), gpu, s);
				warpPan.SetSerialSearchForTest(false);
				Assert::IsTrue(warpPan.Estimate(paPan.planes, pbPan.planes), L"F85 negative control: true +1 px shift parallel Estimate must succeed");
				const DejudderField fPan = DownloadField(gpu, warpPan);

				// F85 sibling parity on true half-pel pan: parallel REFINE_BODY and REFINE_BODY_SERIAL must match bit-identically.
				Dejudder::MotionWarp warpPanSerial(fixture.Log(), gpu, s);
				warpPanSerial.SetSerialSearchForTest(true);
				Assert::IsTrue(warpPanSerial.Estimate(paPan.planes, pbPan.planes), L"F85 negative control: true +1 px shift serial Estimate must succeed");
				const DejudderField fPanSerial = DownloadField(gpu, warpPanSerial);
				for (int by = 0; by < fPan.blocksY; ++by)
				{
					for (int bx = 0; bx < fPan.blocksX; ++bx)
					{
						Assert::AreEqual(fPanSerial.vx(bx, by), fPan.vx(bx, by), 1e-3f,
							L"F85 parity (+1 px pan): parallel REFINE_BODY vx must match REFINE_BODY_SERIAL");
						Assert::AreEqual(fPanSerial.vy(bx, by), fPan.vy(bx, by), 1e-3f,
							L"F85 parity (+1 px pan): parallel REFINE_BODY vy must match REFINE_BODY_SERIAL");
					}
				}

				double sumVx = 0.0;
				int panCount = 0;
				for (int by = 1; by < fPan.blocksY - 1; ++by)
				{
					for (int bx = 1; bx < fPan.blocksX - 1; ++bx)
					{
						sumVx += static_cast<double>(fPan.vx(bx, by));
						++panCount;
					}
				}
				const double meanVx = panCount > 0 ? sumVx / static_cast<double>(panCount) : 0.0;
				Assert::IsTrue(meanVx >= 0.75 && meanVx <= 1.25,
					L"F85 negative control: true +1 source px (+0.5 half-res px) shift must still converge to ~+1.0 px");
			}

			// ---- Part B (F86): LowResSearch halves consistencyPixels on the inner matcher ----
			{
				// Height 1536 triggers HalvesForSearch() when lowRes == true (1536^2 >= 2 * 1080^2).
				const int W = 128;
				const int H = 1536;
				auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [](int x, int y) { return DejudderTexture(x, y, 86u); }, flatChroma), pa);
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [](int x, int y) { return DejudderTexture(x - 8, y, 86u); }, flatChroma), pb);

				Dejudder::Settings sLow = DejudderTestSettings();
				sLow.lowRes = true;
				sLow.lowResAll = true;
				sLow.opticalFlow = true;
				sLow.consistencyPixels = 2.0f;
				sLow.generalRates = false;
				sLow.hostReadable = true;

				Dejudder::MotionWarp lowWarp(fixture.Log(), gpu, sLow);
				// Inner matcher operates at half size (W/2 x H/2 = 64 x 768).
				lowWarp.SetExternalFlow(SyntheticAheadFlow(W / 2, H / 2, 2, 10, 0, 0, 0, 0));
				Assert::IsTrue(lowWarp.Estimate(pa.planes, pb.planes), L"F86: lowRes Estimate must succeed");

				Dejudder::MotionWarp::SeedState lowSeed{};
				Assert::IsTrue(lowWarp.LastSeed(lowSeed), L"F86: lowRes inner matcher must report active seed state");
				Assert::AreEqual(1, lowSeed.halvings, L"F86: height 1536 with lowRes=true must halve once");
				Assert::AreEqual(1.0f, lowSeed.consistencyPx, 1e-5f,
					L"F86: lowRes inner matcher must halve consistencyPixels (2.0 -> 1.0)");

				// Negative control: same frame with lowRes = false keeps unhalved consistencyPixels == 2.0f.
				Dejudder::Settings sFull = sLow;
				sFull.lowRes = false;
				sFull.lowResAll = false;

				Dejudder::MotionWarp fullWarp(fixture.Log(), gpu, sFull);
				fullWarp.SetExternalFlow(SyntheticAheadFlow(W, H, 4, 10, 0, 0, 0, 0));
				Assert::IsTrue(fullWarp.Estimate(pa.planes, pb.planes), L"F86 negative control: full-res Estimate must succeed");

				Dejudder::MotionWarp::SeedState fullSeed{};
				Assert::IsTrue(fullWarp.LastSeed(fullSeed), L"F86 negative control: full-res matcher must report active seed state");
				Assert::AreEqual(0, fullSeed.halvings, L"F86 negative control: lowRes=false must have 0 halvings");
				Assert::AreEqual(2.0f, fullSeed.consistencyPx, 1e-5f,
					L"F86 negative control: full-res outer matcher keeps unhalved consistencyPixels == 2.0");
			}
		}
	};
}
