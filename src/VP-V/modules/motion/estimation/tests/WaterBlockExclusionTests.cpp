// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/global_model/DynamicTexture.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelSearchHints.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraUsable.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct SyntheticGrid
		{
			int gw = 32, gh = 18;
			double blockSize = 16.0;
			CameraModel::Rect pic{ 0, 0, 32 * 16, 18 * 16 };
			std::vector<float> fx, fy, ft;

			SyntheticGrid(int w = 32, int h = 18)
				: gw(w), gh(h), pic{ 0, 0, w * 16, h * 16 }
				, fx(size_t(w) * h, 0.0f), fy(size_t(w) * h, 0.0f), ft(size_t(w) * h, 1.0f) {}

			CameraModel::PairInput Input(uint64_t seq) const
			{
				CameraModel::PairInput in;
				in.gridW = gw;
				in.gridH = gh;
				in.blockSize = blockSize;
				in.picture = pic;
				in.fwdX = fx.data();
				in.fwdY = fy.data();
				in.fwdTrust = ft.data();
				in.seq = seq;
				in.pairFrom = seq > 0 ? seq - 1 : 0;
				in.pairTo = seq;
				in.pairSeconds = 1.0 / 24.0;
				in.precisionPx = 0.25;
				return in;
			}
		};

		// Deterministic pseudo-random ripple vector (mean ~0, large spatial & temporal incoherence like choppy water).
		void WaterRipple(uint64_t seq, int bx, int by, float& vx, float& vy)
		{
			uint64_t h = (seq * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(bx) * 0xBF58476D1CE4E5B9ull) ^
				(static_cast<uint64_t>(by) * 0x94D049BB133111EBull);
			h ^= (h >> 30); h *= 0xBF58476D1CE4E5B9ull; h ^= (h >> 27); h *= 0x94D049BB133111EBull; h ^= (h >> 31);
			const double a = (static_cast<double>(h & 0xFFFFu) / 65535.0) * 6.283185307179586;
			const double mag = 3.5 + (static_cast<double>((h >> 16) & 0xFFFFu) / 65535.0) * 8.5;
			vx = static_cast<float>(mag * std::cos(a));
			vy = static_cast<float>(mag * std::sin(a));
		}

		std::shared_ptr<CameraModel::CameraMotion> MakePanMotion(uint64_t seq, double tx, double ty,
			double pairSeconds = 1.0 / 24.0)
		{
			auto m = std::make_shared<CameraModel::CameraMotion>();
			m->seq = seq;
			m->pairFrom = seq > 0 ? seq - 1 : 0;
			m->pairTo = seq;
			m->pairSeconds = pairSeconds;
			m->resyncGeneration = 1;
			m->rebaseGeneration = 1;
			m->valid = true;
			m->reason = CameraModel::Reason::Ok;
			m->confidence = 0.92;
			m->picture = { 0, 0, 512, 320 };
			m->params.type = CameraModel::ModelType::Translation;
			m->params.h[0] = 1.0; m->params.h[1] = 0.0; m->params.h[2] = tx;
			m->params.h[3] = 0.0; m->params.h[4] = 1.0; m->params.h[5] = ty;
			m->params.h[6] = 0.0; m->params.h[7] = 0.0; m->params.h[8] = 1.0;
			m->rates.tx = tx / pairSeconds;
			m->rates.ty = ty / pairSeconds;
			return m;
		}

		// Deterministic large chaotic choppy-water jump strictly in [0.75 * blockSize, 1.5 * blockSize] = [12, 24] px
		// at 16 px blocks. Spatial checkerboard flips 180 deg across 4-neighbours; odd/even seq rotates 90 deg between
		// quadrants I/III and II/IV so temporal differences remain incoherent regardless of advected source block.
		void ChoppyWaterJump(uint64_t seq, int bx, int by, double blockSize, float& vx, float& vy)
		{
			uint64_t h = (seq * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(bx) * 0xBF58476D1CE4E5B9ull) ^
				(static_cast<uint64_t>(by) * 0x94D049BB133111EBull);
			h ^= (h >> 30); h *= 0xBF58476D1CE4E5B9ull; h ^= (h >> 27); h *= 0x94D049BB133111EBull; h ^= (h >> 31);
			const double pi = 3.14159265358979323846;
			const double jitter = (static_cast<double>(h & 0xFFFFu) / 65535.0) * (0.20 * pi);
			const double quadBase = ((seq & 1u) != 0u) ? (0.15 * pi) : (0.65 * pi);
			const double angle = quadBase + jitter + ((((bx + by) & 1) != 0) ? pi : 0.0);
			const double mag = (0.75 + 0.75 * (static_cast<double>((h >> 16) & 0xFFFFu) / 65535.0)) * blockSize;
			vx = static_cast<float>(mag * std::cos(angle));
			vy = static_cast<float>(mag * std::sin(angle));
		}

		template <typename... Extra>
		auto CallWaterMaskImpl(int, const CameraModel::DynTextureExcludeConfig& cfg,
			const CameraModel::PairInput& in, CameraModel::DynTextureState& state,
			double precPx, std::vector<uint8_t>& maskOut, Extra&&... extra)
			-> decltype(CameraModel::ComputeWaterExclusionMask(cfg, in, state, precPx, maskOut, std::forward<Extra>(extra)...))
		{
			return CameraModel::ComputeWaterExclusionMask(cfg, in, state, precPx, maskOut, std::forward<Extra>(extra)...);
		}

		template <typename... Extra>
		CameraModel::WaterExcludeStats CallWaterMaskImpl(long, const CameraModel::DynTextureExcludeConfig& cfg,
			const CameraModel::PairInput& in, CameraModel::DynTextureState& state,
			double precPx, std::vector<uint8_t>& maskOut, Extra&&...)
		{
			return CameraModel::ComputeWaterExclusionMask(cfg, in, state, precPx, maskOut);
		}

		CameraModel::WaterExcludeStats ComputeWaterMaskWithPrevModel(const CameraModel::DynTextureExcludeConfig& cfg,
			const CameraModel::PairInput& in, CameraModel::DynTextureState& state,
			double precPx, std::vector<uint8_t>& maskOut, const CameraModel::Params* prevCameraModel)
		{
			return CallWaterMaskImpl(0, cfg, in, state, precPx, maskOut, prevCameraModel);
		}
	}

	TEST_CLASS(WaterBlockExclusionTests)
	{
	public:
		TEST_METHOD(DefaultOffKeepsTheWaterInTheFitAndOnExcludesIt)
		{
			CameraModel::Config def;
			Assert::IsFalse(def.waterBlockExclude, L"CE-WATER-C1 defaults to OFF");
			Assert::IsFalse(def.twoLayer, L"twoLayer stays default OFF");
			Assert::IsFalse(def.dynTexture, L"dynTexture stays default OFF");
			Assert::IsFalse(def.staticCamera, L"staticCamera stays default OFF");

			CameraModel::Config cfgOn = def;
			cfgOn.waterBlockExclude = true;
			CameraModel::Fitter fDefault(def), fWaterOn(cfgOn), fMaskedShore(def);

			// 60% coherent-drift rippling water (-32 +- 0.58, 0) + 40% rigid shoreline pan (7, -2).
			// Proves def (waterBlockExclude == false) genuinely leaves water blocks in the single-layer RANSAC pool
			// (locking onto the 60% water drift at ~ -32 px) and diverges sharply from cfgOn (which excludes water
			// and matches the shoreline-only single-layer fit at +7 px).
			SyntheticGrid g(32, 20);
			SyntheticGrid gShoreOnly(32, 20);
			const int waterStartRow = 8;
			CameraModel::CameraMotion lastDef, lastOn, lastShore;
			for (uint64_t s = 1; s <= 4; ++s)
			{
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						if (by >= waterStartRow)
						{
							const float ripple = (((bx + by + static_cast<int>(s)) & 1) != 0) ? 0.58f : -0.58f;
							g.fx[i] = -32.0f + ripple;
							g.fy[i] = 0.0f;
							gShoreOnly.fx[i] = 0.0f;
							gShoreOnly.fy[i] = 0.0f;
							gShoreOnly.ft[i] = 0.0f;   // explicit ground-truth mask removing water rows
						}
						else
						{
							g.fx[i] = 7.0f;
							g.fy[i] = -2.0f;
							gShoreOnly.fx[i] = 7.0f;
							gShoreOnly.fy[i] = -2.0f;
							gShoreOnly.ft[i] = 1.0f;
						}
					}
				const CameraModel::PairInput in = g.Input(s);
				lastDef = fDefault.Fit(in);
				lastOn = fWaterOn.Fit(in);
				lastShore = fMaskedShore.Fit(gShoreOnly.Input(s));
				Assert::AreEqual(0.0, lastDef.signals.waterExcludedShare, 1e-12,
					L"default OFF must record zero waterExcludedShare on every frame");
			}

			Assert::IsTrue(lastOn.signals.waterExcludedShare > 0.35,
				L"positive contrast: waterBlockExclude=true excludes rippling water on the same sequence");
			Assert::AreEqual(lastShore.params.h[2], lastOn.params.h[2], 0.25,
				L"waterBlockExclude=true matches explicit shoreline-only single-layer fit");
			Assert::AreEqual(-32.0, lastDef.params.h[2], 1.0,
				L"default OFF keeps water blocks in the single-layer RANSAC pool (locks onto 60% water drift)");
			Assert::IsTrue(std::fabs(lastDef.params.h[2] - lastOn.params.h[2]) > 35.0,
				L"default OFF and waterBlockExclude=true genuinely diverge on water-dominated scenes");
			// Re-derived for owner option (c) (2026-11-29; was "unusable"): one sample per block (32 x 20 <= targetCells), the drifting
			// water holds 12 of 20 rows (384 samples) against the shore's 256, z = 128 / sqrt(640) = 5.1 >= layerSplitSigmas, and its
			// +-0.58 px ripple lies inside the 0.75 px band, so both are coherent rigid layers. Unprotected, the water is the larger
			// coherent layer: it is published confidently as the camera (the hazard: a confident WRONG camera) with the shore as
			// its objectLayer.
			Assert::IsTrue((lastDef.verdictFlags & CameraModel::kVerdictLargerLayer) != 0 && lastDef.haveObjectLayer,
				L"default OFF: the 60% drifting water wins as the larger coherent layer (option (c)), the shore is the objectLayer");
			Assert::IsTrue(CameraLink::Usable(lastOn), L"waterBlockExclude=true recovers usable shoreline pan");
		}

		TEST_METHOD(CleanPanAndZoomExcludeZeroBlocksAndKeepFullAccuracy)
		{
			CameraModel::Config cfgOff, cfgOn;
			cfgOn.waterBlockExclude = true;
			CameraModel::Fitter fOff(cfgOff), fOn(cfgOn);

			// 1. Clean pan (10, -4).
			SyntheticGrid pan;
			for (size_t i = 0; i < pan.fx.size(); ++i) { pan.fx[i] = 10.0f; pan.fy[i] = -4.0f; }
			for (uint64_t s = 1; s <= 4; ++s)
			{
				const auto rOff = fOff.Fit(pan.Input(s));
				const auto rOn = fOn.Fit(pan.Input(s));
				Assert::AreEqual(0.0, rOn.signals.waterExcludedShare, 1e-12, L"clean pan excludes zero blocks");
				Assert::IsTrue(rOn.valid && rOn.confidence >= 0.8);
				Assert::AreEqual(rOff.params.h[2], rOn.params.h[2], 1e-6);
				Assert::AreEqual(rOff.params.h[5], rOn.params.h[5], 1e-6);
			}

			// 2. Clean 1.04x zoom + pan (4, 2).
			fOff.Reset();
			fOn.Reset();
			SyntheticGrid zoom;
			for (int by = 0; by < zoom.gh; ++by)
				for (int bx = 0; bx < zoom.gw; ++bx)
				{
					double cx = 0.0, cy = 0.0;
					CameraModel::BlockCentre(bx, by, zoom.blockSize, zoom.pic, &cx, &cy);
					const size_t i = size_t(by) * zoom.gw + bx;
					zoom.fx[i] = static_cast<float>(0.04 * cx + 4.0);
					zoom.fy[i] = static_cast<float>(0.04 * cy + 2.0);
				}
			for (uint64_t s = 1; s <= 4; ++s)
			{
				const auto rOn = fOn.Fit(zoom.Input(s));
				Assert::AreEqual(0.0, rOn.signals.waterExcludedShare, 1e-12, L"clean zoom excludes zero blocks");
				Assert::IsTrue(rOn.valid && rOn.confidence >= 0.8);
				Assert::AreEqual(1.04, rOn.params.h[0], 5e-3);
				Assert::AreEqual(4.0, rOn.params.h[2], 0.2);
			}
		}

		TEST_METHOD(SyntheticWaterAndPanExcludesWaterBlocksAndRecoversTrueCameraPan)
		{
			// (a) Bottom 60% of the frame = choppy chaotic water ripples; top 40% = true rigid camera pan (8, -3).
			// Verifies HIGH-1 allows a 2-quadrant horizontal shoreline with borderSupport >= borderVetoRatio and
			// preWaterInlierShare >= inlierShareLo, while keeping water strictly OUT of BlockData::excluded,
			// Label::Overlay, and BlockHint::Excluded (CE-WATER-C1 contract).
			{
				CameraModel::Config cfg;
				cfg.waterBlockExclude = true;
				CameraModel::Fitter fitter(cfg);

				SyntheticGrid g(32, 20);
				const int waterStartRow = 8;   // 12 of 20 rows (60%) are water; 8 rows (40%) are rigid pan
				CameraModel::CameraMotion last;
				for (uint64_t s = 1; s <= 4; ++s)
				{
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							if (by >= waterStartRow)
								WaterRipple(s, bx, by, g.fx[i], g.fy[i]);
							else
							{
								g.fx[i] = 8.0f;
								g.fy[i] = -3.0f;
							}
						}
					last = fitter.Fit(g.Input(s));
				}

				Assert::IsTrue(CameraLink::Usable(last), L"true 2-quadrant shoreline pan is usable after water exclusion");
				Assert::IsTrue(last.signals.waterExcludedShare >= 0.45, L"water blocks excluded from fitter sample set");
				Assert::AreEqual(8.0, last.params.h[2], 0.25, L"pan X accurately recovered");
				Assert::AreEqual(-3.0, last.params.h[5], 0.25, L"pan Y accurately recovered");
				Assert::IsNotNull(last.blocks.get());

				const CameraModel::HintConfig hintCfg;
				const CameraModel::SearchHints hints = CameraModel::BuildHints(
					hintCfg, &last, g.fx.data(), g.fy.data(), nullptr, nullptr, false, false, false, 1.0, 0.0, 0.25);

				int waterMarkedExcluded = 0, waterLabeledOverlay = 0, waterHintExcluded = 0;
				for (int by = waterStartRow; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						if (last.blocks->excluded[i] != 0)
							++waterMarkedExcluded;
						if (last.blocks->label[i] == static_cast<uint8_t>(CameraModel::Label::Overlay))
							++waterLabeledOverlay;
						if (hints.hint[i] == static_cast<uint8_t>(CameraModel::BlockHint::Excluded))
							++waterHintExcluded;
					}
				Assert::AreEqual(0, waterMarkedExcluded, L"water blocks must NEVER be stamped into BlockData::excluded");
				Assert::AreEqual(0, waterLabeledOverlay, L"water blocks must NEVER be stamped Label::Overlay");
				Assert::AreEqual(0, waterHintExcluded, L"BuildHints must NEVER mark water blocks BlockHint::Excluded");
			}

			// (b) Rule 3 Same-Input Negative Control ("Prove the Hazard Is Real"):
			// Bottom 60% = coherent-drift water (-32, 0) (exact 2-block advection avoiding 1.5-block rounding parity alias)
			// with modest spatio-temporal checkerboard ripples (+-0.58 px, within 0.05 * 32 = 1.60 px RANSAC agreement gate
			// so unprotected RANSAC locks onto the 60% drifting water, while discrete curvature 2 * 0.58 = 1.16 px > 3 * sigma_C
			// and advected temporal diff 1.16 px > 3 * sqrt(2) * prec cleanly exclude it); top 40% = true rigid camera pan (8, -3).
			{
				CameraModel::Config cfgOff, cfgOn;
				cfgOff.waterBlockExclude = false;
				cfgOn.waterBlockExclude = true;
				CameraModel::Fitter fOff(cfgOff), fOn(cfgOn);

				SyntheticGrid g(32, 20);
				const int waterStartRow = 8;
				CameraModel::CameraMotion lastOff, lastOn;
				for (uint64_t s = 1; s <= 4; ++s)
				{
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							if (by >= waterStartRow)
							{
								const float ripple = (((bx + by + static_cast<int>(s)) & 1) != 0) ? 0.58f : -0.58f;
								g.fx[i] = -32.0f + ripple;
								g.fy[i] = 0.0f;
							}
							else
							{
								g.fx[i] = 8.0f;
								g.fy[i] = -3.0f;
							}
						}
					const CameraModel::PairInput in = g.Input(s);
					lastOff = fOff.Fit(in);
					lastOn = fOn.Fit(in);
				}

				// Negative control: unprotected fitter fails on the exact same input (locks onto drifting water).
				double offDx = 0.0, offDy = 0.0;
				CameraModel::Displacement(lastOff.params, 0.0, 0.0, &offDx, &offDy);
				const double offErrPx = std::hypot(offDx - 8.0, offDy - (-3.0));
				// Re-derived for owner option (c) (2026-11-29; was "fails Usable"): the same 60 / 40 layout as
				// DefaultOffKeepsTheWaterInTheFitAndOnExcludesIt (z = 5.1, both coherent): unprotected, the drifting water is the larger
				// coherent layer and is published as a confident WRONG camera, the shore pan only as its objectLayer.
				Assert::IsTrue((lastOff.verdictFlags & CameraModel::kVerdictLargerLayer) != 0 && lastOff.haveObjectLayer,
					L"unprotected fitter publishes the 60% drifting water as the larger layer (the shore is only the objectLayer)");
				Assert::AreEqual(-32.0, lastOff.params.h[2], 1.0, L"unprotected fitter's camera is the water drift");
				Assert::IsTrue(offErrPx > 0.5, L"unprotected fitter drifts / locks onto coherent-drift water (> 0.5 px error)");

				// Protected fitter: excludes water cleanly and recovers exact camera pan on the exact same input.
				Assert::IsTrue(CameraLink::Usable(lastOn), L"protected fitter recovers usable camera pan");
				Assert::IsTrue(lastOn.signals.waterExcludedShare > 0.35, L"coherent-drift rippling water excluded");
				Assert::AreEqual(8.0, lastOn.params.h[2], 0.25, L"protected pan X recovered");
				Assert::AreEqual(-3.0, lastOn.params.h[5], 0.25, L"protected pan Y recovered");
				Assert::IsNotNull(lastOn.blocks.get());

				const CameraModel::HintConfig hintCfg;
				const CameraModel::SearchHints hints = CameraModel::BuildHints(
					hintCfg, &lastOn, g.fx.data(), g.fy.data(), nullptr, nullptr, false, false, false, 1.0, 0.0, 0.25);
				for (int by = waterStartRow; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						Assert::AreEqual<uint8_t>(0u, lastOn.blocks->excluded[i], L"drifting water not stamped excluded");
						Assert::IsTrue(lastOn.blocks->label[i] != static_cast<uint8_t>(CameraModel::Label::Overlay),
							L"drifting water not stamped Label::Overlay");
						Assert::IsTrue(hints.hint[i] != static_cast<uint8_t>(CameraModel::BlockHint::Excluded),
							L"drifting water not marked BlockHint::Excluded");
					}
			}
		}

		TEST_METHOD(FastPanWithModestRipplesExcludesWaterViaCurvatureInvariance)
		{
			// Fast pan (12.0, 0.0) over top 40% shoreline + bottom 60% water carrying modest 2.5 px spatial ripples
			// on top of the fast pan (|v| ~ 12.1 .. 14.6 px).
			// Model-free discrete curvature (nabla^2 v) cancels the 12 px/frame pan identically and excludes water,
			// whereas the pre-fix 0.25 * max(|v|, |nv|) ~ 3.64 px threshold exceeds the 2.5 px ripple difference
			// (pan blind spot).
			CameraModel::Config cfgOff, cfgOn;
			cfgOff.waterBlockExclude = false;
			cfgOn.waterBlockExclude = true;
			CameraModel::Fitter fOff(cfgOff), fOn(cfgOn);

			SyntheticGrid g(32, 20);
			const int waterStartRow = 8;   // 12 rows (60%) water, 8 rows (40%) rigid fast-pan shoreline
			CameraModel::CameraMotion lastOff, lastOn;
			for (uint64_t s = 1; s <= 4; ++s)
			{
				const float tempRippleY = ((s & 1u) != 0u) ? 1.5f : -1.5f;
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						if (by >= waterStartRow)
						{
							const float spatialRippleX = (((bx + by) & 1) != 0) ? 2.5f : 0.0f;
							g.fx[i] = 12.0f + spatialRippleX;
							g.fy[i] = tempRippleY;
						}
						else
						{
							g.fx[i] = 12.0f;
							g.fy[i] = 0.0f;
						}
					}
				const CameraModel::PairInput in = g.Input(s);
				lastOff = fOff.Fit(in);
				lastOn = fOn.Fit(in);
			}

			// Rule 3 Same-Input Negative Control 1 (pre-fix pan blind-spot hazard):
			// On the exact same frame-4 vector field, verify every interior water neighbour pair has
			// |v - nv| == 2.5 px < 0.25 * max(|v|, |nv|) (~3.64 px), so the pre-fix relative-magnitude
			// heuristic flags ZERO interior water neighbour pairs as spatially incoherent.
			int checkedPairs = 0, preFixFlaggedPairs = 0;
			for (int by = waterStartRow + 1; by < g.gh - 1; ++by)
				for (int bx = 1; bx < g.gw - 1; ++bx)
				{
					const size_t b = size_t(by) * g.gw + bx;
					const double vx = g.fx[b], vy = g.fy[b];
					const double magB = std::hypot(vx, vy);
					const size_t nbrs[2] = { b + 1, b + static_cast<size_t>(g.gw) };
					for (size_t nb : nbrs)
					{
						const double nvx = g.fx[nb], nvy = g.fy[nb];
						const double diff = std::hypot(vx - nvx, vy - nvy);
						const double preFixThr = 0.25 * std::max(magB, std::hypot(nvx, nvy));
						Assert::IsTrue(preFixThr > diff, L"pre-fix 0.25 * max(|v|, |nv|) threshold exceeds 2.5 px ripple diff");
						if (diff > preFixThr)
							++preFixFlaggedPairs;
						++checkedPairs;
					}
				}
			Assert::IsTrue(checkedPairs > 200, L"checked substantial interior water neighbour pairs");
			Assert::AreEqual(0, preFixFlaggedPairs, L"pre-fix relative-magnitude heuristic has 100% blind spot under fast pan");

			// Rule 3 Same-Input Negative Control 2: unprotected fitter (waterBlockExclude = false) fails usability.
			Assert::IsFalse(CameraLink::Usable(lastOff), L"unprotected fitter cannot recover usable fast pan over modest-ripple water");

			// Protected fitter: model-free curvature excludes water and recovers exact fast pan (12.0, 0.0).
			Assert::IsTrue(CameraLink::Usable(lastOn), L"curvature-based water exclusion recovers usable fast pan");
			Assert::IsTrue(lastOn.signals.waterExcludedShare > 0.35, L"water excluded despite 12 px/frame fast pan");
			Assert::AreEqual(12.0, lastOn.params.h[2], 0.25, L"fast pan X recovered cleanly");
			Assert::AreEqual(0.0, lastOn.params.h[5], 0.25, L"fast pan Y recovered cleanly");
			Assert::IsNotNull(lastOn.blocks.get());
			for (int by = waterStartRow; by < g.gh; ++by)
				for (int bx = 0; bx < g.gw; ++bx)
				{
					const size_t i = size_t(by) * g.gw + bx;
					Assert::AreEqual<uint8_t>(0u, lastOn.blocks->excluded[i], L"fast-pan water not stamped excluded");
					Assert::IsTrue(lastOn.blocks->label[i] != static_cast<uint8_t>(CameraModel::Label::Overlay),
						L"fast-pan water not stamped Label::Overlay");
				}
		}

		TEST_METHOD(BoatOnWaterWithForegroundExcludesWaterWithoutFalseWaterLock)
		{
			// (a) 55% chaotic water (lower rows), 35% rigid sky/shore panning (6, 1), 10% rigid boat moving (-10, 0).
			{
				CameraModel::Config cfg, cfgOff;
				cfg.waterBlockExclude = true;
				cfgOff.waterBlockExclude = false;
				CameraModel::Fitter fitter(cfg), fitterOff(cfgOff);

				SyntheticGrid g(32, 20);
				CameraModel::CameraMotion last, lastOff;
				for (uint64_t s = 1; s <= 4; ++s)
				{
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							const bool boat = (by >= 7 && by < 11 && bx >= 10 && bx < 22);
							if (boat)
							{
								g.fx[i] = -10.0f;
								g.fy[i] = 0.0f;
							}
							else if (by >= 7)
								WaterRipple(s, bx, by, g.fx[i], g.fy[i]);
							else
							{
								g.fx[i] = 6.0f;
								g.fy[i] = 1.0f;
							}
						}
					const CameraModel::PairInput in = g.Input(s);
					last = fitter.Fit(in);
					lastOff = fitterOff.Fit(in);
				}

				Assert::IsTrue(last.signals.waterExcludedShare >= 0.35, L"water region excluded");
				Assert::AreEqual(0.0, lastOff.signals.waterExcludedShare, 1e-12);
				Assert::IsTrue(last.signals.rawShare > lastOff.signals.rawShare + 0.25,
					L"excluding 55% water raises effective shore rawShare substantially over unexcluded pool");
				Assert::IsTrue(last.valid && last.confidence >= 0.5, L"sky/shore pan survives water exclusion");
				Assert::IsTrue(CameraLink::Usable(last), L"shoreline camera model is usable");
				Assert::AreEqual(6.0, last.params.h[2], 0.3, L"camera pan X recovered instead of boat or water");
				Assert::AreEqual(1.0, last.params.h[5], 0.3, L"camera pan Y recovered");
				Assert::IsNotNull(last.blocks.get());

				const CameraModel::HintConfig hintCfg;
				const CameraModel::SearchHints hints = CameraModel::BuildHints(
					hintCfg, &last, g.fx.data(), g.fy.data(), nullptr, nullptr, false, false, false, 1.0, 0.0, 0.25);
				for (int by = 7; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const bool boat = (by >= 7 && by < 11 && bx >= 10 && bx < 22);
						if (boat)
							continue;
						const size_t i = size_t(by) * g.gw + bx;
						Assert::AreEqual<uint8_t>(0u, last.blocks->excluded[i], L"boat-scene water not stamped excluded");
						Assert::IsTrue(last.blocks->label[i] != static_cast<uint8_t>(CameraModel::Label::Overlay),
							L"boat-scene water not stamped Label::Overlay");
						Assert::IsTrue(hints.hint[i] != static_cast<uint8_t>(CameraModel::BlockHint::Excluded),
							L"boat-scene water not marked BlockHint::Excluded");
					}
			}

			// (b) Rule 3 Same-Input Negative Control on the exact same 55% water / 35% (6, 1) shore / 10% (-10, 0) boat layout
			// with coherent-drift rippling water (-32 +- 0.58, 0): unprotected fitter (waterBlockExclude = false) locks onto
			// the 55% water drift and fails Usable, whereas waterBlockExclude = true excludes water and recovers (6, 1).
			{
				CameraModel::Config cfgOn, cfgOff;
				cfgOn.waterBlockExclude = true;
				cfgOff.waterBlockExclude = false;
				CameraModel::Fitter fOn(cfgOn), fOff(cfgOff);

				SyntheticGrid g(32, 20);
				CameraModel::CameraMotion lastOn, lastOff;
				for (uint64_t s = 1; s <= 4; ++s)
				{
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							const bool boat = (by >= 7 && by < 11 && bx >= 10 && bx < 22);
							if (boat)
							{
								g.fx[i] = -10.0f;
								g.fy[i] = 0.0f;
							}
							else if (by >= 7)
							{
								const float ripple = (((bx + by + static_cast<int>(s)) & 1) != 0) ? 0.58f : -0.58f;
								g.fx[i] = -32.0f + ripple;
								g.fy[i] = 0.0f;
							}
							else
							{
								g.fx[i] = 6.0f;
								g.fy[i] = 1.0f;
							}
						}
					const CameraModel::PairInput in = g.Input(s);
					lastOff = fOff.Fit(in);
					lastOn = fOn.Fit(in);
				}

				double offDx = 0.0, offDy = 0.0;
				CameraModel::Displacement(lastOff.params, 0.0, 0.0, &offDx, &offDy);
				// Re-derived for owner option (c) (2026-11-29; was "fails Usable"): one sample per block, the drifting water holds
				// 13 x 32 - 48 = 368 samples against the shore's 7 x 32 = 224, z = 144 / sqrt(592) = 5.9 >= layerSplitSigmas, both
				// coherent; the 48-sample boat is a third motion of 48 / 368 = 0.13 of the camera's support, thirdAmb = 1 - 0.13 / 0.5 =
				// 0.74 >= the 0.35 ambiguity gate. Unprotected, the water is published as a confident WRONG camera (larger layer).
				Assert::IsTrue((lastOff.verdictFlags & CameraModel::kVerdictLargerLayer) != 0,
					L"negative control: unprotected fitter publishes the 55% drifting water as the larger layer");
				Assert::IsTrue(std::hypot(offDx - 6.0, offDy - 1.0) > 20.0,
					L"negative control: unprotected fitter misses (6, 1) shore pan and locks onto -32 px water drift");

				Assert::IsTrue(CameraLink::Usable(lastOn), L"protected fitter recovers usable shore pan despite 55% water + 10% boat");
				Assert::IsTrue(lastOn.signals.waterExcludedShare >= 0.35, L"rippling water excluded on boat+shore scene");
				Assert::AreEqual(6.0, lastOn.params.h[2], 0.3, L"protected fitter recovers shore pan X = 6.0");
				Assert::AreEqual(1.0, lastOn.params.h[5], 0.3, L"protected fitter recovers shore pan Y = 1.0");
			}
		}

		TEST_METHOD(ChoppyWaterWithSmallMovingBoatTriggersRemainingRigidSupportGuard)
		{
			// 85% choppy water + 15% moving boat hull (16x6 = 96 of 640 blocks = 0.15 < inlierShareLo = 0.25),
			// centred so it spans all 4 quadrants (proving a quadrant-count-only guard would miss it).
			// Remaining-rigid-support guard must DEMOTE to Reason::Ambiguous | kVerdictDynamicTexture (!Usable).
			CameraModel::Config cfgOn;
			cfgOn.waterBlockExclude = true;
			CameraModel::Fitter fProtected(cfgOn);

			CameraModel::Config cfgNoGuard;
			cfgNoGuard.waterBlockExclude = false;
			CameraModel::Fitter fUnguarded(cfgNoGuard);

			SyntheticGrid gFull(32, 20);
			SyntheticGrid gBoatOnly(32, 20);
			CameraModel::CameraMotion lastProtected, lastBoatOnly;
			for (uint64_t s = 1; s <= 4; ++s)
			{
				for (int by = 0; by < gFull.gh; ++by)
					for (int bx = 0; bx < gFull.gw; ++bx)
					{
						const size_t i = size_t(by) * gFull.gw + bx;
						const bool boat = (by >= 7 && by < 13 && bx >= 8 && bx < 24);   // 96 / 640 = 15%
						if (boat)
						{
							gFull.fx[i] = -6.0f;
							gFull.fy[i] = 2.0f;
							gFull.ft[i] = 1.0f;

							gBoatOnly.fx[i] = -6.0f;
							gBoatOnly.fy[i] = 2.0f;
							gBoatOnly.ft[i] = 1.0f;
						}
						else
						{
							WaterRipple(s, bx, by, gFull.fx[i], gFull.fy[i]);
							gFull.ft[i] = 1.0f;

							// Same boat blocks alone (simulating water stripped WITHOUT the remaining-rigid-support guard).
							gBoatOnly.fx[i] = 0.0f;
							gBoatOnly.fy[i] = 0.0f;
							gBoatOnly.ft[i] = 0.0f;
						}
					}
				lastProtected = fProtected.Fit(gFull.Input(s));
				lastBoatOnly = fUnguarded.Fit(gBoatOnly.Input(s));
			}

			// Rule 3 Same-Input Negative Control: without the remaining-rigid-support guard, feeding the exact
			// same 15% moving boat hull blocks to RANSAC produces a confident false lock onto boat velocity!
			Assert::IsTrue(CameraLink::Usable(lastBoatOnly), L"without remaining-rigid-support guard, RANSAC locks onto 15% boat");
			Assert::IsTrue(lastBoatOnly.reason == CameraModel::Reason::Ok, L"unguarded boat-only fit reports Reason::Ok");
			Assert::AreEqual(-6.0, lastBoatOnly.params.h[2], 0.25, L"unguarded fit locks onto boat vx");
			Assert::AreEqual(2.0, lastBoatOnly.params.h[5], 0.25, L"unguarded fit locks onto boat vy");

			// Protected path: water is excluded, and the remaining-rigid-support guard demotes the 15% boat cleanly.
			Assert::IsTrue(lastProtected.signals.waterExcludedShare > 0.70, L"majority water excluded");
			Assert::IsFalse(CameraLink::Usable(lastProtected), L"85% water + 15% moving boat must never be usable");
			Assert::IsTrue(lastProtected.reason == CameraModel::Reason::Ambiguous, L"demoted to Reason::Ambiguous");
			Assert::IsTrue((lastProtected.verdictFlags & CameraModel::kVerdictDynamicTexture) != 0,
				L"verdictFlags carries kVerdictDynamicTexture");
			Assert::IsTrue(lastProtected.confidence < 0.5, L"demoted confidence stays strictly below 0.5");
		}

		TEST_METHOD(PureWaterSceneExcludesIncoherentBlocksAndNeverReportsConfidentCamera)
		{
			CameraModel::Config cfg;
			cfg.waterBlockExclude = true;
			CameraModel::Fitter fitter(cfg);

			SyntheticGrid g(32, 18);
			for (uint64_t s = 1; s <= 4; ++s)
			{
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
						WaterRipple(s, bx, by, g.fx[size_t(by) * g.gw + bx], g.fy[size_t(by) * g.gw + bx]);
				const auto r = fitter.Fit(g.Input(s));
				const bool usable = r.valid && r.confidence >= 0.5;
				Assert::IsFalse(usable, L"100% chaotic water must never produce a confident camera model");
				if (s >= 2)
					Assert::IsTrue(r.signals.waterExcludedShare >= 0.80, L"majority of pure-water blocks excluded");
			}
		}

		TEST_METHOD(C4SignalsAndShearDipoleOverfitGuard)
		{
			// (a) Verify rawShare stays unsaturated (< 1.0) at 0.60 true inlier fraction while inlierShare saturates at 1.0,
			// and verify dipoleTB / dipoleLR are populated on CameraMotion::Signals.
			{
				CameraModel::Fitter fitter;
				SyntheticGrid gTB(32, 20);
				for (int by = 0; by < gTB.gh; ++by)
					for (int bx = 0; bx < gTB.gw; ++bx)
					{
						const size_t i = size_t(by) * gTB.gw + bx;
						if (by < 12)   // 12 / 20 = exact 60% rigid camera pan
						{
							gTB.fx[i] = 6.0f;
							gTB.fy[i] = 0.0f;
						}
						else           // 40% scattered rightward bottom dipole (no single competing layer)
						{
							const int m = (bx + by) % 3;
							gTB.fx[i] = 9.0f;
							gTB.fy[i] = (m == 0) ? 4.0f : (m == 1 ? -4.0f : 8.0f);
						}
					}
				const CameraModel::CameraMotion rTB = fitter.Fit(gTB.Input(1));
				Assert::IsTrue(rTB.valid, L"60% pan fit is valid");
				Assert::AreEqual(0.60, rTB.signals.rawShare, 0.02, L"rawShare reports exact unsaturated 0.60 inlier fraction");
				Assert::IsTrue(rTB.signals.rawShare < 1.0, L"rawShare is strictly unsaturated (< 1.0) at 60% inliers");
				Assert::AreEqual(1.0, rTB.signals.inlierShare, 1e-9, L"ramped inlierShare saturates at 1.0 above inlierShareHi (0.55)");
				Assert::IsTrue(rTB.signals.dipoleTB > 0.75, L"top-bottom signed residual dipole populated (> absThr)");
				Assert::IsTrue(rTB.signals.dipoleLR < 0.15, L"left-right dipole stays near zero on symmetric rows");
				Assert::AreEqual(0.0, rTB.signals.shearEnergy, 1e-12, L"Translation model reports zero shearEnergy");
			}

			// Verify dipoleLR is populated symmetrically on a left-vs-right 60%/40% dipole field.
			{
				CameraModel::Fitter fitter;
				SyntheticGrid gLR(20, 20);
				for (int by = 0; by < gLR.gh; ++by)
					for (int bx = 0; bx < gLR.gw; ++bx)
					{
						const size_t i = size_t(by) * gLR.gw + bx;
						if (bx < 12)   // 12 / 20 = exact 60% rigid pan on left
						{
							gLR.fx[i] = 6.0f;
							gLR.fy[i] = 0.0f;
						}
						else           // 40% scattered downward dipole on right
						{
							const int m = (bx + by) % 3;
							gLR.fx[i] = (m == 0) ? 10.0f : (m == 1 ? 2.0f : 14.0f);
							gLR.fy[i] = 3.0f;
						}
					}
				const CameraModel::CameraMotion rLR = fitter.Fit(gLR.Input(1));
				Assert::IsTrue(rLR.valid, L"left-right 60% pan fit is valid");
				Assert::AreEqual(0.60, rLR.signals.rawShare, 0.02, L"rawShare unsaturated 0.60 on left-right split");
				Assert::AreEqual(1.0, rLR.signals.inlierShare, 1e-9, L"inlierShare saturated 1.0 on left-right split");
				Assert::IsTrue(rLR.signals.dipoleLR > 0.75, L"left-right signed residual dipole populated (> absThr)");
				Assert::IsTrue(rLR.signals.dipoleTB < 0.15, L"top-bottom dipole stays near zero on symmetric columns");
			}

			// (b) the removed C4 shear-dipole guard (ported from r2/fix-camera 94d4b2846 + 1757b900c; H1 / R-L1, camera audit
			// 2026-11-28: the old test certified the WRONG model; owner 2026-11-28 15:00: the shear guard stays REMOVED). The top 50 %
			// is a TRUE camera with horizontal shear (dx = 2 + 0.015*(y + 80), dy = 0; rawShare 0.50 < inlierShareHi; Affine
			// shearEnergy ~ 1.82 px > absThr 0.75 px); the bottom half is water / movers far from it. Truth is the shear field, so the
			// answer is judged by its ERROR against that truth over the true-camera half, not by its type:
			//  * the ladder's Affine stands and reproduces the true shear exactly (the removed C4 guard stepped back to Similarity
			//    here: 1.04 px error over the true-camera half).
			//  * negative control (zero-mean symmetric bottom outliers): Affine with populated shearEnergy, as before.
			{
				SyntheticGrid gDipole(32, 20);
				SyntheticGrid gNoDipole(32, 20);
				for (int by = 0; by < gDipole.gh; ++by)
					for (int bx = 0; bx < gDipole.gw; ++bx)
					{
						const size_t i = size_t(by) * gDipole.gw + bx;
						double cx = 0.0, cy = 0.0;
						CameraModel::BlockCentre(bx, by, gDipole.blockSize, gDipole.pic, &cx, &cy);
						if (by < 10)   // exact 50% top half (y < 0)
						{
							const float sx = static_cast<float>(2.0 + 0.015 * (cy + 80.0));
							gDipole.fx[i] = sx;
							gDipole.fy[i] = 0.0f;
							gNoDipole.fx[i] = sx;
							gNoDipole.fy[i] = 0.0f;
						}
						else           // exact 50% bottom half (y >= 0)
						{
							const int m3 = (bx + by) % 3;
							gDipole.fx[i] = 10.0f;
							gDipole.fy[i] = (m3 == 0) ? -5.0f : (m3 == 1 ? 5.0f : 10.0f);

							const float ox = ((bx & 1) != 0) ? 12.0f : -12.0f;
							const float oy = ((by & 1) != 0) ? 12.0f : -12.0f;
							gNoDipole.fx[i] = 2.0f + ox;
							gNoDipole.fy[i] = oy;
						}
					}

				CameraModel::Fitter fDipole, fNoDipole;
				const CameraModel::CameraMotion rDipole = fDipole.Fit(gDipole.Input(1));
				const CameraModel::CameraMotion rNoDipole = fNoDipole.Fit(gNoDipole.Input(1));
				// Max error of a record against the true shear over the true-camera (top) half.
				auto topHalfErr = [&](const CameraModel::CameraMotion& m)
				{
					double e = 0.0;
					for (int by = 0; by < 10; ++by)
						for (int bx = 0; bx < gDipole.gw; ++bx)
						{
							double cx = 0.0, cy = 0.0;
							CameraModel::BlockCentre(bx, by, gDipole.blockSize, gDipole.pic, &cx, &cy);
							const double* h = m.params.h;
							const double w = h[6] * cx + h[7] * cy + h[8];
							const double dx = (h[0] * cx + h[1] * cy + h[2]) / w - cx;
							const double dy = (h[3] * cx + h[4] * cy + h[5]) / w - cy;
							e = (std::max)(e, std::hypot(dx - (2.0 + 0.015 * (cy + 80.0)), dy));
						}
					return e;
				};

				// Negative control (same top-50% shear without bottom dipole): Affine wins and populates shearEnergy > 1.0.
				Assert::IsTrue(rNoDipole.valid, L"no-dipole shear fit is valid");
				Assert::IsTrue(rNoDipole.params.type == CameraModel::ModelType::Affine,
					L"without bottom dipole, Affine legitimately wins the model ladder");
				Assert::IsTrue(rNoDipole.signals.shearEnergy > 1.0,
					L"Affine shearEnergy is populated (> 1.0 px) on CameraMotion::Signals");
				Assert::IsTrue(rNoDipole.signals.dipoleTB < 0.5, L"zero-mean bottom outliers produce low dipoleTB");
				Assert::IsTrue(rNoDipole.signals.rawShare <= 0.52, L"rawShare stays below inlierShareHi (0.55)");

				// The true camera, judged against truth.
				Assert::IsTrue(rDipole.valid, L"dipole shear fit is valid");
				Assert::IsTrue(topHalfErr(rDipole) < 0.05, L"the fit reproduces the true shear over the true-camera half (< 0.05 px)");
				Assert::IsTrue(rDipole.signals.shearEnergy > 1.0, L"the true shear is kept (Affine / Homography)");
				Assert::IsTrue(rDipole.signals.dipoleTB > 0.75,
					L"the record's (all-sample) dipole signal still reports the half-frame dipole");
				Assert::IsTrue(rDipole.signals.rawShare < 0.55, L"rawShare is below inlierShareHi");
			}
		}

		TEST_METHOD(CameraSmootherLooInnovationFlagsSingleFrameSpike)
		{
			// 5 frames: frames 1, 2, 4, 5 are a smooth pan (4.0, 0.0); frame 3 has a +6.0 px single-frame water spike (10.0, 0.0).
			CameraLink::CameraSmoother smoother(2);
			CameraModel::FixedLagSmoother naiveSmoother(2);
			for (uint64_t seq = 1; seq <= 5; ++seq)
			{
				const double tx = (seq == 3) ? 10.0 : 4.0;
				auto rec = MakePanMotion(seq, tx, 0.0);
				smoother.Push(rec);
				naiveSmoother.Push(*rec);
			}

			CameraLink::SmoothQueryResult q3;
			Assert::IsTrue(smoother.Query(3, q3), L"Query(3) succeeds");
			Assert::IsTrue(q3.haveLoo, L"Query(3) computes LOO innovation from usable neighbours 2 and 4");
			Assert::IsTrue(q3.looSpikeFlagged, L"Query(3) flags the +6.0 px single-frame spike");
			Assert::IsTrue(q3.looInnovationPx > 3.0, L"Query(3) reports looInnovationPx > 3.0 px");
			Assert::AreEqual(6.0, q3.looInnovationPx, 1e-6, L"LOO innovation equals exact 6.0 px spike magnitude");
			Assert::IsTrue(smoother.Counters().looSpikes.load() >= 1u, L"looSpikes counter incremented visibly");
			Assert::IsTrue(q3.smoothed && q3.record != nullptr, L"Query(3) returns smoothed substituted record");
			const double smoothErr = std::fabs(q3.record->smoothedParams.h[2] - 4.0);
			const double rawErr = std::fabs(10.0 - 4.0);
			Assert::IsTrue(smoothErr < rawErr, L"smoothed output is strictly closer to (4.0, 0.0) than raw (10.0, 0.0) spike");
			Assert::AreEqual(4.0, q3.record->smoothedParams.h[2], 1e-6, L"LOO substitution eliminates the single-frame spike");
			Assert::AreEqual(0.0, q3.record->smoothedParams.h[5], 1e-6, L"pan Y remains 0.0");

			// Rule 3 Same-Input Negative Control 1 (unprotected naive triangular smoother on the exact same 5 frames):
			// Without LOO spike substitution, centre-frame self-attenuation leaves a +2.0 px residual spike (6.0 vs 4.0).
			CameraModel::Params naiveSp;
			Assert::IsTrue(naiveSmoother.Smoothed(3, naiveSp), L"naive FixedLagSmoother produces smoothed frame 3");
			Assert::IsTrue(std::fabs(naiveSp.h[2] - 4.0) > 1.5,
				L"naive triangular smoothing without LOO leaves > 1.5 px spike residual (exact 2.0 px)");

			// Rule 3 Negative Control 2: clean smooth pan (4.0, 0.0) on frames 1..5 never false-flags frame 2 or frame 3.
			CameraLink::CameraSmoother cleanSmoother(2);
			for (uint64_t seq = 1; seq <= 5; ++seq)
				cleanSmoother.Push(MakePanMotion(seq, 4.0, 0.0));
			CameraLink::SmoothQueryResult qClean2, qClean3;
			Assert::IsTrue(cleanSmoother.Query(2, qClean2), L"clean Query(2) succeeds");
			Assert::IsTrue(qClean2.haveLoo, L"clean frame 2 has symmetric usable neighbours 1 and 3");
			Assert::IsFalse(qClean2.looSpikeFlagged, L"clean frame 2 has looSpikeFlagged == false");
			Assert::AreEqual(0.0, qClean2.looInnovationPx, 1e-6, L"clean frame 2 has zero LOO innovation");
			Assert::IsTrue(cleanSmoother.Query(3, qClean3), L"clean Query(3) succeeds");
			Assert::IsTrue(qClean3.haveLoo && !qClean3.looSpikeFlagged, L"clean frame 3 has looSpikeFlagged == false");
			Assert::AreEqual<uint64_t>(0u, cleanSmoother.Counters().looSpikes.load(), L"clean pan records zero LOO spikes");

			// Rule 3 Negative Control 3: in a 6-frame stream with a single spike at frame 4, clean frame 2
			// (whose neighbours 1 and 3 are clean) has looSpikeFlagged == false while spiked frame 4 is flagged.
			CameraLink::CameraSmoother streamSmoother(2);
			for (uint64_t seq = 1; seq <= 6; ++seq)
				streamSmoother.Push(MakePanMotion(seq, (seq == 4) ? 10.0 : 4.0, 0.0));
			CameraLink::SmoothQueryResult qStream2, qStream4;
			Assert::IsTrue(streamSmoother.Query(2, qStream2), L"stream Query(2) succeeds");
			Assert::IsTrue(qStream2.haveLoo && !qStream2.looSpikeFlagged,
				L"in-stream clean frame 2 has looSpikeFlagged == false");
			Assert::IsTrue(streamSmoother.Query(4, qStream4), L"stream Query(4) succeeds");
			Assert::IsTrue(qStream4.haveLoo && qStream4.looSpikeFlagged && qStream4.looInnovationPx > 3.0,
				L"in-stream spiked frame 4 is flagged");
			Assert::AreEqual(4.0, qStream4.record->smoothedParams.h[2], 1e-6,
				L"in-stream spiked frame 4 is cleanly substituted to (4.0, 0.0)");
		}

		TEST_METHOD(CameraSmootherLooSpikesCountsOnlyWhenSubstitutedNotOnShortWindow)
		{
			// Lead = 2: push frames 1, 2, 3 (spike +6.0 px), 4 (so immediate neighbours 2 and 4 exist for LOO
			// detection, while frame 5 = seq + 2 has NOT arrived yet -> causalWindowShort == true, smoothed == false).
			CameraLink::CameraSmoother smoother(2);
			CameraLink::CameraSmoother lead1Smoother(1);
			Assert::AreEqual(2, smoother.EffectiveLead(), L"effective lead is 2");
			Assert::AreEqual(1, lead1Smoother.EffectiveLead(), L"control smoother effective lead is 1");

			for (uint64_t seq = 1; seq <= 4; ++seq)
			{
				const double tx = (seq == 3) ? 10.0 : 4.0;
				auto rec = MakePanMotion(seq, tx, 0.0);
				smoother.Push(rec);
				lead1Smoother.Push(rec);
			}

			// 1. Query seq = 3 BEFORE frame 5 arrives: LOO detects the +6.0 px spike, but because the lead = 2
			// window is still short (causalWindowShort == true, smoothed == false), substitution has NOT occurred
			// and Counters().looSpikes MUST remain 0 (not incremented prematurely).
			CameraLink::SmoothQueryResult qShort;
			Assert::IsTrue(smoother.Query(3, qShort), L"short-window Query(3) succeeds with causal fallback");
			Assert::IsTrue(qShort.haveLoo, L"short-window Query(3) computes LOO from neighbours 2 and 4");
			Assert::IsTrue(qShort.looSpikeFlagged, L"short-window Query(3) flags the +6.0 px spike");
			Assert::AreEqual(6.0, qShort.looInnovationPx, 1e-6, L"short-window Query(3) reports exact 6.0 px LOO innovation");
			Assert::IsFalse(qShort.smoothed, L"short-window Query(3) is not smoothed yet");
			Assert::IsTrue(qShort.causalWindowShort, L"short-window Query(3) reports causalWindowShort == true");
			Assert::IsNotNull(qShort.record.get(), L"short-window Query(3) returns causal record");
			Assert::IsFalse(qShort.record->smoothed, L"short-window causal record is not marked smoothed");
			Assert::AreEqual(10.0, CameraLink::ActiveParams(*qShort.record).h[2], 1e-6,
				L"short-window causal record preserves raw un-substituted spike");
			Assert::AreEqual<uint64_t>(0u, smoother.Counters().looSpikes.load(),
				L"looSpikes counter must stay 0 while causalWindowShort prevents substitution");
			Assert::AreEqual<uint64_t>(1u, smoother.Counters().causalWindowShort.load(),
				L"causalWindowShort counter incremented visibly");
			Assert::AreEqual<uint64_t>(0u, smoother.Counters().smoothed.load(),
				L"smoothed counter remains 0 while window is short");

			// Same-input control (exact same 4 frames 1..4 with lead = 1, where window [2, 3, 4] IS complete):
			// proves the exact same input immediately triggers substitution and increments looSpikes to 1 when not short.
			CameraLink::SmoothQueryResult qLead1;
			Assert::IsTrue(lead1Smoother.Query(3, qLead1), L"lead=1 Query(3) succeeds on frames 1..4");
			Assert::IsTrue(qLead1.smoothed && !qLead1.causalWindowShort,
				L"lead=1 window [2, 3, 4] is complete on frames 1..4");
			Assert::IsTrue(qLead1.haveLoo && qLead1.looSpikeFlagged,
				L"lead=1 flags the exact same +6.0 px spike");
			Assert::IsNotNull(qLead1.record.get(), L"lead=1 returns substituted record");
			Assert::AreEqual(4.0, qLead1.record->smoothedParams.h[2], 1e-6,
				L"lead=1 substitutes the spike to 4.0 px immediately");
			Assert::AreEqual<uint64_t>(1u, lead1Smoother.Counters().looSpikes.load(),
				L"lead=1 increments looSpikes strictly once upon substitution");

			// 2. Push frame 5 to complete the lead = 2 window and re-query seq = 3:
			// substitution now occurs cleanly and Counters().looSpikes increments strictly once (1, NOT 2).
			smoother.Push(MakePanMotion(5, 4.0, 0.0));
			CameraLink::SmoothQueryResult qFull;
			Assert::IsTrue(smoother.Query(3, qFull), L"full-window Query(3) succeeds after frame 5 arrives");
			Assert::IsTrue(qFull.smoothed, L"full-window Query(3) is smoothed");
			Assert::IsFalse(qFull.causalWindowShort, L"full-window Query(3) clears causalWindowShort");
			Assert::IsTrue(qFull.haveLoo, L"full-window Query(3) has LOO");
			Assert::IsTrue(qFull.looSpikeFlagged, L"full-window Query(3) flags the spike");
			Assert::AreEqual(6.0, qFull.looInnovationPx, 1e-6, L"full-window Query(3) reports 6.0 px LOO innovation");
			Assert::IsNotNull(qFull.record.get(), L"full-window Query(3) returns substituted record");
			Assert::IsTrue(qFull.record->smoothed, L"full-window record is marked smoothed");
			Assert::AreEqual(4.0, qFull.record->smoothedParams.h[2], 1e-6,
				L"full-window Query(3) substitutes spike to 4.0 px");
			Assert::AreEqual(0.0, qFull.record->smoothedParams.h[5], 1e-6,
				L"full-window Query(3) keeps pan Y at 0.0 px");
			Assert::AreEqual(4.0, CameraLink::ActiveParams(*qFull.record).h[2], 1e-6,
				L"ActiveParams reflects substituted 4.0 px motion");
			Assert::AreEqual<uint64_t>(1u, smoother.Counters().looSpikes.load(),
				L"looSpikes counted strictly once upon substitution (NOT double-counted as 2)");
			Assert::AreEqual<uint64_t>(1u, smoother.Counters().smoothed.load(),
				L"smoothed counter incremented once on full-window query");
			Assert::AreEqual<uint64_t>(1u, smoother.Counters().causalWindowShort.load(),
				L"causalWindowShort counter remains 1 from the earlier short-window query");
		}

		// Owner CE-WATER refinement (a): short motion-advected water persistence (time-domain OnePole decay,
		// zero per-frame scratch reallocation) keeps a momentary coherent wave crest flagged, decays back
		// to rigid after > 0.173 s, and resets immediately on scene cut.
		TEST_METHOD(MotionAdvectedWaterPersistenceHoldsWaveCrestAndResetsOnCut)
		{
			SyntheticGrid g(32, 20);
			const int waterStartRow = 8;
			CameraModel::DynTextureExcludeConfig cfgPersist;
			CameraModel::DynTextureExcludeConfig cfgNoPersist;
			cfgNoPersist.persistenceSeconds = 0.0;   // NC: without persistence

			CameraModel::DynTextureState statePersist, stateNoPersist, stateCut;
			std::vector<uint8_t> maskPersist, maskNoPersist, maskCut;

			auto fillWaterWithPan = [&](uint64_t seq) {
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						if (by >= waterStartRow)
						{
							float rx = 0.0f, ry = 0.0f;
							WaterRipple(seq, bx, by, rx, ry);
							g.fx[i] = 16.0f + rx;   // 1-block horizontal pan + choppy water
							g.fy[i] = ry;
						}
						else
						{
							g.fx[i] = 16.0f;
							g.fy[i] = 0.0f;
						}
					}
			};

			// Frames 1..2: active choppy water under 1-block pan seeds waterProb = 1.0 on water blocks.
			const uint8_t* scratchPtrAfter1 = nullptr;
			for (uint64_t s = 1; s <= 2; ++s)
			{
				fillWaterWithPan(s);
				const CameraModel::PairInput in = g.Input(s);
				CameraModel::ComputeWaterExclusionMask(cfgPersist, in, statePersist, 0.25, maskPersist);
				CameraModel::RecordRawFieldForWaterExclusion(in, statePersist);
				CameraModel::ComputeWaterExclusionMask(cfgNoPersist, in, stateNoPersist, 0.25, maskNoPersist);
				CameraModel::RecordRawFieldForWaterExclusion(in, stateNoPersist);
				CameraModel::ComputeWaterExclusionMask(cfgPersist, in, stateCut, 0.25, maskCut);
				CameraModel::RecordRawFieldForWaterExclusion(in, stateCut);
				if (s == 1)
					scratchPtrAfter1 = statePersist.scratchValid.data();
				else
					Assert::IsTrue(statePersist.scratchValid.data() == scratchPtrAfter1,
						L"POD1-M7: ComputeWaterExclusionMask reuses hoisted scratchValid without reallocating");
			}

			// Frame 3: momentary coherent wave crest (entire grid briefly matches rigid pan (16, 0), zero curvature).
			for (size_t i = 0; i < g.fx.size(); ++i) { g.fx[i] = 16.0f; g.fy[i] = 0.0f; }
			const CameraModel::PairInput crest3 = g.Input(3);
			const auto stPersist3 = CameraModel::ComputeWaterExclusionMask(cfgPersist, crest3, statePersist, 0.25, maskPersist);
			CameraModel::RecordRawFieldForWaterExclusion(crest3, statePersist);
			const auto stNoPersist3 = CameraModel::ComputeWaterExclusionMask(cfgNoPersist, crest3, stateNoPersist, 0.25, maskNoPersist);

			Assert::IsTrue(stPersist3.excluded > 250,
				L"motion-advected persistence keeps momentarily coherent water blocks flagged across wave crest");
			// Verify motion advection moved the water sheet +1 block right (bx=0 came from off-screen so unflagged; bx>=1 flagged).
			Assert::AreEqual<uint8_t>(1u, maskPersist[size_t(12) * g.gw + 10],
				L"interior wave-crest block stays flagged via motion-advected water probability");
			Assert::AreEqual<uint8_t>(0u, maskPersist[size_t(4) * g.gw + 10],
				L"rigid shoreline block never gets falsely flagged by water persistence");

			// Negative Control 1 (same input, persistence disabled): crest immediately drops to 0 excluded.
			Assert::AreEqual(0, stNoPersist3.excluded,
				L"NC: without persistence, momentary coherent wave crest immediately flips back to rigid");

			// Negative Control 2 (same input, scene cut): persistence resets immediately on cut.
			CameraModel::PairInput cutIn = crest3;
			cutIn.cut = true;
			const auto stCut3 = CameraModel::ComputeWaterExclusionMask(cfgPersist, cutIn, stateCut, 0.25, maskCut);
			Assert::AreEqual(0, stCut3.excluded,
				L"NC: scene cut immediately clears water persistence (zero bleed into new shot)");

			// Sustained calm beyond half-life (tau * ln(2) ~= 0.173 s -> 5 frames = 0.208 s at 24 fps) clears back to rigid.
			CameraModel::WaterExcludeStats stLate;
			for (uint64_t s = 4; s <= 7; ++s)
			{
				const CameraModel::PairInput calm = g.Input(s);
				stLate = CameraModel::ComputeWaterExclusionMask(cfgPersist, calm, statePersist, 0.25, maskPersist);
				CameraModel::RecordRawFieldForWaterExclusion(calm, statePersist);
			}
			Assert::AreEqual(0, stLate.excluded,
				L"water persistence decays below 0.5 and clears back to rigid after > 0.173 s of sustained calm");
		}

		// Owner CE-WATER refinement (b): 3x3 cell-grid neighbor fill closes lone rigid islands (>= 6/8 flagged
		// valid neighbors), preserves <= 5/8 shoreline cells, and never bleeds from blanked/active-rect borders.
		TEST_METHOD(ThreeByThreeNeighborFillClosesOceanIslandWithoutBorderBleed)
		{
			SyntheticGrid g(20, 16);
			// Active picture leaves a 2-block blanked letterbox/pillarbox border: valid bx in [2..17], by in [2..13].
			g.pic = { 2 * 16, 2 * 16, 18 * 16, 14 * 16 };

			// Build checkerboard +-8 px water inside active picture, then carve exact zero-curvature test islands:
			//  1. (10, 8): 8/8 flagged neighbors -> MUST be filled.
			//  2. (5, 8):  6/8 flagged neighbors (U=(5,7) and D=(5,9) calm, 6 others flagged) -> MUST be filled.
			//  3. (14, 4): 5/8 flagged neighbors (L, R, and 3 diagonals flagged; U, D, and 1 diag calm) -> MUST stay unflagged (NC).
			//  4. (10, 2): top active-picture border row (by=1 is blanked outside pic; 5 in-pic neighbors flagged) -> MUST stay unflagged (NC).
			for (int by = 0; by < g.gh; ++by)
				for (int bx = 0; bx < g.gw; ++bx)
				{
					const size_t i = size_t(by) * g.gw + bx;
					g.fx[i] = (((bx + by) & 1) != 0) ? 8.0f : -8.0f;
					g.fy[i] = 0.0f;
				}
			auto setVec = [&](int bx, int by, float vx, float vy) {
				const size_t i = size_t(by) * g.gw + bx;
				g.fx[i] = vx;
				g.fy[i] = vy;
			};

			// Island 1 at (10, 8): 8/8 flagged neighbors, zero curvature at (10, 8).
			setVec(10, 8, 0.0f, 0.0f);
			setVec(9, 8, 8.0f, 0.0f);
			setVec(11, 8, -8.0f, 0.0f);
			setVec(10, 7, 0.0f, 8.0f);
			setVec(10, 9, 0.0f, -8.0f);

			// Island 2 at (5, 8): exactly 6/8 flagged neighbors (4 diagonals + L + R), zero curvature at (5, 8).
			setVec(5, 8, 0.0f, 0.0f);
			setVec(5, 7, 0.0f, 0.0f);
			setVec(5, 9, 0.0f, 0.0f);
			setVec(5, 6, 0.0f, 0.0f);
			setVec(5, 10, 0.0f, 0.0f);
			setVec(4, 8, 8.0f, 0.0f);
			setVec(6, 8, -8.0f, 0.0f);
			setVec(4, 7, -8.0f, 0.0f);
			setVec(6, 7, 8.0f, 0.0f);
			setVec(4, 9, -8.0f, 0.0f);
			setVec(6, 9, 8.0f, 0.0f);

			// NC 1 at (14, 4): exact zero-curvature cell with 5/8 flagged neighbors and 3 zero-curvature calm neighbors
			// (14,3), (15,3), (14,5): each of the 3 calm neighbors has balanced opposing cardinal neighbours (avg == 0).
			setVec(14, 4, 0.0f, 0.0f);
			setVec(13, 4, 8.0f, 0.0f);
			setVec(15, 4, -8.0f, 0.0f);
			setVec(14, 3, 0.0f, 0.0f);
			setVec(15, 3, 0.0f, 0.0f);
			setVec(16, 3, 0.0f, 0.0f);
			setVec(13, 3, -8.0f, 0.0f);
			setVec(14, 2, 8.0f, 0.0f);
			setVec(15, 2, 8.0f, 0.0f);
			setVec(14, 5, 0.0f, 0.0f);
			setVec(14, 6, 0.0f, 0.0f);
			setVec(13, 5, -8.0f, 0.0f);
			setVec(15, 5, 8.0f, 0.0f);
			setVec(16, 4, 8.0f, 0.0f);
			setVec(16, 5, -8.0f, 0.0f);
			// Neighbors of (14, 4): flagged = (13,3), (13,4), (15,4), (13,5), (15,5) -> 5/8; calm = (14,3), (15,3), (14,5).

			// NC 2 at (10, 2): top active-picture edge (by=1 is outside active picture rect); L=(+8,0), R=(-8,0) -> curv == 0.
			setVec(10, 2, 0.0f, 0.0f);
			setVec(9, 2, 8.0f, 0.0f);
			setVec(11, 2, -8.0f, 0.0f);

			const CameraModel::PairInput in = g.Input(1);
			CameraModel::DynTextureExcludeConfig cfgFill, cfgNoFill;
			cfgNoFill.neighborFillMin = 0;   // NC: disable 3x3 fill

			CameraModel::DynTextureState stFill, stNoFill;
			std::vector<uint8_t> maskFill, maskNoFill;
			CameraModel::ComputeWaterExclusionMask(cfgFill, in, stFill, 0.25, maskFill);
			CameraModel::ComputeWaterExclusionMask(cfgNoFill, in, stNoFill, 0.25, maskNoFill);

			// Verify Pass-1 baseline (no fill): islands are genuinely unflagged without the 3x3 pass.
			Assert::AreEqual<uint8_t>(0u, maskNoFill[size_t(8) * g.gw + 10], L"NC: 8/8 island is unflagged without 3x3 fill");
			Assert::AreEqual<uint8_t>(0u, maskNoFill[size_t(8) * g.gw + 5], L"NC: 6/8 island is unflagged without 3x3 fill");

			// With 3x3 fill enabled: >= 6/8 islands are filled; <= 5/8 and active-rect edge cells stay unflagged.
			Assert::AreEqual<uint8_t>(1u, maskFill[size_t(8) * g.gw + 10], L"8/8 surrounded ocean island gets filled");
			Assert::AreEqual<uint8_t>(1u, maskFill[size_t(8) * g.gw + 5], L"6/8 surrounded ocean island gets filled");
			Assert::AreEqual<uint8_t>(0u, maskFill[size_t(4) * g.gw + 14], L"NC: <= 5/8 neighbors stays unflagged");
			Assert::AreEqual<uint8_t>(0u, maskFill[size_t(2) * g.gw + 10], L"NC: active-picture border cell never bleeds from blanking");
			Assert::AreEqual<uint8_t>(0u, maskFill[size_t(1) * g.gw + 10], L"blanked cell outside active picture stays unflagged");
		}

		// Owner CE-WATER refinement (c): 2x2 spatial covariance eigenvalue ratio (lambdaMin / lambdaMax) steps down
		// a thin horizontal skyline strip from 8-DOF perspective homography to 4-DOF Similarity / 2-DOF Translation
		// so corners never swing > 1.5 px, while a full 2D-spread rigid scene keeps 8-DOF Homography.
		TEST_METHOD(SpatialSpreadLeverageCheckStepsDownThinStripAndKeepsFull2DHomography)
		{
			auto maxCornerErrAgainstPan = [](const CameraModel::Params& p, const CameraModel::Rect& pic, double tx, double ty) {
				const double hw = 0.5 * pic.Width(), hh = 0.5 * pic.Height();
				const double cx[4] = { -hw, hw, hw, -hw };
				const double cy[4] = { -hh, -hh, hh, hh };
				double worst = 0.0;
				for (int k = 0; k < 4; ++k)
				{
					double dx = 0.0, dy = 0.0;
					CameraModel::Displacement(p, cx[k], cy[k], &dx, &dy);
					worst = std::max(worst, std::hypot(dx - tx, dy - ty));
				}
				return worst;
			};

			// 1. Thin horizontal skyline strip (rows 8..11 of 20 = 20% height, straddling horizon so all 4 quadrants
			//    are populated, lambdaMin/lambdaMax = 0.04 < 1/9) carrying subtle perspective noise within 3*prec on
			//    the strip that extrapolates to > 3 px corner swing under 8-DOF Homography.
			{
				SyntheticGrid g(32, 20);
				CameraModel::Params pert = CameraModel::IdentityParams(CameraModel::ModelType::Homography);
				pert.h[2] = 6.0;
				pert.h[7] = 8e-5;   // <= 0.48 px on rows 8..11 (|y| <= 24), extrapolates to ~3.3 px at y = +-160
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						if (by >= 8 && by <= 11)
						{
							double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
							CameraModel::BlockCentre(bx, by, g.blockSize, g.pic, &x, &y);
							CameraModel::Displacement(pert, x, y, &dx, &dy);
							g.fx[i] = static_cast<float>(dx);
							g.fy[i] = static_cast<float>(dy);
							g.ft[i] = 1.0f;
						}
						else
						{
							g.fx[i] = 0.0f;
							g.fy[i] = 0.0f;
							g.ft[i] = 0.0f;   // untrusted flat sky / flat ocean
						}
					}

				CameraModel::Config cfgOff, cfgOn;
				cfgOff.waterBlockExclude = false;
				cfgOn.waterBlockExclude = true;
				CameraModel::Fitter fOff(cfgOff), fOn(cfgOn);
				const CameraModel::PairInput in = g.Input(1);
				const CameraModel::CameraMotion rOff = fOff.Fit(in);
				const CameraModel::CameraMotion rOn = fOn.Fit(in);

				// Negative Control: without spatial-spread leverage check, 8-DOF Homography fits the 4-quadrant thin strip
				// and swings picture corners by > 1.5 px!
				Assert::IsTrue(rOff.valid && rOff.params.type == CameraModel::ModelType::Homography,
					L"NC: unprotected fitter chooses 8-DOF Homography on 4-quadrant thin strip");
				const double offCornerErr = maxCornerErrAgainstPan(rOff.params, g.pic, 6.0, 0.0);
				Assert::IsTrue(offCornerErr > 1.5,
					L"NC: unprotected 8-DOF Homography on noisy thin strip swings corners > 1.5 px");

				// Protected path: low lambdaMin/lambdaMax steps down to Similarity / Translation -> tight corners (< 0.5 px)!
				Assert::IsTrue(rOn.valid, L"protected thin-strip fit stays valid");
				Assert::IsTrue(rOn.params.type == CameraModel::ModelType::Similarity ||
					rOn.params.type == CameraModel::ModelType::Translation,
					L"low lambdaMin/lambdaMax steps down from 8-DOF Homography to Similarity or Translation");
				const double onCornerErr = maxCornerErrAgainstPan(rOn.params, g.pic, 6.0, 0.0);
				Assert::IsTrue(onCornerErr < 0.5,
					L"stepped-down Similarity/Translation keeps corner error strictly tight (< 0.5 px)");
			}

			// 2. Full 2D-spread rigid scene with true 8-DOF perspective homography keeps Homography under waterBlockExclude!
			{
				SyntheticGrid g(32, 20);
				CameraModel::Params trueHom = CameraModel::IdentityParams(CameraModel::ModelType::Homography);
				trueHom.h[2] = 6.0;
				trueHom.h[6] = 1.2e-4;
				trueHom.h[7] = 8e-5;
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = size_t(by) * g.gw + bx;
						double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
						CameraModel::BlockCentre(bx, by, g.blockSize, g.pic, &x, &y);
						CameraModel::Displacement(trueHom, x, y, &dx, &dy);
						g.fx[i] = static_cast<float>(dx);
						g.fy[i] = static_cast<float>(dy);
						g.ft[i] = 1.0f;
					}
				CameraModel::Config cfgOn;
				cfgOn.waterBlockExclude = true;
				CameraModel::Fitter fOn(cfgOn);
				const CameraModel::CameraMotion rHom = fOn.Fit(g.Input(1));
				Assert::IsTrue(CameraLink::Usable(rHom), L"full 2D-spread perspective scene is usable");
				Assert::AreEqual(0.0, rHom.signals.waterExcludedShare, 1e-12, L"smooth perspective field excludes zero blocks");
				Assert::IsTrue(rHom.params.type == CameraModel::ModelType::Homography,
					L"full 2D-spread rigid scene retains 8-DOF perspective Homography");
				const double cornerDiff = CameraModel::MaxCornerDifference(rHom.params, trueHom, g.pic)
					* std::hypot(g.pic.Width(), g.pic.Height());
				Assert::IsTrue(cornerDiff < 0.25, L"full 2D-spread Homography recovers exact corner motion");
			}
		}

		// Red-Team Spec 1: Choppy water persistence under large chaotic random jumps (+-12..24 px/frame)
		// verified BOTH with a panning+zooming prevCameraModel AND with prevCameraModel == nullptr (local 8-neighbour median),
		// plus same-input self-advection failure proof, persistence-off control, sustained-calm decay, and Fitter::Fit check.
		TEST_METHOD(ChoppyWaterPersistenceHoldsAcrossLargeChaoticJumpsWithAndWithoutModel)
		{
			SyntheticGrid g(32, 20);
			const int waterRowFirst = 8;
			const int waterRowLast = 13;   // 6-row choppy water channel bounded by rigid land rows [0..7] and [14..19]

			// Smooth zooming (1.02x) + panning (8.0, 1.5) Similarity camera model in pairSeconds units.
			CameraModel::Params camModel = CameraModel::IdentityParams(CameraModel::ModelType::Similarity);
			camModel.h[0] = 1.02; camModel.h[1] = 0.0;  camModel.h[2] = 8.0;
			camModel.h[3] = 0.0;  camModel.h[4] = 1.02; camModel.h[5] = 1.5;

			auto fillCameraField = [&]() {
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						double x = 0.0, y = 0.0, cdx = 0.0, cdy = 0.0;
						CameraModel::BlockCentre(bx, by, g.blockSize, g.pic, &x, &y);
						CameraModel::Displacement(camModel, x, y, &cdx, &cdy);
						const size_t i = size_t(by) * g.gw + bx;
						g.fx[i] = static_cast<float>(cdx);
						g.fy[i] = static_cast<float>(cdy);
						g.ft[i] = 1.0f;
					}
			};

			CameraModel::DynTextureExcludeConfig cfgPersist;
			CameraModel::DynTextureExcludeConfig cfgNoPersist;
			cfgNoPersist.persistenceSeconds = 0.0;

			CameraModel::DynTextureState stateWithModel, stateNullModel, stateNoPersist;
			std::vector<uint8_t> maskWithModel, maskNullModel, maskNoPersist;

			// Frame 1: calm camera-motion warmup establishes state.have (haveTemporal == true) so rigid land row 14
			// immediately bordering water row 13 verifies temporal coherence (temporalIncoh == false) when choppy water begins.
			fillCameraField();
			{
				const CameraModel::PairInput warmup1 = g.Input(1);
				ComputeWaterMaskWithPrevModel(cfgPersist, warmup1, stateWithModel, 0.25, maskWithModel, nullptr);
				CameraModel::RecordRawFieldForWaterExclusion(warmup1, stateWithModel);
				CameraModel::ComputeWaterExclusionMask(cfgPersist, warmup1, stateNullModel, 0.25, maskNullModel);
				CameraModel::RecordRawFieldForWaterExclusion(warmup1, stateNullModel);
				ComputeWaterMaskWithPrevModel(cfgNoPersist, warmup1, stateNoPersist, 0.25, maskNoPersist, nullptr);
				CameraModel::RecordRawFieldForWaterExclusion(warmup1, stateNoPersist);
			}

			// Frames 2..3: active choppy water with chaotic jumps in [12, 24] px/frame seeds waterProb = 1.0 on rows [8..13].
			for (uint64_t s = 2; s <= 3; ++s)
			{
				fillCameraField();
				for (int by = waterRowFirst; by <= waterRowLast; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						float jx = 0.0f, jy = 0.0f;
						ChoppyWaterJump(s, bx, by, g.blockSize, jx, jy);
						const double jMag = std::hypot(static_cast<double>(jx), static_cast<double>(jy));
						Assert::IsTrue(jMag >= 0.75 * g.blockSize - 1e-4 && jMag <= 1.5 * g.blockSize + 1e-4,
							L"choppy jump magnitude stays strictly in derived [0.75, 1.5] * blockSize = [12, 24] px");
						const size_t i = size_t(by) * g.gw + bx;
						g.fx[i] += jx;
						g.fy[i] += jy;
					}

				const CameraModel::PairInput in = g.Input(s);
				ComputeWaterMaskWithPrevModel(cfgPersist, in, stateWithModel, 0.25, maskWithModel, &camModel);
				CameraModel::RecordRawFieldForWaterExclusion(in, stateWithModel);

				// Explicit 5-argument call exercises default prevCameraModel == nullptr (local 8-neighbour median advection).
				CameraModel::ComputeWaterExclusionMask(cfgPersist, in, stateNullModel, 0.25, maskNullModel);
				CameraModel::RecordRawFieldForWaterExclusion(in, stateNullModel);

				ComputeWaterMaskWithPrevModel(cfgNoPersist, in, stateNoPersist, 0.25, maskNoPersist, &camModel);
				CameraModel::RecordRawFieldForWaterExclusion(in, stateNoPersist);
			}

			// Verify Frame-3 baseline before Frame 4: interior water channel has waterProb == 1.0; rigid land has waterProb == 0.0.
			for (int bx = 2; bx < g.gw - 2; ++bx)
			{
				for (int by = waterRowFirst; by <= waterRowLast; ++by)
				{
					const size_t i = size_t(by) * g.gw + bx;
					Assert::AreEqual(1.0f, stateWithModel.waterProb[i], 1e-6f, L"choppy water seeds waterProb=1.0 (with model)");
					Assert::AreEqual(1.0f, stateNullModel.waterProb[i], 1e-6f, L"choppy water seeds waterProb=1.0 (nullptr model)");
				}
				Assert::AreEqual(0.0f, stateWithModel.waterProb[size_t(waterRowLast + 1) * g.gw + bx], 1e-6f,
					L"rigid land row 14 immediately outside water channel has waterProb=0.0");
				Assert::AreEqual(0.0f, stateNullModel.waterProb[size_t(waterRowLast + 1) * g.gw + bx], 1e-6f,
					L"rigid land row 14 has waterProb=0.0 (nullptr mode)");
			}

			const std::vector<float> preSurgeProbSnapshot = stateNullModel.waterProb;

			// Frame 4: momentary calm camera-matching wave crest on interior water rows [8..11], PLUS 5 disjoint
			// zero-curvature choppy surges at (bx_c, 13) where du_y(C) = -18 px = 0.25 * (-24 - 24 - 24 + 0):
			//  - 4-point symmetric curvature at C vanishes identically (Pass-1 curvature cannot flag C);
			//  - 3 neighbours on row 14 are rigid land (at most 5 < 6 water neighbours, so Pass-2 hole-fill cannot mask C);
			//  - 5 of 8 neighbours around C have du_y == 0 (so EvalNeighborMedian8 recovers camera motion in nullptr mode);
			//  - raw self-advection (-18 px + 2.62 px = -15.38 px) jumps +1 row onto rigid land row 14 (carriedProb == 0 < 0.5).
			fillCameraField();
			const int surgeCols[5] = { 6, 11, 16, 21, 26 };
			const float neighborJumpY = static_cast<float>(-1.5 * g.blockSize);   // -24.0 px
			const float centerJumpY = 0.75f * neighborJumpY;                      // -18.0 px = 0.25 * (3 * (-24) + 0)
			for (int k = 0; k < 5; ++k)
			{
				const int bxc = surgeCols[k];
				g.fy[size_t(waterRowLast) * g.gw + (bxc - 1)] += neighborJumpY;
				g.fy[size_t(waterRowLast) * g.gw + (bxc + 1)] += neighborJumpY;
				g.fy[size_t(waterRowLast - 1) * g.gw + bxc] += neighborJumpY;
				g.fy[size_t(waterRowLast) * g.gw + bxc] += centerJumpY;
			}

			// Rule 3 In-Test Negative Control 1 (prove pre-fix raw self-advection fails on this exact Frame-4 vector field):
			for (int k = 0; k < 5; ++k)
			{
				const int bxc = surgeCols[k];
				const size_t cIdx = size_t(waterRowLast) * g.gw + bxc;
				const double avgCardX = 0.25 * (
					static_cast<double>(g.fx[cIdx - 1]) + static_cast<double>(g.fx[cIdx + 1]) +
					static_cast<double>(g.fx[cIdx - g.gw]) + static_cast<double>(g.fx[cIdx + g.gw]));
				const double avgCardY = 0.25 * (
					static_cast<double>(g.fy[cIdx - 1]) + static_cast<double>(g.fy[cIdx + 1]) +
					static_cast<double>(g.fy[cIdx - g.gw]) + static_cast<double>(g.fy[cIdx + g.gw]));
				const double curvPx = std::hypot(g.fx[cIdx] - avgCardX, g.fy[cIdx] - avgCardY);
				Assert::AreEqual(0.0, curvPx, 1e-5, L"NC: surge centre has exact zero 4-neighbour curvature on surge frame");

				const int rawAdvPbx = static_cast<int>(std::lround(bxc - static_cast<double>(g.fx[cIdx]) / g.blockSize));
				const int rawAdvPby = static_cast<int>(std::lround(waterRowLast - static_cast<double>(g.fy[cIdx]) / g.blockSize));
				Assert::AreEqual(waterRowLast + 1, rawAdvPby,
					L"NC: raw self-advection of -18 px choppy jump lands on unflagged rigid land row 14");
				const float rawCarriedProb = preSurgeProbSnapshot[size_t(rawAdvPby) * g.gw + rawAdvPbx];
				Assert::AreEqual(0.0f, rawCarriedProb, 1e-6f,
					L"NC: raw self-advection collapses carriedProb to 0.0 (< 0.5) on this exact input");
			}

			const CameraModel::PairInput in4 = g.Input(4);
			ComputeWaterMaskWithPrevModel(cfgPersist, in4, stateWithModel, 0.25, maskWithModel, &camModel);
			CameraModel::RecordRawFieldForWaterExclusion(in4, stateWithModel);

			CameraModel::ComputeWaterExclusionMask(cfgPersist, in4, stateNullModel, 0.25, maskNullModel);
			CameraModel::RecordRawFieldForWaterExclusion(in4, stateNullModel);

			ComputeWaterMaskWithPrevModel(cfgNoPersist, in4, stateNoPersist, 0.25, maskNoPersist, &camModel);

			// Both modes MUST hold all 5 choppy surge centres AND all calm interior wave-crest rows excluded (FAILS RED pre-fix!).
			for (int k = 0; k < 5; ++k)
			{
				const size_t cIdx = size_t(waterRowLast) * g.gw + surgeCols[k];
				Assert::AreEqual<uint8_t>(1u, maskWithModel[cIdx],
					L"prevCameraModel mode holds choppy surge block excluded via model-safe advection");
				Assert::AreEqual<uint8_t>(1u, maskNullModel[cIdx],
					L"prevCameraModel==nullptr mode holds choppy surge block excluded via 8-neighbour median advection");
				Assert::AreEqual<uint8_t>(0u, maskNoPersist[cIdx],
					L"NC: without persistence, zero-curvature surge centre immediately drops to 0");
			}
			for (int by = waterRowFirst; by <= waterRowFirst + 2; ++by)
				for (int bx = 3; bx < g.gw - 3; ++bx)
				{
					const size_t i = size_t(by) * g.gw + bx;
					Assert::AreEqual<uint8_t>(1u, maskWithModel[i], L"calm wave-crest interior stays excluded (with model)");
					Assert::AreEqual<uint8_t>(1u, maskNullModel[i], L"calm wave-crest interior stays excluded (nullptr model)");
					Assert::AreEqual<uint8_t>(0u, maskNoPersist[i], L"NC: calm wave-crest interior drops to 0 without persistence");
				}
			for (int bx = 0; bx < g.gw; ++bx)
			{
				for (int by = 0; by <= waterRowFirst - 2; ++by)
				{
					Assert::AreEqual<uint8_t>(0u, maskWithModel[size_t(by) * g.gw + bx], L"top rigid land stays unflagged");
					Assert::AreEqual<uint8_t>(0u, maskNullModel[size_t(by) * g.gw + bx], L"top rigid land stays unflagged (nullptr)");
				}
				for (int by = waterRowLast + 2; by < g.gh; ++by)
				{
					Assert::AreEqual<uint8_t>(0u, maskWithModel[size_t(by) * g.gw + bx], L"bottom rigid land stays unflagged");
					Assert::AreEqual<uint8_t>(0u, maskNullModel[size_t(by) * g.gw + bx], L"bottom rigid land stays unflagged (nullptr)");
				}
			}

			// Sustained calm beyond half-life (5 frames at 24 fps = 0.2083 s > 0.25 * ln(2) = 0.1733 s) decays back to rigid 0.
			fillCameraField();
			CameraModel::WaterExcludeStats stCalmModel, stCalmNull;
			for (uint64_t s = 5; s <= 9; ++s)
			{
				const CameraModel::PairInput calmIn = g.Input(s);
				stCalmModel = ComputeWaterMaskWithPrevModel(cfgPersist, calmIn, stateWithModel, 0.25, maskWithModel, &camModel);
				CameraModel::RecordRawFieldForWaterExclusion(calmIn, stateWithModel);
				stCalmNull = CameraModel::ComputeWaterExclusionMask(cfgPersist, calmIn, stateNullModel, 0.25, maskNullModel);
				CameraModel::RecordRawFieldForWaterExclusion(calmIn, stateNullModel);
			}
			Assert::AreEqual(0, stCalmModel.excluded, L"sustained calm > 0.173 s decays all water blocks back to rigid (with model)");
			Assert::AreEqual(0, stCalmNull.excluded, L"sustained calm > 0.173 s decays all water blocks back to rigid (nullptr)");

			// End-to-end Fitter::Fit verification: 40% shoreline pan (8, -3) + 60% choppy water on frames 1..2 followed by a
			// momentary zero-curvature coherent wave surge (-12, -3) on frame 3. Protected fitter holds water excluded via h0
			// persistence and recovers (8, -3), whereas unprotected fitter gets pulled off by the 60% wave surge.
			{
				CameraModel::Config cfgFitOff, cfgFitOn;
				cfgFitOff.waterBlockExclude = false;
				cfgFitOn.waterBlockExclude = true;
				CameraModel::Fitter fOff(cfgFitOff), fOn(cfgFitOn);

				SyntheticGrid gFit(32, 20);
				const int shoreRows = 8;
				CameraModel::CameraMotion rOff, rOn;
				for (uint64_t s = 1; s <= 3; ++s)
				{
					for (int by = 0; by < gFit.gh; ++by)
						for (int bx = 0; bx < gFit.gw; ++bx)
						{
							const size_t i = size_t(by) * gFit.gw + bx;
							if (by < shoreRows)
							{
								gFit.fx[i] = 8.0f;
								gFit.fy[i] = -3.0f;
							}
							else if (s <= 2)
							{
								float jx = 0.0f, jy = 0.0f;
								ChoppyWaterJump(s, bx, by, gFit.blockSize, jx, jy);
								gFit.fx[i] = 8.0f + jx;
								gFit.fy[i] = -3.0f + jy;
							}
							else
							{
								// Momentary coherent wave crest (-12, -3) across the 60% water sheet (zero interior curvature).
								gFit.fx[i] = -12.0f;
								gFit.fy[i] = -3.0f;
							}
						}
					const CameraModel::PairInput fitIn = gFit.Input(s);
					rOff = fOff.Fit(fitIn);
					rOn = fOn.Fit(fitIn);
				}

				Assert::IsFalse(CameraLink::Usable(rOff) && std::fabs(rOff.params.h[2] - 8.0) < 1.0,
					L"NC: unprotected fitter fails to hold usable (8, -3) shoreline pan during 60% coherent wave surge");
				Assert::IsTrue(CameraLink::Usable(rOn), L"Fitter::Fit with h0 persistence keeps shoreline pan usable across wave crest");
				Assert::IsTrue(rOn.signals.waterExcludedShare >= 0.40, L"60% wave crest stays excluded via persistence");
				Assert::AreEqual(8.0, rOn.params.h[2], 0.25, L"shoreline pan X = 8.0 recovered on wave-crest frame");
				Assert::AreEqual(-3.0, rOn.params.h[5], 0.25, L"shoreline pan Y = -3.0 recovered on wave-crest frame");
			}
		}

		// Red-Team Spec 2: 3x3 neighbour hole-fill seeds temporal persistence on the filled interior cell so it
		// stays flagged across a momentary coherent wave crest (dt < 0.173 s) even when outer neighbours decay below
		// neighborFillMin, then decays cleanly to 0 after > 0.173 s of sustained calm and resets immediately on cut.
		TEST_METHOD(ThreeByThreeHoleFillSeedsPersistenceAcrossWaveCrestAndDecaysOrResetsOnCut)
		{
			SyntheticGrid g(20, 16);
			const int hx = 10, hy = 8;
			const size_t hIdx = size_t(hy) * g.gw + hx;

			auto clearGrid = [&]() {
				std::fill(g.fx.begin(), g.fx.end(), 0.0f);
				std::fill(g.fy.begin(), g.fy.end(), 0.0f);
			};
			auto setVec = [&](int bx, int by, float vx, float vy) {
				const size_t i = size_t(by) * g.gw + bx;
				g.fx[i] = vx;
				g.fy[i] = vy;
			};

			CameraModel::DynTextureExcludeConfig cfgFill;
			CameraModel::DynTextureExcludeConfig cfgNoFill;
			cfgNoFill.neighborFillMin = 0;   // NC: verify Pass-1 leaves centre hole unflagged without 3x3 fill

			CameraModel::DynTextureState stFill, stNoFill, stCut;
			std::vector<uint8_t> maskFill, maskNoFill, maskCut;

			const float stepPx = static_cast<float>(0.5 * g.blockSize);   // 8.0 px

			// Frame 1: seed 2 diagonal neighbours UL=(9,7) and UR=(11,7) to waterProb = 1.0; centre H=(10,8) stays 0.0.
			clearGrid();
			setVec(hx - 1, hy - 1, 0.0f, stepPx);
			setVec(hx + 1, hy - 1, 0.0f, stepPx);
			{
				const CameraModel::PairInput in1 = g.Input(1);
				CameraModel::ComputeWaterExclusionMask(cfgFill, in1, stFill, 0.25, maskFill);
				CameraModel::RecordRawFieldForWaterExclusion(in1, stFill);
				CameraModel::ComputeWaterExclusionMask(cfgNoFill, in1, stNoFill, 0.25, maskNoFill);
				CameraModel::RecordRawFieldForWaterExclusion(in1, stNoFill);
				CameraModel::ComputeWaterExclusionMask(cfgFill, in1, stCut, 0.25, maskCut);
				CameraModel::RecordRawFieldForWaterExclusion(in1, stCut);
				Assert::AreEqual<uint8_t>(0u, maskFill[hIdx], L"Frame 1: only 2/8 neighbours flagged, centre H stays 0");
			}

			// Frames 2..4: calm (0,0) lets UL and UR coast on persistence (exp(-3/6) ~= 0.6065 after Frame 4).
			clearGrid();
			for (uint64_t s = 2; s <= 4; ++s)
			{
				const CameraModel::PairInput inCalm = g.Input(s);
				CameraModel::ComputeWaterExclusionMask(cfgFill, inCalm, stFill, 0.25, maskFill);
				CameraModel::RecordRawFieldForWaterExclusion(inCalm, stFill);
				CameraModel::ComputeWaterExclusionMask(cfgNoFill, inCalm, stNoFill, 0.25, maskNoFill);
				CameraModel::RecordRawFieldForWaterExclusion(inCalm, stNoFill);
				CameraModel::ComputeWaterExclusionMask(cfgFill, inCalm, stCut, 0.25, maskCut);
				CameraModel::RecordRawFieldForWaterExclusion(inCalm, stCut);
			}

			// Frame 5 (frame t): 4 cardinal neighbours L, R, U, D jump with balanced opposing vectors so H=(10,8) AND
			// all 4 diagonal corners UL, UR, DL, DR have EXACT zero 4-point curvature:
			//  - Pass 1 flags 6/8 neighbours of H: L, R, U, D (fresh 1.0) + UL, UR (persisting exp(-4/6) ~= 0.5134 >= 0.5),
			//    while leaving H, DL, DR unflagged in Pass 1;
			//  - Pass 2 (6/8 >= neighborFillMin) fills maskFill[H] = 1 AND must seed stFill.waterProb[H] >= 0.5.
			clearGrid();
			setVec(hx - 1, hy,     stepPx,  0.0f);     // L = (+8, 0)
			setVec(hx + 1, hy,    -stepPx,  0.0f);     // R = (-8, 0)
			setVec(hx,     hy - 1, 0.0f,    stepPx);   // U = (0, +8)
			setVec(hx,     hy + 1, 0.0f,   -stepPx);   // D = (0, -8) -> sum at H == (0, 0)
			// Balance outer cardinals of UL, UR, DL, DR so all 4 diagonal neighbours also have exact zero 4-point curvature:
			setVec(hx - 2, hy - 1, 0.0f,   -stepPx);
			setVec(hx - 1, hy - 2, -stepPx, 0.0f);
			setVec(hx + 2, hy - 1, 0.0f,   -stepPx);
			setVec(hx + 1, hy - 2,  stepPx, 0.0f);
			setVec(hx - 2, hy + 1, 0.0f,    stepPx);
			setVec(hx - 1, hy + 2, -stepPx, 0.0f);
			setVec(hx + 2, hy + 1, 0.0f,    stepPx);
			setVec(hx + 1, hy + 2,  stepPx, 0.0f);
			{
				const CameraModel::PairInput in5 = g.Input(5);
				CameraModel::ComputeWaterExclusionMask(cfgFill, in5, stFill, 0.25, maskFill);
				CameraModel::RecordRawFieldForWaterExclusion(in5, stFill);
				CameraModel::ComputeWaterExclusionMask(cfgNoFill, in5, stNoFill, 0.25, maskNoFill);
				CameraModel::RecordRawFieldForWaterExclusion(in5, stNoFill);
				CameraModel::ComputeWaterExclusionMask(cfgFill, in5, stCut, 0.25, maskCut);
				CameraModel::RecordRawFieldForWaterExclusion(in5, stCut);

				Assert::AreEqual<uint8_t>(0u, maskNoFill[hIdx],
					L"NC: Pass 1 genuinely leaves zero-curvature centre hole H unflagged when 3x3 fill is disabled");
				Assert::AreEqual<uint8_t>(1u, maskFill[hIdx],
					L"Frame 5 (t): Pass 2 3x3 hole-fill flags centre H surrounded by 6/8 flagged water neighbours");
				Assert::AreEqual<uint8_t>(1u, maskCut[hIdx], L"cut-control state matches Frame-5 hole fill");
			}

			// Frame 6 (frame t+1): momentary coherent zero-curvature wave crest (0, 0) across the entire grid (dt = 1/24 s < 0.173 s).
			// UL and UR now cross 5 frames of calm (exp(-5/6) ~= 0.4346 < 0.5 -> unflagged), leaving only 4 < 6 flagged neighbours
			// around H so Pass 2 CANNOT re-fill H on Frame 6: H stays flagged ONLY if Pass 2 seeded waterProb[H] on Frame 5!
			// (FAILS RED on pre-fix DynamicTexture.cpp where Pass 2 did not update scratchProb[b]!)
			clearGrid();
			{
				const CameraModel::PairInput crest6 = g.Input(6);
				CameraModel::ComputeWaterExclusionMask(cfgFill, crest6, stFill, 0.25, maskFill);
				CameraModel::RecordRawFieldForWaterExclusion(crest6, stFill);

				Assert::AreEqual<uint8_t>(0u, maskFill[size_t(hy - 1) * g.gw + (hx - 1)],
					L"older diagonal neighbour UL has decayed below 0.5 on Frame 6 (only 4/8 neighbours remain flagged)");
				Assert::AreEqual<uint8_t>(0u, maskFill[size_t(hy - 1) * g.gw + (hx + 1)],
					L"older diagonal neighbour UR has decayed below 0.5 on Frame 6");
				Assert::AreEqual<uint8_t>(1u, maskFill[hIdx],
					L"Frame 6 (t+1): hole-filled interior block H MUST stay flagged across momentary wave crest without flickering to 0");
				Assert::IsTrue(stFill.waterProb[hIdx] >= 0.5f,
					L"hole-filled interior block H retains waterProb >= 0.5 across momentary wave crest");

				// Negative Control A (same Frame-5 state + same Frame-6 geometry with cut = true): resets immediately to 0.
				CameraModel::PairInput cut6 = crest6;
				cut6.cut = true;
				const auto stCutStats = CameraModel::ComputeWaterExclusionMask(cfgFill, cut6, stCut, 0.25, maskCut);
				CameraModel::RecordRawFieldForWaterExclusion(cut6, stCut);
				Assert::AreEqual<uint8_t>(0u, maskCut[hIdx], L"NC: cut = true immediately resets hole-filled cell persistence to 0");
				Assert::AreEqual(0, stCutStats.excluded, L"NC: cut = true clears all persistent water exclusions immediately");
				Assert::AreEqual(0.0f, stCut.waterProb[hIdx], 1e-6f, L"NC: cut = true zeroes waterProb on hole-filled cell");
			}

			// Negative Control B (same geometry, sustained calm > 0.173 s -> 5 total calm frames s = 6..10 = 0.2083 s > 0.1733 s):
			// decays hole-filled cell cleanly back to rigid mask == 0.
			CameraModel::WaterExcludeStats stCalmEnd;
			for (uint64_t s = 7; s <= 10; ++s)
			{
				const CameraModel::PairInput calmIn = g.Input(s);
				stCalmEnd = CameraModel::ComputeWaterExclusionMask(cfgFill, calmIn, stFill, 0.25, maskFill);
				CameraModel::RecordRawFieldForWaterExclusion(calmIn, stFill);
			}
			Assert::AreEqual<uint8_t>(0u, maskFill[hIdx],
				L"NC: sustained calm > 0.173 s decays hole-filled interior cell cleanly back to 0");
			Assert::AreEqual(0, stCalmEnd.excluded,
				L"NC: sustained calm > 0.173 s decays entire patch back to rigid 0");
		}

		// Red-Team Spec 3a: Adversarial anti-false-positive test for a coherent rigid object translating at 16 px/frame
		// (+1 block/frame) over (a) a smooth panning camera background and (b) chaotic choppy water + panning shoreline.
		// Verifies zero persistence wake / comet-tail inside the object, zero steady-state straight-edge false flags,
		// and accurate camera motion recovery via Fitter::Fit(waterBlockExclude = true).
		TEST_METHOD(RigidMovingObjectOverPanningBackgroundAndWaterNeverTriggersWakeOrEdgeFalsePositive)
		{
			const int objW = 6, objH = 5;
			const float objVx = 16.0f, objVy = 0.0f;   // exact +1 block/frame translation
			const float bgVx = -4.0f, bgVy = 2.0f;

			CameraModel::Params bgPanModel = CameraModel::IdentityParams(CameraModel::ModelType::Translation);
			bgPanModel.h[2] = bgVx;
			bgPanModel.h[5] = bgVy;

			auto countFlaggedObjectRegions = [](const std::vector<uint8_t>& mask, const std::vector<float>* prob,
				int gw, int bx0, int by0, int w, int h, int& interiorFlagged, int& straightEdgeFlagged, float& maxInteriorProb) {
				interiorFlagged = 0;
				straightEdgeFlagged = 0;
				maxInteriorProb = 0.0f;
				for (int dy = 0; dy < h; ++dy)
					for (int dx = 0; dx < w; ++dx)
					{
						const size_t i = size_t(by0 + dy) * gw + (bx0 + dx);
						const bool interior = (dx >= 1 && dx <= w - 2 && dy >= 1 && dy <= h - 2);
						const bool corner = ((dx == 0 || dx == w - 1) && (dy == 0 || dy == h - 1));
						if (interior)
						{
							if (mask[i] != 0)
								++interiorFlagged;
							if (prob != nullptr)
								maxInteriorProb = std::max(maxInteriorProb, (*prob)[i]);
						}
						else if (!corner)
						{
							if (mask[i] != 0)
								++straightEdgeFlagged;
						}
					}
			};

			// (a) Rigid 6x5 object translating at (16, 0) over clean panning background (-4, 2) across frames 1..8.
			{
				SyntheticGrid g(32, 20);
				const int by0 = 7;

				CameraModel::Config cfgOn, cfgOff;
				cfgOn.waterBlockExclude = true;
				cfgOff.waterBlockExclude = false;
				CameraModel::Fitter fOn(cfgOn), fOff(cfgOff);

				CameraModel::DynTextureExcludeConfig maskCfg;
				CameraModel::DynTextureState maskState;
				std::vector<uint8_t> mask;
				std::vector<float> frame1Prob;

				for (uint64_t s = 1; s <= 8; ++s)
				{
					const int bx0 = 4 + static_cast<int>(s);   // translates +1 block/frame matching +16 px/frame
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							const bool inObj = (bx >= bx0 && bx < bx0 + objW && by >= by0 && by < by0 + objH);
							g.fx[i] = inObj ? objVx : bgVx;
							g.fy[i] = inObj ? objVy : bgVy;
						}

					const CameraModel::PairInput in = g.Input(s);
					const CameraModel::Params* prevModel = (s >= 2) ? &bgPanModel : nullptr;
					ComputeWaterMaskWithPrevModel(maskCfg, in, maskState, 0.25, mask, prevModel);
					CameraModel::RecordRawFieldForWaterExclusion(in, maskState);

					if (s == 1)
						frame1Prob = maskState.waterProb;
					if (s == 2)
					{
						// Rule 3 Same-Input Hazard Verification: on Frame 1 (state.have == false), leading straight edge
						// col (bx0_1 + 5 = 10) had step discontinuity curvature and seeded waterProb = 1.0; on Frame 2
						// (bx0_2 = 6..11), col 10 is now INSIDE the object interior — naive camera-model advection (-4, 2)
						// at col 10 (pbx = lround(10 - (-4)/16) = 10) would have dragged waterProb = 1.0 into the interior!
						const size_t col10Mid = size_t(by0 + 2) * g.gw + 10;
						Assert::AreEqual(1.0f, frame1Prob[col10Mid], 1e-6f,
							L"NC hazard proof: Frame-1 cold-start step edge at col 10 seeded waterProb=1.0");
					}

					int interiorFlagged = 0, straightEdgeFlagged = 0;
					float maxInteriorProb = 0.0f;
					countFlaggedObjectRegions(mask, &maskState.waterProb, g.gw, bx0, by0, objW, objH,
						interiorFlagged, straightEdgeFlagged, maxInteriorProb);
					Assert::AreEqual(0, interiorFlagged,
						L"translating rigid object interior must NEVER get flagged as water (zero wake / comet-tail)");
					Assert::AreEqual(0.0f, maxInteriorProb, 1e-6f,
						L"translating rigid object interior must retain exact 0.0 waterProb on every frame");
					if (s >= 2)
					{
						// Even on s == 2..5, leading edge advances into fresh unflagged background with coherent med8,
						// and by s >= 6 (> 0.173 s after Frame-1 cold start) all 14 straight-edge blocks must be 0.
						if (s >= 6)
							Assert::AreEqual(0, straightEdgeFlagged,
								L"steady-state translating rigid object straight edges (5/8 coherent majority) must NEVER be flagged");
					}

					const CameraModel::CameraMotion rOn = fOn.Fit(in);
					const CameraModel::CameraMotion rOff = fOff.Fit(in);
					Assert::IsTrue(CameraLink::Usable(rOn), L"camera pan stays usable with translating rigid object");
					Assert::AreEqual(static_cast<double>(bgVx), rOn.params.h[2], 0.2, L"pan X unaffected by moving object");
					Assert::AreEqual(static_cast<double>(bgVy), rOn.params.h[5], 0.2, L"pan Y unaffected by moving object");

					// Derived kinematic disocclusion wake + 1-block boundary collar envelope:
					// Each frame the object advances +1 block right, vacating objH background blocks behind its trailing edge
					// that jump from (16, 0) to (-4, 2) and decay below 0.5 after ceil(tau * ln(2) / dt) = 5 frames.
					// Every excluded block must lie strictly inside this trailing disocclusion wake / boundary collar (never in
					// clean background and never inside the object interior or straight edges).
					const int decayFrames = static_cast<int>(std::ceil(
						maskCfg.persistenceSeconds * std::log(2.0) / in.pairSeconds));
					const int bgDriftX = static_cast<int>(std::ceil(
						decayFrames * std::fabs(static_cast<double>(bgVx)) / g.blockSize));
					const int bgDriftY = static_cast<int>(std::ceil(
						decayFrames * std::fabs(static_cast<double>(bgVy)) / g.blockSize));
					const int wakeMinBx = std::max(0, bx0 - 1 - decayFrames - bgDriftX);
					const int wakeMaxBx = std::min(g.gw - 1, bx0 + objW + bgDriftX);
					const int wakeMinBy = std::max(0, by0 - 1 - bgDriftY);
					const int wakeMaxBy = std::min(g.gh - 1, by0 + objH + bgDriftY);
					int outsideWakeOrCollarFlagged = 0;
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							if (bx < wakeMinBx || bx > wakeMaxBx || by < wakeMinBy || by > wakeMaxBy)
							{
								if (mask[size_t(by) * g.gw + bx] != 0)
									++outsideWakeOrCollarFlagged;
							}
						}
					Assert::AreEqual(0, outsideWakeOrCollarFlagged,
						L"zero blocks flagged outside the derived trailing disocclusion wake and boundary collar");

					if (s >= 6)
					{
						const int maxWakeCollarBlocks = (decayFrames + 2) * (objH + 2);
						const double maxDerivedShare = static_cast<double>(maxWakeCollarBlocks) / (g.gw * g.gh);
						Assert::IsTrue(rOn.signals.waterExcludedShare <= maxDerivedShare + 1e-6,
							L"steady-state waterExcludedShare stays bounded by derived disocclusion wake + boundary collar area");
						Assert::AreEqual(rOff.params.h[2], rOn.params.h[2], 0.1,
							L"waterBlockExclude=true matches single-layer camera fit on rigid object + clean pan");
					}
				}
			}

			// (b) Rigid 6x5 boat translating at (16, 0) completely surrounded by chaotic choppy water (rows 10..19)
			// below a panning shoreline (rows 0..9 at (-4, 2)) across frames 1..8.
			{
				SyntheticGrid g(32, 20);
				const int waterStartRow = 10;
				const int by0 = 12;   // rows [12..16] strictly inside choppy water rows [10..19]

				CameraModel::Config cfgOn;
				cfgOn.waterBlockExclude = true;
				CameraModel::Fitter fOn(cfgOn);

				CameraModel::DynTextureExcludeConfig maskCfg;
				CameraModel::DynTextureState maskState;
				std::vector<uint8_t> mask;
				CameraModel::CameraMotion lastOn;

				for (uint64_t s = 1; s <= 8; ++s)
				{
					const int bx0 = 4 + static_cast<int>(s);
					for (int by = 0; by < g.gh; ++by)
						for (int bx = 0; bx < g.gw; ++bx)
						{
							const size_t i = size_t(by) * g.gw + bx;
							const bool inBoat = (bx >= bx0 && bx < bx0 + objW && by >= by0 && by < by0 + objH);
							if (inBoat)
							{
								g.fx[i] = objVx;
								g.fy[i] = objVy;
							}
							else if (by >= waterStartRow)
							{
								float jx = 0.0f, jy = 0.0f;
								ChoppyWaterJump(s, bx, by, g.blockSize, jx, jy);
								g.fx[i] = bgVx + jx;
								g.fy[i] = bgVy + jy;
							}
							else
							{
								g.fx[i] = bgVx;
								g.fy[i] = bgVy;
							}
						}

					const CameraModel::PairInput in = g.Input(s);
					const CameraModel::Params* prevModel = (s >= 2) ? &bgPanModel : nullptr;
					const auto st = ComputeWaterMaskWithPrevModel(maskCfg, in, maskState, 0.25, mask, prevModel);
					CameraModel::RecordRawFieldForWaterExclusion(in, maskState);

					int interiorFlagged = 0, straightEdgeFlagged = 0;
					float maxInteriorProb = 0.0f;
					countFlaggedObjectRegions(mask, &maskState.waterProb, g.gw, bx0, by0, objW, objH,
						interiorFlagged, straightEdgeFlagged, maxInteriorProb);
					Assert::AreEqual(0, interiorFlagged,
						L"moving boat interior surrounded by choppy water must NEVER be flagged as water");
					Assert::AreEqual(0.0f, maxInteriorProb, 1e-6f,
						L"moving boat interior surrounded by choppy water must retain 0.0 waterProb (no comet-tail)");
					if (s >= 6)
						Assert::AreEqual(0, straightEdgeFlagged,
							L"steady-state moving boat straight edges over choppy water must NEVER be flagged as water");
					Assert::IsTrue(st.excluded >= 240, L"surrounding choppy water outside the boat is genuinely excluded");

					lastOn = fOn.Fit(in);
				}

				Assert::IsTrue(CameraLink::Usable(lastOn), L"shoreline pan stays usable with moving boat in choppy water");
				Assert::IsTrue(lastOn.signals.waterExcludedShare >= 0.35, L"choppy water excluded around moving boat");
				Assert::AreEqual(static_cast<double>(bgVx), lastOn.params.h[2], 0.25, L"shoreline pan X recovered");
				Assert::AreEqual(static_cast<double>(bgVy), lastOn.params.h[5], 0.25, L"shoreline pan Y recovered");
			}
		}

		// Red-Team Spec 3b & 3c: Smooth linear camera motions (Pan, Zoom, Rotation+Zoom Similarity, and Anisotropic
		// Shear Affine) exclude zero blocks (waterExcludedShare == 0.0) and stay strictly identical to waterBlockExclude = false;
		// non-finite (NaN / Inf / zero-denominator) prevCameraModel safely falls back without NaN contamination or false exclusions.
		TEST_METHOD(SmoothLinearCameraModelsAndNonFinitePrevModelProduceZeroFalseExclusions)
		{
			// (a) Pan, Zoom, Rotation+Zoom, and general Shear Affine camera motions across 4 frames each.
			CameraModel::Params models[4];
			models[0] = CameraModel::IdentityParams(CameraModel::ModelType::Translation);
			models[0].h[2] = -9.5;
			models[0].h[5] = 5.25;

			models[1] = CameraModel::IdentityParams(CameraModel::ModelType::Similarity);
			models[1].h[0] = 1.035; models[1].h[1] = 0.0;   models[1].h[2] = 3.0;
			models[1].h[3] = 0.0;   models[1].h[4] = 1.035; models[1].h[5] = -2.0;

			const double rotScale = 1.015, rotRad = 0.025;
			models[2] = CameraModel::IdentityParams(CameraModel::ModelType::Similarity);
			models[2].h[0] = rotScale * std::cos(rotRad); models[2].h[1] = -rotScale * std::sin(rotRad); models[2].h[2] = 4.5;
			models[2].h[3] = rotScale * std::sin(rotRad); models[2].h[4] =  rotScale * std::cos(rotRad); models[2].h[5] = -1.5;

			models[3] = CameraModel::IdentityParams(CameraModel::ModelType::Affine);
			models[3].h[0] = 1.025; models[3].h[1] = 0.018; models[3].h[2] = -5.0;
			models[3].h[3] = -0.012; models[3].h[4] = 0.982; models[3].h[5] = 3.5;

			CameraModel::Config cfgOff, cfgOn;
			cfgOff.waterBlockExclude = false;
			cfgOn.waterBlockExclude = true;

			for (int m = 0; m < 4; ++m)
			{
				CameraModel::Fitter fOff(cfgOff), fOn(cfgOn);
				SyntheticGrid g(32, 20);
				for (int by = 0; by < g.gh; ++by)
					for (int bx = 0; bx < g.gw; ++bx)
					{
						double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
						CameraModel::BlockCentre(bx, by, g.blockSize, g.pic, &x, &y);
						CameraModel::Displacement(models[m], x, y, &dx, &dy);
						const size_t i = size_t(by) * g.gw + bx;
						g.fx[i] = static_cast<float>(dx);
						g.fy[i] = static_cast<float>(dy);
					}

				for (uint64_t s = 1; s <= 4; ++s)
				{
					const CameraModel::PairInput in = g.Input(s);
					const CameraModel::CameraMotion rOff = fOff.Fit(in);
					const CameraModel::CameraMotion rOn = fOn.Fit(in);

					Assert::AreEqual(0.0, rOn.signals.waterExcludedShare, 1e-12,
						L"smooth linear camera motion must exclude zero blocks");
					Assert::IsTrue(CameraLink::Usable(rOn), L"smooth linear camera motion remains usable");
					Assert::AreEqual(rOff.valid, rOn.valid, L"valid flag identical to waterBlockExclude=false");
					Assert::IsTrue(rOff.reason == rOn.reason, L"reason identical to waterBlockExclude=false");
					Assert::AreEqual(rOff.verdictFlags, rOn.verdictFlags, L"verdictFlags identical to waterBlockExclude=false");
					Assert::IsTrue(rOff.params.type == rOn.params.type, L"model type identical to waterBlockExclude=false");
					Assert::AreEqual(rOff.confidence, rOn.confidence, 1e-12, L"confidence identical to waterBlockExclude=false");
					for (int k = 0; k < 9; ++k)
						Assert::AreEqual(rOff.params.h[k], rOn.params.h[k], 1e-12,
							L"fitted camera parameters strictly identical to waterBlockExclude=false");
				}
			}

			// Rule 3 Same-Input Contrast Control on models[3] (Affine): adding choppy water on bottom half genuinely triggers exclusion.
			{
				CameraModel::Fitter fOn(cfgOn);
				SyntheticGrid gMixed(32, 20);
				CameraModel::CameraMotion rMixed;
				for (uint64_t s = 1; s <= 3; ++s)
				{
					for (int by = 0; by < gMixed.gh; ++by)
						for (int bx = 0; bx < gMixed.gw; ++bx)
						{
							double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
							CameraModel::BlockCentre(bx, by, gMixed.blockSize, gMixed.pic, &x, &y);
							CameraModel::Displacement(models[3], x, y, &dx, &dy);
							const size_t i = size_t(by) * gMixed.gw + bx;
							if (by >= 10)
							{
								float jx = 0.0f, jy = 0.0f;
								ChoppyWaterJump(s, bx, by, gMixed.blockSize, jx, jy);
								dx += jx;
								dy += jy;
							}
							gMixed.fx[i] = static_cast<float>(dx);
							gMixed.fy[i] = static_cast<float>(dy);
						}
					rMixed = fOn.Fit(gMixed.Input(s));
				}
				Assert::IsTrue(rMixed.signals.waterExcludedShare > 0.35,
					L"contrast control: choppy water added onto Affine camera field is actively excluded");
			}

			// (b) Non-finite prevCameraModel guard (NaN, +-Inf, and degenerate h[8] == 0 Homography):
			//  1. Smooth rotation+zoom rigid scene -> zero false exclusions and strictly finite 0.0 waterProb;
			//  2. Choppy water surge persistence scene -> falls back cleanly to local 8-neighbour median (retains surge flags).
			const double qNan = std::numeric_limits<double>::quiet_NaN();
			const double posInf = std::numeric_limits<double>::infinity();

			CameraModel::Params badModels[3];
			badModels[0] = models[2];
			badModels[0].h[2] = qNan;
			badModels[0].h[0] = qNan;

			badModels[1] = models[2];
			badModels[1].h[5] = posInf;
			badModels[1].h[1] = -posInf;

			badModels[2] = CameraModel::IdentityParams(CameraModel::ModelType::Homography);
			badModels[2].h[6] = qNan;
			badModels[2].h[8] = 0.0;

			CameraModel::DynTextureExcludeConfig maskCfg;
			for (int b = 0; b < 3; ++b)
			{
				// 1. Clean smooth rotation+zoom field with non-finite prevCameraModel:
				SyntheticGrid gSmooth(32, 20);
				for (int by = 0; by < gSmooth.gh; ++by)
					for (int bx = 0; bx < gSmooth.gw; ++bx)
					{
						double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
						CameraModel::BlockCentre(bx, by, gSmooth.blockSize, gSmooth.pic, &x, &y);
						CameraModel::Displacement(models[2], x, y, &dx, &dy);
						const size_t i = size_t(by) * gSmooth.gw + bx;
						gSmooth.fx[i] = static_cast<float>(dx);
						gSmooth.fy[i] = static_cast<float>(dy);
					}

				CameraModel::DynTextureState stSmooth;
				std::vector<uint8_t> maskSmooth;
				for (uint64_t s = 1; s <= 3; ++s)
				{
					const CameraModel::PairInput in = gSmooth.Input(s);
					const auto stats = ComputeWaterMaskWithPrevModel(maskCfg, in, stSmooth, 0.25, maskSmooth, &badModels[b]);
					CameraModel::RecordRawFieldForWaterExclusion(in, stSmooth);
					Assert::IsTrue(stats.evaluated > 0, L"non-finite prevCameraModel still evaluates valid picture blocks");
					Assert::AreEqual(0, stats.excluded, L"non-finite prevCameraModel produces zero false exclusions on smooth camera");
					for (size_t i = 0; i < stSmooth.waterProb.size(); ++i)
					{
						Assert::IsTrue(std::isfinite(stSmooth.waterProb[i]),
							L"non-finite prevCameraModel must never contaminate state.waterProb with NaN/Inf");
						Assert::AreEqual(0.0f, stSmooth.waterProb[i], 1e-6f, L"smooth camera waterProb remains 0.0f");
						Assert::AreEqual<uint8_t>(0u, maskSmooth[i], L"smooth camera mask remains 0");
					}
				}

				// 2. Choppy water persistence fallback with non-finite prevCameraModel: safely falls back to 8-neighbour median.
				SyntheticGrid gChoppy(32, 20);
				const int waterRowFirst = 8, waterRowLast = 13;
				CameraModel::DynTextureState stChoppy;
				std::vector<uint8_t> maskChoppy;
				std::fill(gChoppy.fx.begin(), gChoppy.fx.end(), 8.0f);
				std::fill(gChoppy.fy.begin(), gChoppy.fy.end(), 2.0f);
				{
					const CameraModel::PairInput warm1 = gChoppy.Input(1);
					ComputeWaterMaskWithPrevModel(maskCfg, warm1, stChoppy, 0.25, maskChoppy, &badModels[b]);
					CameraModel::RecordRawFieldForWaterExclusion(warm1, stChoppy);
				}
				for (uint64_t s = 2; s <= 3; ++s)
				{
					for (int by = 0; by < gChoppy.gh; ++by)
						for (int bx = 0; bx < gChoppy.gw; ++bx)
						{
							const size_t i = size_t(by) * gChoppy.gw + bx;
							gChoppy.fx[i] = 8.0f;
							gChoppy.fy[i] = 2.0f;
							if (by >= waterRowFirst && by <= waterRowLast)
							{
								float jx = 0.0f, jy = 0.0f;
								ChoppyWaterJump(s, bx, by, gChoppy.blockSize, jx, jy);
								gChoppy.fx[i] += jx;
								gChoppy.fy[i] += jy;
							}
						}
					const CameraModel::PairInput in = gChoppy.Input(s);
					ComputeWaterMaskWithPrevModel(maskCfg, in, stChoppy, 0.25, maskChoppy, &badModels[b]);
					CameraModel::RecordRawFieldForWaterExclusion(in, stChoppy);
				}

				// Frame 4 zero-curvature surge at (16, 13): raw self-advection (-18 + 2 = -16 px) lands on row 14 (land, prob == 0),
				// whereas safe fallback to 8-neighbour median (8, 2) keeps (16, 13) flagged!
				std::fill(gChoppy.fx.begin(), gChoppy.fx.end(), 8.0f);
				std::fill(gChoppy.fy.begin(), gChoppy.fy.end(), 2.0f);
				const float nJump = static_cast<float>(-1.5 * gChoppy.blockSize);
				gChoppy.fy[size_t(waterRowLast) * gChoppy.gw + 15] += nJump;
				gChoppy.fy[size_t(waterRowLast) * gChoppy.gw + 17] += nJump;
				gChoppy.fy[size_t(waterRowLast - 1) * gChoppy.gw + 16] += nJump;
				gChoppy.fy[size_t(waterRowLast) * gChoppy.gw + 16] += 0.75f * nJump;

				const CameraModel::PairInput in4 = gChoppy.Input(4);
				ComputeWaterMaskWithPrevModel(maskCfg, in4, stChoppy, 0.25, maskChoppy, &badModels[b]);
				for (float p : stChoppy.waterProb)
					Assert::IsTrue(std::isfinite(p) && p >= 0.0f && p <= 1.0f,
						L"non-finite prevCameraModel keeps choppy waterProb finite in [0, 1]");
				Assert::AreEqual<uint8_t>(1u, maskChoppy[size_t(waterRowLast) * gChoppy.gw + 16],
					L"non-finite prevCameraModel safely falls back to 8-neighbour median and retains choppy surge persistence");
				Assert::AreEqual<uint8_t>(0u, maskChoppy[size_t(2) * gChoppy.gw + 16],
					L"non-finite prevCameraModel keeps rigid land unflagged");
			}
		}

		// GAP-16 (Batch 3): Post-water borderSupportOk (GlobalModelFit.cpp:3813-3856) vetoes a dominant boat (+10, 0)
		// over choppy water that touches opposite X borders thinly (satisfying oppositeBorderSpan and all 4 quadrants)
		// while failing inlRingMass >= borderVetoRatio * preWaterRingMass against the rigid sky border ring,
		// whereas same-input negative control borderVetoRatio = 0.0 genuinely locks onto the +10 px boat!
		BEGIN_TEST_METHOD_ATTRIBUTE(PostWaterBorderSupportVetoRejectsOppositeSpanBoatWhileZeroRatioControlLocksOntoBoat)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostWaterBorderSupportVetoRejectsOppositeSpanBoatWhileZeroRatioControlLocksOntoBoat)
		{
			SyntheticGrid g(32, 18);   // ringX = 4 (bx < 4 or bx >= 28), ringY = 2 (by < 2 or by >= 16), preWaterRingMass = 240
			auto fillScene = [&](uint64_t seq) {
				for (int by = 0; by < g.gh; ++by)
				{
					for (int bx = 0; bx < g.gw; ++bx)
					{
						const size_t i = static_cast<size_t>(by) * g.gw + bx;
						// Boat spans interior bx=4..27 across by=5..11 (all 4 quadrants) plus 40 thin border-ring contact blocks
						// across bx<4 and bx>=28 (by=6..10) so edge cells (0,8) and (31,8) stay unexcluded under +10 px advection
						// (oppositeBorderSpan touchL && touchR == TRUE) while inlRingMass <= 40 < 0.25 * 240 = 60.
						const bool boatInterior = (bx >= 4 && bx <= 27 && by >= 5 && by <= 11);
						const bool boatBorderTouch = ((bx < 4 || bx >= 28) && by >= 6 && by <= 10);
						if (boatInterior || boatBorderTouch)
						{
							g.fx[i] = 10.0f;
							g.fy[i] = 0.0f;
						}
						else if (by < 3)
						{
							// Rigid stationary sky across top 3 rows (96 blocks, including top border ring).
							g.fx[i] = 0.0f;
							g.fy[i] = 0.0f;
						}
						else
						{
							float rx = 0.0f, ry = 0.0f;
							WaterRipple(seq, bx, by, rx, ry);
							g.fx[i] = rx;
							g.fy[i] = ry;
						}
						g.ft[i] = 1.0f;
					}
				}
			};

			CameraModel::Config cfgVeto;
			cfgVeto.waterBlockExclude = true;
			cfgVeto.twoLayer = false;
			cfgVeto.borderVetoRatio = 0.25;
			CameraModel::Fitter fitVeto(cfgVeto);

			CameraModel::Config cfgNoVeto = cfgVeto;
			cfgNoVeto.borderVetoRatio = 0.0;
			CameraModel::Fitter fitNoVeto(cfgNoVeto);

			CameraModel::CameraMotion lastVeto, lastNoVeto;
			for (uint64_t seq = 1; seq <= 4; ++seq)
			{
				fillScene(seq);
				const CameraModel::PairInput in = g.Input(seq);
				lastVeto = fitVeto.Fit(in);
				lastNoVeto = fitNoVeto.Fit(in);
			}

			Assert::IsTrue(lastVeto.signals.waterExcludedShare > 0.15, L"premise: choppy water blocks excluded");

			// Same-input negative control (borderVetoRatio = 0.0): oppositeBorderSpan + 4 quadrants pass, so fitter locks onto +10 px boat!
			Assert::IsTrue(lastNoVeto.valid && CameraModel::ReasonUsable(lastNoVeto.reason) && lastNoVeto.confidence >= 0.5,
				L"negative control (borderVetoRatio=0.0) must accept the opposite-border-spanning boat as usable");
			Assert::AreEqual(10.0, lastNoVeto.params.h[2], 0.75,
				L"negative control (borderVetoRatio=0.0) genuinely locks onto +10 px boat translation");

			// Protected path (borderVetoRatio = 0.25): inlRingMass (<= 40) < 0.25 * preWaterRingMass (60) -> demoted to Ambiguous!
			Assert::AreEqual(int(CameraModel::Reason::Ambiguous), int(lastVeto.reason),
				L"borderSupportOk must demote boat fit to Reason::Ambiguous when border ring mass disagrees");
			Assert::IsTrue((lastVeto.verdictFlags & CameraModel::kVerdictDynamicTexture) != 0,
				L"borderSupportOk demotion must set kVerdictDynamicTexture");
			Assert::IsTrue(lastVeto.confidence < 0.5 && lastVeto.confidence < lastNoVeto.confidence - 0.2,
				L"borderSupportOk must strictly demote confidence below 0.5 and >0.2 below unprotected control");
		}
	};
}
