// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Audit M5 (vp-no-silent-fallbacks): the Fast Objects downgrades as FallbackCatalog decisions (ids, technical reasons for
// Ctrl+I / Config status / the log) plus one plain sentence per id for the one-time notice. A future host call site syncs
// each decision into the renderer's FallbackStatus registry (one line, FallbackCatalog::Sync).
// Parked add-on, default OFF and unwired: the builders live here, in the module, so no Bill translation unit compiles a
// line of them today (check_hook_gating tu ceiling). At wiring they move into core/FallbackCatalog.h and
// core/FallbackPlainText.h with their catalog tests (check_fallback_coverage), as every catalog entry does.
// Header-only, pure, C++14.
#pragma once

#include <string>
#include <vector>

#include <VP-V/core/FallbackCatalog.h>

#include "FastObjectTypes.h"

namespace FastObjects
{
	constexpr const char* kFallbackCameraId = "fast objects camera";
	constexpr const char* kFallbackNoLookAheadId = "fast objects no look-ahead";
	constexpr const char* kFallbackEvaluationCameraId = "fast objects evaluation camera";
	constexpr const char* kFallbackNoiseId = "fast objects noise";
	constexpr const char* kFallbackEvaluationNoiseId = "fast objects evaluation noise";
	constexpr const char* kFallbackTileCapId = "fast objects active tile cap";
	constexpr const char* kFallbackGpuId = "fast objects gpu";
	constexpr const char* kFallbackAsyncId = "fast objects async";

	// The shared camera product said "unusable" for a pair: detection pauses (no private camera replaces it).
	inline FallbackCatalog::Decision FallbackCamera(bool enabled, bool unusable)
	{
		return (enabled && unusable)
			? FallbackCatalog::Engaged(kFallbackCameraId, "shared camera unusable for this pair; fast-object detection paused (no private camera is used)")
			: FallbackCatalog::Released(kFallbackCameraId);
	}

	// No look-ahead: ball vectors are extrapolations (ValidityState::Predicted), never used for warps; TD protection only.
	inline FallbackCatalog::Decision FallbackNoLookAhead(bool enabled, bool causal)
	{
		return (enabled && causal)
			? FallbackCatalog::Engaged(kFallbackNoLookAheadId, "no look-ahead: ball vectors predicted, not measured, and not used; TD protection only")
			: FallbackCatalog::Released(kFallbackNoLookAheadId);
	}

	// The EVALUATION-ONLY 2-DOF camera stand-in is on (owner ruling 2026-11-28: a test aid while the shared camera is not accepted).
	inline FallbackCatalog::Decision FallbackEvaluationCamera(bool enabled, bool standInOn)
	{
		return (enabled && standInOn)
			? FallbackCatalog::Engaged(kFallbackEvaluationCameraId, "evaluation-only camera stand-in on (test aid, not production)")
			: FallbackCatalog::Released(kFallbackEvaluationCameraId);
	}

	// No shared grain / noise product (P10g) for this frame: detection pauses (no private noise estimate is used; U1, OD 11-28).
	inline FallbackCatalog::Decision FallbackNoise(bool enabled, bool noSharedNoise)
	{
		return (enabled && noSharedNoise)
			? FallbackCatalog::Engaged(kFallbackNoiseId, "no shared grain / noise product for this frame; fast-object detection paused (no private noise estimate is used)")
			: FallbackCatalog::Released(kFallbackNoiseId);
	}

	// The EVALUATION-ONLY MAD noise floor is on (owner ruling 2026-11-28 ~11:00: same rule as the camera stand-in).
	inline FallbackCatalog::Decision FallbackEvaluationNoise(bool enabled, bool standInOn)
	{
		return (enabled && standInOn)
			? FallbackCatalog::Engaged(kFallbackEvaluationNoiseId, "evaluation-only noise stand-in on (private MAD floor; test aid, not production)")
			: FallbackCatalog::Released(kFallbackEvaluationNoiseId);
	}

	// M9: Active 64x64 tile budget saturated: confirmed/coasting balls stay prioritized first while excess scout tiles are dropped visibly.
	inline FallbackCatalog::Decision FallbackTileCap(bool enabled, bool capped)
	{
		return (enabled && capped)
			? FallbackCatalog::Engaged(kFallbackTileCapId, "active 64x64 tile cap reached: locked balls kept first while extra scout regions were skipped")
			: FallbackCatalog::Released(kFallbackTileCapId);
	}

	// Wave B: GPU Stage A init / upload / submit / readback failure (Rule 4: never silently skip GPU detection).
	inline FallbackCatalog::Decision FallbackGpu(bool enabled, bool failed, const std::string& detail = std::string())
	{
		if (enabled && failed)
		{
			return FallbackCatalog::Engaged(kFallbackGpuId,
				detail.empty() ? "fast-object GPU Stage A unavailable or failed; detection paused" : detail);
		}
		return FallbackCatalog::Released(kFallbackGpuId);
	}

	// Wave B: Async Stage B worker queue saturation or missing skeleton demand (Rule 4: visible drops / unavailable host).
	inline FallbackCatalog::Decision FallbackAsync(bool enabled, bool degraded, const std::string& detail = std::string())
	{
		if (enabled && degraded)
		{
			return FallbackCatalog::Engaged(kFallbackAsyncId,
				detail.empty() ? "fast-object async Stage B queue saturated or skeleton unavailable" : detail);
		}
		return FallbackCatalog::Released(kFallbackAsyncId);
	}

	// The one-time notice sentence of an id ("" when the id is not one of these).
	inline const char* FallbackSentence(const std::string& id)
	{
		if (id == kFallbackCameraId)
			return "Ball protection is paused because the camera movement could not be measured for this frame";
		if (id == kFallbackNoLookAheadId)
			return "Ball movement is only predicted (no frames ahead), so it is not used to move the ball; the ball is still protected from smearing";
		if (id == kFallbackEvaluationCameraId)
			return "A test-only camera estimate is in use for the ball tracker (evaluation, not for normal viewing)";
		if (id == kFallbackNoiseId)
			return "Ball protection is paused because the picture's noise level is not available for this frame";
		if (id == kFallbackEvaluationNoiseId)
			return "A test-only noise estimate is in use for the ball tracker (evaluation, not for normal viewing)";
		if (id == kFallbackTileCapId)
			return "Too many moving regions competed for the ball scan budget; locked balls were kept first and extra search spots were skipped";
		if (id == kFallbackGpuId)
			return "Fast-object GPU detection is unavailable or failed; ball tracking is paused";
		if (id == kFallbackAsyncId)
			return "Fast-object tracking fell behind or its shared analysis host is unavailable";
		return "";
	}

	// Every decision for the current frame's track set (engaged or released, one per id, fixed order).
	inline std::vector<FallbackCatalog::Decision> FallbackDecisions(const Config& cfg, const FastObjectTrackSet& set)
	{
		const bool on = cfg.enabled && !cfg.originalPathway;
		const bool cameraUnusable = set.diag.sharedCameraUnusable || (set.abstainReason & AbstainReason::NoUsableCamera) != 0u;
		const bool causal = set.diag.causalMode || set.diag.predictedTracks > 0u ||
			(set.abstainReason & AbstainReason::CausalNoLookAhead) != 0u;
		std::vector<FallbackCatalog::Decision> out;
		out.push_back(FallbackCamera(on, cameraUnusable && !set.diag.usedCameraFallback));
		out.push_back(FallbackNoLookAhead(on, causal));
		out.push_back(FallbackEvaluationCamera(on, cfg.evaluationCameraStandIn));
		out.push_back(FallbackNoise(on, (set.abstainReason & AbstainReason::NoSharedNoise) != 0u));
		out.push_back(FallbackEvaluationNoise(on, cfg.evaluationNoiseStandIn));
		out.push_back(FallbackTileCap(on, set.diag.activeTilesCapped || set.diag.tilesDroppedCap > 0u));
		return out;
	}
}
