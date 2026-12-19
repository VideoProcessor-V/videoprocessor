// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Final-Seal Zone D (All Settings, Schema, Defaults & UI-to-Pixel Audit) —
// Additive Pure-CPU Red-Team Settings Contract Tests (commit c3307aec6).
//
// Design rules:
// - Strictly additive, pure-CPU C++14 tests exercising real production headers
//   (zero source-grep tests, zero edits to existing files or .props).
// - All assertions pin currently-true production contracts on c3307aec6 with
//   explicit same-input negative controls so local builds remain green until
//   Zone D fixes are applied; post-fix Red-Team repro assertions are documented
//   in REPORT-FINALSEAL-ZONED-ALL-SETTINGS-c3307aec6.md.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/colour/sdr_tone_shape/SdrToneShape.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <ConfigurationApplyPolicy.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/input/queue_timing/LowLatencySlip.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>

#include <libplacebo/colorspace.h>

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FinalSealZoneDSettingsAuditRedTestsNs
{
	TEST_CLASS(FinalSealZoneDSettingsAuditRedTests)
	{
	public:
		// Verifies Vpv::ApplyPolicy restart vs renderer-rebuild vs dialog-banner classification
		// (supports findings S1-04, S2-01, S2-03).
		BEGIN_TEST_METHOD_ATTRIBUTE(ApplyPolicy_RestartAndRebuildKeyClassificationContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ApplyPolicy_RestartAndRebuildKeyClassificationContract)
		{
			// 7 canonical restart keys must classify as RestartRenderer and dialog rebuild.
			const char* const kRestartKeys[] = {
				"pipeline_original_pathway",
				"pipeline_order",
				"pipeline_entrance_once",
				"output_segments_merged",
				"frame_analysis_store",
				"resync_event",
				"entrance_gpu_drain"
			};
			for (size_t i = 0; i < sizeof(kRestartKeys) / sizeof(kRestartKeys[0]); ++i)
			{
				const std::string key = kRestartKeys[i];
				Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vpv", key));
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vpv", key));
			}

			// OD-05 = B split (S2-03): fbo_float32 and dejudder_warp_stage trigger the dialog rebuild
			// warning banner while NOT classified as full restart keys.
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vprenderer", "fbo_float32"));
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vprenderer", "fbo_float32"));

			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vprenderer.Movie", "dejudder_warp_stage"));
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer.Movie", "dejudder_warp_stage"));
			Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vprenderer.Movie", "dejudder_warp_stage"));

			// Zone D S2-01: [general] use_frame_queue restarts the renderer and must show the dialog rebuild banner.
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("general", "use_frame_queue"));

			// Negative control: unrelated key / non-renderer section must never trigger rebuild/restart.
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("general", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vpv", "activity_toast"));
			Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvInterfaceKey("vpv", "activity_toast"));
		}

		// Verifies RetiredSettings migration & lookup contracts with negative controls
		// (supports S1-05 & schema migration invariants).
		BEGIN_TEST_METHOD_ATTRIBUTE(RetiredSettings_MigrationAndNegativeControlContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RetiredSettings_MigrationAndNegativeControlContract)
		{
			Assert::IsNotNull(RetiredSettings::FindKey("fix_scene_cooldown"));
			Assert::IsNotNull(RetiredSettings::FindKey("dejudder_picture_area"));
			Assert::IsNotNull(RetiredSettings::FindKey("dither_vectors_new_frame"));
			Assert::IsNull(RetiredSettings::FindKey("temporal_detail"));

			Assert::AreEqual(std::string("auto"), RetiredSettings::Migrate("adaptive_faithful", "POLAR"));
			Assert::AreEqual(std::string("whole"), RetiredSettings::Migrate("dejudder_even_rates", "30"));
			Assert::AreEqual(std::string("whole_and_1001"), RetiredSettings::Migrate("dejudder_even_rates", "30_and_29.97"));

			// Negative control: active non-retired values pass through normalized without alteration.
			Assert::AreEqual(std::string("1d"), RetiredSettings::Migrate("adaptive_faithful", "1D"));
			Assert::IsNull(RetiredSettings::FindValue("dejudder_even_rates", "whole"));
		}

		// Verifies PicturePrecision decision table across Original, Stable, and Beta lanes
		// (supports S4-01).
		BEGIN_TEST_METHOD_ATTRIBUTE(PicturePrecision_FboFloat32AndFallbackContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PicturePrecision_FboFloat32AndFallbackContract)
		{
			// auto (-1) and on (1) request float32; off (0) requests float16.
			Assert::IsTrue(PicturePrecision::FboFloat32(-1));
			Assert::IsTrue(PicturePrecision::FboFloat32(1));
			Assert::IsFalse(PicturePrecision::FboFloat32(0));

			// Original pathway releases fallback even when lane lacks float32 or setting is off.
			Assert::IsFalse(PicturePrecision::Precision(true, false, 0).engaged);
			Assert::IsTrue(PicturePrecision::Classify(true, false, 0) == PicturePrecision::Why::None);

			// Stable lane (no float32 FBO) always engages fallback in VP-V pathway.
			Assert::IsTrue(PicturePrecision::Classify(false, false, 1) == PicturePrecision::Why::StableLane);
			Assert::IsTrue(PicturePrecision::Precision(false, false, 1).engaged);

			// Beta lane engages fallback only when fbo_float32 is explicitly off (0).
			Assert::IsTrue(PicturePrecision::Classify(false, true, 0) == PicturePrecision::Why::SettingOff);
			Assert::IsTrue(PicturePrecision::Precision(false, true, 0).engaged);
			Assert::IsTrue(PicturePrecision::Classify(false, true, -1) == PicturePrecision::Why::None);
			Assert::IsFalse(PicturePrecision::Precision(false, true, -1).engaged);
		}

		// Documents SigmaDeltaDomain::FromTarget bit-depth domain gate (supports S4-01):
		// 8-bit and 10-bit integer targets are supported; 12-bit targets return supported=false.
		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaDomain_FromTargetBitDepthContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaDomain_FromTargetBitDepthContract)
		{
			pl_color_repr r8 = {};
			r8.bits.sample_depth = 8;
			r8.bits.color_depth = 8;
			const SigmaDeltaDomain::Domain d8 = SigmaDeltaDomain::FromTarget(r8);
			Assert::IsTrue(d8.supported);
			Assert::AreEqual(8, d8.color);

			pl_color_repr r10 = {};
			r10.bits.sample_depth = 10;
			r10.bits.color_depth = 10;
			const SigmaDeltaDomain::Domain d10 = SigmaDeltaDomain::FromTarget(r10);
			Assert::IsTrue(d10.supported);
			Assert::AreEqual(10, d10.color);

			// Currently false on c3307aec6 — which S4-01 flags because CoreSegments.inl:1238
			// reuses ditherDomain.supported to disable output_fbo_float32 on 12-bit targets.
			pl_color_repr r12 = {};
			r12.bits.sample_depth = 12;
			r12.bits.color_depth = 12;
			const SigmaDeltaDomain::Domain d12 = SigmaDeltaDomain::FromTarget(r12);
			Assert::IsFalse(d12.supported);
			Assert::AreEqual(12, d12.color);
		}

		// Verifies TdV2::EvaluateQueuePriority latency-mode Temporal Detail fallback engagement
		// (supports S4-02: NoteTemporalDetailHost must not erase qp.tdLatencyFallback).
		BEGIN_TEST_METHOD_ATTRIBUTE(TdV2Scheduler_QueuePriorityLatencyModeContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdV2Scheduler_QueuePriorityLatencyModeContract)
		{
			// Competitive mode with Temporal Detail enabled must refuse TD and engage fallback.
			TdV2::QueuePriorityInput compIn;
			compIn.tdEnabled = true;
			compIn.latencyMode = VpSkeleton::Admission::LatencyMode::Competitive;
			compIn.tdGamesMode = true;
			const TdV2::QueuePriorityDecision compDec = TdV2::EvaluateQueuePriority(compIn);
			Assert::IsFalse(compDec.tdProductsAllowed);
			Assert::IsTrue(compDec.tdRefusedByLatencyMode);
			Assert::IsTrue(compDec.tdLatencyFallback.engaged);

			// Games mode with td_games_mode=off must refuse TD and engage fallback.
			TdV2::QueuePriorityInput gamesOff;
			gamesOff.tdEnabled = true;
			gamesOff.latencyMode = VpSkeleton::Admission::LatencyMode::Games;
			gamesOff.tdGamesMode = false;
			const TdV2::QueuePriorityDecision gamesOffDec = TdV2::EvaluateQueuePriority(gamesOff);
			Assert::IsFalse(gamesOffDec.tdProductsAllowed);
			Assert::IsTrue(gamesOffDec.tdRefusedByLatencyMode);
			Assert::IsTrue(gamesOffDec.tdLatencyFallback.engaged);

			// Games mode with td_games_mode=on permits backward-only TD.
			TdV2::QueuePriorityInput gamesOn;
			gamesOn.tdEnabled = true;
			gamesOn.latencyMode = VpSkeleton::Admission::LatencyMode::Games;
			gamesOn.tdGamesMode = true;
			const TdV2::QueuePriorityDecision gamesOnDec = TdV2::EvaluateQueuePriority(gamesOn);
			Assert::IsTrue(gamesOnDec.tdProductsAllowed);
			Assert::IsTrue(gamesOnDec.tdBackwardOnly);
			Assert::IsFalse(gamesOnDec.tdRefusedByLatencyMode);

			// Negative control: Competitive mode with Temporal Detail off does not refuse TD.
			TdV2::QueuePriorityInput compTdOff;
			compTdOff.tdEnabled = false;
			compTdOff.latencyMode = VpSkeleton::Admission::LatencyMode::Competitive;
			const TdV2::QueuePriorityDecision compTdOffDec = TdV2::EvaluateQueuePriority(compTdOff);
			Assert::IsFalse(compTdOffDec.tdRefusedByLatencyMode);
			Assert::IsFalse(compTdOffDec.tdLatencyFallback.engaged);
		}

		// Verifies LowLatencySlip::ModeFallbackDecision text sensitivity to tdDisabled
		// (supports S4-04: caller must gate tdDisabled on temporalDetail == "on").
		BEGIN_TEST_METHOD_ATTRIBUTE(LowLatencySlip_ModeFallbackDecisionContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowLatencySlip_ModeFallbackDecisionContract)
		{
			const FallbackCatalog::Decision compTdOn =
				VpQueueTiming::LowLatency::ModeFallbackDecision(
					VpSkeleton::Admission::LatencyMode::Competitive, false, true, true);
			Assert::IsTrue(compTdOn.engaged);
			Assert::IsTrue(compTdOn.reason.find("zero TD products") != std::string::npos);

			// Same-input negative control: tdDisabled=false omits the TD-refusal clause.
			const FallbackCatalog::Decision compTdOff =
				VpQueueTiming::LowLatency::ModeFallbackDecision(
					VpSkeleton::Admission::LatencyMode::Competitive, false, false, true);
			Assert::IsTrue(compTdOff.engaged);
			Assert::IsTrue(compTdOff.reason.find("zero TD products") == std::string::npos);

			const FallbackCatalog::Decision standard =
				VpQueueTiming::LowLatency::ModeFallbackDecision(
					VpSkeleton::Admission::LatencyMode::Standard, false, false, false);
			Assert::IsFalse(standard.engaged);
		}

		// Verifies SdrToneShape::Active reacts to headroom > 0 even when knee is false
		// (supports S3-02: ApplyOriginal must clear both knee and headroom).
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShape_ActiveStateHeadroomContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShape_ActiveStateHeadroomContract)
		{
			SdrToneShape::Settings neutral;
			Assert::IsFalse(SdrToneShape::Active(neutral));

			SdrToneShape::Settings headroomOnly;
			headroomOnly.knee = false;
			headroomOnly.headroom = 0.25;
			Assert::IsTrue(SdrToneShape::Active(headroomOnly));

			SdrToneShape::Settings kneeOnly;
			kneeOnly.knee = true;
			kneeOnly.headroom = 0.0;
			Assert::IsTrue(SdrToneShape::Active(kneeOnly));
		}

		// Verifies single source of truth for look-ahead ceiling (supports S2-02).
		BEGIN_TEST_METHOD_ATTRIBUTE(AheadCeiling_SingleSourceOfTruthContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AheadCeiling_SingleSourceOfTruthContract)
		{
			Assert::AreEqual(static_cast<unsigned int>(6), static_cast<unsigned int>(VpSkeleton::kAheadCeiling));
		}

		// Box 2 C-02: Vpv::ApplyPolicy::ClassifyChanges delegates to ApplyPolicyDetail::IsVpvLiveSection (dotted sub-sections).
		BEGIN_TEST_METHOD_ATTRIBUTE(ApplyPolicy_LiveSectionDottedPrefixContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ApplyPolicy_LiveSectionDottedPrefixContract)
		{
			using Action = ConfigurationApplyPolicy::Action;
			auto classify = [](const char* section) {
				return Vpv::ApplyPolicy::ClassifyChanges({ { section, "probe" } }, false);
			};
			Assert::IsTrue(classify("projector") == Action::ApplyProfiles);
			Assert::IsTrue(classify("projector.jvc") == Action::ApplyProfiles);
			Assert::IsTrue(classify("projector_foo") == Action::SaveOnly);
			Assert::IsTrue(classify("calibration") == Action::ApplyProfiles);
			Assert::IsTrue(classify("calibration.lut") == Action::ApplyProfiles);
			Assert::IsTrue(classify("calibration_bar") == Action::SaveOnly);
			Assert::IsTrue(classify("led_drive.barco") == Action::ApplyProfiles);
			Assert::IsTrue(classify("led_drive_fake") == Action::SaveOnly);
			Assert::IsTrue(classify("dynamic_drive.zone") == Action::ApplyProfiles);
			Assert::IsTrue(classify("dynamic_drive_fake") == Action::SaveOnly);
		}
	};
}
