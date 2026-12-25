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
				bool sceneCut, const DvFidelity::FrameExtension* ext, bool& trimsWanted) -> const DvTrimSelection::Selection*
			{
				DvHostStage::ParameterList params;
				trimsWanted = false;
				DvHostStage::Frame f{ mode, true, curve, folder, true, img, sdrTarget, dm, 2.4, state, nullptr, counter,
					true, nullptr, ext, nullptr, false, true, sceneCut };
				stage.PrepareToneAndTrims(f, colorMap, templates, trimsWanted, params);
				stage.FinishTrims(trimsWanted ? 1u : 0u);
				return stage.TakeTrimsSelection();
			};

			const VpvDolbyVisionMetadata freshDm = MakeL8Dm(false);
			const VpvDolbyVisionMetadata reusedDm = MakeL8Dm(true);

			// 1. Negative control: Scene 1 starts cleanly (not on late-table fallback) -> L8 trims apply.
			bool wanted = false;
			const DvTrimSelection::Selection* s1 = runFrame(dvImage, &freshDm, 1, false, nullptr, wanted);
			Assert::IsNotNull(s1);
			Assert::IsTrue(wanted && s1->apply && s1->level == DvTrimSelection::Level::L8 && !s1->sceneStartedOnLateTableFallback,
				L"Negative control: normal scene start applies L8 trims");

			// 2. Scene 2 cut starts on reusedPreviousDm == true (late-table fallback) -> MUST latch even when reusedPreviousDm is true!
			DvFidelity::FrameExtension cutExt{};
			cutExt.sceneRefreshFlag = true;
			const DvTrimSelection::Selection* s2a = runFrame(dvImage, &reusedDm, 2, false, &cutExt, wanted);
			Assert::IsNotNull(s2a);
			Assert::IsTrue(s2a->sceneStartedOnLateTableFallback,
				L"F59: new scene starting on reusedPreviousDm must latch sceneStartedOnLateTableFallback");
			Assert::IsFalse(wanted || s2a->apply, L"F59: scene starting on fallback must suppress trims");
			Assert::IsTrue(s2a->level == DvTrimSelection::Level::None);

			// 3. Repeat refresh of the SAME source frame (counter == 2) with fresh DM must NOT re-fire newScene or clear latch!
			const DvTrimSelection::Selection* s2Repeat = runFrame(dvImage, &freshDm, 2, true, &cutExt, wanted);
			Assert::IsNotNull(s2Repeat);
			Assert::IsTrue(s2Repeat->sceneStartedOnLateTableFallback,
				L"F59: repeat refresh of same source frame counter must not spuriously re-fire newScene");
			Assert::IsFalse(wanted || s2Repeat->apply);

			// 4. Mid-scene frame (counter == 3, no cut) where late table arrives (reusedPreviousDm == false) -> STILL latched!
			const DvTrimSelection::Selection* s2Mid = runFrame(dvImage, &freshDm, 3, false, nullptr, wanted);
			Assert::IsNotNull(s2Mid);
			Assert::IsTrue(s2Mid->sceneStartedOnLateTableFallback);
			Assert::IsFalse(wanted || s2Mid->apply, L"F59: trims must never jump in mid-scene after late-table fallback start");
			Assert::IsTrue(std::string(s2Mid->reason).find("late-table fallback") != std::string::npos);

			// 5. Scene 3 cut (counter == 4, sceneCut == true, fresh DM) -> latch clears and L8 trims resume.
			const DvTrimSelection::Selection* s3 = runFrame(dvImage, &freshDm, 4, true, nullptr, wanted);
			Assert::IsNotNull(s3);
			Assert::IsFalse(s3->sceneStartedOnLateTableFallback);
			Assert::IsTrue(wanted && s3->apply && s3->level == DvTrimSelection::Level::L8,
				L"F59: next scene cut without fallback resumes L8 trims");

			// 6. ReleaseHooks() clears an active late-table fallback latch cleanly.
			const DvTrimSelection::Selection* s4Latched = runFrame(dvImage, &reusedDm, 5, true, nullptr, wanted);
			Assert::IsNotNull(s4Latched);
			Assert::IsTrue(s4Latched->sceneStartedOnLateTableFallback);
			stage.ReleaseHooks();
			const DvTrimSelection::Selection* s4AfterRelease = runFrame(dvImage, &freshDm, 6, false, nullptr, wanted);
			Assert::IsNotNull(s4AfterRelease);
			Assert::IsFalse(s4AfterRelease->sceneStartedOnLateTableFallback, L"ReleaseHooks must clear scene latch");
			Assert::IsTrue(wanted && s4AfterRelease->apply);

			// 7. Non-DV frame clears an active late-table fallback latch cleanly.
			const DvTrimSelection::Selection* s5Latched = runFrame(dvImage, &reusedDm, 7, true, nullptr, wanted);
			Assert::IsNotNull(s5Latched);
			Assert::IsTrue(s5Latched->sceneStartedOnLateTableFallback);
			pl_frame nonDvImage = dvImage;
			nonDvImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
			(void)runFrame(nonDvImage, nullptr, 8, false, nullptr, wanted);
			const DvTrimSelection::Selection* s5AfterNonDv = runFrame(dvImage, &freshDm, 9, false, nullptr, wanted);
			Assert::IsNotNull(s5AfterNonDv);
			Assert::IsFalse(s5AfterNonDv->sceneStartedOnLateTableFallback, L"Non-DV transition must clear scene latch");
			Assert::IsTrue(wanted && s5AfterNonDv->apply);
		}
	};
}
