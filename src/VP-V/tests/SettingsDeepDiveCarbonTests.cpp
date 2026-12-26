// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Additive C++14 CPU regression suite for VP-V Settings Deep-Dive (Carbon):
//   - Track 1: vpv.cfg schema, ReadBase flat section coverage, sidecar .default section fallback,
//     [shader.standard*] param_* sidecar ownership, bounded adaptive pair clamping + InvalidChoice,
//     [vpv.camera] ToConfigText / FitSwitches round-trip, [led_drive*]/[projector*]/[ambient]/[calibration]
//     bounded parsing and section resolution, and ReadViewportBlanking bounds / Original-pathway guard.
//   - Track 3: CopyLive vpvCameraValues/vpvSkeletonValues propagation, VpvApplyPolicy interface/effect
//     parity, and LookupNormalizedProfileSetting scaling/motion/viewport group coverage.
//   - Track 4: PipelineSlots::SwitchHonoured(ColourAppearance), Dejudder::EffectiveTaperSad safety floor,
//     StatusText / StatusExtension Camera + Skeleton + non-TD Bundle visibility, and VpvTierModel
//     boolean 0==off / dejudder_strength_even GPU budget parity.

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <DisplayRuleExpression.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <RendererProfileConfig.h>

#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/config/config_pages/VpvTierModel.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/control/diagnostics/StatusExtension.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/input/capture/filesource/FileHostSettings.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cmath>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

std::string LookupNormalizedProfileSetting(
	const RendererProfileConfig::Model& model,
	const RendererProfileConfig::Selections& effective,
	const char* key,
	const std::string& fallback);

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	struct ScopedChoiceNoticeReset
	{
		ScopedChoiceNoticeReset()
		{
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
		}
		~ScopedChoiceNoticeReset()
		{
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
		}
		ScopedChoiceNoticeReset(const ScopedChoiceNoticeReset&) = delete;
		ScopedChoiceNoticeReset& operator=(const ScopedChoiceNoticeReset&) = delete;
	};

	std::string NarrowAscii(const std::wstring& wide)
	{
		std::string out;
		out.reserve(wide.size());
		for (size_t i = 0; i < wide.size(); ++i)
			out.push_back(static_cast<char>(wide[i] & 0xFF));
		return out;
	}

	bool LoadIniInIsolatedDir(const VpvTestSupport::ScopedTempDir& dir,
		const std::string& iniText,
		ConfigFile& outConfig,
		const char* filename = "VideoProcessor.cfg")
	{
		const std::string fullPath = dir.path + "\\" + filename;
		{
			std::ofstream out(fullPath.c_str(), std::ios::binary | std::ios::trunc);
			if (!out.is_open())
				return false;
			out.write(iniText.data(), static_cast<std::streamsize>(iniText.size()));
		}
		return outConfig.Load(fullPath, ConfigFile::ReadPolicy::Fresh) &&
			outConfig.GetWarnings().empty();
	}
}

namespace SettingsDeepDiveCarbonTests
{
	TEST_CLASS(SettingsDeepDiveCarbonCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(T1_ReadBaseHonoursFlatBaseSectionProfileKeysWithoutPollutingProfileValues)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_ReadBaseHonoursFlatBaseSectionProfileKeysWithoutPollutingProfileValues)
		{
			ScopedChoiceNoticeReset reset;

			VpvTestSupport::ScopedTempDir dir("vpv-dd-flat");
			ConfigFile flatCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dir,
				"[display]\n"
				"source_resolution: native\n"
				"[vpvr.display]\n"
				"sdr_tone_shape: knee\n"
				"[vprenderer]\n"
				"dejudder_strength: 0.65\n"
				"hdr10_plus: auto\n",
				flatCfg));

			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadBase(flatCfg, fields);
			Assert::AreEqual(std::string("native"), fields.sourceResolution);
			Assert::IsTrue(fields.sdrTone.knee);
			Assert::AreEqual(0.65, fields.dejudderStrength, 1e-6);
			Assert::AreEqual(std::string("auto"), fields.hdr10Plus);
			Assert::IsTrue(fields.profileValues.empty(),
				L"Flat base sections must not inject synthetic entries into profileValues");

			// Negative control: empty config leaves defaults untouched and reports zero InvalidChoice notices.
			VpvTestSupport::ScopedTempDir emptyDir("vpv-dd-empty");
			ConfigFile emptyCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(emptyDir, "", emptyCfg));
			VpvRenderer::Fields defaults;
			VpvRendererSettings::ReadBase(emptyCfg, defaults);
			Assert::AreEqual(std::string("auto"), defaults.sourceResolution);
			Assert::IsFalse(defaults.sdrTone.knee);
			Assert::AreEqual(0.0, defaults.dejudderStrength, 1e-6);
			Assert::AreEqual(std::string("off"), defaults.hdr10Plus);
			Assert::AreEqual(static_cast<size_t>(0), InvalidChoice::SessionCount());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_SidecarDefaultSectionFallbackAndConditionalOverridePrecedence)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_SidecarDefaultSectionFallbackAndConditionalOverridePrecedence)
		{
			VpvTestSupport::ScopedTempDir dir1("vpv-dd-sec1");
			ConfigFile vpvOnlyDefault;
			Assert::IsTrue(LoadIniInIsolatedDir(dir1,
				"[vprenderer.default]\n"
				"dejudder_strength: 0.4\n"
				"[vprenderer.orphan_without_when]\n"
				"dejudder_strength: 0.9\n",
				vpvOnlyDefault,
				"vpv.cfg"));

			const DisplayRuleExpression::ValueLookup emptyLookup =
				[](const std::string&, std::string&) { return false; };

			std::vector<Vpv::ProfileRules::MatchedSection> matched;
			std::string err;
			Assert::IsTrue(Vpv::ProfileRules::SelectSidecarRendererSections(
				vpvOnlyDefault, emptyLookup, matched, &err));
			size_t displayMatches = 0;
			const Vpv::ProfileRules::MatchedSection* displayMatch = nullptr;
			for (size_t i = 0; i < matched.size(); ++i)
			{
				Assert::AreNotEqual(std::string("vprenderer.orphan_without_when"), matched[i].section,
					L"Non-default section without when: must be ignored");
				if (matched[i].group == "display")
				{
					++displayMatches;
					displayMatch = &matched[i];
				}
			}
			Assert::AreEqual(static_cast<size_t>(1), displayMatches,
				L"Exactly one display group section must match unconditional [vprenderer.default]");
			Assert::IsNotNull(displayMatch);
			Assert::AreEqual(std::string("vprenderer.default"), displayMatch->section);
			Assert::IsFalse(displayMatch->contentGated);

			// Specificity precedence negative control: a matching conditional rule outranks unconditional .default.
			VpvTestSupport::ScopedTempDir dir2("vpv-dd-sec2");
			ConfigFile withConditional;
			Assert::IsTrue(LoadIniInIsolatedDir(dir2,
				"[vprenderer.default]\n"
				"dejudder_strength: 0.4\n"
				"[vprenderer.cinema]\n"
				"when: $ambient == \"dark\"\n"
				"dejudder_strength: 0.8\n",
				withConditional,
				"vpv.cfg"));

			const DisplayRuleExpression::ValueLookup darkLookup =
				[](const std::string& key, std::string& value) {
					if (key == "ambient") { value = "dark"; return true; }
					return false;
				};
			matched.clear();
			Assert::IsTrue(Vpv::ProfileRules::SelectSidecarRendererSections(
				withConditional, darkLookup, matched, &err));
			displayMatches = 0;
			displayMatch = nullptr;
			for (size_t i = 0; i < matched.size(); ++i)
			{
				if (matched[i].group == "display")
				{
					++displayMatches;
					displayMatch = &matched[i];
				}
			}
			Assert::AreEqual(static_cast<size_t>(1), displayMatches,
				L"Exactly one display group section must match when conditional rule beats .default");
			Assert::IsNotNull(displayMatch);
			Assert::AreEqual(std::string("vprenderer.cinema"), displayMatch->section);
			Assert::IsFalse(displayMatch->contentGated);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_SidecarOwnsStandardShaderParamKeysWhilePreservingBillShaderKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_SidecarOwnsStandardShaderParamKeysWhilePreservingBillShaderKeys)
		{
			Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedKey("shader.standard", "param_sharpness", "0.5"));
			Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedKey("shader.standard.film", "param_gain", "1.2"));
			// Negative controls: Bill's own shader keys and non-standard shader sections remain Bill-owned.
			Assert::IsFalse(Vpv::SidecarConfig::IsVpvOwnedKey("shader.standard.film", "glsl", "sharp.glsl"));
			Assert::IsFalse(Vpv::SidecarConfig::IsVpvOwnedKey("shader.custom.film", "param_gain", "1.2"));

			// AUDIT-3-8-R2-A §4 granted waiver: param_curve_height stays in the Bill text and is not in the VP-V text
			// (IsVpvOwnedKey lines kept intact above); verify VP-V still applies 0.75 after the split.
			std::string billOut;
			std::string vpvOut;
			Vpv::SidecarConfig::SplitMixedConfigText(
				"[shader.standard.film]\n"
				"shader_type: custom\n"
				"glsl_file: adaptive-sharpen.glsl\n"
				"param_curve_height: 0.75\n",
				billOut,
				vpvOut);
			Assert::IsTrue(billOut.find("glsl_file: adaptive-sharpen.glsl") != std::string::npos);
			Assert::IsTrue(billOut.find("param_curve_height: 0.75") != std::string::npos);
			Assert::IsTrue(vpvOut.find("param_curve_height") == std::string::npos);
			VpvTestSupport::ScopedTempDir dirSplit("vpv-dd-shader-split");
			ConfigFile hostCfg;
			ConfigFile vpvCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirSplit, billOut, hostCfg));
			Assert::IsTrue(LoadIniInIsolatedDir(dirSplit, vpvOut, vpvCfg));
			Vpv::TargetShaderPolicy::CustomShaderParamTable table;
			Vpv::TargetShaderPolicy::CollectCustomShaderParametersWithSidecar(hostCfg, vpvCfg, table);
			const auto secIt = table.find("shader.standard.film");
			Assert::IsTrue(secIt != table.end(), L"VP-V must still collect shader.standard.film params after split");
			const auto valIt = secIt->second.find("curve_height");
			const auto valItPref = secIt->second.find("param_curve_height");
			const bool applied075 = (valIt != secIt->second.end() && valIt->second == "0.75")
				|| (valItPref != secIt->second.end() && valItPref->second == "0.75");
			Assert::IsTrue(applied075, L"VP-V must still apply param_curve_height = 0.75 after split");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_AdaptivePairClampsStayWithinSchemaBoundsAndReportInvalidChoice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_AdaptivePairClampsStayWithinSchemaBoundsAndReportInvalidChoice)
		{
			ScopedChoiceNoticeReset reset;

			VpvTestSupport::ScopedTempDir dirValid("vpv-dd-adap1");
			ConfigFile validCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirValid,
				"[vprenderer.default]\n"
				"adaptive_edge_lo: 10\n"
				"adaptive_edge_hi: 40\n"
				"adaptive_grain_lo: 2\n"
				"adaptive_grain_hi: 8\n"
				"adaptive_motion_speed_lo: 0.5\n"
				"adaptive_motion_speed_hi: 2.0\n",
				validCfg));
			VpvRenderer::Fields validFields;
			VpvRendererSettings::ReadProfile(validCfg, "vprenderer.default", "default", false, validFields);
			Assert::AreEqual(static_cast<size_t>(0), InvalidChoice::SessionCount(),
				L"Negative control: ordered adaptive lo/hi pairs emit zero InvalidChoice notices");

			VpvTestSupport::ScopedTempDir dirMax("vpv-dd-adap2");
			ConfigFile maxBoundaryCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirMax,
				"[vprenderer.default]\n"
				"adaptive_edge_lo: 255\n"
				"adaptive_edge_hi: 255\n"
				"adaptive_grain_lo: 64\n"
				"adaptive_grain_hi: 64\n"
				"adaptive_motion_speed_lo: 10\n"
				"adaptive_motion_speed_hi: 10\n",
				maxBoundaryCfg));
			VpvRenderer::Fields clampedFields;
			VpvRendererSettings::ReadProfile(maxBoundaryCfg, "vprenderer.default", "default", false, clampedFields);
			Assert::IsTrue(clampedFields.adaptive.edgeHi <= 255.0f, L"adaptive_edge_hi must not exceed schema max 255");
			Assert::IsTrue(clampedFields.adaptive.grainHi <= 64.0f, L"adaptive_grain_hi must not exceed schema max 64");
			Assert::IsTrue(clampedFields.adaptive.motionSpeedHi <= 10.0f, L"adaptive_motion_hi must not exceed schema max 10");
			Assert::AreEqual(static_cast<size_t>(3), InvalidChoice::SessionCount(),
				L"Inverted/equal adaptive pairs must report visible InvalidChoice notices");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_CameraSettingsRoundTripsAheadFitAndFitSwitchesWithExplicitFlags)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_CameraSettingsRoundTripsAheadFitAndFitSwitchesWithExplicitFlags)
		{
			// Negative control: default CameraSettings omits link/fit keys from ToConfigText.
			const Vpv::Camera::CameraSettings defaultCam;
			const std::string defaultText = Vpv::Camera::ToConfigText(defaultCam);
			Assert::IsTrue(defaultText.find("camera_ahead_fit") == std::string::npos);
			Assert::IsTrue(defaultText.find("camera_fit_") == std::string::npos);

			VpvTestSupport::ScopedTempDir dir1("vpv-dd-cam1");
			ConfigFile configured;
			Assert::IsTrue(LoadIniInIsolatedDir(dir1,
				"[vpv.camera]\n"
				"camera_model: on\n"
				"camera_ahead_fit: on\n"
				"camera_fit_water_exclude: on\n"
				"camera_fit_dyn_texture: off\n"
				"camera_fit_static_camera: on\n",
				configured,
				"vpv.cfg"));
			const Vpv::Camera::CameraSettings parsed = Vpv::Camera::Parse(configured);
			Assert::IsTrue(parsed.aheadFit && parsed.aheadFitExplicit);
			Assert::IsTrue(parsed.fit.waterExclude && parsed.fit.waterExcludeExplicit);
			Assert::IsTrue(!parsed.fit.dynTexture && parsed.fit.dynTextureExplicit);
			Assert::IsTrue(parsed.fit.staticCamera && parsed.fit.staticCameraExplicit);

			const std::string serialized = Vpv::Camera::ToConfigText(parsed);
			VpvTestSupport::ScopedTempDir dir2("vpv-dd-cam2");
			ConfigFile reloadedCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dir2, serialized, reloadedCfg, "vpv.cfg"));
			const Vpv::Camera::CameraSettings roundTripped = Vpv::Camera::Parse(reloadedCfg);
			Assert::IsTrue(parsed == roundTripped,
				L"CameraSettings::ToConfigText -> Parse must preserve aheadFit, camera_fit_*, and explicit flags");

			Vpv::Camera::CameraSettings implicitCopy = roundTripped;
			implicitCopy.fit.dynTextureExplicit = false;
			Assert::IsFalse(roundTripped == implicitCopy,
				L"FitSwitches::operator== must distinguish explicit off from unset default");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_LedDriveProjectorAmbientAndCalibrationParsersEnforceSchemaBounds)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_LedDriveProjectorAmbientAndCalibrationParsersEnforceSchemaBounds)
		{
			ScopedChoiceNoticeReset reset;

			// 1. DynamicDriveParams default compensationEotf matches LedDriveConfig (2.41) + bare section fallback.
			Assert::AreEqual(LedDrive::LedDriveConfig().compensationEotf,
				LedDrive::DynamicDriveParams().compensationEotf, 1e-9);

			VpvTestSupport::ScopedTempDir dirDrive("vpv-dd-drv");
			ConfigFile bareDriveCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirDrive,
				"[projector]\n"
				"port: COM7\n"
				"led_latency_ms: 95\n"
				"[dynamic_drive]\n"
				"gamma_boost: 2.4\n"
				"knee: 99.0\n",
				bareDriveCfg,
				"vpv.cfg"));
			Assert::AreEqual(std::string("projector"), LedDrive::ResolveProjectorSection(bareDriveCfg));
			Assert::AreEqual(std::string("dynamic_drive"), LedDrive::ResolveLedDriveSection(bareDriveCfg));
			const LedDrive::ProjectorConfig proj = LedDrive::ReadProjectorConfig(bareDriveCfg);
			Assert::AreEqual(std::string("COM7"), proj.port);
			Assert::AreEqual(95, proj.ledLatencyMs);
			const LedDrive::LedDriveConfig led = LedDrive::ReadLedDriveConfig(bareDriveCfg);
			Assert::AreEqual(2.4, led.gammaBoost, 1e-9, L"Valid gamma_boost=2.4 in [1.0, 3.0] must apply");
			Assert::AreEqual(LedDrive::LedDriveConfig().knee, led.knee, 1e-9,
				L"Out-of-range knee=99.0 must retain default instead of corrupting struct");

			// 2. Ambient::Read enforces port & upper bounds, preserves multiple errors, and clashes against bare [projector].
			VpvTestSupport::ScopedTempDir dirAmb1("vpv-dd-amb1");
			ConfigFile badAmbientCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirAmb1,
				"[ambient]\n"
				"mode: sensor\n"
				"port: INVALID_PORT\n"
				"lux_lit: 500000\n"
				"hold_s: 999\n",
				badAmbientCfg,
				"vpv.cfg"));
			Ambient::Settings ambSettings;
			std::string ambErr;
			Assert::IsFalse(Ambient::Read(badAmbientCfg, ambSettings, ambErr));
			Assert::IsTrue(ambErr.find("ambient.port") != std::string::npos);
			Assert::IsTrue(ambErr.find("ambient.lux_lit") != std::string::npos);
			Assert::IsTrue(ambErr.find("ambient.hold_s") != std::string::npos);

			VpvTestSupport::ScopedTempDir dirAmb2("vpv-dd-amb2");
			ConfigFile clashCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirAmb2,
				"[projector]\nport: COM7\n"
				"[ambient]\nmode: sensor\nport: com7\nlux_lit: 10\nlux_dark: 25\n",
				clashCfg,
				"vpv.cfg"));
			std::string clashErr;
			Assert::IsTrue(Ambient::PortClashesWithProjector(clashCfg, clashErr));
			Assert::IsTrue(Ambient::Read(clashCfg, ambSettings, ambErr));
			Assert::AreEqual(10.0, ambSettings.luxDark, 1e-9);
			Assert::IsTrue(InvalidChoice::SessionCount() >= 1,
				L"lux_dark > lux_lit hysteresis clamp must emit InvalidChoice::Report");

			// 3. Calibration::ReadSettings rejects atoi garbage/overflow and out-of-range floats.
			VpvTestSupport::ScopedTempDir dirCal("vpv-dd-cal");
			ConfigFile calCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dirCal,
				"[calibration]\n"
				"meter_port: 999999999999999\n"
				"settle_ms: 250ms_garbage\n"
				"target_gamma: 9.5\n"
				"lut_size: 33extra\n"
				"warmup_minutes: 15\n",
				calCfg,
				"vpv.cfg"));
			const Calibration::CalibrationSettings cal = Calibration::ReadSettings(calCfg);
			const Calibration::CalibrationSettings calDefault;
			Assert::AreEqual(calDefault.meterPort, cal.meterPort);
			Assert::AreEqual(calDefault.settleMs, cal.settleMs);
			Assert::AreEqual(calDefault.targetGamma, cal.targetGamma, 1e-9);
			Assert::AreEqual(calDefault.lutSize, cal.lutSize);
			Assert::AreEqual(15, cal.warmupMinutes, L"Negative control: valid integer warmup_minutes=15 applies");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_ViewportBlankingEnforcesMaxInsetOriginalGuardAndFileHostBoolDiagnostic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_ViewportBlankingEnforcesMaxInsetOriginalGuardAndFileHostBoolDiagnostic)
		{
			ScopedChoiceNoticeReset reset;

			VpvTestSupport::ScopedTempDir dir1("vpv-dd-vb1");
			ConfigFile vpCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dir1,
				"[display]\nblank_left: 24\n"
				"[vprenderer]\nblank_top: 50000\n"
				"[vprenderer.viewport.scope]\nblank_right: 48\n",
				vpCfg));
			const auto blank = Vpv::ProfileQueueAdvice::ReadViewportBlanking(vpCfg, "scope");
			Assert::AreEqual(24, blank.left);
			Assert::AreEqual(0, blank.top, L"blank_top=50000 > EdgeBlanking::MAX_INSET_PIXELS must be rejected");
			Assert::AreEqual(48, blank.right);
			Assert::AreEqual(static_cast<size_t>(1), InvalidChoice::SessionCount());

			// Original pathway negative control: ReadViewportBlanking returns 0 insets.
			VpvTestSupport::ScopedTempDir dir2("vpv-dd-vb2");
			ConfigFile origCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dir2,
				"[vpv]\npipeline_original_pathway: on\n"
				"[vprenderer]\nblank_left: 24\n",
				origCfg));
			const auto origBlank = Vpv::ProfileQueueAdvice::ReadViewportBlanking(origCfg, "scope");
			Assert::AreEqual(0, origBlank.left);

			// FileHostSettings surfaces invalid use_beta_libplacebo in problems vector.
			VpvTestSupport::ScopedTempDir dir3("vpv-dd-fhs");
			ConfigFile badFileCfg;
			Assert::IsTrue(LoadIniInIsolatedDir(dir3, "[general]\nuse_beta_libplacebo: maybe\n", badFileCfg));
			std::vector<std::string> problems;
			(void)FileSource::ReadFileHostSettings(badFileCfg, &problems);
			Assert::AreEqual(static_cast<size_t>(1), problems.size());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T3_CopyLiveCopiesCameraAndSkeletonValueMapsAndApplyPolicyAligns)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T3_CopyLiveCopiesCameraAndSkeletonValueMapsAndApplyPolicyAligns)
		{
			VpvRenderer::Fields current;
			current.pipelineOriginalPathway = false;
			VpvRenderer::Fields next = current;
			next.pipelineOriginalPathway = true; // restart-only field (must NOT be copied by CopyLive)
			next.vpvCameraSnapshot = "camera_model=on";
			next.vpvSkeletonSnapshot = "camera_link=report";
			next.vpvCameraValues["camera_model"] = "on";
			next.vpvSkeletonValues["camera_link"] = "report";

			VpvRendererSettings::CopyLive(current, next);
			Assert::AreEqual(std::string("on"), current.vpvCameraValues["camera_model"],
				L"CopyLive must propagate vpvCameraValues map to live CoreSegments");
			Assert::AreEqual(std::string("report"), current.vpvSkeletonValues["camera_link"],
				L"CopyLive must propagate vpvSkeletonValues map to live CoreSegments");
			Assert::IsFalse(current.pipelineOriginalPathway,
				L"Negative control: CopyLive must not copy restart-only pipelineOriginalPathway");

			// ApplyPolicy parity for retirement_a..d and calibration EffectCategory.
			Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvInterfaceKey("vpv", "retirement_a"));
			Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvInterfaceKey("vpv", "retirement_d"));
			Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvInterfaceKey("vpv", "pipeline_order"));
			const char* calCat = Vpv::ApplyPolicy::EffectCategory("calibration");
			Assert::IsNotNull(calCat);
			Assert::AreEqual(std::string("Calibration"), std::string(calCat));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T3_ProfileOverridePolicyIncludesScalingMotionAndViewportGroups)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T3_ProfileOverridePolicyIncludesScalingMotionAndViewportGroups)
		{
			RendererProfileConfig::Model model;
			model.profiles["scaling.sharp"].settings["source_resolution"] = "Auto";
			model.profiles["motion.film"].settings["dejudder_strength"] = "0.75";
			model.profiles["viewport.scope"].settings["blank_top"] = "32";

			RendererProfileConfig::Selections effective;
			effective["scaling"].push_back("sharp");
			effective["motion"].push_back("film");
			effective["viewport"].push_back("scope");

			Assert::AreEqual(std::string("auto"),
				LookupNormalizedProfileSetting(model, effective, "source_resolution", "native"));
			Assert::AreEqual(std::string("0.75"),
				LookupNormalizedProfileSetting(model, effective, "dejudder_strength", "0"));
			Assert::AreEqual(std::string("32"),
				LookupNormalizedProfileSetting(model, effective, "blank_top", "0"));
			// Negative control: unselected profile value falls back cleanly.
			Assert::AreEqual(std::string("fallback_val"),
				LookupNormalizedProfileSetting(model, effective, "nonexistent_key", "FALLBACK_VAL"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T4_SlotSwitchColourAppearanceAndEffectiveTaperSadInvariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T4_SlotSwitchColourAppearanceAndEffectiveTaperSadInvariants)
		{
			Assert::IsTrue(PipelineSlots::SwitchHonoured(PipelineSlots::Id::ColourAppearance),
				L"colour.appearance checks pipelineSlots.Runs(ColourAppearance) and must be honoured in pipeline_slots_off");
			// Negative control: unswitched capture slot remains false.
			Assert::IsFalse(PipelineSlots::SwitchHonoured(PipelineSlots::Id::InputCapture));

			// EffectiveTaperSad guarantees taper_sad > matchTolerance even when configured taper_sad <= matchTolerance.
			Assert::IsTrue(Dejudder::EffectiveTaperSad(4.5f, 0.0f) > 4.5f);
			Assert::IsTrue(Dejudder::EffectiveTaperSad(4.5f, 4.5f) > 4.5f);
			Assert::IsTrue(Dejudder::EffectiveTaperSad(4.5f, 2.0f) > 4.5f);
			Assert::AreEqual(12.0f, Dejudder::EffectiveTaperSad(4.5f, 12.0f), 1e-6f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T4_StatusTextAndBundleSurfaceCameraSkeletonAndNonTdRendererLines)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T4_StatusTextAndBundleSurfaceCameraSkeletonAndNonTdRendererLines)
		{
			VpStatusText::RendererLines<wchar_t> lines;
			lines.appearance.Set(true, L"dark (CAM16)");
			lines.btbWtw.Set(true, L"kept (0.12 ms)");
			lines.sceneCuts.Set(true, L"scene cuts: U7 (3 cuts, 0 frames unanswered)");
			lines.fastObjects.Set(true, L"fast_objects: 1 tracked");
			lines.lowLatency.Set(true, L"Low latency (games): 0 slips");
			lines.grainSeparation.Set(true, L"active");
			lines.outputDepth.Set(true, L"10-bit matched");
			lines.hdr10Plus.Set(true, L"HDR10+ dynamic");

			const std::vector<std::string> extEntries = {
				"resync=clean",
				"camera=link report (120 pairs)",
				"camera=model pan+zoom",
				"skeleton=lane idle"
			};
			VpStatusText::SetExtensionLines(lines, extEntries,
				[](const std::string& s) { return VpStatusText::Widen<wchar_t>(s.c_str()); });
			Assert::IsTrue(lines.camera.known);
			Assert::AreEqual(std::wstring(L"link report (120 pairs); model pan+zoom"), lines.camera.text,
				L"Duplicate camera= lines from camera_link and camera_model must be joined rather than dropped");
			Assert::IsTrue(lines.skeleton.known);
			Assert::AreEqual(std::wstring(L"lane idle"), lines.skeleton.text);

			const std::wstring wire = VpStatusText::ComposeRendererModule(lines);
			const StatusExtension::Snapshot snap = StatusExtension::Read(true, true, wire);
			const StatusExtension::DialogTexts dlgTexts;
			const StatusExtension::Rows ctrlI = StatusExtension::CtrlIRows(snap, dlgTexts, true);

			bool sawCameraRow = false;
			bool sawSkeletonRow = false;
			for (size_t i = 0; i < ctrlI.afterShaders.size(); ++i)
			{
				if (ctrlI.afterShaders[i].label == L"Camera:" &&
					ctrlI.afterShaders[i].value == L"link report (120 pairs); model pan+zoom")
					sawCameraRow = true;
				if (ctrlI.afterShaders[i].label == L"Skeleton:" &&
					ctrlI.afterShaders[i].value == L"lane idle")
					sawSkeletonRow = true;
			}
			Assert::IsTrue(sawCameraRow, L"Ctrl+I rows must include Camera:");
			Assert::IsTrue(sawSkeletonRow, L"Ctrl+I rows must include Skeleton:");

			const StatusExtension::HostLines host;
			const StatusExtension::Pairs bundle = StatusExtension::Bundle(snap, host, &NarrowAscii);
			std::map<std::string, std::string> bundleMap(bundle.begin(), bundle.end());
			Assert::AreEqual(std::string("dark (CAM16)"), bundleMap["appearance"]);
			Assert::AreEqual(std::string("kept (0.12 ms)"), bundleMap["btb_wtw"]);
			Assert::AreEqual(std::string("10-bit matched"), bundleMap["output_depth"]);
			Assert::AreEqual(std::string("HDR10+ dynamic"), bundleMap["hdr10_plus"]);
			Assert::AreEqual(std::string("link report (120 pairs); model pan+zoom"), bundleMap["camera"]);
			Assert::AreEqual(std::string("lane idle"), bundleMap["skeleton"]);

			// Negative control: unknown lines are omitted from bundle, and crash-state stays at 10 keys.
			const StatusExtension::Snapshot emptySnap = StatusExtension::Read(true, true, std::wstring());
			const StatusExtension::Pairs emptyBundle = StatusExtension::Bundle(emptySnap, host, &NarrowAscii);
			Assert::IsTrue(emptyBundle.empty());
			const StatusExtension::Pairs crash = StatusExtension::CrashState(emptySnap, host, dlgTexts, &NarrowAscii);
			Assert::AreEqual(static_cast<size_t>(10), crash.size());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T4_TierModelEquatesZeroWithOffAndCountsEvenCadenceDejudder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T4_TierModelEquatesZeroWithOffAndCountsEvenCadenceDejudder)
		{
			const Vpv::Table& table = Vpv::TierTable();
			Assert::IsTrue(Vpv::IsValueInOffList("0", "off"));
			Assert::IsTrue(Vpv::IsValueInOffList("false", "off"));
			Assert::IsFalse(Vpv::IsValueInOffList("1", "off"));

			const Vpv::FeatureCost* dejudderCost = table.FindCost("dejudder_strength");
			Assert::IsNotNull(dejudderCost);

			// Negative control: both uneven and even dejudder at 0 -> disabled.
			const auto bothOffGetter = [](const std::string& k) -> std::string {
				if (k == "dejudder_strength") return "0";
				if (k == "dejudder_strength_even") return "0";
				return "";
			};
			Assert::IsFalse(Vpv::IsFeatureEnabled(table, *dejudderCost, bothOffGetter));

			// Even-cadence dejudder enabled while uneven is 0 -> budget counts dejudder_strength!
			const auto evenOnlyGetter = [](const std::string& k) -> std::string {
				if (k == "dejudder_strength") return "0";
				if (k == "dejudder_strength_even") return "0.6";
				return "";
			};
			Assert::IsTrue(Vpv::IsFeatureEnabled(table, *dejudderCost, evenOnlyGetter));
		}
	};
}
