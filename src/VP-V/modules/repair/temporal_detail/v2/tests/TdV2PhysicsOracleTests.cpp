// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"
#include "SyntheticCodecPhysicsRig.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>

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
		}
	};
} // namespace TdV2PhysicsOracle
} // namespace Tests
