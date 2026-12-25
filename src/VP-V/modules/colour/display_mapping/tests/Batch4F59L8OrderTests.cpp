// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	TEST_CLASS(Batch4F59L8OrderTests)
	{
	public:
		TEST_METHOD(L8PreferredOverL2UnlessEmptyOrExplicitlyForcedByL254)
		{
			// F59 Dolby order: whenever usable L8 trims exist and preferL2 is false, L8 wins even
			// when L2 targets bracket the display peak better than L8.
			VpvDolbyVisionMetadata dmBoth{};
			dmBoth.valid = true;
			dmBoth.sourceMinPq = 0;
			dmBoth.sourceMaxPq = 3696; // 4000 nits
			dmBoth.trimCount = 3;

			// L2 targets at 100 nits (2081) and 600 nits (2851): bracket a 300-nit display.
			dmBoth.trims[0].level = 2;
			dmBoth.trims[0].targetMaxPq = 2081;
			dmBoth.trims[0].slope = 2500;
			dmBoth.trims[0].offset = 2048;
			dmBoth.trims[0].power = 2048;
			dmBoth.trims[0].chromaWeight = 2048;
			dmBoth.trims[0].saturationGain = 2048;

			dmBoth.trims[1].level = 2;
			dmBoth.trims[1].targetMaxPq = 2851;
			dmBoth.trims[1].slope = 2400;
			dmBoth.trims[1].offset = 2048;
			dmBoth.trims[1].power = 2048;
			dmBoth.trims[1].chromaWeight = 2048;
			dmBoth.trims[1].saturationGain = 2048;

			// Single L8 target at predefined index 1 (100 nits, 2081 PQ): one-sided relative to 300 nits.
			dmBoth.trims[2].level = 8;
			dmBoth.trims[2].targetDisplayIndex = 1;
			dmBoth.trims[2].slope = 2300;
			dmBoth.trims[2].offset = 2048;
			dmBoth.trims[2].power = 2048;
			dmBoth.trims[2].chromaWeight = 2048;
			dmBoth.trims[2].saturationGain = 2048;

			const DvTrimSelection::Selection sL8 = DvTrimSelection::Select(
				dmBoth, 300.0, DvFidelity::GamutClass::Bt709, nullptr, nullptr);
			Assert::IsTrue(sL8.level == DvTrimSelection::Level::L8,
				L"F59: L8 must be preferred over L2 in Dolby order even when L2 brackets display better");
			Assert::IsFalse(sL8.l8CoveredWorse, L"F59: l8CoveredWorse must be false when L8 is selected");
			Assert::IsTrue(sL8.apply, L"F59: non-neutral L8 trim must apply");
			Assert::IsTrue(std::string(sL8.reason).find("L8 preferred (Dolby order)") != std::string::npos,
				L"F59: Selection::reason must preserve 'L8 preferred (Dolby order)'");

			// Negative control 1: empty L8 falls back cleanly to Level::L2.
			VpvDolbyVisionMetadata dmL2Only = dmBoth;
			dmL2Only.trimCount = 2;
			const DvTrimSelection::Selection sEmptyL8 = DvTrimSelection::Select(
				dmL2Only, 300.0, DvFidelity::GamutClass::Bt709, nullptr, nullptr);
			Assert::IsTrue(sEmptyL8.level == DvTrimSelection::Level::L2, L"Negative control: empty L8 selects L2");
			Assert::IsFalse(sEmptyL8.l8CoveredWorse);
			Assert::IsTrue(sEmptyL8.apply);

			// Negative control 2: explicit preferL2 = true (CMv2.9 via L254 dm_version_index < 2) selects Level::L2 even with L8 present.
			DvFidelity::FrameExtension extPreferL2{};
			extPreferL2.hasL254 = true;
			extPreferL2.l254DmVersionIndex = 0; // CMv2.9 -> PreferL2FromL254 == true
			DvFidelity::Switches swPreferL2{};
			swPreferL2.l254Level = true;
			const DvTrimSelection::Selection sForcedL2 = DvTrimSelection::Select(
				dmBoth, 300.0, DvFidelity::GamutClass::Bt709, &extPreferL2, &swPreferL2);
			Assert::IsTrue(sForcedL2.level == DvTrimSelection::Level::L2,
				L"Negative control: CMv2.9 L254 preferL2=true forces L2 even when L8 is present");
			Assert::IsFalse(sForcedL2.l8CoveredWorse);
			Assert::IsTrue(sForcedL2.apply);
		}
	};
}
