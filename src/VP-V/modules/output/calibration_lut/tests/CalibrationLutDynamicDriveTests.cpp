// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#if defined(_WIN64)
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <libplacebo/renderer.h>
#endif

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-C job LUT (owner 2026-12-05 10:18): calibration_lut_stage auto also moves the calibration LUT to VP's stage
// whenever Dynamic Drive measures (the LED must see target light, not LUT codes). Contract pinned in
// p3-audit\cf-c-spec.md "Job LUT": FrameStageFacts, AutoStepWants and DynamicDriveMeasures in
// CalibrationLutHostPolicy.h, decided per frame by the existing AutoKeepsVpStage gate inside Adapter::TakeLut.
// Expected values are derived from the production policy (ResolveStage, UseVpStage, kVpStagePrefix, FileName),
// never retyped.
namespace CalibrationLutDynamicDriveTests
{
	using namespace CalibrationLutHost;

	TEST_CLASS(CalibrationLutFrameStageFactsTests)
	{
	public:
		// auto wants the VP stage per frame whatever PostLoad resolved it to (the per-frame AutoKeepsVpStage gate
		// decides); before CF-C auto resolved to libplacebo (no display-mapping step) never reached the VP stage.
		TEST_METHOD(AutoWantsTheVpStageWhateverItResolvedTo)
		{
			const std::string resolvedNoSteps = ResolveStage("auto", false);
			const std::string resolvedSteps = ResolveStage("auto", true);
			Assert::AreEqual(std::string("libplacebo"), resolvedNoSteps, L"precondition: auto without steps resolves to libplacebo");
			Assert::IsTrue(FrameStageFacts("auto", resolvedNoSteps, false, true).vpStageWanted,
				L"auto resolved to libplacebo still wants the VP stage (the per-frame gate decides)");
			Assert::IsTrue(FrameStageFacts("auto", resolvedSteps, false, true).vpStageWanted,
				L"auto resolved to vp wants the VP stage");
		}

		// Negative control: an explicit libplacebo choice is never overridden (not even while Dynamic Drive measures).
		TEST_METHOD(ExplicitLibplaceboNeverWantsTheVpStage)
		{
			const std::string resolved = ResolveStage("libplacebo", true);
			Assert::IsFalse(FrameStageFacts("libplacebo", resolved, false, true).vpStageWanted,
				L"calibration_lut_stage libplacebo: libplacebo's target LUT");
			Assert::IsFalse(FrameStageFacts("libplacebo", ResolveStage("libplacebo", false), false, true).vpStageWanted);
		}

		TEST_METHOD(ExplicitVpWantsTheVpStage)
		{
			Assert::IsTrue(FrameStageFacts("vp", ResolveStage("vp", false), false, true).vpStageWanted,
				L"calibration_lut_stage vp: the VP stage");
		}

		// originalPathway and slotRuns are the caller's facts, copied unchanged (UseVpStage reads them).
		TEST_METHOD(OriginalPathwayAndSlotRunsAreCopied)
		{
			for (int bits = 0; bits < 4; ++bits)
			{
				const bool original = (bits & 1) != 0;
				const bool slot = (bits & 2) != 0;
				const StageFacts facts = FrameStageFacts("vp", "vp", original, slot);
				Assert::AreEqual(original, facts.originalPathway, L"originalPathway copied");
				Assert::AreEqual(slot, facts.slotRuns, L"slotRuns copied");
				StageFacts expected;
				expected.vpStageWanted = true;
				expected.originalPathway = original;
				expected.slotRuns = slot;
				Assert::AreEqual(UseVpStage(expected, false), UseVpStage(facts, false), L"same stage decision as the explicit facts");
			}
		}

		// The auto step need is the OR of appearance, display mapping and Dynamic Drive's measurement (full table).
		TEST_METHOD(AutoStepWantsIsTheOrOfItsThreeSteps)
		{
			for (int bits = 0; bits < 8; ++bits)
			{
				const bool appearance = (bits & 1) != 0;
				const bool mapping = (bits & 2) != 0;
				const bool measures = (bits & 4) != 0;
				Assert::AreEqual(appearance || mapping || measures, AutoStepWants(appearance, mapping, measures));
			}
			Assert::IsFalse(AutoStepWants(false, false, false), L"negative control: no step wants the LUT stage");
			Assert::IsTrue(AutoStepWants(false, false, true), L"Dynamic Drive's measurement alone wants it");
		}

		// Dynamic Drive measures only with the LED block on, the measurement on and the Original pathway off (full table).
		TEST_METHOD(DynamicDriveMeasuresNeedsBlockMeasureAndNoOriginal)
		{
			for (int bits = 0; bits < 8; ++bits)
			{
				const bool block = (bits & 1) != 0;
				const bool measure = (bits & 2) != 0;
				const bool original = (bits & 4) != 0;
				Assert::AreEqual(block && measure && !original, DynamicDriveMeasures(block, measure, original));
			}
			Assert::IsFalse(DynamicDriveMeasures(true, true, true), L"negative control: never on the Original pathway");
			Assert::IsFalse(DynamicDriveMeasures(true, false, false), L"negative control: no measurement");
		}
	};

#if defined(_WIN64)
	// The adapter rig: the per-frame order of the renderer (the colour segment's SetAutoNeed, then the next frame's
	// TakeLut from ConfigureDisplayLutForTarget). CPU only: TakeLut stores the LUT pointer; nothing is rendered.
	TEST_CLASS(CalibrationLutDynamicDriveAdapterTests)
	{
		static constexpr const char* kPath = "C:\\luts\\projector.cube";
		static constexpr const char* kPriorStatus = "Active: projector.cube (17^3)";

		struct Frame
		{
			TakeResult result;
			std::string status;
			const pl_custom_lut* stageLut = nullptr;
			bool hook = false;
		};

		static Frame Run(Adapter& adapter, const pl_custom_lut& lut, const std::string& configured, bool ledBlock,
			bool ledMeasure, bool original)
		{
			const bool measures = DynamicDriveMeasures(ledBlock, ledMeasure, original);
			adapter.SetAutoNeed(configured == "auto", AutoStepWants(false, false, measures));
			// PostLoad's resolution: no display-mapping or appearance step is configured in this rig.
			const std::string resolved = ResolveStage(configured, false);
			Frame frame;
			frame.status = kPriorStatus;
			frame.result = adapter.TakeLut(&lut, FrameStageFacts(configured, resolved, original, true), kPath, frame.status);
			frame.stageLut = adapter.Stage().Lut();
			frame.hook = adapter.HookForFrame() != nullptr;
			return frame;
		}

		static void AssertLibplacebo(const Frame& frame, const wchar_t* why)
		{
			Assert::IsFalse(frame.result.vpStage, why);
			Assert::IsTrue(frame.stageLut == nullptr, L"the VP stage holds no LUT");
			Assert::IsFalse(frame.hook, L"no VP stage hook this frame");
			Assert::AreEqual(std::string(kPriorStatus), frame.status, L"Bill's LUT status is left to his libplacebo branch");
			Assert::IsFalse(frame.result.statusChanged);
		}

	public:
		// Base: auto with no display-mapping step resolves to libplacebo and Dynamic Drive's measurement is no step
		// need, so the LUT stays on libplacebo's target LUT (before the LED compensation sees the picture).
		TEST_METHOD(AutoTakesTheVpStageWhileDynamicDriveMeasures)
		{
			pl_custom_lut lut{};
			Adapter adapter;
			const Frame frame = Run(adapter, lut, "auto", true, true, false);
			Assert::IsTrue(frame.result.vpStage, L"auto + Dynamic Drive measuring: the VP stage applies the LUT");
			Assert::IsTrue(frame.stageLut == &lut, L"the VP stage holds this frame's LUT");
			Assert::IsTrue(frame.hook, L"the render path gets the VP stage hook");
			Assert::AreEqual(std::string(kVpStagePrefix) + FileName(kPath), frame.status, L"the LUT status shows the VP stage");
			Assert::IsTrue(frame.result.statusChanged, L"the status change is published");

			// The measurement stops: the next frame goes back to libplacebo's target LUT.
			const Frame after = Run(adapter, lut, "auto", true, false, false);
			Assert::IsFalse(after.result.vpStage, L"measurement off: back to libplacebo");
			Assert::IsTrue(after.stageLut == nullptr);
			Assert::IsFalse(after.hook);
		}

		// Negative control: LED block on but not measuring -> auto stays on libplacebo (byte-identical to today).
		TEST_METHOD(AutoStaysOnLibplaceboWhenDynamicDriveDoesNotMeasure)
		{
			pl_custom_lut lut{};
			Adapter adapter;
			AssertLibplacebo(Run(adapter, lut, "auto", true, false, false), L"ledMeasure off: libplacebo's target LUT");
			Adapter noBlock;
			AssertLibplacebo(Run(noBlock, lut, "auto", false, true, false), L"LED block off: libplacebo's target LUT");
		}

		// Negative control: the Original pathway keeps libplacebo's target LUT, whether the measurement term or the
		// stage facts carry it.
		TEST_METHOD(OriginalPathwayKeepsLibplaceboWhileDynamicDriveMeasures)
		{
			pl_custom_lut lut{};
			Adapter adapter;
			AssertLibplacebo(Run(adapter, lut, "auto", true, true, true), L"Original pathway: libplacebo's target LUT");

			// Stage facts alone carry Original: even with the step need forced on, UseVpStage refuses.
			Adapter forced;
			forced.SetAutoNeed(true, AutoStepWants(false, false, DynamicDriveMeasures(true, true, false)));
			std::string status = kPriorStatus;
			const TakeResult result = forced.TakeLut(&lut, FrameStageFacts("auto", ResolveStage("auto", false), true, true),
				kPath, status);
			Assert::IsFalse(result.vpStage, L"Original pathway in the stage facts: libplacebo");
			Assert::AreEqual(std::string(kPriorStatus), status);
		}

		// HOOK-P3-CFC-LUT grant condition: on the Original pathway the seam is a no-op. The host seam itself needs the
		// renderer (not CPU-reachable here); its thunk returning first is pinned by CalibrationLutSeamSourceTests. At the
		// adapter: even an explicit vp stage with every step wanting the LUT leaves the stage empty, no hook and the
		// status untouched. Negative control: the same inputs off the Original pathway take the VP stage.
		TEST_METHOD(OriginalPathwayLeavesTheStageAndStatusUntouchedEvenForExplicitVp)
		{
			pl_custom_lut lut{};
			Adapter original;
			original.NoteConfiguredStage(false);
			original.SetAutoNeed(false, AutoStepWants(true, true, true));
			std::string status = kPriorStatus;
			const TakeResult originalResult = original.TakeLut(&lut, FrameStageFacts("vp", ResolveStage("vp", false), true, true),
				kPath, status);
			Assert::IsFalse(originalResult.vpStage, L"Original pathway: libplacebo's target LUT");
			Assert::IsFalse(originalResult.statusChanged, L"Original pathway: no status write");
			Assert::AreEqual(std::string(kPriorStatus), status, L"Original pathway: Bill's status untouched");
			Assert::IsTrue(original.Stage().Lut() == nullptr, L"Original pathway: the VP stage holds no LUT");
			Assert::IsTrue(original.HookForFrame() == nullptr, L"Original pathway: no VP stage hook");

			Adapter vpv;
			vpv.NoteConfiguredStage(false);
			vpv.SetAutoNeed(false, AutoStepWants(true, true, true));
			std::string vpvStatus = kPriorStatus;
			const TakeResult vpvResult = vpv.TakeLut(&lut, FrameStageFacts("vp", ResolveStage("vp", false), false, true),
				kPath, vpvStatus);
			Assert::IsTrue(vpvResult.vpStage, L"negative control: VP-V pathway, stage vp takes the LUT");
			Assert::IsTrue(vpv.Stage().Lut() == &lut, L"negative control: the VP stage holds the LUT");
			Assert::IsTrue(vpv.HookForFrame() != nullptr, L"negative control: the VP stage hook is pushed");
			Assert::AreEqual(std::string(kVpStagePrefix) + FileName(kPath), vpvStatus, L"negative control: VP stage status");
		}

		// Negative control: an explicit libplacebo choice is kept while Dynamic Drive measures.
		TEST_METHOD(ExplicitLibplaceboIgnoresDynamicDrive)
		{
			pl_custom_lut lut{};
			Adapter adapter;
			adapter.NoteConfiguredStage(false);
			AssertLibplacebo(Run(adapter, lut, "libplacebo", true, true, false), L"calibration_lut_stage libplacebo is kept");
		}
	};
#endif
}
