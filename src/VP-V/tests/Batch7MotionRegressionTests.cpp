// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Batch 7 Motion regression tests (real production calls + in-test negative controls):
//   - F166: GapSeed::Make accepts pre-bump epoch when lastCauseIsGap == true + pre-queue knownGapFrames (Audit D S10)
//   - F83:  DejudderWarp SMOOTH_BODY photometric match check preserves valid outlier block AND smooths grain outliers within 3-SE noise margin (Audit D S9)
//   - F84:  DejudderWarp REFINE_BODY / REFINE_BODY_SERIAL holds still flat plate beside still lettering (negative control: global pan surround + serial/parallel parity)
//   - F85:  DejudderWarp exact grain-compensated sub-pel law (half-pel + QPEL + C++ ref) locks noisy static grain, refines clean (7,3) half-pel, and refines fine texture over grain
//   - F86 (withdrawn 2026-12-26): DejudderWarp LowResSearch keeps unhalved October consistencyPixels (2.0 inner half-size px = 8 source px at 4K)
//   - Audit C S2: MotionAhead::Producer::ApplyActivePictureToFlow reads queued frame's own P4 active rect instead of falling back to older drawn frame's rect
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/motion/estimation/GapSeed.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/global_model/CameraGuidanceGpu.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <thread>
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

			// Audit D S10 (F166 pre-queue drop): consecutive sequence numbers (10 -> 11) WITH knownGapFrames > 0
			// (2 frames dropped before the queue -> spans 2 + 1 = 3 periods) MUST trigger gap seeding cleanly.
			const VpMotion::GapSeed preQueueGap = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 11, 5, 6, true, 2u);
			Assert::IsTrue(preQueueGap.valid, L"F166 S10: consecutive seq with knownGapFrames=2 must produce a valid seed");
			Assert::AreEqual(6.0f, preQueueGap.global[0][0], 1e-5f, L"F166 S10: forward dx scaled by 3 periods (gapFrames + 1)");
			Assert::AreEqual(-1.5f, preQueueGap.global[0][1], 1e-5f, L"F166 S10: forward dy scaled by 3 periods (gapFrames + 1)");
			Assert::AreEqual(-6.0f, preQueueGap.global[1][0], 1e-5f, L"F166 S10: backward dx scaled by 3 periods");
			Assert::AreEqual(0.5f, preQueueGap.global[0][2], 1e-5f, L"F166 S10: seed ambiguity fixed at 0.5");

			// Negative controls for pre-queue gap length:
			const VpMotion::GapSeed preQueueNonGap = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 11, 5, 6, false, 2u);
			Assert::IsFalse(preQueueNonGap.valid, L"F166 S10 negative control: knownGapFrames > 0 with non-Gap cause must be rejected");
			const VpMotion::GapSeed preQueueTooLong = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 11, 5, 6, true, static_cast<uint32_t>(VpMotion::GapSeed::kMaxPeriods));
			Assert::IsFalse(preQueueTooLong.valid, L"F166 S10 negative control: knownGapFrames + 1 > kMaxPeriods must be rejected");
			const VpMotion::GapSeed preQueueSameSeq = VpMotion::GapSeed::Make(pairGlobal, 10, 10, 10, 5, 6, true, 2u);
			Assert::IsFalse(preQueueSameSeq.valid, L"F166 S10 negative control: gapTo <= gapFrom must be rejected even with knownGapFrames > 0");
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

			// Audit D S9 (F83 grain smoothing): in a grainy panning frame where a noise-fitted outlier block
			// has slightly lower raw SAD than the true panning median (e_cur < e_med <= e_cur + noiseMargin),
			// SMOOTH_BODY must accept the median instead of leaving smoothing switched off in grain,
			// while STILL preserving a genuine stationary textured object in the exact same grain.
			{
				std::mt19937 rngA(8301u);
				std::mt19937 rngB(8302u);
				// Uniform [-1780, 1780] in 16-bit UNORM -> full-res 8-bit std ~4.0 -> half-res 8-bit std s = 2.0.
				std::uniform_int_distribution<int> gdist(-1780, 1780);
				std::vector<uint16_t> lumaA(static_cast<size_t>(W) * H);
				std::vector<uint16_t> lumaB(static_cast<size_t>(W) * H);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						int baseA = 32000;
						int baseB = 32000;
						if (x >= 110 && x < 130 && y >= 78 && y < 98)
						{
							const bool hi = (((x / 4) + (y / 4)) & 1) != 0;
							baseA = baseB = hi ? 52000 : 12000;
						}
						lumaA[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::max)(4096, (std::min)(60000, baseA + gdist(rngA))));
						lumaB[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::max)(4096, (std::min)(60000, baseB + gdist(rngB))));
					}
				}
				// Find a genuine noise-fitted integer shift at block (3, 3) on the half-res luma where e_cur < e_med
				// (true median = (+8, 0) source px = (+4, 0) half-res px) so strict e_med <= e_cur would refuse to smooth it.
				const int halfW = W / 2, halfH = H / 2;
				auto halfPx = [&](const std::vector<uint16_t>& src, int hx, int hy) -> float {
					const int cx = (std::max)(0, (std::min)(halfW - 1, hx));
					const int cy = (std::max)(0, (std::min)(halfH - 1, hy));
					const int x0 = cx * 2, y0 = cy * 2;
					const float avg = 0.25f * (
						static_cast<float>(src[static_cast<size_t>(y0) * W + x0]) +
						static_cast<float>(src[static_cast<size_t>(y0) * W + x0 + 1]) +
						static_cast<float>(src[static_cast<size_t>(y0 + 1) * W + x0]) +
						static_cast<float>(src[static_cast<size_t>(y0 + 1) * W + x0 + 1])) / 65535.0f;
					return avg * 255.0f;
				};
				auto blockSad = [&](int bx, int by, int vxHalf, int vyHalf) -> float {
					float sum = 0.0f;
					const int ox = bx * 8, oy = by * 8;
					for (int y = -2; y < 10; ++y)
						for (int x = -2; x < 10; ++x)
							sum += std::fabs(halfPx(lumaA, ox + x, oy + y) - halfPx(lumaB, ox + x + vxHalf, oy + y + vyHalf));
					return sum / 144.0f;
				};
				const float eMed = blockSad(3, 3, 4, 0);
				int outVxHalf = 0, outVyHalf = 0;
				float bestOutSad = eMed;
				for (int dy = -3; dy <= 3; ++dy)
					for (int dx = -3; dx <= 3; ++dx)
					{
						if (dx == 4 && dy == 0) continue;
						const float e = blockSad(3, 3, dx, dy);
						if (e < bestOutSad) { bestOutSad = e; outVxHalf = dx; outVyHalf = dy; }
					}
				Assert::IsTrue(bestOutSad < eMed,
					L"F83 S9 precondition: grainy block (3, 3) must have a noise-fitted outlier with e_cur < e_med");

				DejudderGpuPlanes gpa, gpb;
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaA[static_cast<size_t>(y) * W + x]; }, flatChroma), gpa);
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaB[static_cast<size_t>(y) * W + x]; }, flatChroma), gpb);

				Dejudder::Settings gs = DejudderTestSettings();
				gs.vectorSmooth = false;
				gs.matchTolerance = 50.0f;
				gs.hostReadable = true;
				Dejudder::MotionWarp gwarp(fixture.Log(), gpu, gs);
				gwarp.SetGrainSigmaHalf(2.0f);
				Assert::IsTrue(gwarp.Estimate(gpa.planes, gpb.planes), L"F83 S9: grainy Estimate must succeed");

				const int bxN = gwarp.BlocksX(), byN = gwarp.BlocksY();
				std::vector<uint16_t> rawHalf(static_cast<size_t>(bxN) * byN * 4u, 0u);
				auto putBlock = [&](int bx, int by, float vx, float vy, float trust, float sad) {
					const size_t idx = (static_cast<size_t>(by) * bxN + bx) * 4u;
					rawHalf[idx + 0] = FloatToHalf(vx);
					rawHalf[idx + 1] = FloatToHalf(vy);
					rawHalf[idx + 2] = FloatToHalf(trust);
					rawHalf[idx + 3] = FloatToHalf(sad);
				};
				for (int by = 0; by < byN; ++by)
					for (int bx = 0; bx < bxN; ++bx)
						putBlock(bx, by, 8.0f, 0.0f, 1.0f, eMed);
				// Inject noise-fitted outlier at (3, 3) and genuine stationary textured object at (7, 5).
				putBlock(3, 3, static_cast<float>(outVxHalf * 2), static_cast<float>(outVyHalf * 2), 1.0f, bestOutSad);
				putBlock(7, 5, 0.0f, 0.0f, 1.0f, 2.0f);

				pl_tex_params rp{};
				rp.w = bxN;
				rp.h = byN;
				rp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16, PL_FMT_CAP_SAMPLEABLE);
				rp.sampleable = true;
				rp.initial_data = rawHalf.data();
				pl_tex rawTex = rp.format ? pl_tex_create(gpu, &rp) : nullptr;
				Assert::IsNotNull(rawTex);
				const bool smOk = gwarp.Smooth(rawTex);
				pl_tex_destroy(gpu, &rawTex);
				Assert::IsTrue(smOk, L"F83 S9: Smooth on grainy field must succeed");
				const DejudderField gfield = DownloadField(gpu, gwarp);

				Assert::IsTrue(std::fabs(gfield.vx(3, 3) - 8.0f) <= 0.5f && std::fabs(gfield.vy(3, 3)) <= 0.5f,
					L"F83 S9: noise-fitted outlier in grain (e_cur < e_med <= e_cur + noiseMargin) must be smoothed to median (+8, 0)");
				Assert::IsTrue(std::fabs(gfield.vx(7, 5)) <= 0.5f && std::fabs(gfield.vy(7, 5)) <= 0.5f,
					L"F83 S9: genuine stationary textured block in grain (e_cur << e_med) must remain preserved at (0, 0)");
			}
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

			// ---- Part A (F85): Exact Audit D grain-compensation law (C++ ref, noisy static grain, clean (7,3) half-pel, fine texture over grain) ----
			{
				// 0) C++ reference formula checks (VpMotion::SubpelBilinearNoiseWeight / SubpelGrainScore / SubpelBeats).
				Assert::AreEqual(1.0f, VpMotion::SubpelBilinearNoiseWeight(0.0f, 0.0f), 1e-6f, L"F85 ref: integer w == 1");
				Assert::AreEqual(0.5f, VpMotion::SubpelBilinearNoiseWeight(0.5f, 0.0f), 1e-6f, L"F85 ref: cardinal half-pel w == 0.5");
				Assert::AreEqual(0.25f, VpMotion::SubpelBilinearNoiseWeight(0.5f, 0.5f), 1e-6f, L"F85 ref: diagonal half-pel w == 0.25");
				Assert::AreEqual(0.625f, VpMotion::SubpelBilinearNoiseWeight(0.25f, 0.0f), 1e-6f, L"F85 ref: cardinal quarter-pel w == 0.625");
				// When s == 0, any strict SAD reduction wins (plain SAD comparison).
				Assert::IsTrue(VpMotion::SubpelBeats(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, false, 0.99f, 0.5f, 0.0f, 0.0f),
					L"F85 ref: s == 0 must reduce to exact plain SAD comparison");
				// When s = 2.0 (s2 = 4.0), bilinear noise reduction alone (1.128*sqrt(3/4)*2 vs 1.128*2) must NOT beat integer zero.
				const float meanSadInt = 2.0f / std::sqrt(3.14159265f) * 2.0f;
				const float meanSadHalf = meanSadInt * std::sqrt(0.75f);
				Assert::IsFalse(VpMotion::SubpelBeats(meanSadInt, 0.0f, 0.0f, meanSadInt, 0.0f, 0.0f, false, meanSadHalf, 0.5f, 0.0f, 4.0f),
					L"F85 ref: pure bilinear grain suppression must NOT beat integer zero when s == 2");

				const int W = 160;
				const int H = 128;
				auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

				// 1) Noisy static grain: independent zero-mean uniform(-2200, 2200) in 16-bit UNORM.
				// Exact half-res 8-bit std: (2200 / sqrt(3)) * (255 / 65535) * 0.5 = 2.4712 codes.
				const float kStaticGrainSigmaHalf = static_cast<float>((2200.0 / std::sqrt(3.0)) * (255.0 / 65535.0) * 0.5);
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
				s.estQpel = true;
				s.estStillZero = false;
				s.vectorSmooth = false;
				s.matchTolerance = 20.0f;
				s.hostReadable = true;

				// Negative control (unprotected, s == 0): proves the real F85 bilinear grain-pull hazard exists on these exact frames.
				Dejudder::MotionWarp warpUnprotected(fixture.Log(), gpu, s);
				warpUnprotected.SetGrainSigmaHalf(0.0f);
				Assert::IsTrue(warpUnprotected.Estimate(paNoisy.planes, pbNoisy.planes), L"F85 negative control: unprotected Estimate must succeed");
				const DejudderField fUnprot = DownloadField(gpu, warpUnprotected);
				int unprotTotal = 0, unprotDrifted = 0;
				for (int by = 1; by < fUnprot.blocksY - 1; ++by)
					for (int bx = 1; bx < fUnprot.blocksX - 1; ++bx)
					{
						++unprotTotal;
						if (std::fabs(fUnprot.vx(bx, by)) >= 0.25f || std::fabs(fUnprot.vy(bx, by)) >= 0.25f)
							++unprotDrifted;
					}
				Assert::IsTrue(unprotTotal > 0 && unprotDrifted * 2 > unprotTotal,
					L"F85 negative control: without grain level (s == 0), > 50% of noisy static blocks must drift off integer (0, 0)");

				// Protected (shared grain level s set): BOTH half-pel AND quarter-pel keep static grain locked at integer (0, 0).
				Dejudder::MotionWarp warpNoisy(fixture.Log(), gpu, s);
				warpNoisy.SetSerialSearchForTest(false);
				warpNoisy.SetGrainSigmaHalf(kStaticGrainSigmaHalf);
				Assert::IsTrue(warpNoisy.Estimate(paNoisy.planes, pbNoisy.planes), L"F85: noisy static parallel Estimate must succeed");
				const DejudderField fNoisy = DownloadField(gpu, warpNoisy);

				// F85 sibling parity: parallel SEARCH/REFINE/QPEL and serial references must agree bit-identically.
				Dejudder::MotionWarp warpNoisySerial(fixture.Log(), gpu, s);
				warpNoisySerial.SetSerialSearchForTest(true);
				warpNoisySerial.SetGrainSigmaHalf(kStaticGrainSigmaHalf);
				Assert::IsTrue(warpNoisySerial.Estimate(paNoisy.planes, pbNoisy.planes), L"F85: noisy static serial Estimate must succeed");
				const DejudderField fNoisySerial = DownloadField(gpu, warpNoisySerial);
				for (int by = 0; by < fNoisy.blocksY; ++by)
				{
					for (int bx = 0; bx < fNoisy.blocksX; ++bx)
					{
						Assert::AreEqual(fNoisySerial.vx(bx, by), fNoisy.vx(bx, by), 1e-3f,
							L"F85 parity (noisy static): parallel REFINE/QPEL vx must match serial reference");
						Assert::AreEqual(fNoisySerial.vy(bx, by), fNoisy.vy(bx, by), 1e-3f,
							L"F85 parity (noisy static): parallel REFINE/QPEL vy must match serial reference");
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
					L"F85: >= 75% of noisy static interior blocks must remain locked at integer (0, 0) through half-pel + QPEL");

				// 2) Clean (3.5, 1.5) half-pixel == (7, 3) full-res shift (Must-Fix #5 / mirrors DejudderRefinesToHalfAPixel).
				{
					const int cw = 256, ch = 128;
					auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
					DejudderGpuPlanes paClean, pbClean;
					UploadDejudderFrame(gpu, MakeDejudderFrame(cw, ch, [](int x, int y) { return DejudderTexture(x, y); }, chroma), paClean);
					UploadDejudderFrame(gpu, MakeDejudderFrame(cw, ch, [](int x, int y) { return DejudderTexture(x - 7, y - 3); }, chroma), pbClean);

					Dejudder::MotionWarp warpClean(fixture.Log(), gpu, DejudderTestSettings());
					Assert::IsTrue(warpClean.Estimate(paClean.planes, pbClean.planes), L"F85 clean (7,3): Estimate must succeed");
					const DejudderField fClean = DownloadField(gpu, warpClean);
					int cleanInterior = 0, cleanGood = 0;
					for (int by = 2; by < fClean.blocksY - 2; ++by)
						for (int bx = 2; bx < fClean.blocksX - 2; ++bx)
						{
							++cleanInterior;
							if (std::fabs(fClean.vx(bx, by) - 7.0f) <= 0.5f && std::fabs(fClean.vy(bx, by) - 3.0f) <= 0.5f)
								++cleanGood;
						}
					Assert::IsTrue(cleanInterior > 0 && cleanGood * 100 >= cleanInterior * 90,
						(L"F85 clean (7, 3) half-pel: expected >= 90% within 0.5 px, got " +
							std::to_wstring(cleanGood) + L"/" + std::to_wstring(cleanInterior)).c_str());
				}

				// 3) Fine texture over grain with true half-pixel motion (+1 source px = +0.5 half-res px, grain s = 2.0 codes).
				// Audit D law adds back only the bilinear-removed grain variance so fine texture over grain still refines accurately.
				{
					const float kFineGrainSigmaHalf = 2.0f;
					// Uniform [-1780, 1780] in 16-bit UNORM -> half-res 8-bit std ~ 2.0 codes.
					std::mt19937 rngFA(8511u);
					std::mt19937 rngFB(8512u);
					std::uniform_int_distribution<int> gFine(-1780, 1780);
					// Non-periodic broadband fine texture (incommensurate + spatially varying phase so blocks never alias by a grating period)
					// of amplitude ~7 half-res 8-bit codes over grain s = 2.0 codes.
					auto fineTex = [](double x, double y) -> double {
						const double u = x * 0.031 + y * 0.017;
						const double v = x * 0.019 - y * 0.029;
						return 32768.0
							+ 1600.0 * std::sin(0.55 * x + 0.30 * y + 2.5 * std::sin(u))
							+ 1400.0 * std::cos(0.42 * x - 0.58 * y + 2.3 * std::cos(v))
							+ 1100.0 * std::sin(0.23 * x + 0.19 * y)
							+ 900.0 * std::cos(0.11 * x - 0.13 * y);
					};
					std::vector<uint16_t> fa(static_cast<size_t>(W) * H);
					std::vector<uint16_t> fb(static_cast<size_t>(W) * H);
					for (int y = 0; y < H; ++y)
						for (int x = 0; x < W; ++x)
						{
							const double va = fineTex(static_cast<double>(x), static_cast<double>(y)) + static_cast<double>(gFine(rngFA));
							const double vb = fineTex(static_cast<double>(x - 1), static_cast<double>(y)) + static_cast<double>(gFine(rngFB));
							fa[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::max)(4096.0, (std::min)(60000.0, va)));
							fb[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::max)(4096.0, (std::min)(60000.0, vb)));
						}
					DejudderGpuPlanes paFine, pbFine;
					UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return fa[static_cast<size_t>(y) * W + x]; }, flatChroma), paFine);
					UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return fb[static_cast<size_t>(y) * W + x]; }, flatChroma), pbFine);

					Dejudder::Settings sf = s;
					sf.estQpel = false;
					Dejudder::MotionWarp warpFine(fixture.Log(), gpu, sf);
					warpFine.SetSerialSearchForTest(false);
					warpFine.SetGrainSigmaHalf(kFineGrainSigmaHalf);
					Assert::IsTrue(warpFine.Estimate(paFine.planes, pbFine.planes), L"F85 fine texture over grain: parallel Estimate must succeed");
					const DejudderField fFine = DownloadField(gpu, warpFine);

					Dejudder::MotionWarp warpFineSerial(fixture.Log(), gpu, sf);
					warpFineSerial.SetSerialSearchForTest(true);
					warpFineSerial.SetGrainSigmaHalf(kFineGrainSigmaHalf);
					Assert::IsTrue(warpFineSerial.Estimate(paFine.planes, pbFine.planes), L"F85 fine texture over grain: serial Estimate must succeed");
					const DejudderField fFineSerial = DownloadField(gpu, warpFineSerial);
					for (int by = 0; by < fFine.blocksY; ++by)
						for (int bx = 0; bx < fFine.blocksX; ++bx)
						{
							Assert::AreEqual(fFineSerial.vx(bx, by), fFine.vx(bx, by), 1e-3f,
								L"F85 parity (fine texture over grain): parallel REFINE vx must match serial");
							Assert::AreEqual(fFineSerial.vy(bx, by), fFine.vy(bx, by), 1e-3f,
								L"F85 parity (fine texture over grain): parallel REFINE vy must match serial");
						}

					double sumVx = 0.0;
					int fineCount = 0, fineExactHalf = 0;
					for (int by = 1; by < fFine.blocksY - 1; ++by)
						for (int bx = 1; bx < fFine.blocksX - 1; ++bx)
						{
							sumVx += static_cast<double>(fFine.vx(bx, by));
							++fineCount;
							if (std::fabs(fFine.vx(bx, by) - 1.0f) <= 0.25f && std::fabs(fFine.vy(bx, by)) <= 0.25f)
								++fineExactHalf;
						}
					const double meanVx = fineCount > 0 ? sumVx / static_cast<double>(fineCount) : 0.0;
					Assert::IsTrue(meanVx >= 0.75 && meanVx <= 1.25 && fineExactHalf * 4 >= fineCount * 3,
						(L"F85 fine texture over grain: true +1 source px (+0.5 half-res px) shift must refine accurately (meanVx=" +
							std::to_wstring(meanVx) + L", hit=" + std::to_wstring(fineExactHalf) + L"/" + std::to_wstring(fineCount) + L")").c_str());
				}
			}

			// ---- Part B (F86 withdrawn): LowResSearch keeps October's unhalved consistencyPixels on the inner matcher ----
			// F86 withdrawn (2026-12-26, Claude): it halved the forward/backward agreement of the inner matcher at 4K
			// (innerSettings.consistencyPixels *= 0.5f, 22cf543d3). October's measured score (41.3 / 41.9 % of the judder
			// removed) was made with the unhalved value: 2.0 inner half-size pixels (8 source pixels at 4K, the same
			// share of the picture as at 1080p). Nobody measured the halved one.
			{
				// 2048 x 1536 triggers HalvesForSearch() when lowRes == true (1536^2 >= 2 * 1080^2) with full non-degenerate width.
				const int W = 2048;
				const int H = 1536;
				auto flatChroma = [](int, int, int) -> uint16_t { return 32768u; };

				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [](int x, int y) { return DejudderTexture(x, y, 86u); }, flatChroma), pa);
				UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [](int x, int y) { return DejudderTexture(x - 8, y, 86u); }, flatChroma), pb);

				Dejudder::Settings sLow = DejudderTestSettings();
				sLow.lowRes = true;
				sLow.lowResAll = true;
				sLow.estCandidates = true;
				sLow.opticalFlow = true;
				sLow.opticalFlowCandidate = true;
				sLow.opticalFlowSeed = true;
				sLow.pictureArea = false;
				sLow.consistencyPixels = 2.0f;
				sLow.generalRates = false;
				sLow.hostReadable = true;

				Dejudder::MotionWarp lowWarp(fixture.Log(), gpu, sLow);
				// Inner matcher operates at half size (W/2 x H/2 = 1024 x 768 -> engine halfW=512, halfH=384).
				lowWarp.SetExternalFlow(SyntheticAheadFlow(W / 2, H / 2, 2, 10, 0, 0, 0, 0));
				Assert::IsTrue(lowWarp.Estimate(pa.planes, pb.planes), L"F86 withdrawn: lowRes Estimate must succeed");

				Dejudder::MotionWarp::SeedState lowSeed{};
				Assert::IsTrue(lowWarp.LastSeed(lowSeed), L"F86 withdrawn: lowRes inner matcher must report active seed state");
				Assert::AreEqual(1, lowSeed.halvings, L"F86 withdrawn: height 1536 with lowRes=true must halve once");
				Assert::AreEqual(2.0f, lowSeed.consistencyPx, 1e-5f,
					L"F86 withdrawn: lowRes inner matcher must preserve October's unhalved consistencyPixels (2.0 inner half-size px)");

				// Full-res reference: same frame with lowRes = false also keeps unhalved consistencyPixels == 2.0f.
				Dejudder::Settings sFull = sLow;
				sFull.lowRes = false;
				sFull.lowResAll = false;

				Dejudder::MotionWarp fullWarp(fixture.Log(), gpu, sFull);
				fullWarp.SetExternalFlow(SyntheticAheadFlow(W, H, 4, 10, 0, 0, 0, 0));
				Assert::IsTrue(fullWarp.Estimate(pa.planes, pb.planes), L"F86 withdrawn (full-res): Estimate must succeed");

				Dejudder::MotionWarp::SeedState fullSeed{};
				Assert::IsTrue(fullWarp.LastSeed(fullSeed), L"F86 withdrawn (full-res): matcher must report active seed state");
				Assert::AreEqual(0, fullSeed.halvings, L"F86 withdrawn (full-res): lowRes=false must have 0 halvings");
				Assert::AreEqual(2.0f, fullSeed.consistencyPx, 1e-5f,
					L"F86 withdrawn (full-res): outer matcher keeps unhalved consistencyPixels == 2.0");
			}
		}

		TEST_METHOD(MotionAheadProducerReadsQueuedFrameP4ActiveRectAuditCS2)
		{
			// Audit C S2: drawn frame seq 10 has 2.39:1 letterbox bars, then a format change at a cut occurs before
			// queued look-ahead frame seq 14 (which has no SetActivePicture(14) entry yet). ApplyActivePictureToFlow(flow, 14)
			// must read seq 14's OWN P4 active picture rectangle instead of falling back to older drawn frame 10's bars.
			constexpr int kW = 3840, kH = 2160;
			MotionAhead::Producer producer;
			producer.SetActivePicture(10u, 0, 276, kW, 1884, kW, kH);

			auto makeFlow = [kW, kH]() {
				MotionAhead::Flow f;
				f.halfW = kW / 2;
				f.halfH = kH / 2;
				f.gridW = (f.halfW + 3) / 4;
				f.gridH = (f.halfH + 3) / 4;
				return f;
			};

			// Case 1: Queued frame 14 cut to full-frame 16:9 (P4 reports no black bars).
			uint64_t queriedSeq = 0;
			producer.SetP4ActivePictureReader([&](uint64_t seq, int, int, VpSkeleton::SceneRecordReader::ActivePictureRect& out) {
				queriedSeq = seq;
				out = VpSkeleton::SceneRecordReader::ActivePictureRect{};
				return false;
			});
			MotionAhead::Flow flow14Full = makeFlow();
			producer.ApplyActivePictureToFlow(flow14Full, 14u);
			Assert::AreEqual(uint64_t(14u), queriedSeq, L"Audit C S2: must query P4 for queued frame seq 14 itself");
			Assert::IsFalse(flow14Full.hasActiveRect,
				L"Audit C S2: queued full-frame seq 14 must NOT inherit older drawn frame 10's letterbox rectangle");

			// Case 2: Queued frame 14 cut to 4:3 pillarbox (P4 reports pillarbox bars [480..3360) x [0..2160)).
			producer.SetP4ActivePictureReader([&](uint64_t seq, int rw, int rh, VpSkeleton::SceneRecordReader::ActivePictureRect& out) {
				queriedSeq = seq;
				if (seq == 14u && rw == kW && rh == kH)
				{
					out.valid = true;
					out.left = 480;
					out.top = 0;
					out.right = 3360;
					out.bottom = kH;
					return true;
				}
				return false;
			});
			MotionAhead::Flow flow14Pillar = makeFlow();
			producer.ApplyActivePictureToFlow(flow14Pillar, 14u);
			Assert::IsTrue(flow14Pillar.hasActiveRect, L"Audit C S2: queued frame 14 must adopt its own P4 pillarbox rect");
			Assert::IsTrue(flow14Pillar.activeRect[0] > 0 && flow14Pillar.activeRect[2] < flow14Pillar.gridW,
				L"Audit C S2: pillarbox horizontal bounds must be trimmed from P4");
			Assert::AreEqual(0, flow14Pillar.activeRect[1], L"Audit C S2: pillarbox must NOT inherit drawn frame 10's top letterbox bar");
			Assert::AreEqual(flow14Pillar.gridH, flow14Pillar.activeRect[3], L"Audit C S2: pillarbox must NOT inherit drawn frame 10's bottom letterbox bar");

			// Case 3: Exact sequence match for drawn frame 10 still uses frame 10's letterbox bars.
			MotionAhead::Flow flow10 = makeFlow();
			producer.ApplyActivePictureToFlow(flow10, 10u);
			Assert::IsTrue(flow10.hasActiveRect, L"Audit C S2: exact seq 10 entry must still apply its letterbox rect");
			Assert::AreEqual(0, flow10.activeRect[0]);
			Assert::IsTrue(flow10.activeRect[1] > 0 && flow10.activeRect[3] < flow10.gridH);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraGuidanceGpuUsesExactF85GrainCompensatedSubpelLaw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraGuidanceGpuUsesExactF85GrainCompensatedSubpelLaw)
		{
			// Must-Fix #5 (Test Audit MEDIUM #4): verify CameraGuidanceGpu uses the exact same F85 law
			// score(v) = (1.253314137 * mean_sad)^2 + (1 - w(v)) * s^2 as SEARCH/REFINE/QPEL.
			const std::string hdr = CameraModel::GuidedPassHeaderGlsl();
			const std::string body = CameraModel::GuidedPassBodyGlsl();
			Assert::IsTrue(hdr.find("vpm_subpel_beats") != std::string::npos,
				L"CameraGuidanceGpu header must include shared vpm_subpel_beats helper");
			Assert::IsTrue(hdr.find("vpm_subpel_beats_n") != std::string::npos,
				L"B1 / S8: CameraGuidanceGpu header must provide sample-count-scaled vpm_subpel_beats_n helper");
			Assert::IsTrue(body.find("vpm_subpel_beats") != std::string::npos && body.find("vpm_block_grain_s2") != std::string::npos,
				L"CameraGuidanceGpu body must compare candidates with vpm_subpel_beats + vpm_block_grain_s2");

			const float s = 3.0f;
			const float s2 = s * s;
			const float wHalf = VpMotion::SubpelBilinearNoiseWeight(0.5f, 0.0f);
			Assert::AreEqual(0.5f, wHalf, 1e-6f);
			const float wDiag = VpMotion::SubpelBilinearNoiseWeight(0.5f, 0.5f);
			Assert::AreEqual(0.25f, wDiag, 1e-6f);
			// Equal pure-noise integer vs half-pel: half-pel has lower raw SAD (sqrt(0.75)x), MUST NOT beat integer when s > 0.
			const float intSad = std::sqrt(2.0f) * s / 1.253314137f;
			const float halfSad = std::sqrt(1.5f) * s / 1.253314137f;
			Assert::IsFalse(VpMotion::SubpelBeats(intSad, 0.0f, 0.0f, intSad, 0.0f, 0.0f, false, halfSad, 0.5f, 0.0f, s2),
				L"F85 CameraGuidance C++ ref: half-pel pure noise must NOT beat integer shift when s > 0");
			// Negative control: with s == 0, lower raw SAD wins immediately.
			Assert::IsTrue(VpMotion::SubpelBeats(intSad, 0.0f, 0.0f, intSad, 0.0f, 0.0f, false, halfSad, 0.5f, 0.0f, 0.0f),
				L"F85 negative control: with s == 0, lower raw SAD wins");

			// Audit B S8: 4x4 split search uses N = 16 samples -> noise margin scales by sqrt(144/16) = 3x.
			const float margin144 = VpMotion::SubpelOffIntMarginN(0.0f, 0.0f, 0.5f, 0.0f, s2, 144.0f);
			const float margin16 = VpMotion::SubpelOffIntMarginN(0.0f, 0.0f, 0.5f, 0.0f, s2, 16.0f);
			Assert::AreEqual(margin144 * 3.0f, margin16, 1e-5f,
				L"B1 / S8: 16-sample off-integer margin must equal 3x the 144-sample margin");
			Assert::AreEqual(margin144, VpMotion::SubpelOffIntMargin(0.0f, 0.0f, 0.5f, 0.0f, s2), 1e-6f);
			// Candidate whose score beats integer base by 2x margin144 passes at N=144 but MUST be rejected at N=16.
			const float baseSc = VpMotion::SubpelGrainScore(intSad, 0.0f, 0.0f, s2);
			const float borderSc = baseSc - 2.0f * margin144;
			const float borderMeanSad = std::sqrt((borderSc - (1.0f - wHalf) * s2)) / 1.253314137f;
			Assert::IsTrue(VpMotion::SubpelBeatsN(intSad, 0.0f, 0.0f, intSad, 0.0f, 0.0f, false, borderMeanSad, 0.5f, 0.0f, s2, 144.0f),
				L"B1 / S8 negative control: 2x margin144 improvement beats integer at N=144");
			Assert::IsFalse(VpMotion::SubpelBeatsN(intSad, 0.0f, 0.0f, intSad, 0.0f, 0.0f, false, borderMeanSad, 0.5f, 0.0f, s2, 16.0f),
				L"B1 / S8: 2x margin144 improvement must NOT beat integer at N=16 (requires > 3x)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F85NormalSearchAcquiresAndRetainsGrainLevelFromSkeletonMemo)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F85NormalSearchAcquiresAndRetainsGrainLevelFromSkeletonMemo)
		{
			// B1 / F85 host-path test: NO hand-set SetGrainLevel or SetGrainSigmaHalf!
			// Proves normal search (1) reports "grain unknown" and drifts without memo grain,
			// (2) acquires kP10gGrainLevel through SkeletonMemo when not pre-published before Estimate,
			// (3) retains the prior frame's kP10gGrainLevel across a Begin-style memo clear for frame t+1.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			const int W = 128, H = 96;
			const int grainGridW = (W + 15) / 16;
			const int grainGridH = (H + 15) / 16;
			const float kFullResSigma10 = 12.0f * (1023.0f / 255.0f); // ~12 codes in 8-bit full-res -> ~6 codes half-res
			const float kGrainVar10 = kFullResSigma10 * kFullResSigma10;

			std::vector<uint16_t> lumaA(size_t(W) * H), lumaB(size_t(W) * H), lumaC(size_t(W) * H);
			std::mt19937 rng(0xF850BEEFu);
			std::normal_distribution<float> grainDist(0.0f, kFullResSigma10);
			// Match the real F85 test's stationary scene texture-to-noise ratio (~2.4x) scaled to 10-bit codes,
			// then pack 10-bit samples into R16_UNORM ([0..65535]) so GPU noise matches kGrainVar10 * codeToEightBit^2.
			constexpr float kTextureAmp10 = 114.0f;
			constexpr float kTenToSixteen = 65535.0f / 1023.0f;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const float base = 512.0f
						+ kTextureAmp10 * std::sin(0.15f * static_cast<float>(x)) * std::cos(0.15f * static_cast<float>(y))
						+ kTextureAmp10 * std::cos(0.11f * static_cast<float>(x) - 0.13f * static_cast<float>(y));
					auto clamp10ToU16 = [kTenToSixteen](float v) {
						const float c10 = (std::max)(64.0f, (std::min)(940.0f, std::round(v)));
						return static_cast<uint16_t>(std::round(c10 * kTenToSixteen));
					};
					lumaA[size_t(y) * W + x] = clamp10ToU16(base + grainDist(rng));
					lumaB[size_t(y) * W + x] = clamp10ToU16(base + grainDist(rng));
					lumaC[size_t(y) * W + x] = clamp10ToU16(base + grainDist(rng));
				}
			auto flatChroma = [](int, int, int) { return uint16_t(32768u); };

			DejudderGpuPlanes pa, pb, pc;
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaA[size_t(y) * W + x]; }, flatChroma), pa);
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaB[size_t(y) * W + x]; }, flatChroma), pb);
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaC[size_t(y) * W + x]; }, flatChroma), pc);
			pa.planes.sequence = 10u;
			pb.planes.sequence = 11u;
			pc.planes.sequence = 12u;

			Dejudder::Settings s = DejudderTestSettings();
			s.estCandidates = true;
			s.estQpel = true;
			s.estStillZero = false;
			s.vectorSmooth = false;
			s.matchTolerance = 20.0f;
			s.hostReadable = true;

			auto countDrifted = [&](const DejudderField& f, int& total, int& drifted) {
				total = drifted = 0;
				for (int by = 1; by < f.blocksY - 1; ++by)
					for (int bx = 1; bx < f.blocksX - 1; ++bx)
					{
						++total;
						if (std::fabs(f.vx(bx, by)) >= 0.25f || std::fabs(f.vy(bx, by)) >= 0.25f)
							++drifted;
					}
			};

			// 1. Negative control: no skeleton memo bound -> "grain unknown" status visible and grain pulls blocks off (0,0).
			{
				Dejudder::MotionWarp warpUnk(fixture.Log(), gpu, s);
				Assert::IsTrue(warpUnk.Estimate(pa.planes, pb.planes), L"F85 negative control Estimate must succeed");
				Assert::IsFalse(warpUnk.LastGrainKnown(), L"F85: missing memo must report LastGrainKnown == false");
				Assert::IsTrue(warpUnk.LastGrainStatus().find("grain unknown") == 0,
					L"F85: missing grain must visibly report 'grain unknown'");
				int total = 0, drifted = 0;
				countDrifted(DownloadField(gpu, warpUnk), total, drifted);
				Assert::IsTrue(total > 0 && drifted * 2 > total,
					L"F85 negative control: without grain level, >50% of noisy static blocks drift off (0,0)");
			}

			// 2. Host path with real SkeletonMemo + kP10gGrainLevel owner fill (NO pre-publish, NO SetGrainLevel/Sigma).
			std::vector<float> grainTexels(size_t(grainGridW) * grainGridH * 4u, 0.0f);
			for (size_t i = 0; i < size_t(grainGridW) * grainGridH; ++i)
				grainTexels[i * 4u] = kGrainVar10;
			pl_fmt f4 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(f4);
			pl_tex_params tp{};
			tp.w = grainGridW; tp.h = grainGridH; tp.format = f4;
			tp.sampleable = true; tp.initial_data = grainTexels.data();
			pl_tex grainTex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(grainTex);
			struct GrainTexGuard { pl_gpu g; pl_tex t; ~GrainTexGuard() { if (t) pl_tex_destroy(g, &t); } } grainGuard{ gpu, grainTex };

			auto fillCount = std::make_shared<int>(0);
			auto allowFill = std::make_shared<bool>(true);
			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			VpSkeleton::OwnerFill fill;
			fill.renderThreadOnly = false;
			fill.view = true;
			fill.reserveBytes = 0;
			fill.fill = [grainTex, fillCount, allowFill](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				if (!*allowFill)
					return false;
				++(*fillCount);
				auto facts = std::make_shared<GrainSplit::LevelGpu::P10gFacts>();
				facts->sourceBits = 10;
				facts->blockPx = 16;
				facts->originPx[0] = facts->originPx[1] = 0;
				facts->codeToEightBit = GrainSplit::CodeToEightBitOf(10);
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(grainTex));
				out.gpu.textureSet = GrainSplit::LevelGpu::P10gFactsTag();
				out.gpu.keepAlive = facts;
				return true;
			};
			const auto reg = memo.RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu, "repair/grain_split", fill);
			Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered);

			Dejudder::MotionWarp warpHost(fixture.Log(), gpu, s);
			// (a) Frame pair 10 -> 11: kP10gGrainLevel NOT yet published -> Estimate MUST trigger 0 owner fills,
			//     report LastGrainKnown == false / "grain unknown", and NOT publish/latch seq 10 or 11 prematurely.
			warpHost.SetSkeletonMemo(&memo, 11u);
			Assert::IsTrue(warpHost.Estimate(pa.planes, pb.planes), L"F85 host-path unpublished Estimate (10->11) must succeed");
			Assert::AreEqual(0, *fillCount, L"F85: Estimate must trigger 0 owner fills when kP10gGrainLevel is unpublished");
			Assert::IsFalse(warpHost.LastGrainKnown(), L"F85: unpublished kP10gGrainLevel must report LastGrainKnown == false");
			Assert::IsTrue(warpHost.LastGrainStatus().find("grain unknown") == 0,
				L"F85: unpublished status must report 'grain unknown'");
			Assert::IsFalse(memo.TryReadPublishedGpu(VpSkeleton::kP10gGrainLevel, 10u).Ok(),
				L"F85: Estimate must not publish or latch seq 10 prematurely");
			Assert::IsFalse(memo.TryReadPublishedGpu(VpSkeleton::kP10gGrainLevel, 11u).Ok(),
				L"F85: Estimate must not publish or latch seq 11 prematurely");

			// (b) Simulate readers publishing frame 10's kP10gGrainLevel, then pin it read-only via RetainPublishedGrainLevel.
			const auto pub10 = memo.Acquire(VpSkeleton::kP10gGrainLevel, 10u, VpSkeleton::AcquireForm::Gpu);
			Assert::IsTrue(pub10.Ok(), L"F85: simulated reader Acquire of kP10gGrainLevel (seq 10) must succeed");
			Assert::AreEqual(1, *fillCount, L"F85: simulated reader Acquire must fill kP10gGrainLevel exactly once");
			warpHost.RetainPublishedGrainLevel(&memo, 10u);

			// Both 10 -> 11 and 11 -> 12 across an empty memo (owner fill refuses new work) reuse the retained pin cleanly.
			*allowFill = false;
			VpSkeleton::SkeletonMemo emptyMemo;
			emptyMemo.SetRenderThread(std::this_thread::get_id());
			(void)emptyMemo.RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu, "repair/grain_split", fill);

			warpHost.SetSkeletonMemo(&emptyMemo, 11u);
			Assert::IsTrue(warpHost.Estimate(pa.planes, pb.planes), L"F85 retained Estimate (10->11) must succeed");
			Assert::AreEqual(1, *fillCount, L"F85: retained grain pin (10->11) must be reused without extra owner fill");
			Assert::IsTrue(warpHost.LastGrainKnown(), L"F85: retained pin (10->11) must keep LastGrainKnown == true");
			Assert::IsTrue(warpHost.LastGrainStatus().find("grain p10g") == 0,
				L"F85: host-path status (10->11) must record p10g source");
			Assert::IsTrue(warpHost.LastGrainStatus().find("retained") != std::string::npos,
				L"F85: status (10->11) must indicate retained grain level");
			{
				int total = 0, drifted = 0;
				countDrifted(DownloadField(gpu, warpHost), total, drifted);
				Assert::IsTrue(total > 0 && drifted * 10 <= total,
					L"F85: retained kP10gGrainLevel (10->11) must hold >=90% of noisy static blocks at integer (0,0)");
			}

			warpHost.SetSkeletonMemo(&emptyMemo, 12u);
			Assert::IsTrue(warpHost.Estimate(pb.planes, pc.planes), L"F85 retained Estimate (11->12) must succeed");
			Assert::AreEqual(1, *fillCount, L"F85: retained grain pin (11->12) must be reused without extra owner fill");
			Assert::IsTrue(warpHost.LastGrainKnown(), L"F85: retained pin across Begin (11->12) must keep LastGrainKnown == true");
			Assert::IsTrue(warpHost.LastGrainStatus().find("grain p10g") == 0,
				L"F85: host-path status (11->12) must record p10g source");
			Assert::IsTrue(warpHost.LastGrainStatus().find("retained") != std::string::npos,
				L"F85: status (11->12) must indicate retained grain level");
			{
				int total = 0, drifted = 0;
				countDrifted(DownloadField(gpu, warpHost), total, drifted);
				Assert::IsTrue(total > 0 && drifted * 10 <= total,
					L"F85: retained kP10gGrainLevel (11->12) must hold >=90% of noisy static blocks at integer (0,0)");
			}
			warpHost.SetSkeletonMemo(nullptr, 0u);
		}

		// Audit ruling §2.4 (F85): flat still grain (pure flat noise, NO texture, grain level known).
		// Prints the share of interior blocks at (0,0) and their trust (no pass/fail threshold yet).
		BEGIN_TEST_METHOD_ATTRIBUTE(F85FlatStillGrain_ReportsZeroVectorShareAndTrust)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F85FlatStillGrain_ReportsZeroVectorShareAndTrust)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			const int W = 128, H = 96;
			const int grainGridW = (W + 15) / 16;
			const int grainGridH = (H + 15) / 16;
			const float kFullResSigma10 = 12.0f * (1023.0f / 255.0f);
			const float kGrainVar10 = kFullResSigma10 * kFullResSigma10;
			constexpr float kTenToSixteen = 65535.0f / 1023.0f;

			std::vector<uint16_t> lumaA(size_t(W) * H), lumaB(size_t(W) * H);
			std::mt19937 rng(0xF85F1A70u);
			std::normal_distribution<float> grainDist(0.0f, kFullResSigma10);
			for (int i = 0; i < W * H; ++i)
			{
				auto toU16 = [kTenToSixteen](float v) {
					const float c10 = (std::max)(64.0f, (std::min)(940.0f, std::round(v)));
					return static_cast<uint16_t>(std::round(c10 * kTenToSixteen));
				};
				lumaA[size_t(i)] = toU16(512.0f + grainDist(rng));
				lumaB[size_t(i)] = toU16(512.0f + grainDist(rng));
			}
			auto flatChroma = [](int, int, int) { return uint16_t(32768u); };

			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaA[size_t(y) * W + x]; }, flatChroma), pa);
			UploadDejudderFrame(gpu, MakeDejudderFrame(W, H, [&](int x, int y) { return lumaB[size_t(y) * W + x]; }, flatChroma), pb);

			std::vector<float> grainTexels(size_t(grainGridW) * grainGridH * 4u, 0.0f);
			for (size_t i = 0; i < size_t(grainGridW) * grainGridH; ++i)
				grainTexels[i * 4u] = kGrainVar10;
			pl_fmt f4 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(f4);
			pl_tex_params tp{};
			tp.w = grainGridW; tp.h = grainGridH; tp.format = f4;
			tp.sampleable = true; tp.initial_data = grainTexels.data();
			pl_tex grainTex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(grainTex);
			struct GrainTexGuard { pl_gpu g; pl_tex t; ~GrainTexGuard() { if (t) pl_tex_destroy(g, &t); } } grainGuard{ gpu, grainTex };

			Dejudder::Settings s = DejudderTestSettings();
			s.estCandidates = true;
			s.estQpel = true;
			s.estStillZero = false;
			s.vectorSmooth = false;
			s.matchTolerance = 20.0f;
			s.hostReadable = true;

			Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
			warp.SetGrainLevel(grainTex, static_cast<float>(GrainSplit::CodeToEightBitOf(10)), 16, 0, 0);
			Assert::IsTrue(warp.Estimate(pa.planes, pb.planes), L"F85 flat still grain Estimate must succeed");
			Assert::IsTrue(warp.LastGrainKnown(), L"F85 flat still grain must run with known grain level");

			const DejudderField f = DownloadField(gpu, warp);
			int total = 0, exactZero = 0, nearZero = 0, zeroTrusted = 0, totalTrusted = 0;
			double zeroTrustSum = 0.0, allTrustSum = 0.0;
			for (int by = 1; by < f.blocksY - 1; ++by)
			{
				for (int bx = 1; bx < f.blocksX - 1; ++bx)
				{
					const float vx = f.vx(bx, by);
					const float vy = f.vy(bx, by);
					const float tr = f.texels[(by * f.blocksX + bx) * 4 + 2];
					++total;
					allTrustSum += tr;
					if (tr > 0.5f) ++totalTrusted;
					if (std::fabs(vx) < 0.05f && std::fabs(vy) < 0.05f)
					{
						++exactZero;
						zeroTrustSum += tr;
						if (tr > 0.5f) ++zeroTrusted;
					}
					if (std::fabs(vx) < 0.25f && std::fabs(vy) < 0.25f)
						++nearZero;
				}
			}
			const double shareExactZero = total > 0 ? (100.0 * exactZero / total) : 0.0;
			const double shareNearZero = total > 0 ? (100.0 * nearZero / total) : 0.0;
			const double meanTrustZero = exactZero > 0 ? (zeroTrustSum / exactZero) : 0.0;
			const double meanTrustAll = total > 0 ? (allTrustSum / total) : 0.0;
			char msg[256];
			std::snprintf(msg, sizeof(msg),
				"F85 flat still grain (sigmaFull=12 8-bit, known): blocks=%d exact(0,0)=%d (%.1f%%) near(0,0)=%d (%.1f%%) "
				"zeroMeanTrust=%.3f zeroTrusted(>0.5)=%d/%d allMeanTrust=%.3f allTrusted(>0.5)=%d/%d\n",
				total, exactZero, shareExactZero, nearZero, shareNearZero,
				meanTrustZero, zeroTrusted, exactZero, meanTrustAll, totalTrusted, total);
			Logger::WriteMessage(msg);
		}
	};
}
