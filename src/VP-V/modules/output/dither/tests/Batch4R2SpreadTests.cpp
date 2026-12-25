// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4DeltaTests
{
	TEST_CLASS(Batch4R2SpreadTests)
	{
	public:
		TEST_METHOD(BarMeasurementReportsMinMaxStddevSoDriverDitherCannotHideInMedian)
		{
			// 1. Captured bar with identical median (128) but +/-2 code driver dither via production ComputeBarSpreadStats.
			const std::vector<double> dithered = { 126.0, 127.0, 128.0, 128.0, 128.0, 129.0, 130.0 };
			const SigmaDeltaDomain::BarSpreadStats dStats =
				SigmaDeltaDomain::ComputeBarSpreadStats(dithered.data(), dithered.size());
			Assert::AreEqual(dithered.size(), dStats.count);
			Assert::AreEqual(128.0, dStats.median, 1e-12, L"Median alone hides symmetric driver dither");
			Assert::AreEqual(126.0, dStats.minVal, 1e-12);
			Assert::AreEqual(130.0, dStats.maxVal, 1e-12);
			Assert::AreEqual(4.0, dStats.Spread(), 1e-12, L"R2: min/max spread must expose driver dither");
			Assert::IsTrue(dStats.stddev > 1.0, L"R2: stddev must expose driver dither hidden by median");

			// 2. Real SigmaDeltaDomain::QuantiseStep dithered bar also yields non-zero spread & stddev.
			const SigmaDeltaDomain::CodeLimits lim = SigmaDeltaDomain::Limits(8, false);
			std::vector<double> sdBar;
			sdBar.reserve(64);
			for (int x = 0; x < 64; ++x)
			{
				double r = 0.0;
				const double d = static_cast<double>(SigmaDeltaDomain::Ign(static_cast<float>(x), 0.0f, 0)) - 0.5;
				sdBar.push_back(SigmaDeltaDomain::QuantiseStep(128.5, r, d, lim, 0.5));
			}
			const SigmaDeltaDomain::BarSpreadStats sdStats =
				SigmaDeltaDomain::ComputeBarSpreadStats(sdBar.data(), sdBar.size());
			Assert::IsTrue(sdStats.Spread() >= 1.0, L"R2: sigma-delta dithered bar has spread >= 1 code");
			Assert::IsTrue(sdStats.stddev > 0.4, L"R2: sigma-delta dithered bar has measurable stddev");

			// 3. Negative control: clean undithered flat bar has the exact same median (128) with 0 spread and 0 stddev.
			const std::vector<double> flat(7, 128.0);
			const SigmaDeltaDomain::BarSpreadStats flatStats =
				SigmaDeltaDomain::ComputeBarSpreadStats(flat.data(), flat.size());
			Assert::AreEqual(128.0, flatStats.median, 1e-12);
			Assert::AreEqual(0.0, flatStats.Spread(), 1e-12, L"Negative control: undithered bar has zero spread");
			Assert::AreEqual(0.0, flatStats.stddev, 1e-12, L"Negative control: undithered bar has zero stddev");
		}
	};
}
