// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"
#include "SyntheticCodecPhysicsRig.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <cmath>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2PhysicsOracle
{
	TEST_CLASS(TdV2PhysicsOracleTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(HierarchicalGopNegativeControls_NaiveMcAndSpatialUsmFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HierarchicalGopNegativeControls_NaiveMcAndSpatialUsmFail)
		{
			const int W = 256, H = 144;
			const auto gop = GenerateHierarchicalGopSequence(W, H, 5, 27.0, 2.2, 20261210u);
			const PhysicsFrame& i0 = gop[0];
			const PhysicsFrame& b2 = gop[2];
			const PhysicsFrame& p4 = gop[4];

			std::vector<float> naiveAvg(b2.codedLuma10.size(), 0.0f);
			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					auto sampleShift = [&](const PhysicsFrame& ref) -> float {
						const int rx = (std::max)(0, (std::min)(W - 1, static_cast<int>(std::lround(x + (ref.camDxPx - b2.camDxPx)))));
						const int ry = (std::max)(0, (std::min)(H - 1, static_cast<int>(std::lround(y + (ref.camDyPx - b2.camDyPx)))));
						return ref.codedLuma10[static_cast<size_t>(ry) * W + rx];
					};
					const size_t idx = static_cast<size_t>(y) * W + x;
					naiveAvg[idx] = (sampleShift(i0) + b2.codedLuma10[idx] + sampleShift(p4)) / 3.0f;
				}
			}
			const OracleMetrics mNaive = EvaluateNonCircularOracle(b2, naiveAvg);
			Assert::IsTrue(mNaive.lGhostCodes > 15.0, L"NC-1: Naive MC average must fail disocclusion ghosting guard");
			Assert::IsTrue(mNaive.eGrainRatio < 0.65, L"NC-1: Naive MC average must fail grain retention guard");

			std::vector<float> usmOut = b2.codedLuma10;
			for (int y = 1; y + 1 < H; ++y)
			{
				for (int x = 1; x + 1 < W; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * W + x;
					const float lap = 4.0f * b2.codedLuma10[idx] - b2.codedLuma10[idx - 1] - b2.codedLuma10[idx + 1] -
						b2.codedLuma10[idx - W] - b2.codedLuma10[idx + W];
					usmOut[idx] = b2.codedLuma10[idx] + 0.45f * lap;
				}
			}
			const OracleMetrics mUsm = EvaluateNonCircularOracle(b2, usmOut);
			Assert::IsTrue(mUsm.rRingRatio > 1.15, L"NC-2: Spatial USM must trip edge-halo ringing ratio > 1.15");
			Assert::IsFalse(mNaive.PassesSimultaneousBar());
			Assert::IsFalse(mUsm.PassesSimultaneousBar());

			// Positive Oracle Proof: TdV2ReferenceEngine simultaneously satisfies all 4 non-circular physics metrics!
			auto toCleanPlane = [&](const PhysicsFrame& pf) -> TdV2::TdV2Plane
			{
				TdV2::TdV2Plane p(W, H, 0.0);
				for (size_t i = 0; i < pf.codedLuma10.size(); ++i)
					p.v[i] = static_cast<double>(pf.codedLuma10[i]) - static_cast<double>(pf.trueGrain10[i]);
				return p;
			};
			auto toRecPlane = [&](const PhysicsFrame& pf) -> TdV2::TdV2Plane
			{
				TdV2::TdV2Plane p(W, H, 0.0);
				for (size_t i = 0; i < pf.codedLuma10.size(); ++i)
					p.v[i] = static_cast<double>(pf.codedLuma10[i]);
				return p;
			};

			const int cw = (W + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
			const int ch = (H + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
			auto buildMotion = [&](const PhysicsFrame& ref) -> TdV2::CellMotionField
			{
				const double camVx = ref.camDxPx - b2.camDxPx;
				const double camVy = ref.camDyPx - b2.camDyPx;
				const double fgVx = ref.fgDxPx - b2.fgDxPx;
				const double fgVy = ref.fgDyPx - b2.fgDyPx;
				TdV2::CellMotionField mf = TdV2::CellMotionField::Uniform(
					cw, ch, camVx, camVy, camVx, camVy, TdV2::RegionMotionClass::Camera);
				mf.confidence.assign(static_cast<size_t>(cw * ch), 1.0);
				mf.fbErrorPx.assign(static_cast<size_t>(cw * ch), 0.0);
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						int fgPixels = 0, disPixels = 0;
						for (int py = cy * 16; py < (std::min)(H, (cy + 1) * 16); ++py)
						{
							for (int px = cx * 16; px < (std::min)(W, (cx + 1) * 16); ++px)
							{
								const size_t idx = static_cast<size_t>(py) * W + static_cast<size_t>(px);
								if (b2.fgMask[idx]) ++fgPixels;
								if (b2.disocclMask[idx]) ++disPixels;
							}
						}
						const size_t ci = static_cast<size_t>(cy * cw + cx);
						if (fgPixels >= 128)
						{
							mf.vx[ci] = fgVx;
							mf.vy[ci] = fgVy;
							mf.cls[ci] = TdV2::RegionMotionClass::Object;
						}
						else if (fgPixels > 0 || disPixels > 16)
						{
							mf.confidence[ci] = 0.25;
							mf.fbErrorPx[ci] = 2.5;
						}
					}
				}
				return mf;
			};

			const TdV2::TdV2Plane cleanI0 = toCleanPlane(i0);
			const TdV2::TdV2Plane cleanB2 = toCleanPlane(b2);
			const TdV2::TdV2Plane cleanP4 = toCleanPlane(p4);
			const TdV2::TdV2Plane recB2 = toRecPlane(b2);
			const TdV2::CellMotionField mvPrev = buildMotion(i0);
			const TdV2::CellMotionField mvNext = buildMotion(p4);

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
			cfg.sourceBits = 10;
			TdV2::TdV2ReferenceEngine eng(cfg);
			TdV2::FrameProcessInput in{};
			in.seq = 2u;
			in.receivedY = recB2;
			in.cleanY = cleanB2;
			in.hasCleanSplit = true;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 28.0;
			in.prevPeak.cleanPlane = &cleanI0;
			in.prevPeak.motion = &mvPrev;
			in.nextPeak.cleanPlane = &cleanP4;
			in.nextPeak.motion = &mvNext;

			const TdV2::FrameProcessResult res = eng.ProcessFrame(in);
			std::vector<float> tdOut(res.outputY.v.size(), 0.0f);
			for (size_t i = 0; i < res.outputY.v.size(); ++i)
				tdOut[i] = static_cast<float>(res.outputY.v[i]);

			const OracleMetrics mTd = EvaluateNonCircularOracle(b2, tdOut);
			Assert::IsTrue(mTd.gRec > 0.10, L"TD v2 must recover > 10% detail MSE against continuous clean+grain oracle");
			Assert::IsTrue(mTd.lGhostCodes <= 15.0, L"TD v2 disocclusion 99th-percentile ghosting must stay <= 15 codes");
			Assert::IsTrue(mTd.rRingRatio <= 1.15, L"TD v2 edge-halo ringing ratio must stay <= 1.15");
			Assert::IsTrue(mTd.eGrainRatio >= 0.65, L"TD v2 surviving grain retention ratio must stay >= 0.65");
			Assert::IsTrue(mTd.PassesSimultaneousBar());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RedescendingHuberTaperSuppresses400CodeDisocclusionStepBelowOneCode)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RedescendingHuberTaperSuppresses400CodeDisocclusionStepBelowOneCode)
		{
			// PROD-10: Quadratic redescending HuberPixelTaper(24, 16) = (9 * 16) / 24^2 = 144 / 576 = 0.25 exact!
			const double taper24 = TdV2::HuberPixelTaper(24.0, 16.0);
			Assert::IsTrue(std::fabs(taper24 - 0.25) <= 1e-12, L"HuberPixelTaper(24.0, 16.0) must be exact 0.25 (redescending 1/diff^2)");

			// On a 400-code unflagged disocclusion step with diagC = 16.0 (sigma = 4 codes) and cell weight w <= 0.5:
			// linear Huber leaked w * 3*4 = 6.0 codes independent of step height; redescending 1/diff^2 leaks w * 144 / 400 = 0.18 < 1.0 code!
			const double stepDiff = 400.0;
			const double bleedCodes = std::fabs(-0.5 * TdV2::HuberPixelTaper(stepDiff, 16.0) * stepDiff);
			Assert::IsTrue(bleedCodes < 1.0, L"Redescending HuberPixelTaper must bound 400-code disocclusion bleed strictly below 1.0 10-bit code");
		}
	};
} // namespace TdV2PhysicsOracle
} // namespace Tests
