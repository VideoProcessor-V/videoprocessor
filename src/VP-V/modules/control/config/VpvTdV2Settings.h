// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Single production mapping of Temporal Detail v2 profile keys:
//   VpvRenderer::Fields td_* -> TdV2::TdV2RuntimeSettings -> TdV2::BuildTdV2Config.
// Every td_* value is validated by the module's own parser, TdV2::ParseTdV2Settings (TdV2Settings.h).
// The renderer's display-rule reader (VpvRendererSettings.cpp) stores a value only through Assign(),
// eliminating duplicate choice lists and private numeric parsers.
// Header-only, C++14/17.
#pragma once

#include "VpvRendererFields.h"

#include <VP-V/core/DelayBudget.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>

#include <cstddef>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>

namespace VpvTdV2Settings
{
	// One profile key and the renderer field that stores it (text, numeric double, integer such as td_lookahead_frames, or bool such as td_games_mode).
	struct FieldRef
	{
		const char* key;
		std::string VpvRenderer::Fields::* text;
		double VpvRenderer::Fields::* number;
		int VpvRenderer::Fields::* integer = nullptr;
		bool VpvRenderer::Fields::* flag = nullptr;
		double TdV2::TdV2RuntimeSettings::* runtimeNumber = nullptr;
	};

	inline const FieldRef* Fields(size_t& count)
	{
		using F = VpvRenderer::Fields;
		static const FieldRef kFields[] = {
			{ "temporal_detail", &F::temporalDetail, nullptr },
			{ "td_lookahead_frames", nullptr, nullptr, &F::tdLookaheadFrames },
			{ "td_games_mode", nullptr, nullptr, nullptr, &F::tdGamesMode },
			{ "td_limit_kappa", nullptr, &F::tdLimitKappa, nullptr, nullptr, &TdV2::TdV2RuntimeSettings::limitKappa },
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
			{ "td_h_band_top_sigma", nullptr, &F::tdHBandTopSigma, nullptr, nullptr, &TdV2::TdV2RuntimeSettings::hBandTopSigma },
		};
		count = sizeof(kFields) / sizeof(kFields[0]);
		return kFields;
	}

	inline const FieldRef* Find(const std::string& key)
	{
		const std::string k = TdV2::Detail::NormalizeChoiceToken(key);
		size_t n = 0;
		const FieldRef* refs = Fields(n);
		for (size_t i = 0; i < n; ++i)
		{
			if (k == refs[i].key)
				return &refs[i];
		}
		return nullptr;
	}

	// The field's value in the module parser's text form.
	inline std::string ValueOf(const VpvRenderer::Fields& f, const FieldRef& r)
	{
		if (r.text != nullptr)
			return f.*(r.text);
		if (r.integer != nullptr)
			return std::to_string(f.*(r.integer));
		if (r.flag != nullptr)
			return (f.*(r.flag)) ? "on" : "off";
		std::ostringstream oss;
		oss.imbue(std::locale::classic());
		oss << std::setprecision(17) << (f.*(r.number));
		return oss.str();
	}

	// Validates `raw` with TdV2::ParseTdV2Settings and, only when valid, stores it into the field
	// (text keys keep the normalized choice token, numeric/integer keys store their parsed value).
	// Returns false with the parser's diagnostic otherwise; the field is untouched.
	inline bool Assign(VpvRenderer::Fields& f, const FieldRef& r, const std::string& raw, std::string& problem)
	{
		TdV2::TdV2RuntimeSettings scratch;
		if (!TdV2::ParseTdV2Settings(r.key, raw, scratch, problem))
			return false;
		if (r.text != nullptr)
			f.*(r.text) = TdV2::Detail::NormalizeChoiceToken(raw);
		else if (r.integer != nullptr)
			f.*(r.integer) = scratch.lookaheadFrames;
		else if (r.flag != nullptr)
			f.*(r.flag) = scratch.gamesMode;
		else if (r.runtimeNumber != nullptr)
			f.*(r.number) = scratch.*(r.runtimeNumber);
		else
			f.*(r.number) = scratch.limitKappa;
		return true;
	}

	// Clamps an arbitrary look-ahead frame count to the valid TD options (kDesignDepth or kAheadCeiling).
	inline int ClampLookaheadFrames(int frames)
	{
		return TdV2::ClampLookaheadFrames(frames);
	}

	// Validates `frames` through TdV2::ParseTdV2Settings("td_lookahead_frames", ...); invalid values keep the
	// design default (DelayBudget::kDesignDepth) and append the parser's diagnostic to `problems`.
	inline int ResolveLookaheadFrames(int frames, std::string* problems = nullptr)
	{
		TdV2::TdV2RuntimeSettings scratch;
		std::string problem;
		if (!TdV2::ParseTdV2Settings("td_lookahead_frames", std::to_string(frames), scratch, problem) && problems != nullptr)
			*problems += (problems->empty() ? "" : "; ") + problem;
		return scratch.lookaheadFrames;
	}

	// The engine-facing settings of a renderer profile: every key passes through the module parser
	// starting from module defaults (any rejected field keeps its default and appends to `problems`).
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

	// Overload carrying an explicit look-ahead depth (kDesignDepth or kAheadCeiling) through the module parser.
	inline TdV2::TdV2RuntimeSettings ToTdV2RuntimeSettings(const VpvRenderer::Fields& f, int lookaheadFrames, std::string* problems = nullptr)
	{
		TdV2::TdV2RuntimeSettings s = ToTdV2RuntimeSettings(f, problems);
		s.lookaheadFrames = ResolveLookaheadFrames(lookaheadFrames, problems);
		return s;
	}

	// The engine Config of a renderer profile (Original pathway forces TD off: Original == Bill).
	inline TdV2::Config ToTdV2Config(const VpvRenderer::Fields& f, bool originalPathway, std::string* problems = nullptr)
	{
		return TdV2::BuildTdV2Config(ToTdV2RuntimeSettings(f, problems), originalPathway);
	}
}
