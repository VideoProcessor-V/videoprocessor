// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-SET-1: the one production mapping VpvRenderer::Fields td_* -> TdV2::TdV2RuntimeSettings -> TdV2::BuildTdV2Config
// (VpvTdV2Settings.h), with every value validated by the module's own parser TdV2::ParseTdV2Settings.
// One case per key: a non-default value stored through Assign() changes the engine Config (td_overlay: the runtime
// overlay, it has no Config field); default fields give exactly BuildTdV2Config(TdV2RuntimeSettings{}); invalid values are
// rejected with the parser's diagnostic and leave the field untouched; the Original pathway forces TD off.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/control/config/VpvTdV2Settings.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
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
		       a.bokehMatchDelta == b.bokehMatchDelta && a.enableRegionDeband == b.enableRegionDeband;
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
			                    { "td_anchored_carry", "yes" } };
			for (const Bad& b : bad)
			{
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
	};
}
