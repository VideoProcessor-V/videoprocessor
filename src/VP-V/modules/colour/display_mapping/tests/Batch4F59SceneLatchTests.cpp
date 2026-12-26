// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4DeltaTests
{
	namespace
	{
		const pl_hook* DummyTrimsHook()
		{
			static pl_hook hook{};
			hook.signature = 0x42344635394C4154ull;
			return &hook;
		}

		CustomHookChain::Loader FakeShaderLoader()
		{
			return CustomHookChain::Loader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK MAIN\n"; return true; },
				[](const std::string&) -> const pl_hook* { return DummyTrimsHook(); },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		VpvDolbyVisionMetadata MakeL8Dm(bool reused)
		{
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 0;
			dm.sourceMaxPq = 3696;
			dm.reusedPreviousDm = reused;
			dm.trimCount = 1;
			dm.trims[0].level = 8;
			dm.trims[0].targetDisplayIndex = 1;
			dm.trims[0].slope = 2300;
			dm.trims[0].offset = 2048;
			dm.trims[0].power = 2048;
			dm.trims[0].chromaWeight = 2048;
			dm.trims[0].saturationGain = 2048;
			return dm;
		}
	}

	TEST_CLASS(Batch4F59SceneLatchTests)
	{
	public:
		TEST_METHOD(HostStageLatchesSceneStartingOnReusedFallbackAndResetsOnNextSceneReleaseAndNonDv)
		{
			DvHostStage stage(
				FakeShaderLoader(),
				[](const char*, const std::string&) {},
				[](const char*) {});

			pl_frame dvImage{};
			dvImage.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImage.color.primaries = PL_COLOR_PRIM_BT_2020;
			dvImage.color.transfer = PL_COLOR_TRC_PQ;

			pl_frame sdrTarget{};
			sdrTarget.color.primaries = PL_COLOR_PRIM_BT_709;
			sdrTarget.color.transfer = PL_COLOR_TRC_GAMMA24;
			sdrTarget.color.hdr.max_luma = 100.0f;

			pl_color_map_params colorMap = pl_color_map_default_params;
			CustomHookChain::TemplateValues templates;
			VideoState state{};
			const std::string mode = "libplacebo";
			const std::string curve = "bt2390";
			const std::string folder;

			auto runFrame = [&](const pl_frame& img, const VpvDolbyVisionMetadata* dm, uint64_t counter,
				bool sceneCut, bool gamutTableLate, const DvFidelity::FrameExtension* ext, bool& trimsWanted) -> const DvTrimSelection::Selection*
			{
				DvHostStage::ParameterList params;
				trimsWanted = false;
				DvHostStage::Frame f{ mode, true, curve, folder, true, img, sdrTarget, dm, 2.4, state, nullptr, counter,
					true, nullptr, ext, nullptr, false, true, sceneCut, gamutTableLate };
				stage.PrepareToneAndTrims(f, colorMap, templates, trimsWanted, params);
				stage.FinishTrims(trimsWanted ? 1u : 0u);
				return stage.TakeTrimsSelection();
			};

			const VpvDolbyVisionMetadata freshDm = MakeL8Dm(false);
			VpvDolbyVisionMetadata heldDm = MakeL8Dm(true);
			heldDm.dmHoldPhase = static_cast<uint8_t>(DvMetadataHold::Phase::Held);

			// 1. Held Dolby packet (reusedPreviousDm / dmHoldPhase=Held) MUST keep its trims and NOT falsely latch late-table fallback!
			bool wanted = false;
			const DvTrimSelection::Selection* sHeld = runFrame(dvImage, &heldDm, 1, false, false, nullptr, wanted);
			Assert::IsNotNull(sHeld);
			Assert::IsTrue(wanted && sHeld->apply && sHeld->level == DvTrimSelection::Level::L8,
				L"F59 / DvHostStageTests:1268: held Dolby packet must keep its L8 trims");
			Assert::IsFalse(sHeld->sceneStartedOnLateTableFallback,
				L"Held Dolby packet alone must not latch late-table fallback");
			Assert::IsTrue(sHeld->placement == DvTrimSelection::Placement::GamutTable);

			// 2. Scene 1 starts on late gamut table (gamutTableLate == true) -> latches LegacyTrimsPass placement, NEVER "no trims"!
			const DvTrimSelection::Selection* sLateStart = runFrame(dvImage, &freshDm, 2, true, true, nullptr, wanted);
			Assert::IsNotNull(sLateStart);
			Assert::IsTrue(sLateStart->sceneStartedOnLateTableFallback,
				L"F59: scene starting with late gamut table must latch fallback placement");
			Assert::IsTrue(sLateStart->placement == DvTrimSelection::Placement::LegacyTrimsPass,
				L"F59: late-table latch chooses older trims pass placement");
			Assert::IsTrue(wanted && sLateStart->apply && sLateStart->level == DvTrimSelection::Level::L8,
				L"F59: late-table latch NEVER suppresses trims");

			// 3. Repeat refresh of the SAME source frame (counter == 2) with gamutTableLate == false must NOT re-fire newScene or clear latch!
			const DvTrimSelection::Selection* sRepeat = runFrame(dvImage, &freshDm, 2, true, false, nullptr, wanted);
			Assert::IsNotNull(sRepeat);
			Assert::IsTrue(sRepeat->sceneStartedOnLateTableFallback &&
				sRepeat->placement == DvTrimSelection::Placement::LegacyTrimsPass,
				L"F59: repeat refresh of same source frame counter must not spuriously re-fire newScene");
			Assert::IsTrue(wanted && sRepeat->apply && sRepeat->level == DvTrimSelection::Level::L8);

			// 4. Mid-scene frame (counter == 3, no cut) when gamut table arrives (gamutTableLate == false) -> STILL latched on LegacyTrimsPass!
			const DvTrimSelection::Selection* sMid = runFrame(dvImage, &freshDm, 3, false, false, nullptr, wanted);
			Assert::IsNotNull(sMid);
			Assert::IsTrue(sMid->sceneStartedOnLateTableFallback &&
				sMid->placement == DvTrimSelection::Placement::LegacyTrimsPass,
				L"F59: placement must stay latched on LegacyTrimsPass mid-scene (no mid-scene jump)");
			Assert::IsTrue(wanted && sMid->apply && sMid->level == DvTrimSelection::Level::L8);

			// 5. Scene 2 cut (counter == 4, sceneCut == true, gamutTableLate == false) -> latch releases cleanly to GamutTable!
			const DvTrimSelection::Selection* sScene2 = runFrame(dvImage, &freshDm, 4, true, false, nullptr, wanted);
			Assert::IsNotNull(sScene2);
			Assert::IsFalse(sScene2->sceneStartedOnLateTableFallback,
				L"F59: scene 2 cut must release the late-table fallback latch cleanly");
			Assert::IsTrue(sScene2->placement == DvTrimSelection::Placement::GamutTable,
				L"F59: scene 2 cut returns placement to GamutTable");
			Assert::IsTrue(wanted && sScene2->apply && sScene2->level == DvTrimSelection::Level::L8);

			// 6. ReleaseHooks() clears an active late-table fallback latch cleanly.
			const DvTrimSelection::Selection* s4Latched = runFrame(dvImage, &freshDm, 5, true, true, nullptr, wanted);
			Assert::IsNotNull(s4Latched);
			Assert::IsTrue(s4Latched->sceneStartedOnLateTableFallback &&
				s4Latched->placement == DvTrimSelection::Placement::LegacyTrimsPass);
			stage.ReleaseHooks();
			const DvTrimSelection::Selection* s4AfterRelease = runFrame(dvImage, &freshDm, 6, false, false, nullptr, wanted);
			Assert::IsNotNull(s4AfterRelease);
			Assert::IsFalse(s4AfterRelease->sceneStartedOnLateTableFallback, L"ReleaseHooks must clear scene latch");
			Assert::IsTrue(s4AfterRelease->placement == DvTrimSelection::Placement::GamutTable);
			Assert::IsTrue(wanted && s4AfterRelease->apply);

			// 7. Non-DV frame clears an active late-table fallback latch cleanly.
			const DvTrimSelection::Selection* s5Latched = runFrame(dvImage, &freshDm, 7, true, true, nullptr, wanted);
			Assert::IsNotNull(s5Latched);
			Assert::IsTrue(s5Latched->sceneStartedOnLateTableFallback);
			pl_frame nonDvImage = dvImage;
			nonDvImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
			(void)runFrame(nonDvImage, nullptr, 8, false, false, nullptr, wanted);
			const DvTrimSelection::Selection* s5AfterNonDv = runFrame(dvImage, &freshDm, 9, false, false, nullptr, wanted);
			Assert::IsNotNull(s5AfterNonDv);
			Assert::IsFalse(s5AfterNonDv->sceneStartedOnLateTableFallback, L"Non-DV transition must clear scene latch");
			Assert::IsTrue(s5AfterNonDv->placement == DvTrimSelection::Placement::GamutTable);
			Assert::IsTrue(wanted && s5AfterNonDv->apply);
		}
	};
}
