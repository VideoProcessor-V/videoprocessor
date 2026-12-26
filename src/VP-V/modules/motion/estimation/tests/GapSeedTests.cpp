// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SK-MV hiccup gap seed. CPU: when GapSeed::Make seeds and when it must not (a resync, a seek, more than the gap, no pair, an ambiguous
// pair). GPU (WARP unless hardware): a synthetic pan with one dropped frame - the fill pair seeded from the last valid shared pair has an
// error no larger than the unseeded one - and an invalid seed leaves the result byte-identical to the unseeded estimate.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/GapSeed.h>
#include <VP-V/modules/motion/estimation/global_model/MatcherGlobalD1.h>
#include <VP-V/modules/motion/estimation/global_model/PairGlobalGpu.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	TEST_CLASS(GapSeedTests)
	{
	public:
		TEST_METHOD(SeedsOnlyWhenTheStateMovedForTheGapAndThePairIsUsable)
		{
			using VpMotion::GapSeed;
			// A pair (9 -> 10) with 1.5 cells of horizontal motion per frame, usable (ambiguity < 0.9) both ways; the fill pair is 10 -> 12.
			float g[2][4] = { { 1.5f, 0.25f, 0.2f, 1.0f }, { -1.5f, -0.25f, 0.2f, 1.0f } };
			GapSeed s = GapSeed::Make(g, 10, 10, 12, 7, 8, true);
			Assert::IsTrue(s.valid);
			Assert::AreEqual(3.0, static_cast<double>(s.global[0][0]), 1e-6, L"scaled by the two periods the gap spans");
			Assert::AreEqual(-0.5, static_cast<double>(s.global[1][1]), 1e-6);
			Assert::AreEqual(0.5, static_cast<double>(s.global[0][2]), 1e-6);
			Assert::IsFalse(GapSeed::Make(nullptr, 10, 10, 12, 7, 8, true).valid, L"no shared pair");
			Assert::IsFalse(GapSeed::Make(g, 10, 10, 11, 7, 8, true).valid, L"not a gap pair");
			Assert::IsFalse(GapSeed::Make(g, 10, 10, 10 + GapSeed::kMaxPeriods + 1, 7, 8, true).valid, L"too long to be a hiccup");
			Assert::IsFalse(GapSeed::Make(g, 9, 10, 12, 7, 8, true).valid, L"the pair does not end at the gap's first frame");
			Assert::IsFalse(GapSeed::Make(g, 10, 10, 12, 7, 8, false).valid, L"the last cause was a resync / seek / format change, not the gap");
			Assert::IsFalse(GapSeed::Make(g, 10, 10, 12, 7, 9, true).valid, L"the epoch moved for more than the gap");
			Assert::IsTrue(GapSeed::Make(g, 10, 10, 12, 7, 7, true).valid, L"same epoch is valid when the gap is the cause");
			g[1][2] = 1.0f;
			Assert::IsFalse(GapSeed::Make(g, 10, 10, 12, 7, 8, true).valid, L"an ambiguous whole-frame motion is no prior");
			// The SAD-vs-zero rejection (the matcher's check): the seed must explain both directions far better than the zero vector.
			Assert::IsTrue(GapSeed::Beats(1000.0f, 10.0f, 20.0f), L"a seed that removes nearly all the zero mismatch holds");
			Assert::IsFalse(GapSeed::Beats(1000.0f, 900.0f, 10.0f), L"worse than zero in one direction: dropped");
			Assert::IsFalse(GapSeed::Beats(1000.0f, 1100.0f, 1100.0f), L"worse than zero: dropped");
			Assert::IsFalse(GapSeed::Beats(0.0f, 0.0f, 0.0f), L"identical frames: nothing to seed");
		}

		// W23-Audit-Fix1 HIGH-1 / G6: Pure-CPU dispatch contract for ExecutePairGlobalGpu with gapSeedCheckTex
		// (runs D1 first, then conditional gs_check mux).
		TEST_METHOD(GapSeedDispatchMuxHasZeroBlockingReadbackAndConditionalDispatches)
		{
			static const unsigned char kSent[16] = {};
			pl_tex outVec[2] = { reinterpret_cast<pl_tex>(&kSent[1]), reinterpret_cast<pl_tex>(&kSent[2]) };
			pl_tex outSec[2] = { reinterpret_cast<pl_tex>(&kSent[3]), reinterpret_cast<pl_tex>(&kSent[4]) };
			pl_tex bSad2 = reinterpret_cast<pl_tex>(&kSent[5]);
			pl_tex bSad1 = reinterpret_cast<pl_tex>(&kSent[6]);
			pl_tex bPick = reinterpret_cast<pl_tex>(&kSent[7]);
			pl_tex checkTex = reinterpret_cast<pl_tex>(&kSent[8]);

			int d1Calls = 0, muxCallsWithCheck = 0, muxCallsUnconditional = 0;
			VpMotion::PairGlobalGpuContext ctx;
			ctx.gpu = reinterpret_cast<pl_gpu>(&kSent[0]);
			ctx.twoCandidates = true;
			ctx.l1A = reinterpret_cast<pl_tex>(&kSent[9]);
			ctx.l1B = reinterpret_cast<pl_tex>(&kSent[10]);
			ctx.l2A = reinterpret_cast<pl_tex>(&kSent[11]);
			ctx.l2B = reinterpret_cast<pl_tex>(&kSent[12]);
			ctx.globalVector = outVec;
			ctx.globalSecond = outSec;
			ctx.bothSad2 = &bSad2;
			ctx.bothSad1 = &bSad1;
			ctx.bothPick = &bPick;
			ctx.gapSeedCheckTex = &checkTex;
			ctx.dispatch = [&](const char*, const char*, const char* body,
				const pl_shader_desc* descs, int nDesc, const pl_shader_var*, int, int, int, int) -> bool {
				const bool hasCheck = nDesc >= 2 && descs && std::string(descs[0].desc.name) == "gs_check"
					&& body && std::string(body).find("texelFetch(gs_check") != std::string::npos;
				if (hasCheck) ++muxCallsWithCheck; else ++muxCallsUnconditional;
				return true;
			};
			ctx.dispatchPerBlock = [&](const char*, const char*, const char*,
				const pl_shader_desc*, int, const pl_shader_var*, int, int, int, int, int) -> bool {
				++d1Calls;
				return true;
			};

			VpMotion::PairGlobalSelectionInput pgIn;
			pgIn.globalPrior = true;
			pgIn.gapSeedCandidate = true;
			pgIn.gapSeedVec[0][0] = 2.0f; pgIn.gapSeedVec[0][3] = 1.0f;
			pgIn.gapSeedVec[1][0] = -2.0f; pgIn.gapSeedVec[1][3] = 1.0f;

			VpMotion::PairGlobal rec;
			VpMotion::PairGlobalSelectionOutcome outcome;
			FallbackCatalog::Decision fb;
			std::string err;
			Assert::IsTrue(VpMotion::ExecutePairGlobalGpu(pgIn, ctx, rec, outcome, fb, err));
			Assert::AreEqual(4, d1Calls, L"GPU mux path runs all 4 parallel D1 passes first");
			Assert::AreEqual(4, muxCallsWithCheck, L"GPU mux path conditionally overwrites 2 vectors + 2 seconds via gs_check");
			Assert::AreEqual(0, muxCallsUnconditional);

			// Negative control on exact same PairGlobalSelectionInput: without gapSeedCheckTex, no D1 and no gs_check mux.
			d1Calls = muxCallsWithCheck = muxCallsUnconditional = 0;
			ctx.gapSeedCheckTex = nullptr;
			Assert::IsTrue(VpMotion::ExecutePairGlobalGpu(pgIn, ctx, rec, outcome, fb, err));
			Assert::AreEqual(0, d1Calls, L"negative control: null gapSeedCheckTex skips D1");
			Assert::AreEqual(0, muxCallsWithCheck, L"negative control: null gapSeedCheckTex skips gs_check mux");
			Assert::AreEqual(4, muxCallsUnconditional);
		}

		// W23-Audit-Fix1 M2: Real WARP GPU execution reading back 1x1 MotionWarp::GlobalVector() from the compiled
		// gs_check GPU mux shader — proving valid seeds overwrite GlobalVector(), while identical frames (zeroSad == 0)
		// and wrong seeds failing gs_max_ratio preserve the unseeded D1 global vector.
		BEGIN_TEST_METHOD_ATTRIBUTE(GapSeedGpuMuxGlobalVectorAcceptsValidAndRejectsInvalidOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GapSeedGpuMuxGlobalVectorAcceptsValidAndRejectsInvalidOnWarp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 768, height = 384;

			auto makeShifted = [&](int shiftPx) {
				return MakeDejudderFrame(width, height,
					[shiftPx](int x, int y) { return DejudderTexture(x - shiftPx, y); },
					[shiftPx](int x, int y, int c) { return DejudderTexture((x - shiftPx / 2) * 2, y, 7 + c); });
			};
			auto downloadGlobalVec = [&](const Dejudder::MotionWarp& warp) -> std::array<float, 4> {
				pl_tex gv = warp.GlobalVector();
				Assert::IsNotNull(gv, L"GlobalVector() texture must exist");
				Assert::IsTrue(gv->params.w == 1 && gv->params.h == 1);
				if (gv->params.format->component_depth[0] == 32)
				{
					std::array<float, 4> out{};
					pl_tex_transfer_params dl{};
					dl.tex = gv;
					dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl), L"GlobalVector f32 download");
					return out;
				}
				uint16_t halfs[4] = {};
				pl_tex_transfer_params dl{};
				dl.tex = gv;
				dl.ptr = halfs;
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"GlobalVector f16 download");
				return { HalfBits(halfs[0]), HalfBits(halfs[1]), HalfBits(halfs[2]), HalfBits(halfs[3]) };
			};

			Dejudder::Settings s = DejudderTestSettings();
			s.globalPrior = true;
			s.estCandidates = true;
			s.hostReadable = true;

			DejudderGpuPlanes pa, pShift80, pShift24;
			UploadDejudderFrame(gpu, makeShifted(0), pa);
			UploadDejudderFrame(gpu, makeShifted(80), pShift80);
			UploadDejudderFrame(gpu, makeShifted(24), pShift24);

			// Seed representing +80 source px (+10.0 D1 cells at 1/8 resolution), ambiguity 0.5f (GapSeed::Make's fixed seed ambiguity, distinct from D1's SAD ratio).
			float preGap[2][4] = { { 5.0f, 0.0f, 0.21f, 1.0f }, { -5.0f, 0.0f, 0.21f, 1.0f } };
			const VpMotion::GapSeed seed80 = VpMotion::GapSeed::Make(preGap, 10, 10, 12, 7, 8, true);
			Assert::IsTrue(seed80.valid);
			Assert::AreEqual(10.0f, seed80.global[0][0], 1e-6f);
			Assert::AreEqual(0.5f, seed80.global[0][2], 1e-6f);

			// (a) Valid gap seed on +80 px shifted pair: gs_check.w > 0.5 overwrites GlobalVector() with seed80.global[0].
			{
				Dejudder::MotionWarp unseeded(fixture.Log(), gpu, s);
				Assert::IsTrue(unseeded.Estimate(pa.planes, pShift80.planes));
				const std::array<float, 4> gvUnseeded = downloadGlobalVec(unseeded);

				Dejudder::MotionWarp seeded(fixture.Log(), gpu, s);
				seeded.SetSearchSeed(seed80.global);
				Assert::IsTrue(seeded.Estimate(pa.planes, pShift80.planes));
				Assert::IsTrue(seeded.SearchSeedUsed());
				const std::array<float, 4> gvSeeded = downloadGlobalVec(seeded);

				Assert::AreEqual(10.0f, gvSeeded[0], 1e-3f, L"accepted gap seed writes seed.x = 10.0 into GlobalVector()");
				Assert::AreEqual(0.0f, gvSeeded[1], 1e-3f, L"accepted gap seed writes seed.y = 0.0 into GlobalVector()");
				Assert::AreEqual(0.5f, gvSeeded[2], 2e-3f, L"accepted gap seed writes seed ambiguity 0.5 into GlobalVector().z");
				Assert::AreEqual(1.0f, gvSeeded[3], 1e-3f);
				// Confirm mux actually overwrote D1's output (either D1 missed 80 px or had a distinct SAD ratio in .z).
				Assert::IsTrue(std::fabs(gvSeeded[0] - gvUnseeded[0]) > 0.25f || std::fabs(gvSeeded[2] - gvUnseeded[2]) > 0.01f,
					L"GPU mux genuinely overwrote D1 GlobalVector() with seed80");
			}

			// (b) Rejected seed on identical frames (zeroSad == 0 -> beats == 0): GlobalVector() stays D1's (0, 0), NOT 10.0.
			{
				Dejudder::MotionWarp unseededZero(fixture.Log(), gpu, s);
				Assert::IsTrue(unseededZero.Estimate(pa.planes, pa.planes));
				const std::array<float, 4> gvUnseededZero = downloadGlobalVec(unseededZero);

				Dejudder::MotionWarp seededZero(fixture.Log(), gpu, s);
				seededZero.SetSearchSeed(seed80.global);
				Assert::IsTrue(seededZero.Estimate(pa.planes, pa.planes));
				const std::array<float, 4> gvSeededZero = downloadGlobalVec(seededZero);

				Assert::AreEqual(0.0f, gvSeededZero[0], 1e-3f, L"zeroSad==0 rejects +10 cell gap seed in GPU mux");
				Assert::IsTrue(gvUnseededZero == gvSeededZero,
					L"rejected seed on identical frames leaves GlobalVector() bit-identical to unseeded D1");
			}

			// (c) Rejected wrong-direction seed (-80 px = -10 cells on a +24 px = +3 cell pan, failing gs_max_ratio):
			// GlobalVector() matches unseeded D1 (+3.0, 0.0) rather than the rejected -10.0 seed.
			{
				float wrongPreGap[2][4] = { { -5.0f, 0.0f, 0.2f, 1.0f }, { 5.0f, 0.0f, 0.2f, 1.0f } };
				const VpMotion::GapSeed wrongSeed = VpMotion::GapSeed::Make(wrongPreGap, 10, 10, 12, 7, 8, true);
				Assert::IsTrue(wrongSeed.valid);

				Dejudder::MotionWarp unseeded24(fixture.Log(), gpu, s);
				Assert::IsTrue(unseeded24.Estimate(pa.planes, pShift24.planes));
				const std::array<float, 4> gvUnseeded24 = downloadGlobalVec(unseeded24);
				Assert::AreEqual(3.0f, gvUnseeded24[0], 0.5f, L"unseeded D1 recovers +3.0 cells (+24 px)");

				Dejudder::MotionWarp wrongSeeded24(fixture.Log(), gpu, s);
				wrongSeeded24.SetSearchSeed(wrongSeed.global);
				Assert::IsTrue(wrongSeeded24.Estimate(pa.planes, pShift24.planes));
				const std::array<float, 4> gvWrongSeeded24 = downloadGlobalVec(wrongSeeded24);

				Assert::IsTrue(gvUnseeded24 == gvWrongSeeded24,
					L"GPU mux rejects seed failing gs_max_ratio and preserves unseeded D1 GlobalVector() bit-for-bit");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SeededFillPairIsNoWorseThanUnseededAndAnInvalidSeedIsByteIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SeededFillPairIsNoWorseThanUnseededAndAnInvalidSeedIsByteIdentical)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 768, height = 384, perFrame = 40, dropped = 2;   // frames 0 and 2: one frame dropped between
			const int truth = perFrame * dropped;
			auto frame = [&](int shift) {
				return MakeDejudderFrame(width, height, [shift](int x, int y) { return DejudderTexture(x - shift, y); },
					[shift](int x, int y, int c) { return DejudderTexture((x - shift / 2) * 2, y, 7 + c); });
			};
			const DejudderFrame a = frame(0), b = frame(truth);
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, a, pa);
			UploadDejudderFrame(gpu, b, pb);
			auto settings = [] {
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.estCandidates = true;
				return s;
			};
			auto error = [&](const DejudderField& f) {
				double sum = 0.0;
				long n = 0;
				for (int by = 2; by < f.blocksY - 2; ++by)
					for (int bx = 2; bx < f.blocksX - 2; ++bx)
					{
						// An untrusted block counts as fully wrong: a seed that fails to help must show.
						sum += f.trusted(bx, by) ? std::hypot(f.vx(bx, by) - truth, f.vy(bx, by)) : static_cast<double>(truth);
						++n;
					}
				return n ? sum / n : 1e9;
			};
			Dejudder::MotionWarp unseeded(fixture.Log(), gpu, settings());
			Assert::IsTrue(unseeded.Estimate(pa.planes, pb.planes));
			const DejudderField fieldUnseeded = DownloadField(gpu, unseeded);
			// The shared pair before the gap: perFrame source px of motion, i.e. perFrame / 8 cells; the gap spans two periods.
			float g[2][4] = { { perFrame / 8.0f, 0.0f, 0.2f, 1.0f }, { -perFrame / 8.0f, 0.0f, 0.2f, 1.0f } };
			const VpMotion::GapSeed seed = VpMotion::GapSeed::Make(g, 10, 10, 10 + dropped, 7, 8, true);
			Assert::IsTrue(seed.valid);
			Dejudder::MotionWarp seeded(fixture.Log(), gpu, settings());
			seeded.SetSearchSeed(seed.global);
			Assert::IsTrue(seeded.Estimate(pa.planes, pb.planes));
			Assert::IsTrue(seeded.SearchSeedUsed(), L"D1 started from the gap seed");
			const DejudderField fieldSeeded = DownloadField(gpu, seeded);
			Assert::IsTrue(error(fieldSeeded) <= error(fieldUnseeded) + 1e-6, L"seeded error <= unseeded error");
			// An invalid seed is never handed over: the estimate is the unseeded one, byte for byte; and a seed is consumed by one estimate.
			const VpMotion::GapSeed none = VpMotion::GapSeed::Make(g, 9, 10, 10 + dropped, 7, 8, true);
			Assert::IsFalse(none.valid);
			Dejudder::MotionWarp invalid(fixture.Log(), gpu, settings());
			Assert::IsTrue(invalid.Estimate(pa.planes, pb.planes));
			Assert::IsFalse(invalid.SearchSeedUsed());
			Assert::IsTrue(DownloadField(gpu, invalid).texels == fieldUnseeded.texels, L"no seed: byte-identical to today's estimate");
			Assert::IsTrue(seeded.Estimate(pa.planes, pb.planes));
			Assert::IsFalse(seeded.SearchSeedUsed(), L"the seed was spent by the first estimate");
		}

		// A seed handed to the OUTER matcher reaches the instance that searches: at lowRes (a 4K-class input) the search runs in the half-size
		// inner, so the outer forwards the seed (like the pair computed ahead) and reports the inner's "used". The seed is in the searching
		// instance's own input pixels (half of the source's), as the shared pair's whole-frame motion is.
		BEGIN_TEST_METHOD_ATTRIBUTE(LowResSeedReachesTheInnerAndIsNoWorseThanUnseeded)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowResSeedReachesTheInnerAndIsNoWorseThanUnseeded)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			for (int all = 0; all < 2; ++all)   // dejudder_low_res on (the inner searches, the outer refines) and all (the inner makes the field)
			{
				const CaseResult r = RunCase(fixture, 2048, 1536, true, all == 1, kPreGapTruth);
				Assert::IsTrue(r.lowResEngaged, L"the 1536-line input halves for the search");
				Assert::IsTrue(r.seededUsed, L"D1 started from the gap seed in the inner (the outer reports it)");
				Assert::IsTrue(r.seeded.trustedError <= r.unseeded.trustedError + 1e-6, L"lowRes: seeded trusted-block error <= unseeded");
				Assert::IsTrue(r.seeded.untrustedShare <= r.unseeded.untrustedShare + 1e-9, L"lowRes: seeded untrusted share <= unseeded");
				Assert::IsFalse(r.spentSeedUsedAgain, L"the seed is spent by the one estimate (the inner too)");
			}
		}

		// A wrong seed (the motion CHANGED during the hiccup) must not make the fill pair worse than the unseeded estimate. Two bounds, kept
		// SEPARATE so a loss in one cannot hide behind the other: the mean error of the blocks the matcher TRUSTS (source pixels) may exceed the
		// unseeded one by at most kErrorEpsilonPx, and the share of interior blocks left untrusted by at most kShareEpsilon. Cases: the pan
		// reversed, stopped, and ran at half and at double the pre-gap speed. If any of this fails the seed has to be rejected, not shipped.
		BEGIN_TEST_METHOD_ATTRIBUTE(AWrongSeedIsNoWorseThanUnseededPlusEpsilon)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AWrongSeedIsNoWorseThanUnseededPlusEpsilon)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			for (const int truth : { -kPreGapTruth, 0, kPreGapTruth / 2, kPreGapTruth * 2 })
			{
				const CaseResult full = RunCase(fixture, 768, 384, false, false, truth);
				const std::wstring name = L"full resolution, true motion " + std::to_wstring(truth) + L" px: ";
				Assert::IsTrue(full.seeded.trustedError <= full.unseeded.trustedError + kErrorEpsilonPx, (name + L"trusted-block error").c_str());
				Assert::IsTrue(full.seeded.untrustedShare <= full.unseeded.untrustedShare + kShareEpsilon, (name + L"untrusted share").c_str());
			}
			for (const int truth : { -kPreGapTruth, 0 })
			{
				const CaseResult low = RunCase(fixture, 2048, 1536, true, false, truth);
				Assert::IsTrue(low.lowResEngaged);
				const std::wstring name = L"lowRes, true motion " + std::to_wstring(truth) + L" px: ";
				Assert::IsTrue(low.seeded.trustedError <= low.unseeded.trustedError + kErrorEpsilonPx, (name + L"trusted-block error").c_str());
				Assert::IsTrue(low.seeded.untrustedShare <= low.unseeded.untrustedShare + kShareEpsilon, (name + L"untrusted share").c_str());
			}
		}

	private:
		static constexpr int kPerFrame = 40, kDropped = 2, kPreGapTruth = kPerFrame * kDropped;   // the pre-gap pan, and what it would span over the gap
		static constexpr double kErrorEpsilonPx = 0.5, kShareEpsilon = 0.05;

		struct FieldScore
		{
			double trustedError = 1e9;     // mean |v - truth| over the trusted interior blocks (source px); 0 when none is trusted
			double untrustedShare = 1.0;   // share of the interior blocks that are not trusted
		};
		struct CaseResult
		{
			FieldScore unseeded, seeded;
			bool seededUsed = false, spentSeedUsedAgain = true, lowResEngaged = false;
		};

		static FieldScore Score(const DejudderField& f, int truth)
		{
			FieldScore score;
			double sum = 0.0;
			long trusted = 0, total = 0;
			for (int by = 2; by < f.blocksY - 2; ++by)
				for (int bx = 2; bx < f.blocksX - 2; ++bx)
				{
					++total;
					if (!f.trusted(bx, by))
						continue;
					sum += std::hypot(f.vx(bx, by) - truth, f.vy(bx, by));
					++trusted;
				}
			score.trustedError = trusted ? sum / trusted : 0.0;
			score.untrustedShare = total ? 1.0 - static_cast<double>(trusted) / total : 1.0;
			return score;
		}

		// One fill pair over a dropped frame (frames 0 and 2): the content moves `truth` source px between them (kPreGapTruth = the pan
		// continued as before the gap, the seed is right; anything else = the motion changed during the hiccup, the seed from the pre-gap pair
		// is wrong). Estimated unseeded, then seeded from the pre-gap motion.
		static CaseResult RunCase(TargetLutGpuFixture& fixture, int width, int height, bool lowRes, bool lowResAll, int truth)
		{
			pl_gpu gpu = fixture.Gpu();
			auto frame = [&](int shift) {
				return MakeDejudderFrame(width, height, [shift](int x, int y) { return DejudderTexture(x - shift, y); },
					[shift](int x, int y, int c) { return DejudderTexture((x - shift / 2) * 2, y, 7 + c); });
			};
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, frame(0), pa);
			UploadDejudderFrame(gpu, frame(truth), pb);
			auto settings = [&] {
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.estCandidates = true;
				s.lowRes = lowRes;
				s.lowResAll = lowResAll;
				return s;
			};
			CaseResult r;
			Dejudder::MotionWarp unseeded(fixture.Log(), gpu, settings());
			Assert::IsTrue(unseeded.Estimate(pa.planes, pb.planes), std::wstring(unseeded.LastError().begin(), unseeded.LastError().end()).c_str());
			r.lowResEngaged = unseeded.SearchHalvings() > 0;
			r.unseeded = Score(DownloadField(gpu, unseeded), truth);
			// The shared pair before the gap: kPerFrame source px per frame (always +), in the searching instance's input pixels: half of the
			// source's at lowRes; D1 cells are 1/8 of those. The gap spans kDropped periods.
			const float cell = (lowRes ? 0.5f : 1.0f) * kPerFrame / 8.0f;
			float g[2][4] = { { cell, 0.0f, 0.2f, 1.0f }, { -cell, 0.0f, 0.2f, 1.0f } };
			const VpMotion::GapSeed seed = VpMotion::GapSeed::Make(g, 10, 10, 10 + kDropped, 7, 8, true);
			Assert::IsTrue(seed.valid);
			Dejudder::MotionWarp seeded(fixture.Log(), gpu, settings());
			seeded.SetSearchSeed(seed.global);
			Assert::IsTrue(seeded.Estimate(pa.planes, pb.planes), std::wstring(seeded.LastError().begin(), seeded.LastError().end()).c_str());
			r.seededUsed = seeded.SearchSeedUsed();
			r.seeded = Score(DownloadField(gpu, seeded), truth);
			Assert::IsTrue(seeded.Estimate(pa.planes, pb.planes));
			r.spentSeedUsedAgain = seeded.SearchSeedUsed();
			return r;
		}
	};

	TEST_CLASS(MatcherGlobalD1TextPinTests)
	{
	public:
		TEST_METHOD(AllFourteenD1ShadersHoldStructuralAndGridInvariants)
		{
			using namespace VpMotion::MatcherGlobalD1;

			struct ShaderEntry
			{
				const wchar_t* name;
				const char* text;
			};

			const ShaderEntry kShaders[] = {
				{ L"kGlobalHeader",        kGlobalHeader },
				{ L"kGlobalBody",          kGlobalBody },
				{ L"kGlobalSumHeader",     kGlobalSumHeader },
				{ L"kGlobalL2Body",        kGlobalL2Body },
				{ L"kGlobalPickHeader",    kGlobalPickHeader },
				{ L"kGlobalPick2Body",     kGlobalPick2Body },
				{ L"kGlobalL1Body",        kGlobalL1Body },
				{ L"kGlobalPick1Body",     kGlobalPick1Body },
				{ L"kGlobalBothHeader",    kGlobalBothHeader },
				{ L"kGlobalBothL2Header",  kGlobalBothL2Header },
				{ L"kGlobalBothL2Body",    kGlobalBothL2Body },
				{ L"kGlobalBothPick2Body", kGlobalBothPick2Body },
				{ L"kGlobalBothL1Body",    kGlobalBothL1Body },
				{ L"kGlobalBothPick1Body", kGlobalBothPick1Body },
			};
			Assert::AreEqual(static_cast<size_t>(14u), sizeof(kShaders) / sizeof(kShaders[0]), L"all 14 D1 shader constants present");

			for (const ShaderEntry& s : kShaders)
			{
				Assert::IsNotNull(s.text, s.name);
				Assert::IsTrue(std::strlen(s.text) > 0, s.name);
				Assert::IsNull(std::strchr(s.text, '\r'), s.name);
			}

			// Key structural invariants: J#2 explicit textureLod optimization in kGlobalBothL1Body
			// and M2 second-candidate #ifdef GLOBAL_TWO guards in both pick-1 kernels.
			auto passesBothL1StructuralContract = [](const std::string& body) -> bool {
				return body.find("textureLod(l1_b, t, 0.0)") != std::string::npos &&
					body.find("textureLod(l1_a, t, 0.0)") != std::string::npos &&
					body.find("float fa = texelFetch(l1_a, p, 0).r") == std::string::npos;
			};
			const std::string bothL1(kGlobalBothL1Body);
			Assert::IsTrue(passesBothL1StructuralContract(bothL1),
				L"kGlobalBothL1Body must preserve J#2 textureLod(l1_a/l1_b, t, 0.0) without removed unconditional texelFetch");
			Assert::IsTrue(std::string(kGlobalPick1Body).find("#ifdef GLOBAL_TWO") != std::string::npos,
				L"kGlobalPick1Body must preserve #ifdef GLOBAL_TWO");
			Assert::IsTrue(std::string(kGlobalBothPick1Body).find("#ifdef GLOBAL_TWO") != std::string::npos,
				L"kGlobalBothPick1Body must preserve #ifdef GLOBAL_TWO");

			// Derived D1 search grid dimensions.
			Assert::AreEqual(8, kL2RadiusTexels, L"kL2RadiusTexels");
			Assert::AreEqual(17, kL2Candidates, L"kL2Candidates");
			Assert::AreEqual(2 * kL2RadiusTexels + 1, kL2Candidates, L"kL2Candidates derivation");
			Assert::AreEqual(4, kL1HalfStepRadius, L"kL1HalfStepRadius");
			Assert::AreEqual(9, kL1Candidates, L"kL1Candidates");
			Assert::AreEqual(2 * kL1HalfStepRadius + 1, kL1Candidates, L"kL1Candidates derivation");
			Assert::AreEqual(16, kWorkgroupSide, L"kWorkgroupSide");

			// Same-input negative control: reintroducing removed unconditional texelFetch or dropping textureLod fails contract.
			std::string regressedBothL1 = bothL1 + "\nfloat fa = texelFetch(l1_a, p, 0).r;\n";
			Assert::IsFalse(passesBothL1StructuralContract(regressedBothL1),
				L"negative control: reintroducing removed unconditional texelFetch must fail structural contract");
		}

		// F-24 / HIGH-3: Real libplacebo WARP shader compilation & execution of all 14 MatcherGlobalD1 compute shaders
		// (serial + parallel RunSingle with/without GLOBAL_TWO, and RunBoth with/without GLOBAL_TWO) + broken-GLSL negative control.
		// N-23: renamed from AllFourteenD1ShadersCompileAndExecuteCleanlyOnWarp; step 4 adds a readback of the D1 vector on a
		// known pan (serial and parallel RunSingle, RunBoth both directions). Behaviour parity stays in GapSeedWarpTests.
		BEGIN_TEST_METHOD_ATTRIBUTE(AllFourteenD1ShadersCompileExecuteAndRecoverAKnownPanOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AllFourteenD1ShadersCompileExecuteAndRecoverAKnownPanOnWarp)
		{
			using namespace VpMotion::MatcherGlobalD1;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP GPU fixture required for D1 shader compilation check");
			pl_gpu gpu = fixture.Gpu();
			struct DispatchGuard
			{
				pl_dispatch d = nullptr;
				explicit DispatchGuard(pl_dispatch v) : d(v) {}
				~DispatchGuard() { if (d) pl_dispatch_destroy(&d); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
			};
			struct TexPoolGuard
			{
				pl_gpu g = nullptr;
				std::vector<pl_tex*> ptrs;
				explicit TexPoolGuard(pl_gpu gpuIn) : g(gpuIn) {}
				pl_tex* Track(pl_tex* t) { ptrs.push_back(t); return t; }
				~TexPoolGuard()
				{
					for (pl_tex* t : ptrs)
						if (t && *t)
							pl_tex_destroy(g, t);
				}
				TexPoolGuard(const TexPoolGuard&) = delete;
				TexPoolGuard& operator=(const TexPoolGuard&) = delete;
			};
			DispatchGuard dispatchGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispatchGuard.d;
			Assert::IsNotNull(dispatch, L"pl_dispatch_create");

			auto runCustom = [&](const char* desc, const char* header, const char* body,
				const pl_shader_desc* descs, int nDesc, const pl_shader_var* vars, int nVar,
				int groupsX, int groupsY, int tx, int ty) -> bool {
				pl_custom_shader custom{};
				custom.description = desc;
				custom.header = header;
				custom.body = body;
				custom.input = PL_SHADER_SIG_NONE;
				custom.output = PL_SHADER_SIG_NONE;
				custom.descriptors = descs;
				custom.num_descriptors = nDesc;
				custom.variables = vars;
				custom.num_variables = nVar;
				custom.compute = true;
				custom.compute_group_size[0] = tx;
				custom.compute_group_size[1] = ty;
				pl_shader sh = pl_dispatch_begin(dispatch);
				if (!pl_shader_custom(sh, &custom))
				{
					pl_dispatch_abort(dispatch, &sh);
					return false;
				}
				pl_dispatch_compute_params cp{};
				cp.shader = &sh;
				cp.dispatch_size[0] = groupsX;
				cp.dispatch_size[1] = groupsY;
				cp.dispatch_size[2] = 1;
				return pl_dispatch_compute(dispatch, &cp);
			};

			const DispatchFn dispatchFn = [&](const char* desc, const char* hdr, const char* body,
				const pl_shader_desc* descs, int nDesc, const pl_shader_var* vars, int nVar,
				int w, int h, int group) -> bool {
				return runCustom(desc, hdr, body, descs, nDesc, vars, nVar,
					(w + group - 1) / group, (h + group - 1) / group, group, group);
			};
			const DispatchPerBlockFn dispatchPerBlockFn = [&](const char* desc, const char* hdr, const char* body,
				const pl_shader_desc* descs, int nDesc, const pl_shader_var* vars, int nVar,
				int w, int h, int tx, int ty) -> bool {
				return runCustom(desc, hdr, body, descs, nDesc, vars, nVar, w, h, tx, ty);
			};

			const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
			pl_fmt r16f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 16, 16, caps);
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			Assert::IsNotNull(r16f, L"r16f format required");
			Assert::IsNotNull(rgba32f, L"rgba32f format required");

			auto makeTex = [&](int w, int h, pl_fmt fmt) -> pl_tex {
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.storable = true;
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t);
				return t;
			};

			pl_tex l1A = nullptr, l1B = nullptr, l2A = nullptr, l2B = nullptr;
			pl_tex outPair[2] = { nullptr, nullptr };
			pl_tex secPair[2] = { nullptr, nullptr };
			pl_tex sad2 = nullptr, sad1 = nullptr, pick = nullptr;
			pl_tex bothSad2 = nullptr, bothSad1 = nullptr, bothPick = nullptr;
			TexPoolGuard outerTexGuard(gpu);
			outerTexGuard.Track(&l1A); outerTexGuard.Track(&l1B);
			outerTexGuard.Track(&l2A); outerTexGuard.Track(&l2B);
			outerTexGuard.Track(&outPair[0]); outerTexGuard.Track(&outPair[1]);
			outerTexGuard.Track(&secPair[0]); outerTexGuard.Track(&secPair[1]);
			outerTexGuard.Track(&sad2); outerTexGuard.Track(&sad1); outerTexGuard.Track(&pick);
			outerTexGuard.Track(&bothSad2); outerTexGuard.Track(&bothSad1); outerTexGuard.Track(&bothPick);
			l1A = makeTex(48, 32, r16f);
			l1B = makeTex(48, 32, r16f);
			l2A = makeTex(24, 16, r16f);
			l2B = makeTex(24, 16, r16f);
			outPair[0] = makeTex(1, 1, rgba32f); outPair[1] = makeTex(1, 1, rgba32f);
			secPair[0] = makeTex(1, 1, rgba32f); secPair[1] = makeTex(1, 1, rgba32f);
			std::string error;

			// 1. Serial RunSingle (serialReference == true: kGlobalHeader + kGlobalBody).
			Assert::IsTrue(RunSingle(gpu, true, l1A, l1B, l2A, l2B, outPair[0], nullptr, sad2, sad1, pick,
				dispatchFn, dispatchPerBlockFn, error), L"serial RunSingle D1 shaders must compile and run on WARP");
			// 1b. Parallel RunSingle without GLOBAL_TWO (serialReference == false, second == nullptr).
			Assert::IsTrue(RunSingle(gpu, false, l1A, l1B, l2A, l2B, outPair[0], nullptr, sad2, sad1, pick,
				dispatchFn, dispatchPerBlockFn, error), L"parallel RunSingle (no GLOBAL_TWO) D1 shaders must compile and run on WARP");
			// 2. Parallel RunSingle with GLOBAL_TWO (serialReference == false, second != nullptr).
			Assert::IsTrue(RunSingle(gpu, false, l1A, l1B, l2A, l2B, outPair[0], secPair[0], sad2, sad1, pick,
				dispatchFn, dispatchPerBlockFn, error), L"parallel RunSingle (GLOBAL_TWO) D1 shaders must compile and run on WARP");
			// 3. Parallel RunBoth with GLOBAL_TWO (kGlobalBothHeader, kGlobalBothL2Header, kGlobalBothL2Body, kGlobalBothPick2Body, kGlobalBothL1Body, kGlobalBothPick1Body).
			Assert::IsTrue(RunBoth(gpu, l1A, l1B, l2A, l2B, outPair, secPair, bothSad2, bothSad1, bothPick,
				dispatchPerBlockFn, error), L"RunBoth (GLOBAL_TWO) D1 shaders must compile and run on WARP");
			pl_gpu_finish(gpu);

			// 4. N-23: one readback on a KNOWN PAN (steps 1-3 run on uninitialised textures and read nothing back).
			//    Both levels hold an independent per-texel hash texture (values k / 256, exact in r16f); B is A moved by
			//    d2 = (2, -1) texels at 1/32 and d1 = 4 x d2 = (8, -4) texels at 1/8. D1 compares from(p) with to(p + v),
			//    so to(p + d) = from(p) everywhere: the 1/32 MAD at d2 is exactly 0 (texelFetch), and the 1/8 stage then
			//    lands on 4 x d2 + 0 half steps = d1. Expected (in 1/8 texels): A to B (+8, -4), B to A (-8, +4).
			//    z = (best + 0.05) / (second + 0.05) with best = 0: for independent uniform texels a non-matching MAD is
			//    about 1/3, so z is about 0.13; the bar z < 0.5 only needs every non-matching candidate's MAD above 0.05.
			//    A wrong level scale (e.g. vb * 2 for vb * 4 in the 1/8 stage) or a sign flip lands elsewhere.
			{
				const int d2x = 2, d2y = -1;
				auto levelValue = [](int x, int y, unsigned seed) -> float {
					const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u) ^
						(seed * 83492791u);
					return static_cast<float>((h * 2654435761u) >> 24) / 256.0f;
				};
				auto makeLevel = [&](int w, int h, int dx, int dy, unsigned seed) -> pl_tex {
					std::vector<uint16_t> halfs(static_cast<size_t>(w) * h);
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
							halfs[static_cast<size_t>(y) * w + x] = FloatToHalf(levelValue(x - dx, y - dy, seed));
					pl_tex_params p{};
					p.w = w;
					p.h = h;
					p.format = r16f;
					p.sampleable = true;
					p.storable = true;
					p.initial_data = halfs.data();
					pl_tex t = pl_tex_create(gpu, &p);
					Assert::IsNotNull(t, L"known-pan level texture");
					return t;
				};
				auto makeReadable = [&]() -> pl_tex {
					pl_tex_params p{};
					p.w = 1;
					p.h = 1;
					p.format = rgba32f;
					p.sampleable = true;
					p.storable = true;
					p.host_readable = true;
					pl_tex t = pl_tex_create(gpu, &p);
					Assert::IsNotNull(t, L"host-readable D1 output");
					return t;
				};
				auto readVector = [&](pl_tex tex) -> std::array<float, 4> {
					std::array<float, 4> v{};
					pl_tex_transfer_params dl{};
					dl.tex = tex;
					dl.ptr = v.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl), L"D1 output download");
					return v;
				};
				auto expectPan = [](const std::array<float, 4>& v, float ex, float ey, const wchar_t* what) {
					Assert::AreEqual(ex, v[0], 1e-4f, what);
					Assert::AreEqual(ey, v[1], 1e-4f, what);
					Assert::IsTrue(v[2] >= 0.0f && v[2] < 0.5f, L"known pan: z = best / second well below 1 (an unambiguous match)");
					Assert::AreEqual(1.0f, v[3], 1e-6f, what);
				};
				pl_tex panL1A = nullptr, panL1B = nullptr, panL2A = nullptr, panL2B = nullptr;
				pl_tex panOut[2] = { nullptr, nullptr };
				pl_tex panSec[2] = { nullptr, nullptr };
				TexPoolGuard panTexGuard(gpu);
				panTexGuard.Track(&panL1A); panTexGuard.Track(&panL1B);
				panTexGuard.Track(&panL2A); panTexGuard.Track(&panL2B);
				panTexGuard.Track(&panOut[0]); panTexGuard.Track(&panOut[1]);
				panTexGuard.Track(&panSec[0]); panTexGuard.Track(&panSec[1]);
				panL1A = makeLevel(48, 32, 0, 0, 41u);
				panL1B = makeLevel(48, 32, 4 * d2x, 4 * d2y, 41u);
				panL2A = makeLevel(24, 16, 0, 0, 43u);
				panL2B = makeLevel(24, 16, d2x, d2y, 43u);
				panOut[0] = makeReadable(); panOut[1] = makeReadable();
				panSec[0] = makeReadable(); panSec[1] = makeReadable();
				const float e1x = static_cast<float>(4 * d2x), e1y = static_cast<float>(4 * d2y);

				Assert::IsTrue(RunSingle(gpu, true, panL1A, panL1B, panL2A, panL2B, panOut[0], nullptr, sad2, sad1, pick,
					dispatchFn, dispatchPerBlockFn, error), L"serial RunSingle on the known pan");
				expectPan(readVector(panOut[0]), e1x, e1y, L"serial RunSingle recovers the known pan (+8, -4)");
				Assert::IsTrue(RunSingle(gpu, false, panL1A, panL1B, panL2A, panL2B, panOut[1], nullptr, sad2, sad1, pick,
					dispatchFn, dispatchPerBlockFn, error), L"parallel RunSingle (no GLOBAL_TWO) on the known pan");
				expectPan(readVector(panOut[1]), e1x, e1y, L"parallel RunSingle (no GLOBAL_TWO) recovers the known pan (+8, -4)");
				Assert::IsTrue(RunSingle(gpu, false, panL1A, panL1B, panL2A, panL2B, panOut[1], panSec[0], sad2, sad1, pick,
					dispatchFn, dispatchPerBlockFn, error), L"parallel RunSingle (GLOBAL_TWO) on the known pan");
				expectPan(readVector(panOut[1]), e1x, e1y, L"parallel RunSingle (GLOBAL_TWO) recovers the known pan (+8, -4)");
				Assert::IsTrue(RunBoth(gpu, panL1A, panL1B, panL2A, panL2B, panOut, panSec, bothSad2, bothSad1, bothPick,
					dispatchPerBlockFn, error), L"RunBoth on the known pan");
				expectPan(readVector(panOut[0]), e1x, e1y, L"RunBoth A to B recovers (+8, -4)");
				expectPan(readVector(panOut[1]), -e1x, -e1y, L"RunBoth B to A recovers (-8, +4)");
			}

			// 5. Negative control: syntactically invalid GLSL body is rejected by libplacebo compute compiler.
			const pl_shader_desc badDesc[1] = { Storage("dst", outPair[0]) };
			Assert::IsFalse(runCustom("invalid D1 negative control", "", "THIS_IS_NOT_VALID_GLSL(;;;\n",
				badDesc, 1, nullptr, 0, 1, 1, 1, 1),
				L"negative control: broken GLSL must fail WARP compute compilation");


		}

		TEST_METHOD(RunSingleAndRunBothRejectInvalidInputsVisiblyWithoutDispatching)
		{
			using namespace VpMotion::MatcherGlobalD1;

			// Distinct non-null sentinel addresses (never dereferenced in CPU-only dispatch tests).
			static const unsigned char kSentinelStorage[16] = {};
			const pl_gpu sentinelGpu = reinterpret_cast<pl_gpu>(&kSentinelStorage[0]);
			const pl_tex texFromL1 = reinterpret_cast<pl_tex>(&kSentinelStorage[1]);
			const pl_tex texToL1 = reinterpret_cast<pl_tex>(&kSentinelStorage[2]);
			const pl_tex texFromL2 = reinterpret_cast<pl_tex>(&kSentinelStorage[3]);
			const pl_tex texToL2 = reinterpret_cast<pl_tex>(&kSentinelStorage[4]);
			const pl_tex texOut0 = reinterpret_cast<pl_tex>(&kSentinelStorage[5]);
			const pl_tex texOut1 = reinterpret_cast<pl_tex>(&kSentinelStorage[6]);
			const pl_tex texSecond0 = reinterpret_cast<pl_tex>(&kSentinelStorage[7]);
			const pl_tex texSecond1 = reinterpret_cast<pl_tex>(&kSentinelStorage[8]);
			const pl_tex texSad2 = reinterpret_cast<pl_tex>(&kSentinelStorage[9]);
			const pl_tex texSad1 = reinterpret_cast<pl_tex>(&kSentinelStorage[10]);
			const pl_tex texPick = reinterpret_cast<pl_tex>(&kSentinelStorage[11]);

			struct DispatchRecord
			{
				std::string description;
				const char* header = nullptr;
				const char* body = nullptr;
				int numDescriptors = 0;
				std::vector<std::string> descNames;
				std::vector<pl_tex> descObjects;
				std::vector<enum pl_desc_type> descTypes;
				std::vector<enum pl_tex_sample_mode> descSampleModes;
				int w = 0;
				int h = 0;
				int threadsX = 0;
				int threadsY = 0;
			};

			int dispatchCount = 0;
			std::vector<DispatchRecord> records;
			int failOnCall = 0;   // 0 = never fail, N >= 1 = return false on Nth dispatch call

			auto resetMock = [&](int failCall)
			{
				dispatchCount = 0;
				records.clear();
				failOnCall = failCall;
			};

			auto recordDescriptors = [](DispatchRecord& rec, const pl_shader_desc* descriptors, int numDescriptors)
			{
				rec.numDescriptors = numDescriptors;
				for (int i = 0; i < numDescriptors; ++i)
				{
					rec.descNames.push_back(descriptors && descriptors[i].desc.name ? descriptors[i].desc.name : "");
					rec.descObjects.push_back(descriptors ? static_cast<pl_tex>(descriptors[i].binding.object) : nullptr);
					rec.descTypes.push_back(descriptors ? descriptors[i].desc.type : PL_DESC_INVALID);
					rec.descSampleModes.push_back(descriptors ? descriptors[i].binding.sample_mode : PL_TEX_SAMPLE_NEAREST);
				}
			};

			const DispatchFn countingDispatch = [&](const char* description, const char* header, const char* body,
				const pl_shader_desc* descriptors, int numDescriptors,
				const pl_shader_var*, int, int w, int h, int group) -> bool
			{
				++dispatchCount;
				DispatchRecord rec;
				rec.description = description ? description : "";
				rec.header = header;
				rec.body = body;
				rec.w = w;
				rec.h = h;
				rec.threadsX = group;
				rec.threadsY = group;
				recordDescriptors(rec, descriptors, numDescriptors);
				records.push_back(rec);
				return failOnCall == 0 || dispatchCount != failOnCall;
			};

			const DispatchPerBlockFn countingPerBlock = [&](const char* description, const char* header, const char* body,
				const pl_shader_desc* descriptors, int numDescriptors,
				const pl_shader_var*, int, int w, int h, int threadsX, int threadsY) -> bool
			{
				++dispatchCount;
				DispatchRecord rec;
				rec.description = description ? description : "";
				rec.header = header;
				rec.body = body;
				rec.w = w;
				rec.h = h;
				rec.threadsX = threadsX;
				rec.threadsY = threadsY;
				recordDescriptors(rec, descriptors, numDescriptors);
				records.push_back(rec);
				return failOnCall == 0 || dispatchCount != failOnCall;
			};

			// ScratchTextures default-initializes all caller-owned scratch pointers to nullptr.
			const ScratchTextures defaultScratch{};
			Assert::IsNull(defaultScratch.sad2, L"ScratchTextures::sad2 default nullptr");
			Assert::IsNull(defaultScratch.sad1, L"ScratchTextures::sad1 default nullptr");
			Assert::IsNull(defaultScratch.pick, L"ScratchTextures::pick default nullptr");

			auto expectSingleReject = [&](const wchar_t* label, pl_gpu gpu, bool serialReference,
				pl_tex fromL1, pl_tex toL1, pl_tex fromL2, pl_tex toL2, pl_tex out,
				pl_tex sad2Init, pl_tex sad1Init, pl_tex pickInit,
				const DispatchFn& disp, const DispatchPerBlockFn& dispBlock)
			{
				resetMock(0);
				pl_tex sad2 = sad2Init, sad1 = sad1Init, pick = pickInit;
				std::string error;
				const bool ok = RunSingle(gpu, serialReference, fromL1, toL1, fromL2, toL2, out, nullptr,
					sad2, sad1, pick, disp, dispBlock, error);
				Assert::IsFalse(ok, label);
				Assert::IsFalse(error.empty(), label);
				Assert::AreEqual(0, dispatchCount, label);
			};

			auto expectBothReject = [&](const wchar_t* label, pl_gpu gpu,
				pl_tex l1A, pl_tex l1B, pl_tex l2A, pl_tex l2B, pl_tex* outPtr,
				pl_tex sad2Init, pl_tex sad1Init, pl_tex pickInit,
				const DispatchPerBlockFn& dispBlock)
			{
				resetMock(0);
				pl_tex sad2 = sad2Init, sad1 = sad1Init, pick = pickInit;
				std::string error;
				const bool ok = RunBoth(gpu, l1A, l1B, l2A, l2B, outPtr, nullptr,
					sad2, sad1, pick, dispBlock, error);
				Assert::IsFalse(ok, label);
				Assert::IsFalse(error.empty(), label);
				Assert::AreEqual(0, dispatchCount, label);
			};

			// ---- RunSingle negative controls (serial + parallel) ----
			expectSingleReject(L"RunSingle serial: missing dispatch callback",
				sentinelGpu, true, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, DispatchFn{}, countingPerBlock);
			expectSingleReject(L"RunSingle serial: null fromL1",
				sentinelGpu, true, nullptr, texToL1, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle serial: null toL1",
				sentinelGpu, true, texFromL1, nullptr, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle serial: null fromL2",
				sentinelGpu, true, texFromL1, texToL1, nullptr, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle serial: null toL2",
				sentinelGpu, true, texFromL1, texToL1, texFromL2, nullptr, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle serial: null out",
				sentinelGpu, true, texFromL1, texToL1, texFromL2, texToL2, nullptr,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);

			expectSingleReject(L"RunSingle parallel: missing dispatchPerBlock callback",
				sentinelGpu, false, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, DispatchPerBlockFn{});
			expectSingleReject(L"RunSingle parallel: null gpu with all scratch textures null",
				nullptr, false, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				nullptr, nullptr, nullptr, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null gpu with null sad2 scratch",
				nullptr, false, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				nullptr, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null gpu with null sad1 scratch",
				nullptr, false, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				texSad2, nullptr, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null gpu with null pick scratch",
				nullptr, false, texFromL1, texToL1, texFromL2, texToL2, texOut0,
				texSad2, texSad1, nullptr, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null fromL1",
				sentinelGpu, false, nullptr, texToL1, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null toL1",
				sentinelGpu, false, texFromL1, nullptr, texFromL2, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null fromL2",
				sentinelGpu, false, texFromL1, texToL1, nullptr, texToL2, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null toL2",
				sentinelGpu, false, texFromL1, texToL1, texFromL2, nullptr, texOut0,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);
			expectSingleReject(L"RunSingle parallel: null out",
				sentinelGpu, false, texFromL1, texToL1, texFromL2, texToL2, nullptr,
				texSad2, texSad1, texPick, countingDispatch, countingPerBlock);

			// ---- RunBoth negative controls ----
			pl_tex validOut[2] = { texOut0, texOut1 };
			pl_tex nullOut0[2] = { nullptr, texOut1 };
			pl_tex nullOut1[2] = { texOut0, nullptr };

			expectBothReject(L"RunBoth: missing dispatchPerBlock callback",
				sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, validOut,
				texSad2, texSad1, texPick, DispatchPerBlockFn{});
			expectBothReject(L"RunBoth: null out array pointer",
				sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, nullptr,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null out[0]",
				sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, nullOut0,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null out[1]",
				sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, nullOut1,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null l1A",
				sentinelGpu, nullptr, texToL1, texFromL2, texToL2, validOut,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null l1B",
				sentinelGpu, texFromL1, nullptr, texFromL2, texToL2, validOut,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null l2A",
				sentinelGpu, texFromL1, texToL1, nullptr, texToL2, validOut,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null l2B",
				sentinelGpu, texFromL1, texToL1, texFromL2, nullptr, validOut,
				texSad2, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null gpu with all scratch textures null",
				nullptr, texFromL1, texToL1, texFromL2, texToL2, validOut,
				nullptr, nullptr, nullptr, countingPerBlock);
			expectBothReject(L"RunBoth: null gpu with null bothSad2 scratch",
				nullptr, texFromL1, texToL1, texFromL2, texToL2, validOut,
				nullptr, texSad1, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null gpu with null bothSad1 scratch",
				nullptr, texFromL1, texToL1, texFromL2, texToL2, validOut,
				texSad2, nullptr, texPick, countingPerBlock);
			expectBothReject(L"RunBoth: null gpu with null bothPick scratch",
				nullptr, texFromL1, texToL1, texFromL2, texToL2, validOut,
				texSad2, texSad1, nullptr, countingPerBlock);

			// ---- RunSingle serial reference positive control + failure propagation ----
			{
				resetMock(0);
				pl_tex sad2 = nullptr, sad1 = nullptr, pick = nullptr;
				std::string error;
				const bool ok = RunSingle(sentinelGpu, true, texFromL1, texToL1, texFromL2, texToL2, texOut0, nullptr,
					sad2, sad1, pick, countingDispatch, DispatchPerBlockFn{}, error);
				Assert::IsTrue(ok, L"RunSingle serial reference succeeds with valid sentinels and mock DispatchFn");
				Assert::AreEqual(1, dispatchCount, L"serial reference dispatches exactly once");
				Assert::AreEqual(static_cast<size_t>(1u), records.size());
				const DispatchRecord& rec = records[0];
				Assert::AreEqual(std::string("VideoProcessor de-judder: global motion (D1, serial reference)"),
					rec.description, L"serial reference pass label");
				Assert::IsTrue(rec.header == kGlobalHeader, L"serial reference dispatches exact kGlobalHeader pointer");
				Assert::IsTrue(rec.body == kGlobalBody, L"serial reference dispatches exact kGlobalBody pointer");
				Assert::AreEqual(5, rec.numDescriptors, L"serial reference binds 5 descriptors");
				Assert::AreEqual(std::string("from_l1"), rec.descNames[0]);
				Assert::AreEqual(std::string("to_l1"), rec.descNames[1]);
				Assert::AreEqual(std::string("from_l2"), rec.descNames[2]);
				Assert::AreEqual(std::string("to_l2"), rec.descNames[3]);
				Assert::AreEqual(std::string("dst"), rec.descNames[4]);
				Assert::IsTrue(rec.descObjects[0] == texFromL1, L"descriptor 0 object == fromL1");
				Assert::IsTrue(rec.descObjects[1] == texToL1, L"descriptor 1 object == toL1");
				Assert::IsTrue(rec.descObjects[2] == texFromL2, L"descriptor 2 object == fromL2");
				Assert::IsTrue(rec.descObjects[3] == texToL2, L"descriptor 3 object == toL2");
				Assert::IsTrue(rec.descObjects[4] == texOut0, L"descriptor 4 object == out");
				Assert::IsTrue(rec.descTypes[0] == PL_DESC_SAMPLED_TEX && rec.descSampleModes[0] == PL_TEX_SAMPLE_NEAREST);
				Assert::IsTrue(rec.descTypes[1] == PL_DESC_SAMPLED_TEX && rec.descSampleModes[1] == PL_TEX_SAMPLE_LINEAR);
				Assert::IsTrue(rec.descTypes[2] == PL_DESC_SAMPLED_TEX && rec.descSampleModes[2] == PL_TEX_SAMPLE_NEAREST);
				Assert::IsTrue(rec.descTypes[3] == PL_DESC_SAMPLED_TEX && rec.descSampleModes[3] == PL_TEX_SAMPLE_NEAREST);
				Assert::IsTrue(rec.descTypes[4] == PL_DESC_STORAGE_IMG);
				Assert::AreEqual(kWorkgroupSide, rec.w);
				Assert::AreEqual(kWorkgroupSide, rec.h);
				Assert::AreEqual(kWorkgroupSide, rec.threadsX);

				// Failure propagation when DispatchFn returns false.
				resetMock(1);
				error.clear();
				const bool failOk = RunSingle(sentinelGpu, true, texFromL1, texToL1, texFromL2, texToL2, texOut0, nullptr,
					sad2, sad1, pick, countingDispatch, DispatchPerBlockFn{}, error);
				Assert::IsFalse(failOk, L"RunSingle serial reference must propagate false from DispatchFn");
				Assert::AreEqual(1, dispatchCount, L"failed DispatchFn was invoked exactly once");
			}

			// ---- RunSingle parallel & RunBoth positive dispatch wiring + mid-chain failure propagation ----
			{
				resetMock(0);
				pl_tex sad2 = texSad2, sad1 = texSad1, pick = texPick;
				std::string error;
				const bool okSingle = RunSingle(sentinelGpu, false, texFromL1, texToL1, texFromL2, texToL2, texOut0, texSecond0,
					sad2, sad1, pick, DispatchFn{}, countingPerBlock, error);
				Assert::IsTrue(okSingle, L"RunSingle parallel succeeds with pre-populated scratch sentinels");
				Assert::AreEqual(4, dispatchCount, L"RunSingle parallel dispatches all 4 D1 stages");
				Assert::IsTrue(records[0].body == kGlobalL2Body && records[0].w == kL2Candidates && records[0].h == kL2Candidates);
				Assert::IsTrue(records[1].body == kGlobalPick2Body && records[1].w == 1 && records[1].h == 1);
				Assert::IsTrue(records[2].body == kGlobalL1Body && records[2].w == kL1Candidates && records[2].h == kL1Candidates);
				Assert::IsTrue(records[3].body == kGlobalPick1Body && records[3].numDescriptors == 4);
				Assert::IsTrue(std::string(records[3].header).find("#define GLOBAL_TWO 1") != std::string::npos,
					L"RunSingle parallel enables GLOBAL_TWO when second != nullptr");

				resetMock(2);
				const bool failSingleMid = RunSingle(sentinelGpu, false, texFromL1, texToL1, texFromL2, texToL2, texOut0, nullptr,
					sad2, sad1, pick, DispatchFn{}, countingPerBlock, error);
				Assert::IsFalse(failSingleMid, L"RunSingle parallel propagates stage-2 dispatch failure");
				Assert::AreEqual(2, dispatchCount, L"RunSingle parallel stops dispatching after stage-2 failure");

				resetMock(0);
				pl_tex secondBoth[2] = { texSecond0, texSecond1 };
				const bool okBoth = RunBoth(sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, validOut, secondBoth,
					sad2, sad1, pick, countingPerBlock, error);
				Assert::IsTrue(okBoth, L"RunBoth succeeds with pre-populated scratch sentinels");
				Assert::AreEqual(4, dispatchCount, L"RunBoth dispatches all 4 bidirectional D1 stages");
				Assert::IsTrue(records[0].body == kGlobalBothL2Body && records[0].w == 2 * kL2Candidates && records[0].h == kL2Candidates);
				Assert::IsTrue(records[1].body == kGlobalBothPick2Body && records[1].w == 2 && records[1].h == 1);
				Assert::IsTrue(records[2].body == kGlobalBothL1Body && records[2].w == 2 * kL1Candidates && records[2].h == kL1Candidates);
				Assert::IsTrue(records[3].body == kGlobalBothPick1Body && records[3].numDescriptors == 6);
				Assert::IsTrue(std::string(records[3].header).find("#define GLOBAL_TWO 1") != std::string::npos,
					L"RunBoth enables GLOBAL_TWO when second[0] and second[1] are non-null");

				resetMock(2);
				const bool failBothMid = RunBoth(sentinelGpu, texFromL1, texToL1, texFromL2, texToL2, validOut, nullptr,
					sad2, sad1, pick, countingPerBlock, error);
				Assert::IsFalse(failBothMid, L"RunBoth propagates stage-2 dispatch failure");
				Assert::AreEqual(2, dispatchCount, L"RunBoth stops dispatching after stage-2 failure");
			}
		}
	};
}
