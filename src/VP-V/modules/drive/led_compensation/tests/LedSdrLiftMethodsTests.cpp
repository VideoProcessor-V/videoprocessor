// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/appearance/SdrAmbientLift.h>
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

		TEST_METHOD(UpdateAmbientSdrLiftActivatesOnlyForSdrPowerLawWithElevatedBlack)
		{
			const double sdrBlack = 0.05;
			const double sdrWhite = 100.0;
			const double liftedBlack = 0.50;

			// Positive case: SDR BT.1886 with ambient veil raising effective black above owner black.
			Vpv::LedSdrLiftState state;
			Vpv::LedSdrLift::UpdateAmbientSdrLift(state, sdrBlack, sdrWhite, liftedBlack,
				true /* inputIsSdr */, PL_COLOR_TRC_BT_1886);
			Assert::IsTrue(state.ambientSdrLift, L"SDR BT.1886 with elevated black must enable ambient SDR lift");
			Assert::IsTrue(state.ambientSdrContrast < 1.0f && state.ambientSdrContrast > 0.0f,
				L"BT.1886 black lift reduces contrast slightly to preserve white");
			Assert::IsTrue(state.ambientSdrBrightness > 0.0f,
				L"BT.1886 black lift raises brightness to lift black floor");
			Assert::IsFalse(state.ambientSdrLogged.empty(), L"lift activation must be visibly logged");

			// Exact parity with SdrAmbientLiftModule calculation.
			float refContrast = 1.0f, refBrightness = 0.0f;
			Assert::IsTrue(SdrAmbientLiftModule::SdrAmbientLift(
				sdrBlack, liftedBlack, sdrWhite, PL_COLOR_TRC_BT_1886, refContrast, refBrightness));
			Assert::AreEqual(refContrast, state.ambientSdrContrast, 1e-7f);
			Assert::AreEqual(refBrightness, state.ambientSdrBrightness, 1e-7f);

			// Negative control 1: dark room (renderBlackNits == sdrBlackNits) disables lift (bit-identical identity).
			Vpv::LedSdrLift::UpdateAmbientSdrLift(state, sdrBlack, sdrWhite, sdrBlack,
				true, PL_COLOR_TRC_BT_1886);
			Assert::IsFalse(state.ambientSdrLift, L"dark room must disable ambient SDR lift");
			Assert::AreEqual(1.0f, state.ambientSdrContrast);
			Assert::AreEqual(0.0f, state.ambientSdrBrightness);
			Assert::IsTrue(state.ambientSdrLogged.find("no lift") != std::string::npos,
				L"returning to owner black must log transition visibly");

			// Negative control 2: HDR input (inputIsSdr == false) must NEVER activate SDR black lift.
			Vpv::LedSdrLiftState hdrState;
			Vpv::LedSdrLift::UpdateAmbientSdrLift(hdrState, sdrBlack, sdrWhite, liftedBlack,
				false /* inputIsSdr */, PL_COLOR_TRC_BT_1886);
			Assert::IsFalse(hdrState.ambientSdrLift, L"HDR input must bypass SDR black lift");
			Assert::AreEqual(1.0f, hdrState.ambientSdrContrast);
			Assert::AreEqual(0.0f, hdrState.ambientSdrBrightness);

			// Negative control 3: non-power-law transfer (PQ) with SDR flag refuses lift visibly (no silent fallback).
			Vpv::LedSdrLiftState nonPowerState;
			Vpv::LedSdrLift::UpdateAmbientSdrLift(nonPowerState, sdrBlack, sdrWhite, liftedBlack,
				true, PL_COLOR_TRC_PQ);
			Assert::IsFalse(nonPowerState.ambientSdrLift, L"non-power-law transfer must not apply power-law lift");
			Assert::AreEqual(1.0f, nonPowerState.ambientSdrContrast);
			Assert::AreEqual(0.0f, nonPowerState.ambientSdrBrightness);
			Assert::IsTrue(nonPowerState.ambientSdrLogged.find("not applied") != std::string::npos,
				L"refused transfer must surface a visible diagnostic");
		}

		TEST_METHOD(ApplyAmbientSdrLiftModifiesAdjustmentAndIdentityLeavesNeutralUntouched)
		{
			pl_color_adjustment adj = pl_color_adjustment_neutral;
			Vpv::LedSdrLift::ApplyAmbientSdrLift(0.92f, 0.04f, adj);
			Assert::AreEqual(0.92f, adj.contrast, 1e-6f);
			Assert::AreEqual(0.04f, adj.brightness, 1e-6f);

			// Negative control: neutral (1.0, 0.0) leaves adjustment untouched.
			pl_color_adjustment neutral = pl_color_adjustment_neutral;
			Vpv::LedSdrLift::ApplyAmbientSdrLift(1.0f, 0.0f, neutral);
			Assert::AreEqual(pl_color_adjustment_neutral.contrast, neutral.contrast, 1e-6f);
			Assert::AreEqual(pl_color_adjustment_neutral.brightness, neutral.brightness, 1e-6f);
		}
	};
}
