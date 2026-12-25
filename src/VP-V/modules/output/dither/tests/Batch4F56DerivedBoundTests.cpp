// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <cmath>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	TEST_CLASS(Batch4F56DerivedBoundTests)
	{
	public:
		TEST_METHOD(SixSigmaFlatPatchBoundUnder003CodeWithRealSigmaDeltaQuantiser)
		{
			// F56 production derived bound: N = 128 x 128 = 16384 pixels => 6 * sqrt(0.25 / N) ~ 0.0234375 < 0.03 code.
			const size_t n128 = static_cast<size_t>(SigmaDeltaDomain::kFlatPatchMinSidePx) *
				static_cast<size_t>(SigmaDeltaDomain::kFlatPatchMinSidePx);
			const double bound128 = SigmaDeltaDomain::FlatPatchSixSigmaBoundCodes(n128);
			Assert::IsTrue(bound128 < SigmaDeltaDomain::kFlatPatchMaxMeanErrorCodes,
				L"F56: derived 6-sigma bound for 128x128 flat patch must be strictly < 0.03 code");
			Assert::IsTrue(bound128 > 0.02, L"F56: derived 6-sigma bound sanity floor (~0.02344)");

			// Real production SigmaDeltaDomain::QuantiseStep + Ign across a 128x128 flat patch at fractional code 128.5.
			const SigmaDeltaDomain::CodeLimits lim = SigmaDeltaDomain::Limits(8, false);
			const double targetCode = 128.5;
			double ditheredSum = 0.0;
			double naiveSum = 0.0;
			for (int y = 0; y < SigmaDeltaDomain::kFlatPatchMinSidePx; ++y)
			{
				for (int x = 0; x < SigmaDeltaDomain::kFlatPatchMinSidePx; ++x)
				{
					double r = 0.0;
					const double d = static_cast<double>(SigmaDeltaDomain::Ign(static_cast<float>(x), static_cast<float>(y), 0)) - 0.5;
					ditheredSum += SigmaDeltaDomain::QuantiseStep(targetCode, r, d, lim, 0.5);
					naiveSum += SigmaDeltaDomain::QuantiseStepDisabled(targetCode, 0.0, lim);
				}
			}
			const double ditheredErr = std::fabs((ditheredSum / static_cast<double>(n128)) - targetCode);
			Assert::IsTrue(ditheredErr < bound128 && ditheredErr < SigmaDeltaDomain::kFlatPatchMaxMeanErrorCodes,
				L"F56: real 128x128 dithered flat patch mean error must lie inside derived < 0.03 code bound");

			// Negative controls:
			// 1. Undithered quantization (d = 0) produces 0.5 code bias >> 0.03 code bound.
			const double naiveErr = std::fabs((naiveSum / static_cast<double>(n128)) - targetCode);
			Assert::IsTrue(naiveErr > 0.4, L"Negative control: undithered quantization biases 128.5 by ~0.5 code");
			// 2. Undersized 64x64 patch fails the derived < 0.03 code 6-sigma requirement.
			const double bound64 = SigmaDeltaDomain::FlatPatchSixSigmaBoundCodes(64u * 64u);
			Assert::IsTrue(bound64 > SigmaDeltaDomain::kFlatPatchMaxMeanErrorCodes,
				L"Negative control: 64x64 patch exceeds 0.03 code 6-sigma bound");
		}
	};
}
