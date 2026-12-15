// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Direct photometric refinement of the camera model (doc 103 s3 R3), CPU reference: synthetic pans with sub-pixel
// truth (1.25 engine px, alternating phase) at 1080- and 4K-equivalent engine scale, a fade pan, a mover-masked pan,
// similarity / affine models, the fall-back paths, determinism and a cost line.
#include "pch.h"
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefine.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include "PhotometricRefineScenes.h"
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include "CppUnitTest.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace CameraModel;

		using namespace R3Scenes;

		struct PanStats { double meanX = 0, meanY = 0, maxAbs = 0, maxLastStep = 0; int refined = 0, pairs = 0, maxIter = 0; };

		// A pan of `pairs` pairs: frame k is the texture shifted by k * t; pair k = (frame k, frame k + 1); the model starts
		// at t + err. Errors are measured in source px.
		PanStats RunPan(int frameW, int frameH, double s, double tx, double ty, double errX, double errY, int pairs, double gain, double offset,
			uint64_t seed, const RefineOptions& opt)
		{
			const int w = (frameW + static_cast<int>(s) - 1) / static_cast<int>(s), h = (frameH + static_cast<int>(s) - 1) / static_cast<int>(s);
			const std::vector<Wave> waves = MakeWaves(seed, s, 90.0);
			PhotometricRefiner refiner(opt);
			PanStats st;
			const Rect pic = Pic(frameW, frameH);
			for (int k = 0; k < pairs; ++k)
			{
				std::vector<Layer> la(1, Shifted(waves, k * tx, k * ty));
				std::vector<Layer> lb(1, Shifted(waves, (k + 1) * tx, (k + 1) * ty));
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, la, 1.0, 0.0, seed * 31 + 2 * k, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, lb, gain, offset, seed * 31 + 2 * k + 1, 1.0));
				const RefineResult r = refiner.Refine(Translation(tx + errX, ty + errY), View8(A, B, w, h, s), pic, InlierMask());
				const double ex = r.model.h[2] - tx, ey = r.model.h[5] - ty;
				st.meanX += ex;
				st.meanY += ey;
				st.maxAbs = std::max(st.maxAbs, std::max(std::fabs(ex), std::fabs(ey)));
				st.maxIter = std::max(st.maxIter, r.iterations);
				st.maxLastStep = std::max(st.maxLastStep, r.lastStepPx);
				if (r.status == RefineStatus::Refined)
					++st.refined;
				++st.pairs;
			}
			st.meanX /= pairs;
			st.meanY /= pairs;
			return st;
		}

		void Log(const char* text)
		{
			Logger::WriteMessage(text);
		}

		// Convergence (audit SHOULD 3): never more than maxIterations steps, and the last step moves no corner by more than
		// `limit` source px (the bias target), so the iteration cap does not cut off a solution still moving at that scale.
		void CheckConvergence(const char* name, int maxIter, double maxLastStep, double limit)
		{
			char msg[200];
			std::snprintf(msg, sizeof(msg), "%s convergence: max iterations %d (cap %d), max last step %.5f source px (limit %.3f)\n", name, maxIter,
				RefineOptions().maxIterations, maxLastStep, limit);
			Log(msg);
			Assert::IsTrue(maxIter >= 1 && maxIter <= RefineOptions().maxIterations, L"iterations outside 1..maxIterations");
			Assert::IsTrue(maxLastStep <= limit, L"last Gauss-Newton step above the bias target");
		}

	}

	TEST_CLASS(PhotometricRefineTests)
	{
	public:
		TEST_METHOD(Pan1080HalfAlternatingPhaseBias)
		{
			// 1080 frame, half-size engine (s = 2): 2.5 source px = 1.25 engine px per frame, alternating phase; start 0.4 engine px off.
			const PanStats st = RunPan(1920, 1080, 2.0, 2.5, 0.0, 0.8, -0.5, 8, 1.0, 0.0, 11, RefineOptions());
			char msg[256];
			std::snprintf(msg, sizeof(msg), "1080 pan: refined %d/%d, bias x %.4f y %.4f, max |err| %.4f source px\n", st.refined, st.pairs, st.meanX, st.meanY, st.maxAbs);
			Log(msg);
			Assert::AreEqual(st.pairs, st.refined);
			Assert::IsTrue(std::fabs(st.meanX) <= 0.02 && std::fabs(st.meanY) <= 0.02, L"1080 bias above 0.02 source px");
			Assert::IsTrue(st.maxAbs <= 0.05, L"1080 per-pair error above 0.05 source px");
			CheckConvergence("1080 pan", st.maxIter, st.maxLastStep, 0.02);
		}

		TEST_METHOD(Pan4KQuarterAlternatingPhaseBias)
		{
			// 4K frame, quarter-size engine (s = 4): 5 source px = 1.25 engine px per frame; start 1.7 source px (0.42 engine px) off.
			const PanStats st = RunPan(3840, 2160, 4.0, 5.0, 0.0, 1.7, 0.6, 8, 1.0, 0.0, 12, RefineOptions());
			char msg[256];
			std::snprintf(msg, sizeof(msg), "4K pan: refined %d/%d, bias x %.4f y %.4f, max |err| %.4f source px\n", st.refined, st.pairs, st.meanX, st.meanY, st.maxAbs);
			Log(msg);
			Assert::AreEqual(st.pairs, st.refined);
			Assert::IsTrue(std::fabs(st.meanX) <= 0.04 && std::fabs(st.meanY) <= 0.04, L"4K bias above 0.04 source px");
			Assert::IsTrue(st.maxAbs <= 0.1, L"4K per-pair error above 0.1 source px");
			CheckConvergence("4K pan", st.maxIter, st.maxLastStep, 0.04);
		}

		TEST_METHOD(DiagonalPanBothAxes)
		{
			// 1.25 engine px in x and 0.75 in y (different phase sequences per axis).
			const PanStats st = RunPan(1920, 1080, 2.0, 2.5, 1.5, -0.7, 0.6, 6, 1.0, 0.0, 13, RefineOptions());
			char msg[256];
			std::snprintf(msg, sizeof(msg), "diagonal pan: refined %d/%d, bias x %.4f y %.4f, max |err| %.4f\n", st.refined, st.pairs, st.meanX, st.meanY, st.maxAbs);
			Log(msg);
			Assert::AreEqual(st.pairs, st.refined);
			Assert::IsTrue(std::fabs(st.meanX) <= 0.02 && std::fabs(st.meanY) <= 0.02);
			CheckConvergence("diagonal pan", st.maxIter, st.maxLastStep, 0.02);
		}

		TEST_METHOD(FadePanGainOffset)
		{
			// Frame N = 0.8 x frame N-1 + 10 codes, panning 1.25 engine px.
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(21, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 1, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 0.8, 10.0, 2, 1.0));
			const RefineResult r = PhotometricRefine(Translation(tx + 0.8, -0.4), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			char msg[256];
			std::snprintf(msg, sizeof(msg), "fade: %s, err x %.4f y %.4f, gain %.4f offset %.3f, cost %.3f -> %.3f\n", RefineStatusText(r.status),
				r.model.h[2] - tx, r.model.h[5], r.gain, r.offset, r.residualBefore, r.residualAfter);
			Log(msg);
			Assert::IsTrue(r.status == RefineStatus::Refined);
			Assert::IsTrue(std::fabs(r.model.h[2] - tx) <= 0.02 && std::fabs(r.model.h[5]) <= 0.02);
			Assert::IsTrue(std::fabs(r.gain - 0.8) < 0.01);
			Assert::IsTrue(std::fabs(r.offset - 10.0) < 1.5);
			Assert::IsTrue(r.residualAfter < r.residualBefore);
		}

		TEST_METHOD(MoverMaskedByInlierLabels)
		{
			// A separately textured mover (about 15% of the picture) moves (+14, -9) source px while the camera pans 2.5.
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> bg = MakeWaves(31, s, 90.0);
			const std::vector<Wave> fg = MakeWaves(32, s, 100.0);
			const double l = 700, t = 300, rw = 640, rh = 380, mx = 14, my = -9;
			std::vector<Layer> la(1, Shifted(bg, 0, 0)), lb(1, Shifted(bg, tx, 0));
			Layer ma = Shifted(fg, 0, 0);
			ma.clip = true; ma.l = l; ma.t = t; ma.r = l + rw; ma.b = t + rh;
			Layer mb = Shifted(fg, mx, my);
			mb.clip = true; mb.l = l + mx; mb.t = t + my; mb.r = l + rw + mx; mb.b = t + rh + my;
			la.push_back(ma);
			lb.push_back(mb);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, la, 1.0, 0.0, 3, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, lb, 1.0, 0.0, 4, 1.0));

			BlockData blocks;
			blocks.blockSize = 32;
			blocks.gridW = (frameW + 31) / 32;
			blocks.gridH = (frameH + 31) / 32;
			blocks.label.assign(static_cast<size_t>(blocks.gridW) * blocks.gridH, static_cast<uint8_t>(Label::Camera));
			blocks.excluded.assign(blocks.label.size(), 0);
			const double ul = std::min(l, l + mx) - 4, ut = std::min(t, t + my) - 4, ur = std::max(l + rw, l + rw + mx) + 4, ub = std::max(t + rh, t + rh + my) + 4;
			for (int by = 0; by < blocks.gridH; ++by)
				for (int bx = 0; bx < blocks.gridW; ++bx)
				{
					const double x0 = bx * 32.0, y0 = by * 32.0;
					if (x0 + 32 > ul && x0 < ur && y0 + 32 > ut && y0 < ub)
						blocks.label[static_cast<size_t>(by) * blocks.gridW + bx] = static_cast<uint8_t>(Label::Object);
				}
			const RefineResult masked = PhotometricRefine(Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), MaskOf(blocks));
			const RefineResult unmasked = PhotometricRefine(Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			char msg[320];
			std::snprintf(msg, sizeof(msg), "mover: masked %s err x %.4f y %.4f (mask %d, %u px); unmasked %s err x %.4f y %.4f\n",
				RefineStatusText(masked.status), masked.model.h[2] - tx, masked.model.h[5], masked.maskUsed ? 1 : 0, masked.pixels,
				RefineStatusText(unmasked.status), unmasked.model.h[2] - tx, unmasked.model.h[5]);
			Log(msg);
			Assert::IsTrue(masked.maskUsed);
			Assert::IsFalse(unmasked.maskUsed);
			Assert::IsTrue(masked.status == RefineStatus::Refined);
			Assert::IsTrue(std::fabs(masked.model.h[2] - tx) <= 0.02 && std::fabs(masked.model.h[5]) <= 0.02);
			// The labels matter (audit SHOULD 6): without the mask the mover pulls the fit further from the camera truth.
			const double errMasked = std::max(std::fabs(masked.model.h[2] - tx), std::fabs(masked.model.h[5]));
			const double errUnmasked = std::max(std::fabs(unmasked.model.h[2] - tx), std::fabs(unmasked.model.h[5]));
			Assert::IsTrue(errUnmasked > errMasked, L"unmasked error not above masked error");
		}

		TEST_METHOD(SimilarityAndAffineKeepType)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0;
			const Rect pic = Pic(frameW, frameH);
			const double diag = std::sqrt(1920.0 * 1920.0 + 1080.0 * 1080.0);
			// Truth: zoom 1.002, rotation 0.001 rad, translation (2.5, -1.0), picture-centred.
			Params truth;
			truth.type = ModelType::Similarity;
			const double zc = 1.002 * std::cos(0.001), zs = 1.002 * std::sin(0.001);
			truth.h[0] = zc; truth.h[1] = -zs; truth.h[2] = 2.5;
			truth.h[3] = zs; truth.h[4] = zc; truth.h[5] = -1.0;
			bool ok = false;
			const Params inv = Invert(truth, &ok);
			Assert::IsTrue(ok);
			const std::vector<Wave> waves = MakeWaves(41, s, 90.0);
			// Frame N shows tex(Winv(y)) in centred coordinates: X = Mi (Y - C) + ci + C.
			const double C[2] = { pic.CentreX(), pic.CentreY() };
			Layer lb;
			lb.waves = &waves;
			lb.m[0] = inv.h[0]; lb.m[1] = inv.h[1]; lb.m[2] = inv.h[3]; lb.m[3] = inv.h[4];
			lb.c[0] = inv.h[2] + C[0] - (inv.h[0] * C[0] + inv.h[1] * C[1]);
			lb.c[1] = inv.h[5] + C[1] - (inv.h[3] * C[0] + inv.h[4] * C[1]);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 5, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, lb), 1.0, 0.0, 6, 1.0));

			Params start = truth;
			start.h[2] += 0.7;
			start.h[5] -= 0.4;
			start.h[0] -= 0.0002;   // 0.2 px at the corners
			start.h[4] -= 0.0002;
			const double before = MaxCornerDifference(start, truth, pic) * diag;
			const RefineResult rs = PhotometricRefine(start, View8(A, B, w, h, s), pic, InlierMask());
			const double afterSim = MaxCornerDifference(rs.model, truth, pic) * diag;

			Params startAff = start;
			startAff.type = ModelType::Affine;
			const RefineResult ra = PhotometricRefine(startAff, View8(A, B, w, h, s), pic, InlierMask());
			const double afterAff = MaxCornerDifference(ra.model, truth, pic) * diag;
			char msg[256];
			std::snprintf(msg, sizeof(msg), "similarity: %s corner err %.4f -> %.4f; affine: %s -> %.4f source px\n", RefineStatusText(rs.status), before, afterSim,
				RefineStatusText(ra.status), afterAff);
			Log(msg);
			Assert::IsTrue(rs.status == RefineStatus::Refined && ra.status == RefineStatus::Refined);
			Assert::IsTrue(rs.model.type == ModelType::Similarity);
			Assert::IsTrue(ra.model.type == ModelType::Affine);
			Assert::IsTrue(afterSim <= 0.05 && afterAff <= 0.05, L"corner error above 0.05 source px");
		}

		TEST_METHOD(FallBackFlatFrameReturnsInputModel)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0;
			const std::vector<Wave> waves = MakeWaves(51, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 7, 1.0));
			const std::vector<uint8_t> flat(static_cast<size_t>(w) * h, 128);
			const Params start = Translation(2.9, -0.3);

			const RefineResult r1 = PhotometricRefine(start, View8(A, flat, w, h, s), Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(r1.status != RefineStatus::Refined);
			Assert::IsTrue(RefineFellBack(r1.status));
			Assert::IsTrue(std::memcmp(r1.model.h, start.h, sizeof(start.h)) == 0);
			Assert::IsTrue(r1.model.type == start.type);
			Assert::AreEqual(1.0, r1.gain);
			Assert::AreEqual(0.0, r1.offset);

			RefineOptions o;
			o.fadeTerms = false;
			o.translationOnly = true;
			o.maxCorrectionLumaPx = 1000.0;
			const RefineResult r2 = PhotometricRefine(start, View8(A, flat, w, h, s), Pic(frameW, frameH), InlierMask(), o);
			char msg[200];
			std::snprintf(msg, sizeof(msg), "flat: %s / %s (cost %.4f -> %.4f)\n", RefineStatusText(r1.status), RefineStatusText(r2.status), r2.residualBefore, r2.residualAfter);
			Log(msg);
			Assert::IsTrue(r2.status == RefineStatus::FellBackNoImprovement);
			Assert::IsTrue(std::memcmp(r2.model.h, start.h, sizeof(start.h)) == 0);
		}

		TEST_METHOD(FallBackTooFarAndCounters)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(61, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 8, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 9, 1.0));
			const Params start = Translation(tx + 0.8, 0.0);   // 0.4 engine px off

			RefineOptions tight;
			tight.maxCorrectionLumaPx = 0.05;
			PhotometricRefiner refTight(tight);
			const RefineResult tooFar = refTight.Refine(start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(tooFar.status == RefineStatus::FellBackTooFar);
			Assert::IsTrue(std::memcmp(tooFar.model.h, start.h, sizeof(start.h)) == 0);
			Assert::IsTrue(tooFar.correctionPx > 0.05 * s);

			PhotometricRefiner ref;
			const RefineResult good = ref.Refine(start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(good.status == RefineStatus::Refined);
			LumaPairView none;
			const RefineResult noLuma = ref.Refine(start, none, Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(noLuma.status == RefineStatus::SkippedNoLuma);
			Assert::IsTrue(std::memcmp(noLuma.model.h, start.h, sizeof(start.h)) == 0);
			LumaPairView mismatched = View8(A, B, w, h, s);
			mismatched.to.width = w - 1;
			Assert::IsTrue(ref.Refine(start, mismatched, Pic(frameW, frameH), InlierMask()).status == RefineStatus::SkippedNoLuma);
			Params none2;
			Assert::IsTrue(ref.Refine(none2, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask()).status == RefineStatus::SkippedModel);
			const std::vector<uint8_t> flat(static_cast<size_t>(w) * h, 128);
			const RefineResult fb = ref.Refine(start, View8(A, flat, w, h, s), Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(RefineFellBack(fb.status));
			// Picture larger than the planes cover: no luma for it.
			Assert::IsTrue(ref.Refine(start, View8(A, B, w, h, s), Pic(3840, 2160), InlierMask()).status == RefineStatus::SkippedNoLuma);

			const RefineCounters& c = ref.Counters();
			Assert::AreEqual(static_cast<uint64_t>(1), c.refined);
			Assert::AreEqual(static_cast<uint64_t>(1), c.fellBack);
			Assert::AreEqual(static_cast<uint64_t>(3), c.skippedNoLuma);
			Assert::AreEqual(static_cast<uint64_t>(1), c.skippedOther);
			Assert::AreEqual(static_cast<uint64_t>(1), refTight.Counters().fellBack);
		}

		TEST_METHOD(DeterministicByteEqual)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(71, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 10, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0.5)), 0.9, 5.0, 11, 1.0));
			Params start;
			start.type = ModelType::Similarity;
			start.h[2] = tx + 0.6;
			start.h[5] = 0.1;
			PhotometricRefiner reused;
			const RefineResult r1 = reused.Refine(start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			const RefineResult r2 = reused.Refine(start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			const RefineResult r3 = PhotometricRefine(start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask());
			Assert::IsTrue(r1.status == RefineStatus::Refined);
			const RefineResult* rs[2] = { &r2, &r3 };
			for (int k = 0; k < 2; ++k)
			{
				Assert::IsTrue(std::memcmp(r1.model.h, rs[k]->model.h, sizeof(r1.model.h)) == 0);
				Assert::IsTrue(std::memcmp(&r1.gain, &rs[k]->gain, sizeof(double)) == 0);
				Assert::IsTrue(std::memcmp(&r1.offset, &rs[k]->offset, sizeof(double)) == 0);
				Assert::IsTrue(std::memcmp(&r1.residualBefore, &rs[k]->residualBefore, sizeof(double)) == 0);
				Assert::IsTrue(std::memcmp(&r1.residualAfter, &rs[k]->residualAfter, sizeof(double)) == 0);
				Assert::AreEqual(r1.iterations, rs[k]->iterations);
				Assert::AreEqual(r1.pixels, rs[k]->pixels);
			}
		}

		TEST_METHOD(CandidateGradientIntegerFirstAtExactThreshold)
		{
			// R16 code scale 255/65535: an integer code-difference sum that is a multiple of 257 is EXACTLY a whole number of
			// 8-bit-equivalent codes (257 x 255 = 65535), i.e. exactly on the candidate threshold (minGradientCodes) or a
			// quarter-code bin edge. The magnitude must depend on the integer sum only, never on the code levels or the
			// evaluation order, so the CPU reference and the GPU (CSCand) classify these pixels identically.
			const double k = 255.0 / 65535.0;
			const RefineOptions o;
			int reorderedDiffers = 0, checked = 0;
			for (uint32_t m = 1; m <= 16; ++m)
			{
				const uint32_t sum = 257u * m;
				const double ref = CandidateGradientCodes(0u, sum, 0u, 0u, k);
				Assert::IsTrue(ref == static_cast<double>(sum) * k, L"not one multiply of the integer sum");
				const bool refCand = ref >= o.minGradientCodes;
				const int refBin = static_cast<int>((std::min)(4095.0, ref * 4.0));
				for (uint32_t base = 0; base + sum + 1 < 65536u; base += 997u)
					for (uint32_t split = 0; split <= sum; split += 37u)
					{
						const uint32_t gx = split, gy = sum - split;
						const uint32_t l = base, r = base + gx, t = 65535u - base - gy, d = 65535u - base;
						const uint32_t vs[4][4] = { { l, r, t, d }, { r, l, t, d }, { l, r, d, t }, { r, l, d, t } };
						for (int q = 0; q < 4; ++q)
						{
							const double mag = CandidateGradientCodes(vs[q][0], vs[q][1], vs[q][2], vs[q][3], k);
							Assert::IsTrue(mag == ref, L"magnitude depends on the code levels / order, not only the integer sum");
							Assert::IsTrue((mag >= o.minGradientCodes) == refCand, L"threshold classification differs");
							Assert::AreEqual(refBin, static_cast<int>((std::min)(4095.0, mag * 4.0)), L"bin differs");
							// The former per-code evaluation (|r*k - l*k| + |d*k - t*k|) for the record: it can land either side.
							const double old = std::fabs(static_cast<double>(vs[q][1]) * k - static_cast<double>(vs[q][0]) * k)
								+ std::fabs(static_cast<double>(vs[q][3]) * k - static_cast<double>(vs[q][2]) * k);
							if (old != ref)
								++reorderedDiffers;
							++checked;
						}
					}
			}
			char text[200];
			std::snprintf(text, sizeof(text), "candidate gradient at exact multiples of 257 (k = 255/65535): %d cases, former per-code evaluation differed in %d\n",
				checked, reorderedDiffers);
			Logger::WriteMessage(text);
		}

		TEST_METHOD(CandidateGradientIntegerFirstAtExactThreshold10Bit)
		{
			// The 10-bit R16 case (full-resolution codes, code scale 255/1023 = 85/341): an integer sum that is a multiple of
			// 341 is EXACTLY 85 x m codes. The magnitude must depend on the integer sum only (same rule as the 16-bit case).
			const double k = 255.0 / 1023.0;
			const RefineOptions o;
			int reorderedDiffers = 0, checked = 0;
			for (uint32_t m = 1; m <= 3; ++m)
			{
				const uint32_t sum = 341u * m;
				const double ref = CandidateGradientCodes(0u, sum, 0u, 0u, k);
				Assert::IsTrue(ref == static_cast<double>(sum) * k, L"not one multiply of the integer sum");
				const bool refCand = ref >= o.minGradientCodes;
				const int refBin = static_cast<int>((std::min)(4095.0, ref * 4.0));
				for (uint32_t split = 0; split <= sum; ++split)
				{
					const uint32_t gx = split, gy = sum - split;
					if (gx > 1023u || gy > 1023u)
						continue;
					for (uint32_t base = 0; base + (std::max)(gx, gy) <= 1023u; base += 31u)
					{
						const uint32_t l = base, r = base + gx, t = 1023u - base - gy, d = 1023u - base;
						const uint32_t vs[4][4] = { { l, r, t, d }, { r, l, t, d }, { l, r, d, t }, { r, l, d, t } };
						for (int q = 0; q < 4; ++q)
						{
							const double mag = CandidateGradientCodes(vs[q][0], vs[q][1], vs[q][2], vs[q][3], k);
							Assert::IsTrue(mag == ref, L"magnitude depends on the code levels / order, not only the integer sum");
							Assert::IsTrue((mag >= o.minGradientCodes) == refCand, L"threshold classification differs");
							Assert::AreEqual(refBin, static_cast<int>((std::min)(4095.0, mag * 4.0)), L"bin differs");
							const double old = std::fabs(static_cast<double>(vs[q][1]) * k - static_cast<double>(vs[q][0]) * k)
								+ std::fabs(static_cast<double>(vs[q][3]) * k - static_cast<double>(vs[q][2]) * k);
							if (old != ref)
								++reorderedDiffers;
							++checked;
						}
					}
				}
			}
			char text[200];
			std::snprintf(text, sizeof(text), "candidate gradient at exact multiples of 341 (k = 255/1023): %d cases, former per-code evaluation differed in %d\n",
				checked, reorderedDiffers);
			Logger::WriteMessage(text);
		}

		// F-26: deterministic 1-call convergence check stays in Cpu; multi-iteration ns/unit wall-clock timing moves to Bench.
		TEST_METHOD(RefineConvergesAcrossFormats)
		{
			struct Case { const char* name; int frameW, frameH; double s; bool r16; double stepLimit; };
			const Case cases[3] = { { "1080 half 8-bit", 1920, 1080, 2.0, false, 0.02 }, { "4K quarter 8-bit", 3840, 2160, 4.0, false, 0.04 },
				{ "4K half R16", 3840, 2160, 2.0, true, 0.04 } };
			for (int ci = 0; ci < 3; ++ci)
			{
				const Case& cs = cases[ci];
				const int si = static_cast<int>(cs.s);
				const int w = (cs.frameW + si - 1) / si, h = (cs.frameH + si - 1) / si;
				const double tx = 1.25 * cs.s;
				const std::vector<Wave> waves = MakeWaves(81 + ci, cs.s, 90.0);
				const std::vector<double> Ad = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 12, 1.0);
				const std::vector<double> Bd = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 13, 1.0);
				const std::vector<uint8_t> A8 = To8(Ad), B8 = To8(Bd);
				const std::vector<uint16_t> A16 = To16(Ad), B16 = To16(Bd);
				LumaPairView v;
				if (cs.r16) { v.from.data16 = A16.data(); v.to.data16 = B16.data(); v.codeScale = 255.0 / 65535.0; }
				else { v.from.data8 = A8.data(); v.to.data8 = B8.data(); }
				v.from.width = v.to.width = w; v.from.height = v.to.height = h; v.from.stride = v.to.stride = w;
				v.sourcePxPerPixel = cs.s;
				PhotometricRefiner ref;
				const RefineResult r = ref.Refine(Translation(tx + 0.4 * cs.s, 0.0), v, Pic(cs.frameW, cs.frameH), InlierMask());
				Assert::IsTrue(r.status == RefineStatus::Refined);
				CheckConvergence(cs.name, r.iterations, r.lastStepPx, cs.stepLimit);
				// N-18: converging is not enough; the refined model must recover the true translation (tx, 0).
				// Bar, derived per case: the per-pair accuracy this file already requires of the same scene family (MakeWaves
				// texture, 1.25 engine px pan, start about 0.4 engine px off) is 0.05 source px at s = 2
				// (Pan1080HalfAlternatingPhaseBias) and 0.1 source px at s = 4 (Pan4KQuarterAlternatingPhaseBias): both are
				// 0.025 engine px. So bar = 0.025 x s source px: 0.05 (1080 half), 0.1 (4K quarter), 0.05 (4K half R16, whose
				// 16-bit codes quantise less than the 8-bit pair at the same s). A fit that converges to a model off by a
				// sampling bias (e.g. a 0.1 engine px offset in the warp's sample coordinate) is 4x over the bar.
				const double bar = 0.025 * cs.s;
				const double errX = std::fabs(r.model.h[2] - tx), errY = std::fabs(r.model.h[5]);
				char msg[200];
				std::snprintf(msg, sizeof(msg), "%s: |h[2] - tx| %.4f, |h[5]| %.4f source px (bar %.3f)\n", cs.name, errX, errY, bar);
				Log(msg);
				Assert::IsTrue(errX <= bar, L"refined x translation not within 0.025 engine px of the truth");
				Assert::IsTrue(errY <= bar, L"refined y translation not within 0.025 engine px of the truth (0)");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CostLine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CostLine)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "CostLine",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1 to run photometric refine cost benchmark"))
				return;
			// ms per call (median of 5) at 1080 half luma (960x540, s 2), 4K quarter luma (960x540, s 4) and 4K R16 half
			// luma (1920x1080, s 2). QUALITY 2 plausibility: ns per unit of work (one selection pixel, or one sampled
			// pixel-iteration counted as 16 taps), must lie in a sane CPU band.
			struct Case { const char* name; int frameW, frameH; double s; bool r16; double stepLimit; };
			const Case cases[3] = { { "1080 half 8-bit", 1920, 1080, 2.0, false, 0.02 }, { "4K quarter 8-bit", 3840, 2160, 4.0, false, 0.04 },
				{ "4K half R16", 3840, 2160, 2.0, true, 0.04 } };
			for (int ci = 0; ci < 3; ++ci)
			{
				const Case& cs = cases[ci];
				const int si = static_cast<int>(cs.s);
				const int w = (cs.frameW + si - 1) / si, h = (cs.frameH + si - 1) / si;
				const double tx = 1.25 * cs.s;
				const std::vector<Wave> waves = MakeWaves(81 + ci, cs.s, 90.0);
				const std::vector<double> Ad = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 12, 1.0);
				const std::vector<double> Bd = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 13, 1.0);
				const std::vector<uint8_t> A8 = To8(Ad), B8 = To8(Bd);
				const std::vector<uint16_t> A16 = To16(Ad), B16 = To16(Bd);
				LumaPairView v;
				if (cs.r16)
				{
					v.from.data16 = A16.data(); v.to.data16 = B16.data();
					v.codeScale = 255.0 / 65535.0;
				}
				else
				{
					v.from.data8 = A8.data(); v.to.data8 = B8.data();
				}
				v.from.width = v.to.width = w;
				v.from.height = v.to.height = h;
				v.from.stride = v.to.stride = w;
				v.sourcePxPerPixel = cs.s;
				PhotometricRefiner ref;
				std::vector<double> ms;
				RefineResult r;
				for (int k = 0; k < 5; ++k)
				{
					const auto t0 = std::chrono::steady_clock::now();
					r = ref.Refine(Translation(tx + 0.4 * cs.s, 0.0), v, Pic(cs.frameW, cs.frameH), InlierMask());
					const auto t1 = std::chrono::steady_clock::now();
					ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
				}
				std::sort(ms.begin(), ms.end());
				const double med = ms[2];
				const double work = static_cast<double>(w) * h + static_cast<double>(r.pixels) * (r.iterations + 1) * 16.0;
				const double nsPerUnit = med * 1e6 / work;
				char msg[256];
				std::snprintf(msg, sizeof(msg), "cost %s: %.2f ms/call (median of 5; min %.2f max %.2f), %u px, %d it (last step %.5f source px), %s, %.2f ns/unit\n",
					cs.name, med, ms[0], ms[4], r.pixels, r.iterations, r.lastStepPx, RefineStatusText(r.status), nsPerUnit);
				Log(msg);
				Assert::IsTrue(r.status == RefineStatus::Refined);
				Assert::IsTrue(nsPerUnit > 0.05 && nsPerUnit < 100.0, L"cost outside the plausible CPU band");
				CheckConvergence(cs.name, r.iterations, r.lastStepPx, cs.stepLimit);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RealTextureKnownShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealTextureKnownShift)
		{
			// Audit SHOULD 5: real picture texture with exact motion. One real full-resolution luma frame (8-bit raw, path in
			// VP_R3_REAL_GRAY, size in VP_R3_REAL_W / VP_R3_REAL_H) is cropped at two origins that differ by an integer number of
			// source px and box-downscaled to the engine scale s (2 and, for frames >= 3000 wide, 4), so the engine-scale motion
			// has sub-pixel phase (shift / s) and exact truth; +-1 code independent noise per frame. Real clips have no camera
			// truth finer than about 0.5 px in tools/camera_eval (DIS / NVOF agreement), so this is the finest real-content check.
			const std::string path = EnvText("VP_R3_REAL_GRAY");
			const int fullW = std::atoi(EnvText("VP_R3_REAL_W").c_str()), fullH = std::atoi(EnvText("VP_R3_REAL_H").c_str());
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, "RealTextureKnownShift",
				!path.empty() && fullW > 0 && fullH > 0, "VP_R3_REAL_GRAY / _W / _H not set"))
				return;
			std::vector<uint8_t> full(static_cast<size_t>(fullW) * fullH);
			{
				std::ifstream in(path, std::ios::binary);
				Assert::IsTrue(static_cast<bool>(in), L"real texture file not readable");
				in.read(reinterpret_cast<char*>(full.data()), static_cast<std::streamsize>(full.size()));
				Assert::IsTrue(in.gcount() == static_cast<std::streamsize>(full.size()), L"real texture file shorter than W x H");
			}
			const double limit = fullW >= 3000 ? 0.04 : 0.02;
			const int margin = 16;
			const int shifts[6][2] = { { 3, 1 }, { 5, -2 }, { 7, 3 }, { -2, 5 }, { 1, -3 }, { 6, 2 } };
			for (int si = 0; si < 2; ++si)
			{
				const int s = si == 0 ? 2 : 4;
				if (s == 4 && fullW < 3000)
					continue;
				const int cw = (fullW - 2 * margin) / s * s, ch = (fullH - 2 * margin) / s * s;
				const Rect pic = Pic(cw, ch);
				double meanX = 0, meanY = 0, maxAbs = 0, maxLast = 0, before = 0, after = 0;
				int refined = 0, maxIt = 0;
				for (int k = 0; k < 6; ++k)
				{
					const int sx = shifts[k][0], sy = shifts[k][1];
					// B(x) = A(x - shift): B's crop origin is A's minus the shift.
					const std::vector<uint8_t> A = BoxCrop(full, fullW, margin, margin, cw, ch, s, 900 + 2 * k, 1.0);
					const std::vector<uint8_t> B = BoxCrop(full, fullW, margin - sx, margin - sy, cw, ch, s, 901 + 2 * k, 1.0);
					const RefineResult r = PhotometricRefine(Translation(sx + 0.4 * s, sy - 0.3 * s), View8(A, B, cw / s, ch / s, s), pic, InlierMask());
					const double ex = r.model.h[2] - sx, ey = r.model.h[5] - sy;
					meanX += ex;
					meanY += ey;
					maxAbs = std::max(maxAbs, std::max(std::fabs(ex), std::fabs(ey)));
					maxLast = std::max(maxLast, r.lastStepPx);
					maxIt = std::max(maxIt, r.iterations);
					before += r.residualBefore;
					after += r.residualAfter;
					if (r.status == RefineStatus::Refined)
						++refined;
				}
				meanX /= 6;
				meanY /= 6;
				char msg[320];
				std::snprintf(msg, sizeof(msg), "real texture %dx%d s %d: refined %d/6, bias x %.4f y %.4f, max |err| %.4f source px, mean cost %.2f -> %.2f\n",
					fullW, fullH, s, refined, meanX, meanY, maxAbs, before / 6, after / 6);
				Log(msg);
				Assert::AreEqual(6, refined);
				Assert::IsTrue(std::fabs(meanX) <= limit && std::fabs(meanY) <= limit, L"real-texture bias above the target");
				CheckConvergence("real texture", maxIt, maxLast, limit);
			}
		}

		// Camera R&D Mechanism 3C: spatially stratified candidate selection eliminates high-contrast crowd hijacking.
		TEST_METHOD(PhotometricSelectCandidates_StratifiedEliminatesHighContrastCrowdPull)
		{
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
			const Rect pic = Pic(frameW, frameH);
			const double splitY = (4.0 / 7.0) * frameH + 2.0;
			const double crowdShiftX = 1.4;

			const std::vector<Wave> bgWaves = MakeWaves(801, s, 50.0);
			const std::vector<Wave> crowdMid = MakeWaves(801, s, 26.0);
			const std::vector<Wave> crowdHi = MakeWaves(801, s, 110.0);

			std::vector<Layer> layersA(3), layersB(3);
			layersA[0] = Shifted(bgWaves, 0.0, 0.0);
			layersA[1] = Shifted(crowdMid, 0.0, 0.0);
			layersA[1].clip = true; layersA[1].l = 0; layersA[1].r = frameW; layersA[1].t = splitY; layersA[1].b = frameH;
			layersA[2] = Shifted(crowdHi, 0.0, 0.0);
			layersA[2].clip = true; layersA[2].l = 0.667 * frameW; layersA[2].r = frameW; layersA[2].t = splitY; layersA[2].b = frameH;

			layersB[0] = Shifted(bgWaves, 0.0, 0.0);
			layersB[1] = Shifted(crowdMid, crowdShiftX, 0.0);
			layersB[1].clip = true; layersB[1].l = 0; layersB[1].r = frameW; layersB[1].t = splitY; layersB[1].b = frameH;
			layersB[2] = Shifted(crowdHi, crowdShiftX, 0.0);
			layersB[2].clip = true; layersB[2].l = 0.667 * frameW; layersB[2].r = frameW; layersB[2].t = splitY; layersB[2].b = frameH;

			const std::vector<uint8_t> A = To8(RenderD(w, h, s, layersA, 1.0, 0.0, 810, 0.5));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, layersB, 1.0, 0.0, 811, 0.5));
			const LumaPairView view = View8(A, B, w, h, s);
			const Params start = Translation(0.0, 0.0);

			RefineOptions optStrat;
			optStrat.targetPixels = 20000;
			optStrat.quadrantMinShare = 0.05;
			PhotometricRefiner refStrat(optStrat);
			const RefineResult rStrat = refStrat.Refine(start, view, pic, InlierMask());

			// In-test negative control: unstratified global top-K (quadrantMinShare = 0) gets hijacked by the high-contrast crowd cluster.
			RefineOptions optGlobal = optStrat;
			optGlobal.quadrantMinShare = 0.0;
			PhotometricRefiner refGlobal(optGlobal);
			const RefineResult rGlobal = refGlobal.Refine(start, view, pic, InlierMask());

			const double splitCentered = splitY - pic.CentreY();
			auto crowdShareOf = [&](const PhotometricRefiner& ref) -> double
			{
				const std::vector<double>& ys = ref.LastSelectedYForTest();
				if (ys.empty()) return 0.0;
				size_t inCrowd = 0;
				for (double y : ys)
					if (y >= splitCentered) ++inCrowd;
				return static_cast<double>(inCrowd) / static_cast<double>(ys.size());
			};
			const double shareGlobal = crowdShareOf(refGlobal);
			const double shareStrat = crowdShareOf(refStrat);
			const double pullGlobal = std::fabs(rGlobal.model.h[2]);
			const double pullStrat = std::fabs(rStrat.model.h[2]);
			Assert::IsTrue(shareGlobal > 0.85 && pullGlobal > 1.0, L"negative control: global top-K must be hijacked by crowd");
			Assert::IsTrue(shareStrat >= 0.39 && shareStrat <= 0.49, L"stratified crowd share must stay within +-5% of 44%");
			Assert::IsTrue(pullStrat < 0.5 * pullGlobal, L"stratified selection must reduce crowd pull by >50%");
		}

		// Camera R&D Mechanism 3.1-C: redescending Tukey biweight (iter >= 1, kTukey = 4.685) eliminates high-contrast
		// moving crowd edge pull inside Label::Camera while keeping clean-frame sub-pixel convergence identical.
		TEST_METHOD(PhotometricTukeyRedescendingZeroCrowdEdgePull)
		{
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
			const Rect pic = Pic(frameW, frameH);
			const double splitY = 0.70 * frameH;
			const double crowdShiftX = 5.5;

			const std::vector<Wave> bgWaves = MakeWaves(801, s, 60.0);
			const std::vector<Wave> crowdWaves = MakeWaves(801, s, 115.0);
			std::vector<Layer> lA(2), lB(2);
			lA[0] = Shifted(bgWaves, 0.0, 0.0);
			lA[1] = Shifted(crowdWaves, 0.0, 0.0);
			lA[1].clip = true; lA[1].l = 0; lA[1].r = frameW; lA[1].t = splitY; lA[1].b = frameH;
			lB[0] = Shifted(bgWaves, 0.0, 0.0);
			lB[1] = Shifted(crowdWaves, crowdShiftX, 0.0);
			lB[1].clip = true; lB[1].l = 0; lB[1].r = frameW; lB[1].t = splitY; lB[1].b = frameH;

			const std::vector<uint8_t> A = To8(RenderD(w, h, s, lA, 1.0, 0.0, 1210, 0.5));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, lB, 1.0, 0.0, 1211, 0.5));
			const LumaPairView view = View8(A, B, w, h, s);
			const Params start = Translation(-0.25, 0.0);

			RefineOptions opt;
			opt.targetPixels = 20000;
			opt.quadrantMinShare = 0.05;
			opt.tukeyBiweight = true;
			PhotometricRefiner refTukey(opt);
			const RefineResult rTukey = refTukey.Refine(start, view, pic, InlierMask());
			const double errTukey = std::hypot(rTukey.model.h[2], rTukey.model.h[5]);

			// In-test negative control: identical maxIterations with Huber-only (tukeyBiweight = false) pulls toward moving crowd edges.
			RefineOptions optHuber = opt;
			optHuber.tukeyBiweight = false;
			PhotometricRefiner refHuber(optHuber);
			const RefineResult rHuber = refHuber.Refine(start, view, pic, InlierMask());
			const double errHuber = std::hypot(rHuber.model.h[2], rHuber.model.h[5]);

			// Clean-frame sub-pixel convergence guard (BiasedFourKPan bar < 0.05 px).
			const int cW = 3840, cH = 2160;
			const double cs = 4.0;
			const int cw = static_cast<int>(cW / cs), ch = static_cast<int>(cH / cs);
			const std::vector<Wave> cleanWaves = MakeWaves(21, cs, 90.0);
			const std::vector<Layer> cLA(1, Shifted(cleanWaves, 0.0, 0.0));
			const std::vector<Layer> cLB(1, Shifted(cleanWaves, 10.0, 0.0));
			const std::vector<uint8_t> cA = To8(RenderD(cw, ch, cs, cLA, 1.0, 0.0, 1, 1.0));
			const std::vector<uint8_t> cB = To8(RenderD(cw, ch, cs, cLB, 1.0, 0.0, 2, 1.0));
			RefineOptions optClean;
			optClean.quadrantMinShare = 0.05;
			optClean.tukeyBiweight = true;
			PhotometricRefiner refClean(optClean);
			const RefineResult rClean = refClean.Refine(Translation(10.6, 0.0), View8(cA, cB, cw, ch, cs), Pic(cW, cH), InlierMask());
			const double cleanErr = std::hypot(rClean.model.h[2] - 10.0, rClean.model.h[5]);

			Assert::IsTrue(errHuber > 0.15, L"negative control: Huber-only must be pulled by moving crowd edges");
			Assert::IsTrue(rTukey.status == RefineStatus::Refined && errTukey < 0.06 && errTukey < 0.35 * errHuber,
				L"Tukey iter>=1 must eliminate crowd edge pull and refine cleanly to static background");
			Assert::IsTrue(rClean.status == RefineStatus::Refined && cleanErr < 0.05,
				L"clean 4K pan must preserve sub-pixel convergence < 0.05 px");
		}

		// GAP-01 (Batch 3): active-picture [xLo,xHi]x[yLo,yHi] bounds prevent stationary high-contrast matte bars
		// from bleeding into both direct and binomial-filtered (CSGate) refinement under Bicubic and Bilinear sampling,
		// and active rects yielding < 4x4 luma taps return SkippedFewPixels.
		TEST_METHOD(ActivePictureBoundsPreventStationaryMatteBleedAndGuardTinyRect)
		{
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
			const double tx = 2.5, ty = 0.0;
			const int barSrc = 200;
			const int barEng = static_cast<int>(barSrc / s);
			Rect activePic;
			activePic.left = 0; activePic.top = barSrc; activePic.right = frameW; activePic.bottom = frameH - barSrc;
			const Rect fullPic = Pic(frameW, frameH);
			const std::vector<Wave> waves = MakeWaves(77, s, 90.0);

			auto stampCheckerBars = [&](std::vector<uint8_t>& img) {
				for (int y = 0; y < h; ++y)
				{
					if (y >= barEng && y < h - barEng) continue;
					for (int x = 0; x < w; ++x)
						img[static_cast<size_t>(y) * w + x] = (((x / 2) ^ (y / 2)) & 1) ? 235u : 20u;
				}
			};

			for (const double noise : { 1.0, 18.0 })
			{
				std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0.0, 0.0)), 1.0, 0.0, 501, noise));
				std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, ty)), 1.0, 0.0, 502, noise));
				stampCheckerBars(A);
				stampCheckerBars(B);
				const LumaPairView view = View8(A, B, w, h, s);
				const Params start = Translation(tx + 0.7, -0.35);

				for (const RefineInterp interp : { RefineInterp::Bicubic, RefineInterp::Bilinear })
				{
					RefineOptions opt;
					opt.interp = interp;
					const RefineResult rActive = PhotometricRefine(start, view, activePic, InlierMask(), opt);
					Assert::IsTrue(rActive.status == RefineStatus::Refined, L"active-picture strip must refine cleanly");
					const double errActive = std::hypot(rActive.model.h[2] - tx, rActive.model.h[5] - ty);
					Assert::IsTrue(errActive <= (noise > 10.0 ? 0.20 : 0.06), L"active-picture refinement must recover sub-pixel pan without matte bleed");
					Assert::IsTrue(rActive.residualAfter < rActive.residualBefore, L"active-picture refinement must lower residual");

					// Same-input negative control: full-frame picture rect lets stationary checkerboard bars pull motion off truth.
					const RefineResult rFull = PhotometricRefine(start, view, fullPic, InlierMask(), opt);
					const double errFull = std::hypot(rFull.model.h[2] - tx, rFull.model.h[5] - ty);
					Assert::IsTrue(rFull.status != RefineStatus::Refined || errFull > errActive + 0.25,
						L"negative control: unguarded full-frame rect must suffer stationary checkerboard matte pull");
				}

				// Active rect with < 4x4 luma taps (6x6 source px at s=2.0 -> 3x3 engine taps) returns SkippedFewPixels.
				Rect tinyPic;
				tinyPic.left = 0; tinyPic.top = 0; tinyPic.right = 6; tinyPic.bottom = 6;
				const RefineResult rTiny = PhotometricRefine(start, view, tinyPic, InlierMask(), RefineOptions());
				Assert::IsTrue(rTiny.status == RefineStatus::SkippedFewPixels,
					L"active rect with < 4x4 luma taps must return SkippedFewPixels");
			}
		}
	};
}
