// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-SET-1 (TD lead / coordinator 2026-11-28, fix-not-defer): the ONE production mapping of the Temporal Detail v2 profile
// keys, VpvRenderer::Fields td_* -> TdV2::TdV2RuntimeSettings -> TdV2::BuildTdV2Config.
// Every td_* value is validated by the module's own parser, TdV2::ParseTdV2Settings (TdV2Settings.h). The renderer's
// display-rule reader (VpvRendererSettings.cpp) stores a value only through Assign(), so the same keys are no longer parsed
// twice with two private choice lists. Temporal detail v2 is library-ready and not wired to the live renderer yet; this is
// the mapping its call site uses (ToTdV2Config).
// Header-only, C++14/17.
#pragma once

#include "VpvRendererFields.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>

#include <cstddef>
#include <cstdio>
#include <string>

namespace VpvTdV2Settings
{
	// One profile key and the renderer field that stores it (text, or the one numeric key td_limit_kappa).
	struct FieldRef
	{
		const char* key;
		std::string VpvRenderer::Fields::* text;
		double VpvRenderer::Fields::* number;
	};

	inline const FieldRef* Fields(size_t& count)
	{
		using F = VpvRenderer::Fields;
		static const FieldRef kFields[] = {
			{ "temporal_detail", &F::temporalDetail, nullptr },
			{ "td_limit_kappa", nullptr, &F::tdLimitKappa },
			{ "td_mode", &F::tdMode, nullptr },
			{ "td_overlay", &F::tdOverlay, nullptr },
			{ "td_solver", &F::tdSolver, nullptr },
			{ "td_quality_signal", &F::tdQualitySignal, nullptr },
			{ "td_stats_pooling", &F::tdStatsPooling, nullptr },
			{ "td_anchored_carry", &F::tdAnchoredCarry, nullptr },
			{ "td_smooth_warp", &F::tdSmoothWarp, nullptr },
			{ "td_hard_fb_gate", &F::tdHardFbGate, nullptr },
			{ "td_chroma_weights", &F::tdChromaWeights, nullptr },
			{ "td_smooth_grain_guard", &F::tdSmoothGrainGuard, nullptr },
			{ "td_subpixel_debias", &F::tdSubpixelDebias, nullptr },
			{ "td_edge_upsample", &F::tdEdgeUpsample, nullptr },
			{ "td_neighborhood_clamp", &F::tdNeighborhoodClamp, nullptr },
			{ "td_region_tailoring", &F::tdRegionTailoring, nullptr },
			{ "td_bokeh_match_delta", &F::tdBokehMatchDelta, nullptr },
			{ "td_region_deband", &F::tdRegionDeband, nullptr },
			// TD-SET-2 (package A, settings completion; td_preset stays harness-only, plan 99 TD-12)
			{ "td_blind_estimator", &F::tdBlindEstimator, nullptr },
			{ "td_dpb_detail_bank", &F::tdDpbDetailBank, nullptr },
			{ "td_huber_renorm", &F::tdHuberRenorm, nullptr },
			{ "td_trajectory_dilation", &F::tdTrajectoryDilation, nullptr },
			{ "td_bokeh_mode", &F::tdBokehMode, nullptr },
			{ "td_skip_fine_band_in_bokeh", &F::tdSkipFineBandInBokeh, nullptr },
			{ "td_lm_only", &F::tdLmOnly, nullptr },
		};
		count = sizeof(kFields) / sizeof(kFields[0]);
		return kFields;
	}

	inline const FieldRef* Find(const std::string& key)
	{
		const std::string k = TdV2::Detail::NormalizeSettingToken(key);
		size_t n = 0;
		const FieldRef* refs = Fields(n);
		for (size_t i = 0; i < n; ++i)
			if (k == refs[i].key)
				return &refs[i];
		return nullptr;
	}

	// The field's value in the module parser's text form.
	inline std::string ValueOf(const VpvRenderer::Fields& f, const FieldRef& r)
	{
		if (r.text != nullptr)
			return f.*(r.text);
		char buf[40];
		std::snprintf(buf, sizeof(buf), "%.17g", f.*(r.number));
		return std::string(buf);
	}

	// Validates `raw` with TdV2::ParseTdV2Settings and, only when it is valid, stores it into the field (text keys keep the
	// normalized token, td_limit_kappa the parsed number). Returns false with the parser's diagnostic otherwise; the field is
	// then untouched (the caller keeps the base setting and logs `problem`).
	inline bool Assign(VpvRenderer::Fields& f, const FieldRef& r, const std::string& raw, std::string& problem)
	{
		TdV2::TdV2RuntimeSettings scratch;
		if (!TdV2::ParseTdV2Settings(r.key, raw, scratch, problem))
			return false;
		if (r.text != nullptr)
			f.*(r.text) = TdV2::Detail::NormalizeSettingToken(raw);
		else
			f.*(r.number) = scratch.limitKappa;
		return true;
	}

	// The engine-facing settings of a renderer profile: every key through the module parser, starting from the module's
	// defaults (a field holding a value the parser rejects keeps that key's default, and `problems` names it).
	inline TdV2::TdV2RuntimeSettings ToTdV2RuntimeSettings(const VpvRenderer::Fields& f, std::string* problems = nullptr)
	{
		TdV2::TdV2RuntimeSettings s;
		size_t n = 0;
		const FieldRef* refs = Fields(n);
		for (size_t i = 0; i < n; ++i)
		{
			std::string problem;
			if (!TdV2::ParseTdV2Settings(refs[i].key, ValueOf(f, refs[i]), s, problem) && problems != nullptr)
				*problems += (problems->empty() ? "" : "; ") + problem;
		}
		return s;
	}

	// The engine Config of a renderer profile (the Original pathway forces TD off: Original == Bill).
	inline TdV2::Config ToTdV2Config(const VpvRenderer::Fields& f, bool originalPathway, std::string* problems = nullptr)
	{
		return TdV2::BuildTdV2Config(ToTdV2RuntimeSettings(f, problems), originalPathway);
	}
}
