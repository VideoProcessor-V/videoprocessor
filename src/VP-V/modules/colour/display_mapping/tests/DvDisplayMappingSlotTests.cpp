// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/OrderValidator.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmup.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#if defined(_WIN64)
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/segments/OutputSegments.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-1 P3: the DV display-mapping slots (colour.dm_curve, colour.dm_trims) are real slots with their own
// switches, an either/or master (dv_display_mapping), a pin in the order, and the calibration LUT "auto" stage.
namespace Tests
{
	namespace
	{
		using PipelineSlots::Id;
		inline std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
		inline std::vector<Id> Moved(const std::vector<Id>& base, Id id, Id before)
		{
			std::vector<Id> order = base;
			order.erase(std::remove(order.begin(), order.end(), id), order.end());
			order.insert(std::find(order.begin(), order.end(), before), id);
			return order;
		}
	}

	TEST_CLASS(OrderValidatorDmPinTests)
	{
	public:
		TEST_METHOD(DesignedOrderIsValidWithTheDmSlotsBuilt)
		{
			std::string reason;
			Assert::IsTrue(PipelineSlots::Validate(PipelineSlots::DefaultOrder(), &reason), Wide(reason).c_str());
		}
		TEST_METHOD(TrimsMustPrecedeAppearance)
		{
			std::string reason;
			const auto order = Moved(PipelineSlots::DefaultOrder(), Id::ColourDmTrims, Id::DriveLedMeasure);
			Assert::IsFalse(PipelineSlots::Validate(order, &reason));
			Assert::IsTrue(reason.find("colour.dm_trims must run before colour.appearance") != std::string::npos, Wide(reason).c_str());
		}
		TEST_METHOD(AppearanceMustPrecedeTheLedMeasurement)
		{
			std::string reason;
			const auto order = Moved(PipelineSlots::DefaultOrder(), Id::ColourAppearance, Id::DriveLedCompensation);
			Assert::IsFalse(PipelineSlots::Validate(order, &reason));
			// CF1-FIN SHOULD D: rejected by THIS rule, not by another one.
			Assert::IsTrue(reason.find("colour.appearance must run before drive.led_measure") != std::string::npos, Wide(reason).c_str());
		}
		TEST_METHOD(DmSlotsAreBuiltAndModifyTheTargetLight)
		{
			for (Id id : { Id::ColourDmPre, Id::ColourDmCurve, Id::ColourDmTrims })
			{
				Assert::IsTrue(PipelineSlots::Get(id).status == PipelineSlots::Status::Built);
				Assert::IsTrue(PipelineSlots::ContractOf(id).modifies);
			}
			Assert::IsFalse(PipelineSlots::ContractOf(Id::ColourDmPre).movable);
		}
	};

	TEST_CLASS(DvDisplayMappingOriginalTests)
	{
	public:
		TEST_METHOD(OriginalRowsNameTheDmSlots)
		{
			bool master = false, trims = false, curve = false;
			for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
			{
				if (!std::strcmp(o.key, "dv_display_mapping")) { master = true; Assert::AreEqual("original", o.value); }
				if (!std::strcmp(o.key, "dv_trims")) { trims = true; Assert::AreEqual("colour.dm_trims", o.slot); }
				if (!std::strcmp(o.key, "dv_tone_mapping")) { curve = true; Assert::AreEqual("colour.dm_curve", o.slot); }
			}
			Assert::IsTrue(master && trims && curve);
		}
		TEST_METHOD(OriginalPathwayTurnsTheDmSlotsOff)
		{
			PipelineSlots::Registry registry;
			Assert::IsTrue(registry.Runs(Id::ColourDmTrims) && registry.Runs(Id::ColourDmCurve));
			registry.ApplyOriginalPathway();
			Assert::IsFalse(registry.Runs(Id::ColourDmTrims));
			Assert::IsFalse(registry.Runs(Id::ColourDmCurve));
		}
	};

	TEST_CLASS(DmSlotGateTests)
	{
	public:
		TEST_METHOD(SdrToneShapeOffNoLongerSwitchesDvOff)
		{
			PipelineSlots::Registry registry;
			registry.SetEnabled(Id::ColourSdrToneShape, false);
			Assert::IsTrue(registry.Runs(Id::ColourDmCurve));
			Assert::IsTrue(registry.Runs(Id::ColourDmTrims));
		}
		TEST_METHOD(EachDmSlotHasItsOwnSwitchHonoured)
		{
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::ColourDmCurve));
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::ColourDmTrims));
			PipelineSlots::Registry registry;
			registry.SetEnabled(Id::ColourDmTrims, false);
			Assert::IsFalse(registry.Runs(Id::ColourDmTrims));
			Assert::IsTrue(registry.Runs(Id::ColourDmCurve));
		}
	};

	TEST_CLASS(CalibrationLutAutoStageTests)
	{
	public:
		TEST_METHOD(AutoTakesTheVpStageWhileTheTrimsRun)
		{
			Assert::AreEqual(std::string("vp"), CalibrationLutHost::ResolveStage("auto", true));
			Assert::AreEqual(std::string("libplacebo"), CalibrationLutHost::ResolveStage("auto", false));
		}
		TEST_METHOD(ExplicitChoicesPassThrough)
		{
			Assert::AreEqual(std::string("vp"), CalibrationLutHost::ResolveStage("vp", false));
			Assert::AreEqual(std::string("libplacebo"), CalibrationLutHost::ResolveStage("libplacebo", true));
			Assert::AreEqual(std::string("libplacebo"), CalibrationLutHost::ResolveStage("", true));
		}
		// CF1-G7a: an explicit calibration_lut_stage = vp must take the VP stage on the FIRST frame. The Adapter's
		// autoConfigured started true (auto) and only the colour segment's per-frame SetAutoNeed, which runs AFTER TakeLut,
		// corrected it, so the first frame went to libplacebo's target LUT. The fix initialises it from the resolved setting at
		// the settings seam. The Adapter (CalibrationLutHost.cpp) is not linked into this project, so the decision is checked
		// as the real policy functions plus the wiring read as text (as CamFix1Tests does): reverting the seam call fails here.
		TEST_METHOD(ExplicitVpTakesTheVpStageOnTheFirstFrame)
		{
			using namespace CalibrationLutHost;
			// The policy on the first frame: nothing has wanted a step yet (stepWants false). Auto keeps libplacebo's LUT; an
			// explicit vp (configuredAuto false, from the seam) takes the VP stage.
			StageFacts facts;
			facts.vpStageWanted = true;   // calibration_lut_stage resolves to vp
			facts.slotRuns = true;
			Assert::AreEqual(std::string("vp"), ResolveStage("vp", false));
			Assert::IsTrue(AutoKeepsVpStage(false, false), L"explicit vp keeps the VP stage with no step wanting it");
			StageFacts effective = facts;
			effective.vpStageWanted = facts.vpStageWanted && AutoKeepsVpStage(false, false);
			Assert::IsTrue(UseVpStage(effective, false), L"first frame: the VP stage takes the LUT");
			Assert::IsFalse(AutoKeepsVpStage(true, false), L"the stale initial value (auto, no step) is the libplacebo frame the fix removes");

#if defined(_WIN64)
			// M2 behavioral settings seam check (replacing ReadUp substring greps):
			// PostLoad resolves calibrationLutStageConfigured="vp" to calibrationLutStage="vp" on frame 1 even with no
			// appearance/DV steps active, whereas "auto" with no steps resolves to "libplacebo" (negative control) and
			// "auto" with appearance active resolves to "vp".
			{
				VpvRenderer::Fields explicitVp;
				explicitVp.dvTrims = false;
				explicitVp.appearance = false;
				explicitVp.calibrationLutStageConfigured = "vp";
				(void)VpvRendererSettings::PostLoad(explicitVp, false);
				Assert::AreEqual(std::string("vp"), explicitVp.calibrationLutStageConfigured);
				Assert::AreEqual(std::string("vp"), explicitVp.calibrationLutStage);
				const OutputSegments::PipelineSlotsPlan planVp = OutputSegments::BuildPipelineSlotsPlan(explicitVp);
				Assert::IsTrue(planVp.next.Runs(PipelineSlots::Id::OutputCalibrationLut));

				VpvRenderer::Fields autoIdle;
				autoIdle.dvTrims = false;
				autoIdle.appearance = false;
				autoIdle.calibrationLutStageConfigured = "auto";
				(void)VpvRendererSettings::PostLoad(autoIdle, false);
				Assert::AreEqual(std::string("auto"), autoIdle.calibrationLutStageConfigured);
				Assert::AreEqual(std::string("libplacebo"), autoIdle.calibrationLutStage,
					L"negative control: auto without active steps resolves to libplacebo");

				VpvRenderer::Fields autoAppearance;
				autoAppearance.dvTrims = false;
				autoAppearance.calibrationLutStageConfigured = "auto";
				autoAppearance.appearance = true;
				autoAppearance.appearanceStrength = 0.6;
				(void)VpvRendererSettings::PostLoad(autoAppearance, false);
				Assert::AreEqual(std::string("auto"), autoAppearance.calibrationLutStageConfigured);
				Assert::AreEqual(std::string("vp"), autoAppearance.calibrationLutStage,
					L"auto with active appearance resolves immediately to vp");
			}
#endif
		}


		// CF1-G7a: a Config change from auto to vp takes the VP stage at once (not one libplacebo frame later).
		TEST_METHOD(AutoToVpChangeTakesTheVpStageAtOnce)
		{
			using namespace CalibrationLutHost;
			Assert::IsFalse(AutoKeepsVpStage(true, false), L"auto, no step: libplacebo's target LUT");
			StageFacts facts;
			facts.vpStageWanted = true;
			facts.slotRuns = true;
			facts.vpStageWanted = facts.vpStageWanted && AutoKeepsVpStage(false, false);
			Assert::IsTrue(UseVpStage(facts, false), L"the next frame takes the VP stage");
			Assert::IsFalse(AutoKeepsVpStage(true, false));
			Assert::AreEqual(std::string("libplacebo"), ResolveStage("auto", false));
			Assert::AreEqual(std::string("vp"), ResolveStage("vp", false));

#if defined(_WIN64)
			// M2 behavioral live-apply delta + CopyLive check (replacing LibplaceboVideoRenderer.cpp text grep):
			VpvRenderer::Fields before;
			before.dvTrims = false;
			before.appearance = false;
			before.calibrationLutStageConfigured = "auto";
			(void)VpvRendererSettings::PostLoad(before, false);
			Assert::AreEqual(std::string("libplacebo"), before.calibrationLutStage,
				L"negative control: auto without active steps resolves to libplacebo before live switch");

			VpvRenderer::Fields after = before;
			after.calibrationLutStageConfigured = "vp";
			(void)VpvRendererSettings::PostLoad(after, false);

			std::vector<const char*> delta;
			VpvRendererSettings::AppendDelta(before, after, delta);
			Assert::IsFalse(delta.empty(), L"changing calibration_lut_stage auto -> vp must register in live delta");
			Assert::AreNotEqual(VpvRendererSettings::Fingerprint(before, true), VpvRendererSettings::Fingerprint(after, true));

			VpvRendererSettings::CopyLive(before, after);
			Assert::AreEqual(std::string("vp"), before.calibrationLutStageConfigured);
			Assert::AreEqual(std::string("vp"), before.calibrationLutStage);

			// Original pathway forces calibration_lut_stage back to libplacebo, switches OutputCalibrationLut
			// (Origin::Mixed) to its upstream (libplacebo) form, and never runs the VP calibration stage:
			VpvRenderer::Fields orig = after;
			orig.pipelineOriginalPathway = true;
			(void)VpvRendererSettings::PostLoad(orig, false);
			Assert::AreEqual(std::string("libplacebo"), orig.calibrationLutStage,
				L"Original pathway resolves calibrationLutStage back to libplacebo");
			Assert::AreEqual(std::string("libplacebo"), orig.calibrationLutStageConfigured,
				L"Original pathway forces calibrationLutStageConfigured back to libplacebo");
			const OutputSegments::PipelineSlotsPlan origPlan = OutputSegments::BuildPipelineSlotsPlan(orig);
			Assert::IsTrue(origPlan.next.OriginalPathway(), L"Original pathway flag active on slot registry");
			Assert::IsTrue(origPlan.next.UpstreamForm(PipelineSlots::Id::OutputCalibrationLut),
				L"Original pathway runs OutputCalibrationLut in upstream (libplacebo) form");
			StageFacts origFacts;
			origFacts.vpStageWanted = (orig.calibrationLutStage == "vp");
			origFacts.originalPathway = origPlan.next.OriginalPathway();
			origFacts.slotRuns = origPlan.next.Runs(PipelineSlots::Id::OutputCalibrationLut);
			Assert::IsFalse(CalibrationLutHost::UseVpStage(origFacts, /*stageFailed=*/false),
				L"Original pathway never runs the VP calibration LUT stage");
			StageFacts origForced = origFacts;
			origForced.vpStageWanted = true;
			Assert::IsFalse(CalibrationLutHost::UseVpStage(origForced, /*stageFailed=*/false),
				L"Original pathway vetoes VP calibration LUT stage even when vpStageWanted is forced");
#endif
		}
	};

	TEST_CLASS(DmFallbackCatalogTests)
	{
	public:
		TEST_METHOD(CalibrationLutDisplayMappingIsVisibleWhileItLasts)
		{
			const auto on = FallbackCatalog::CalibrationLutDisplayMapping(true);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("calibration LUT: display mapping"), on.id);
			Assert::IsFalse(FallbackCatalog::CalibrationLutDisplayMapping(false).engaged);
		}
		TEST_METHOD(UnsupportedContainerIsVisible)
		{
			const auto on = FallbackCatalog::DvDisplayMappingContainer(true, "R12B");
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("DV display mapping: container"), on.id);
			Assert::IsFalse(FallbackCatalog::DvDisplayMappingContainer(false, "").engaged);
		}
	};

	TEST_CLASS(ContrastRecoveryWarmupHeaderContractTests)
	{
		static VpContrastRecoveryWarmup::Contract MakeValidContract()
		{
			VpContrastRecoveryWarmup::PlaneKey srcPlane;
			srcPlane.format = "r16";
			srcPlane.w = 1920;
			srcPlane.h = 1080;
			srcPlane.components = 1;
			VpContrastRecoveryWarmup::PlaneKey dstPlane;
			dstPlane.format = "rgb10a2";
			dstPlane.w = 1920;
			dstPlane.h = 1080;
			dstPlane.components = 3;
			VpContrastRecoveryWarmup::Contract c;
			c.revision = 1;
			c.targetActive = true;
			c.source.planes.push_back(srcPlane);
			c.target.planes.push_back(dstPlane);
			return c;
		}

	public:
		TEST_METHOD(GateResumeAfterTimeoutClearsTimedOutAndGuardsNonMonotonicClock)
		{
			VpContrastRecoveryWarmup::Gate gate;
			const std::string key = "cr-resume-key";
			const std::string label = "contrast recovery on";

			auto s0 = gate.Evaluate(true, key, label, VpContrastRecoveryWarmup::Status::Missing, 10.0);
			Assert::IsFalse(s0.allow);
			Assert::IsTrue(s0.pending && !s0.failed);

			// Exceed single-attempt timeout -> enters timedOut (failed = true, pending = false).
			auto sTimeout = gate.Evaluate(true, key, label, VpContrastRecoveryWarmup::Status::Pending,
				10.0 + VpContrastRecoveryWarmup::Gate::kTimeoutSeconds + 1.0);
			Assert::IsFalse(sTimeout.allow);
			Assert::IsTrue(sTimeout.failed && !sTimeout.pending);

			// Drop demand (wanted = false), then resume demand on the same key: timedOut must clear.
			auto sIdle = gate.Evaluate(false, key, label, VpContrastRecoveryWarmup::Status::Pending, 60.0);
			Assert::IsTrue(sIdle.allow);
			auto sResumed = gate.Evaluate(true, key, label, VpContrastRecoveryWarmup::Status::Pending, 61.0);
			Assert::IsFalse(sResumed.allow);
			Assert::IsTrue(sResumed.pending, L"resumed evaluation must return to pending");
			Assert::IsFalse(sResumed.failed, L"resumed evaluation must clear stale timedOut flag");

			// Non-monotonic backward clock step clamps since and epochLast without premature timeout.
			auto sBack = gate.Evaluate(true, key, label, VpContrastRecoveryWarmup::Status::Pending, 50.0);
			Assert::IsFalse(sBack.allow);
			Assert::IsTrue(sBack.pending && !sBack.failed);
			auto sReady = gate.Evaluate(true, key, label, VpContrastRecoveryWarmup::Status::Ready, 52.0);
			Assert::IsTrue(sReady.allow && !sReady.bypass);
			Assert::IsTrue(sReady.log.find("after -") == std::string::npos, L"ready log duration must be non-negative");
			Assert::IsTrue(sReady.log.find("after 2.0 s") != std::string::npos, L"ready log must report 2.0 s after non-monotonic clamp");
		}

		TEST_METHOD(ContractCanonicalizesNegativeZeroAndNaNAndTracksExtendedFields)
		{
			const VpContrastRecoveryWarmup::Contract posZero = MakeValidContract();
			VpContrastRecoveryWarmup::Contract negZero = posZero;
			const double nz = std::copysign(0.0, -1.0);
			negZero.contrastRecoveryValue = nz;
			negZero.filmStrength = nz;
			negZero.source.planes[0].shiftX = nz;
			negZero.source.hdrPrim[0] = nz;
			Assert::AreEqual(VpContrastRecoveryWarmup::MakeKey(posZero), VpContrastRecoveryWarmup::MakeKey(negZero),
				L"-0.0 and +0.0 must produce identical contract keys");
			Assert::AreEqual(VpContrastRecoveryWarmup::Signature(posZero), VpContrastRecoveryWarmup::Signature(negZero),
				L"-0.0 and +0.0 must produce identical contract hashes");

			VpContrastRecoveryWarmup::Contract posNan = posZero;
			VpContrastRecoveryWarmup::Contract negNan = posZero;
			posNan.contrastSmoothness = std::numeric_limits<double>::quiet_NaN();
			negNan.contrastSmoothness = std::copysign(std::numeric_limits<double>::quiet_NaN(), -1.0);
			Assert::AreEqual(VpContrastRecoveryWarmup::MakeKey(posNan), VpContrastRecoveryWarmup::MakeKey(negNan),
				L"+NaN and -NaN must canonicalize to the same key");
			Assert::AreEqual(VpContrastRecoveryWarmup::Signature(posNan), VpContrastRecoveryWarmup::Signature(negNan),
				L"+NaN and -NaN must canonicalize to the same hash");

			// Negative controls: real shader-affecting fields (doviMethod, hdrPrim, vpvIdentityPqPassthrough,
			// hasExtendedRangeRestoreTex, barrierBeforeErRestoreStages) must change both key and signature.
			const std::string baseKey = VpContrastRecoveryWarmup::MakeKey(posZero);
			const unsigned long long baseSig = VpContrastRecoveryWarmup::Signature(posZero);

			VpContrastRecoveryWarmup::Contract cDovi = posZero;
			cDovi.source.doviMethod[0] = 1u;
			Assert::AreNotEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cDovi));
			Assert::AreNotEqual(baseSig, VpContrastRecoveryWarmup::Signature(cDovi));

			VpContrastRecoveryWarmup::Contract cPrim = posZero;
			cPrim.source.hdrPrim[0] = 0.708;
			Assert::AreNotEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cPrim));
			Assert::AreNotEqual(baseSig, VpContrastRecoveryWarmup::Signature(cPrim));

			VpContrastRecoveryWarmup::Contract cPqPass = posZero;
			cPqPass.vpvIdentityPqPassthrough = true;
			Assert::AreNotEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cPqPass));
			Assert::AreNotEqual(baseSig, VpContrastRecoveryWarmup::Signature(cPqPass));

			VpContrastRecoveryWarmup::Contract cErTex = posZero;
			cErTex.hasExtendedRangeRestoreTex = true;
			Assert::AreNotEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cErTex));
			Assert::AreNotEqual(baseSig, VpContrastRecoveryWarmup::Signature(cErTex));

			VpContrastRecoveryWarmup::Contract cErOrder = posZero;
			cErOrder.barrierBeforeErRestoreStages = 0x40u;
			Assert::AreNotEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cErOrder));
			Assert::AreNotEqual(baseSig, VpContrastRecoveryWarmup::Signature(cErOrder));
		}
	};
}
