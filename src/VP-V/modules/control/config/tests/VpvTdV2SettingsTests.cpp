// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-SET-1: the one production mapping VpvRenderer::Fields td_* -> TdV2::TdV2RuntimeSettings -> TdV2::BuildTdV2Config
// (VpvTdV2Settings.h), with every value validated by the module's own parser TdV2::ParseTdV2Settings.
// One case per key: a non-default value stored through Assign() changes the engine Config (td_overlay: the runtime
// overlay, it has no Config field); default fields give exactly BuildTdV2Config(TdV2RuntimeSettings{}); invalid values are
// rejected with the parser's diagnostic and leave the field untouched; the Original pathway forces TD off.
// TD-SET-2 (package A, settings completion): td_blind_estimator and six keys for existing Config fields (td_dpb_detail_bank,
// td_huber_renorm, td_trajectory_dilation, td_bokeh_mode, td_skip_fine_band_in_bokeh, td_lm_only) reach the engine through the
// same table; the default profile with temporal_detail = on is the shipping point P0 member for member; td_overlay is
// reserved (no Config field) and says so in the status line.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>

#include <ConfigFile.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace VpvTdV2SettingsNs
{
	using namespace TdV2;

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	// The Config fields the settings path writes (BuildTdV2Config), compared one by one.
	static bool SameSettingsFields(const Config& a, const Config& b)
	{
		return a.mode == b.mode && a.preset == b.preset && a.residualMode == b.residualMode &&
		       a.pixelBoundKappa == b.pixelBoundKappa && a.solverMode == b.solverMode &&
		       a.qualitySignalMode == b.qualitySignalMode && a.enableA2eEmpiricalPrior == b.enableA2eEmpiricalPrior &&
		       a.enableBandDependentPool == b.enableBandDependentPool &&
		       a.enableEmpiricalBayesShrinkage == b.enableEmpiricalBayesShrinkage &&
		       a.enableTwoFrameSameRoleStatsPool == b.enableTwoFrameSameRoleStatsPool &&
		       a.momentPoolRadiusCells == b.momentPoolRadiusCells && a.estimator == b.estimator && a.fableForm == b.fableForm &&
		       a.enableAnchoredCarry == b.enableAnchoredCarry && a.enableSmoothWarpVectors == b.enableSmoothWarpVectors &&
		       a.enableHardFbOcclusionGate == b.enableHardFbOcclusionGate && a.chromaReuseLumaWeights == b.chromaReuseLumaWeights &&
		       a.enableSmoothLayer4Guard == b.enableSmoothLayer4Guard &&
		       a.enableSubpixelHAttenuationDebias == b.enableSubpixelHAttenuationDebias &&
		       a.enableEdgeAwareWeightUpsample == b.enableEdgeAwareWeightUpsample &&
		       a.enableNeighborhoodSoftClamp == b.enableNeighborhoodSoftClamp && a.enableRegionTailoring == b.enableRegionTailoring &&
		       a.bokehMatchDelta == b.bokehMatchDelta && a.enableRegionDeband == b.enableRegionDeband &&
		       a.enableDpbDetailBankV2 == b.enableDpbDetailBankV2 &&
		       a.enableActiveCornerHuberRenorm == b.enableActiveCornerHuberRenorm &&
		       a.enableTrajectoryMotionDilation == b.enableTrajectoryMotionDilation && a.bokehMode == b.bokehMode &&
		       a.skipFineBandInBokeh == b.skipFineBandInBokeh && a.realTimeLmOnly == b.realTimeLmOnly;
	}

	// Every member of TdV2::Config (TdV2Config.h, 65 members at 6e4ad2c0a), compared one by one; returns the first that differs
	// ("" when all are equal). The P0 test compares the settings path against the shipping point with it.
	static std::string FirstDifferentMember(const Config& a, const Config& b)
	{
#define TD_SET_CMP(m) if (!(a.m == b.m)) return #m
		TD_SET_CMP(mode); TD_SET_CMP(residualMode); TD_SET_CMP(estimator); TD_SET_CMP(fableForm); TD_SET_CMP(solverMode);
		TD_SET_CMP(qualitySignalMode); TD_SET_CMP(enableA2eEmpiricalPrior); TD_SET_CMP(preset); TD_SET_CMP(bokehMode);
		TD_SET_CMP(pixelBoundKappa); TD_SET_CMP(enableJointCrossBandBound); TD_SET_CMP(enableAqStepScaling); TD_SET_CMP(sourceBits);
		TD_SET_CMP(cellPx); TD_SET_CMP(grainCellPx); TD_SET_CMP(maxBackRefs); TD_SET_CMP(maxAheadRefs); TD_SET_CMP(aheadCeiling);
		TD_SET_CMP(enableCarryForward); TD_SET_CMP(enableAnchoredCarry); TD_SET_CMP(maxAnchorAgeFrames); TD_SET_CMP(enableLongAnchor);
		TD_SET_CMP(enableSmoothWarpVectors); TD_SET_CMP(enableHardFbOcclusionGate); TD_SET_CMP(chromaReuseLumaWeights);
		TD_SET_CMP(enableSmoothLayer4Guard); TD_SET_CMP(enableGpuCounterSummary); TD_SET_CMP(momentPoolRadiusCells);
		TD_SET_CMP(cellProjIterations); TD_SET_CMP(enableBandDependentPool); TD_SET_CMP(enableEmpiricalBayesShrinkage);
		TD_SET_CMP(enableTwoFrameSameRoleStatsPool); TD_SET_CMP(enablePerCornerHuber); TD_SET_CMP(enableSubpixelHAttenuationDebias);
		TD_SET_CMP(enableEdgeAwareWeightUpsample); TD_SET_CMP(enableNeighborhoodSoftClamp); TD_SET_CMP(enableRegionTailoring);
		TD_SET_CMP(bokehMatchDelta); TD_SET_CMP(enableRegionDeband); TD_SET_CMP(enableNorm16RealTimeBands);
		TD_SET_CMP(enableHalfResChromaL); TD_SET_CMP(enablePhaseATileEarlyOut); TD_SET_CMP(enableBandRingCache);
		TD_SET_CMP(enableLeanChromaLumaReuse); TD_SET_CMP(enableCheckerboardCellStats); TD_SET_CMP(enableBilinearHardwareWarp);
		TD_SET_CMP(enableAuto4k60SingleRef); TD_SET_CMP(enableRoleAdaptiveK); TD_SET_CMP(enableCoverageAdaptiveK);
		TD_SET_CMP(enableForensicGopPeakV2); TD_SET_CMP(enablePeakV2SkipGrainFreeze); TD_SET_CMP(enablePeakV2AcSparsity);
		TD_SET_CMP(enablePeakV2InnovationBidir); TD_SET_CMP(enablePeakV2CadenceLock); TD_SET_CMP(enableDpbDetailBankV2);
		TD_SET_CMP(enableDpbHomographyTracking); TD_SET_CMP(enableDpbKalmanAccum); TD_SET_CMP(enableDpbAgreementVoter);
		TD_SET_CMP(enableDpbNeighborhoodEnvelopeClamp); TD_SET_CMP(maxDpbBankAgeFrames); TD_SET_CMP(skipFineBandInBokeh);
		TD_SET_CMP(realTimeLmOnly); TD_SET_CMP(enableTrajectoryMotionDilation); TD_SET_CMP(enableActiveCornerHuberRenorm);
		TD_SET_CMP(sourceHz);
#undef TD_SET_CMP
		return std::string();
	}

	struct KeyCase
	{
		const char* key;
		const char* value;   // a valid, non-default value
		std::function<bool(const TdV2RuntimeSettings&, const Config&)> changed;
	};

	static std::vector<KeyCase> AllKeyCases()
	{
		return {
			{ "temporal_detail", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.mode == Mode::On; } },
			{ "td_limit_kappa", "2.5", [](const TdV2RuntimeSettings&, const Config& c) { return c.pixelBoundKappa == 2.5; } },
			{ "td_mode", "strict", [](const TdV2RuntimeSettings&, const Config& c) { return c.residualMode == ResidualMode::Strict; } },
			{ "td_overlay", "maps", [](const TdV2RuntimeSettings& s, const Config&) { return s.overlay == OverlayMode::Maps; } },
			{ "td_solver", "legacy_clip", [](const TdV2RuntimeSettings&, const Config& c) { return c.solverMode == SolverMode::LegacyClipRescale; } },
			{ "td_quality_signal", "non_block_step", [](const TdV2RuntimeSettings&, const Config& c)
				{ return c.qualitySignalMode == QualitySignalMode::NonBlockPictureStep && !c.enableA2eEmpiricalPrior; } },
			{ "td_stats_pooling", "legacy_1x1", [](const TdV2RuntimeSettings&, const Config& c)
				{ return !c.enableBandDependentPool && !c.enableEmpiricalBayesShrinkage && c.momentPoolRadiusCells == 0; } },
			{ "td_anchored_carry", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableAnchoredCarry; } },
			{ "td_smooth_warp", "off", [](const TdV2RuntimeSettings&, const Config& c) { return !c.enableSmoothWarpVectors; } },
			{ "td_hard_fb_gate", "off", [](const TdV2RuntimeSettings&, const Config& c) { return !c.enableHardFbOcclusionGate; } },
			{ "td_chroma_weights", "reuse_luma", [](const TdV2RuntimeSettings&, const Config& c) { return c.chromaReuseLumaWeights; } },
			{ "td_smooth_grain_guard", "off", [](const TdV2RuntimeSettings&, const Config& c) { return !c.enableSmoothLayer4Guard; } },
			{ "td_subpixel_debias", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableSubpixelHAttenuationDebias; } },
			{ "td_edge_upsample", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableEdgeAwareWeightUpsample; } },
			{ "td_neighborhood_clamp", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableNeighborhoodSoftClamp; } },
			{ "td_region_tailoring", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableRegionTailoring; } },
			{ "td_bokeh_match_delta", "0.25", [](const TdV2RuntimeSettings&, const Config& c) { return c.bokehMatchDelta == kBokehMatchDeltaNormal; } },
			{ "td_region_deband", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableRegionDeband; } },
			// TD-SET-2: the Fable estimator switch (parsed by the module since TD-OPT-1) and six keys for existing Config fields.
			{ "td_blind_estimator", "fable_full", [](const TdV2RuntimeSettings&, const Config& c)
				{ return c.estimator == VarianceEstimator::FableEnergy && c.fableForm == FableForm::Full; } },
			{ "td_dpb_detail_bank", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableDpbDetailBankV2; } },
			{ "td_huber_renorm", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.enableActiveCornerHuberRenorm; } },
			{ "td_trajectory_dilation", "off", [](const TdV2RuntimeSettings&, const Config& c) { return !c.enableTrajectoryMotionDilation; } },
			{ "td_bokeh_mode", "low_band_only", [](const TdV2RuntimeSettings&, const Config& c) { return c.bokehMode == BokehMode::LowBandCellOnly; } },
			{ "td_skip_fine_band_in_bokeh", "off", [](const TdV2RuntimeSettings&, const Config& c) { return !c.skipFineBandInBokeh; } },
			{ "td_lm_only", "on", [](const TdV2RuntimeSettings&, const Config& c) { return c.realTimeLmOnly; } },
		};
	}
}

	TEST_CLASS(VpvTdV2SettingsTests)
	{
	public:
		// Every key: a non-default value stored through the one parser changes the engine Config (and nothing else changes
		// a default profile); default fields map to exactly BuildTdV2Config(TdV2RuntimeSettings{}).
		TEST_METHOD(TdV2SettingsEveryKeyReachesTheEngineConfig)
		{
			using namespace VpvTdV2SettingsNs;
			const Config defCfg = BuildTdV2Config(TdV2RuntimeSettings{}, false);
			size_t n = 0;
			const VpvTdV2Settings::FieldRef* refs = VpvTdV2Settings::Fields(n);
			const std::vector<KeyCase> cases = AllKeyCases();
			Assert::IsTrue(n == cases.size() && refs != nullptr, L"every mapped key needs a case (and every case a mapped key)");
			for (const KeyCase& kc : cases)
			{
				const VpvTdV2Settings::FieldRef* r = VpvTdV2Settings::Find(kc.key);
				Assert::IsNotNull(r, Msg("key %s is not mapped", kc.key).c_str());
				VpvRenderer::Fields f;
				std::string problem;
				Assert::IsTrue(VpvTdV2Settings::Assign(f, *r, kc.value, problem), Msg("%s=%s must be accepted (%s)", kc.key, kc.value, problem.c_str()).c_str());
				std::string mapProblems;
				const TdV2RuntimeSettings rs = VpvTdV2Settings::ToTdV2RuntimeSettings(f, &mapProblems);
				const Config cfg = BuildTdV2Config(rs, false);
				Assert::IsTrue(mapProblems.empty(), Msg("%s=%s: mapping problems: %s", kc.key, kc.value, mapProblems.c_str()).c_str());
				Assert::IsTrue(kc.changed(rs, cfg), Msg("%s=%s did not reach the engine", kc.key, kc.value).c_str());
				const bool configMoved = !SameSettingsFields(cfg, defCfg);
				Assert::IsTrue(configMoved == (std::string(kc.key) != "td_overlay"),
					Msg("%s=%s: the Config must move exactly for the engine keys", kc.key, kc.value).c_str());
			}
			std::string defProblems;
			const Config fromDefaults = VpvTdV2Settings::ToTdV2Config(VpvRenderer::Fields{}, false, &defProblems);
			Assert::IsTrue(defProblems.empty() && SameSettingsFields(fromDefaults, defCfg),
				Msg("default renderer fields must give the module defaults (%s)", defProblems.c_str()).c_str());
		}

		// Values the module parser rejects are rejected (with its diagnostic) and leave the field as it was; the parser
		// normalises case and spaces exactly as for the module's own keys.
		TEST_METHOD(TdV2SettingsRejectsWhatTheModuleRejectsAndKeepsTheField)
		{
			using namespace VpvTdV2SettingsNs;
			struct Bad { const char* key; const char* value; };
			const Bad bad[] = { { "temporal_detail", "maybe" }, { "td_limit_kappa", "3.5" }, { "td_limit_kappa", "2x" },
			                    { "td_solver", "qp" }, { "td_stats_pooling", "pool" }, { "td_bokeh_match_delta", "0.2" },
			                    { "td_anchored_carry", "yes" },
			                    // TD-SET-2 keys
			                    { "td_blind_estimator", "fable" }, { "td_dpb_detail_bank", "1" }, { "td_huber_renorm", "true" },
			                    { "td_trajectory_dilation", "auto" }, { "td_bokeh_mode", "l+m" },
			                    { "td_skip_fine_band_in_bokeh", "yes" }, { "td_lm_only", "lm" } };
			for (const Bad& b : bad)
			{
				Assert::IsNotNull(VpvTdV2Settings::Find(b.key), Msg("key %s is not mapped", b.key).c_str());
				VpvRenderer::Fields f;
				const VpvRenderer::Fields before = f;
				std::string problem;
				Assert::IsFalse(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find(b.key), b.value, problem),
					Msg("%s=%s must be rejected", b.key, b.value).c_str());
				Assert::IsFalse(problem.empty(), Msg("%s=%s: the rejection must carry the parser's diagnostic", b.key, b.value).c_str());
				Assert::IsTrue(VpvTdV2Settings::ValueOf(f, *VpvTdV2Settings::Find(b.key)) ==
				               VpvTdV2Settings::ValueOf(before, *VpvTdV2Settings::Find(b.key)),
					Msg("%s=%s: a rejected value must leave the field untouched", b.key, b.value).c_str());
			}
			VpvRenderer::Fields f;
			std::string problem;
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("TD_SOLVER"), " Legacy_Clip ", problem) && f.tdSolver == "legacy_clip",
				Msg("case / space normalisation (%s, got '%s')", problem.c_str(), f.tdSolver.c_str()).c_str());
			Assert::IsTrue(VpvTdV2Settings::ToTdV2Config(f, false).solverMode == SolverMode::LegacyClipRescale,
				L"the normalised value reaches the engine");
		}

		// The Original pathway forces TD off whatever the profile says (Original == Bill); the VP-V pathway keeps it on.
		TEST_METHOD(TdV2SettingsOriginalPathwayForcesTdOff)
		{
			using namespace VpvTdV2SettingsNs;
			VpvRenderer::Fields f;
			std::string problem;
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("temporal_detail"), "on", problem), L"temporal_detail=on");
			Assert::IsTrue(VpvTdV2Settings::ToTdV2Config(f, false).mode == Mode::On, L"VP-V pathway: TD on");
			Assert::IsTrue(VpvTdV2Settings::ToTdV2Config(f, true).mode == Mode::Off, L"Original pathway: TD off");
		}

		// TD-SET-2: the default profile with temporal_detail = on is the shipping point P0 (map s1.3): MakePreset(RealTime, On)
		// with the struct defaults, every one of Config's members equal; the six newly keyed fields hold today's values.
		TEST_METHOD(TdV2SettingsDefaultProfileIsTheShippingPointP0)
		{
			using namespace VpvTdV2SettingsNs;
			VpvRenderer::Fields f;
			std::string problem;
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("temporal_detail"), "on", problem), L"temporal_detail=on");
			std::string mapProblems;
			const Config p0 = VpvTdV2Settings::ToTdV2Config(f, false, &mapProblems);
			Assert::IsTrue(mapProblems.empty(), Msg("default fields: mapping problems: %s", mapProblems.c_str()).c_str());
			const std::string diff = FirstDifferentMember(p0, MakePreset(Preset::RealTime, Mode::On));
			Assert::IsTrue(diff.empty(), Msg("default profile differs from P0 = MakePreset(RealTime, On) in member %s", diff.c_str()).c_str());
			Assert::IsTrue(p0.preset == Preset::RealTime && p0.estimator == VarianceEstimator::A3_ConservativeMin &&
			               !p0.enableDpbDetailBankV2 && !p0.enableActiveCornerHuberRenorm && p0.enableTrajectoryMotionDilation &&
			               p0.bokehMode == BokehMode::Untouched && p0.skipFineBandInBokeh && !p0.realTimeLmOnly,
				L"P0 literal values: RealTime, A3, DPB off, renorm off, trajectory dilation on, bokeh untouched, skip H in bokeh on, L+M only off");
			// The seven TD-SET-2 keys are mapped, and every key set explicitly to its stored default gives the same P0.
			for (const char* k : { "td_blind_estimator", "td_dpb_detail_bank", "td_huber_renorm", "td_trajectory_dilation",
			                       "td_bokeh_mode", "td_skip_fine_band_in_bokeh", "td_lm_only" })
				Assert::IsNotNull(VpvTdV2Settings::Find(k), Msg("key %s is not mapped", k).c_str());
			size_t n = 0;
			const VpvTdV2Settings::FieldRef* refs = VpvTdV2Settings::Fields(n);
			VpvRenderer::Fields g;
			for (size_t i = 0; i < n; ++i)
			{
				const std::string v = std::string(refs[i].key) == "temporal_detail" ? std::string("on") : VpvTdV2Settings::ValueOf(VpvRenderer::Fields{}, refs[i]);
				Assert::IsTrue(VpvTdV2Settings::Assign(g, refs[i], v, problem), Msg("%s=%s (its default) must be accepted (%s)", refs[i].key, v.c_str(), problem.c_str()).c_str());
			}
			const std::string diff2 = FirstDifferentMember(VpvTdV2Settings::ToTdV2Config(g, false), p0);
			Assert::IsTrue(diff2.empty(), Msg("explicit defaults differ from P0 in member %s", diff2.c_str()).c_str());
		}

		// TD-SET-2: td_overlay has no Config field (no overlay consumer exists); the key is reserved and its status says so.
		TEST_METHOD(TdV2SettingsOverlayIsReservedVisibly)
		{
			using namespace VpvTdV2SettingsNs;
			TdCtrlIStatusInput in;
			in.settings.mode = Mode::On;
			in.settings.overlay = OverlayMode::Maps;
			const std::string line = FormatTdCtrlIStatus(in);
			Assert::IsTrue(line.find("overlay=maps (reserved, no effect)") != std::string::npos,
				Msg("status must mark the overlay reserved: %s", line.c_str()).c_str());
			in.settings.overlay = OverlayMode::Off;
			Assert::IsTrue(FormatTdCtrlIStatus(in).find("overlay") == std::string::npos, L"overlay off: no overlay text");
			VpvRenderer::Fields f;
			std::string problem;
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("temporal_detail"), "on", problem));
			const Config before = VpvTdV2Settings::ToTdV2Config(f, false);
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("td_overlay"), "motion", problem));
			Assert::IsTrue(FirstDifferentMember(VpvTdV2Settings::ToTdV2Config(f, false), before).empty(),
				L"td_overlay must not move any Config member");
		}

		// TD-SET-3 (audit 2026-11-29 LOW-4): with a P16 coding-grid source the D1 estimator choice (non_block_step /
		// legacy_block_8px) is overridden (TdV2QualitySignal.h: the source measures, both modes identical); the status says so.
		TEST_METHOD(TdV2SettingsStatusSaysP16OverridesTheD1Estimator)
		{
			using namespace VpvTdV2SettingsNs;
			TdCtrlIStatusInput in;
			in.settings.mode = Mode::On;
			for (QualitySignalMode q : { QualitySignalMode::NonBlockPictureStep, QualitySignalMode::LegacyBlockEdge8px })
			{
				in.settings.qualitySignalMode = q;
				in.codingGridSourceP16 = true;
				const std::string line = FormatTdCtrlIStatus(in);
				const std::string want = std::string("quality signal: P16 coding grid (overrides ") + QualitySignalModeToken(q) + ")";
				Assert::IsTrue(line.find(want) != std::string::npos, Msg("P16 override not named: %s", line.c_str()).c_str());
				in.codingGridSourceP16 = false;
				Assert::IsTrue(FormatTdCtrlIStatus(in).find("P16") == std::string::npos, L"no P16 source: no override text");
			}
			// aligned_a2e never reads the coding grid source: no override text even with P16 present.
			in.settings.qualitySignalMode = QualitySignalMode::AlignedSharpnessA2e;
			in.codingGridSourceP16 = true;
			Assert::IsTrue(FormatTdCtrlIStatus(in).find("P16") == std::string::npos, L"aligned_a2e: P16 does not apply");
		}

		// TD-SET-3 (audit LOW-5): values are normalised exactly as the host's ConfigFile::NormalizeName (trim, lower case, leading
		// '/' and '-' dropped) for every choice key, as before TD-SET-1 and as the Config editor validator does; td_limit_kappa
		// is only trimmed (a leading '-' stays a negative number and is rejected).
		TEST_METHOD(TdV2SettingsValueNormalisationMatchesTheHost)
		{
			using namespace VpvTdV2SettingsNs;
			struct Ok { const char* key; const char* raw; const char* stored; };
			const Ok ok[] = { { "td_solver", "-legacy_clip", "legacy_clip" }, { "td_lm_only", "/ON", "on" },
			                  { "td_bokeh_mode", " --Low_Band_Only ", "low_band_only" }, { "temporal_detail", "-shadow", "shadow" } };
			for (const Ok& o : ok)
			{
				VpvRenderer::Fields f;
				std::string problem;
				Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find(o.key), o.raw, problem),
					Msg("%s='%s' must be accepted as the host accepts it (%s)", o.key, o.raw, problem.c_str()).c_str());
				Assert::IsTrue(VpvTdV2Settings::ValueOf(f, *VpvTdV2Settings::Find(o.key)) == o.stored,
					Msg("%s='%s' must be stored as '%s'", o.key, o.raw, o.stored).c_str());
			}
			VpvRenderer::Fields f;
			std::string problem;
			Assert::IsFalse(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("td_limit_kappa"), "-2", problem), L"kappa -2 is negative: rejected");
			Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("td_limit_kappa"), " 2.5 ", problem) && f.tdLimitKappa == 2.5,
				L"kappa is trimmed");
		}

		// TD-SET-3 (audit LOW-5): the display-rule reader loop itself (VpvRendererSettings::ReadProfile): valid td_* values of a
		// profile section reach the fields through the one parser; an invalid value keeps the base setting.
		TEST_METHOD(TdV2SettingsDisplayRuleReaderUsesTheOneParser)
		{
			using namespace VpvTdV2SettingsNs;
			const std::string path = (std::filesystem::temp_directory_path() / "vp_td_set3_reader.cfg").string();
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out << "[vprenderer]\n"
				    << "[vprenderer.tdtest]\n"
				    << "temporal_detail: On\n"
				    << "td_solver: -Legacy_Clip\n"
				    << "td_limit_kappa:  2.5 \n"
				    << "td_lm_only: on\n"
				    << "td_bokeh_mode: rainbow\n"
				    << "td_blind_estimator: fable_min\n";
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(path, ConfigFile::ReadPolicy::Fresh), L"test config loads");
			VpvRenderer::Fields f;
			VpvRendererSettings::ReadProfile(config, "vprenderer.tdtest", "tdtest", false, f);
			std::remove(path.c_str());
			Assert::IsTrue(f.temporalDetail == "on" && f.tdSolver == "legacy_clip" && f.tdLimitKappa == 2.5 && f.tdLmOnly == "on" &&
			               f.tdBlindEstimator == "fable_min",
				Msg("valid values must reach the fields (td=%s solver=%s kappa=%g lm=%s est=%s)", f.temporalDetail.c_str(), f.tdSolver.c_str(),
				    f.tdLimitKappa, f.tdLmOnly.c_str(), f.tdBlindEstimator.c_str()).c_str());
			Assert::IsTrue(f.tdBokehMode == "untouched", L"an invalid value keeps the base setting");
			const Config cfg = VpvTdV2Settings::ToTdV2Config(f, false);
			Assert::IsTrue(cfg.mode == Mode::On && cfg.solverMode == SolverMode::LegacyClipRescale && cfg.realTimeLmOnly &&
			               cfg.estimator == VarianceEstimator::FableEnergy && cfg.fableForm == FableForm::MinGuarded,
				L"the profile reaches the engine Config");
		}
	};
}
