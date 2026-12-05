// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/drive/led_compensation/LedSdrLiftMethods.h>

#include <cmath>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(LedSdrLiftMethodsTests)
	{
	public:
		TEST_METHOD(DisplayGammaMapsEveryPowerLawAndFallsBackForHdr)
		{
			Assert::AreEqual(1.8, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA18), 1e-9);
			Assert::AreEqual(2.0, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA20), 1e-9);
			Assert::AreEqual(2.2, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA22), 1e-9);
			Assert::AreEqual(2.4, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA24), 1e-9);
			Assert::AreEqual(2.6, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA26), 1e-9);
			Assert::AreEqual(2.8, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_GAMMA28), 1e-9);
			Assert::AreEqual(2.4, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_BT_1886), 1e-9);
			Assert::AreEqual(2.2, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_SRGB), 1e-9);
			// Negative controls: HDR transfers fall back to the 2.2 baseline.
			Assert::AreEqual(2.2, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_PQ), 1e-9);
			Assert::AreEqual(2.2, Vpv::LedSdrLift::DisplayGamma(PL_COLOR_TRC_HLG), 1e-9);
		}
	};
}
