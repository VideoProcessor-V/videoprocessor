// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P-CAM16-FALLBACK (tests): judges the renderer's "Fallbacks engaged" heading for the soak's
// "Appearance / DV trims ran without a shader fallback" checks BY INTENT (Phases 3b and 6d).
//
//  - A shader-MISSING fallback ("Colour appearance"), any "DV trims" entry (when judged) and any other entry naming
//    "appearance" FAIL, exactly as the old substring checks did.
//  - The one exception is the "appearance: 3D LUT" entry whose reason is exactly the CAPABILITY reason (the
//    libplacebo lane has no pl_mpv_user_shader_set_texture, so the analytic CAM16 path runs by design), and only when
//    the renderer itself reports that it is the stable lane. Any other 3D LUT reason (a bake pass failed, the
//    rgba32f 3D storage texture is unavailable, ...) is a real defect and still fails.
//  - "Stable lane" is a renderer-reported fact: its "picture precision" entry carries the Stable 7.360 lane reason
//    (CoreSegments.inl: PicturePrecision::Precision with laneHasFloat32Fbo = false, i.e. the renderer DLL was compiled
//    without the fork's patched headers). The test binary's own #ifdef is NOT evidence: the TestBeta binary always
//    sees the fork header while the soak's renderer DLL does not.
// Pure C++14: no Windows, no libplacebo; unit-tested on the CPU in SoakFallbackJudgeTests.cpp.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>

#include <cstddef>
#include <string>
#include <vector>

namespace SoakFallbackJudge
{
	struct Entry
	{
		std::string id;
		std::string reason;
	};

	inline std::string Trim(const std::string& s)
	{
		const size_t start = s.find_first_not_of(' ');
		if (start == std::string::npos)
			return std::string();
		const size_t end = s.find_last_not_of(' ');
		return s.substr(start, end - start + 1);
	}

	// One "id (reason)" entry: the id ends at the first top-level " (", the reason is the outermost parenthesised text.
	inline Entry ParseEntry(const std::string& text)
	{
		Entry e;
		const std::string t = Trim(text);
		const size_t open = t.find(" (");
		if (open == std::string::npos || t.empty() || t.back() != ')')
		{
			e.id = t;
			return e;
		}
		e.id = Trim(t.substr(0, open));
		e.reason = t.substr(open + 2, t.size() - open - 3);
		return e;
	}

	// The entries of a FallbackStatus::Format() heading ("Fallbacks engaged: id1 (reason1); id2 (reason2)").
	// Only top-level "; " separates entries: reasons may contain "; " and nested parentheses. Duplicated ids are kept
	// (a merged heading may list one id twice; each copy is judged on its own).
	inline std::vector<Entry> ParseHeading(const std::string& heading)
	{
		std::vector<Entry> out;
		const std::string prefix = FallbackStatus::kHeading;
		const bool prefixed = heading.compare(0, prefix.size(), prefix) == 0;
		const std::string body = Trim(prefixed ? heading.substr(prefix.size()) : heading);
		if (body.empty() || body == FallbackStatus::kNone)
			return out;
		int depth = 0;
		std::string current;
		for (size_t i = 0; i < body.size(); ++i)
		{
			const char c = body[i];
			if (c == '(')
				++depth;
			else if (c == ')' && depth > 0)
				--depth;
			if (depth == 0 && c == ';' && i + 1 < body.size() && body[i + 1] == ' ')
			{
				out.push_back(ParseEntry(current));
				current.clear();
				++i;
				continue;
			}
			current += c;
		}
		if (!Trim(current).empty())
			out.push_back(ParseEntry(current));
		return out;
	}

	// True when the renderer lists its "picture precision" entry with the Stable 7.360 lane reason. The expected entry is
	// built by the production classifier itself (laneHasFloat32Fbo = false), so the test never restates its text.
	inline bool RendererReportsStableLane(const std::string& fallbacksStatus)
	{
		const FallbackCatalog::Decision stable = PicturePrecision::Precision(false, false, 1);
		for (const Entry& e : ParseHeading(fallbacksStatus))
			if (e.id == stable.id && e.reason == stable.reason)
				return true;
		return false;
	}

	struct Verdict
	{
		bool pass = true;
		bool capabilityFallbackListed = false;   // the exempt "appearance: 3D LUT" capability entry is present (stays visible)
		std::string offending;                   // the failing entries, "; "-joined, for the assertion message
	};

	// fallbacksStatus: the renderer's heading. rendererIsStableLane: RendererReportsStableLane() (or another renderer fact).
	// capabilityReason: Cam16LutCache::kSetTextureUnavailableReason. judgeDvTrims: Phase 3b also judges "DV trims".
	inline Verdict JudgeAppearanceAndTrims(const std::string& fallbacksStatus, bool rendererIsStableLane,
		const std::string& capabilityReason, bool judgeDvTrims)
	{
		const std::string shaderMissingId = FallbackCatalog::AppearanceShader(true).id;
		const std::string lutId = FallbackCatalog::AppearanceLut(true).id;
		Verdict v;
		for (const Entry& e : ParseHeading(fallbacksStatus))
		{
			const std::string text = e.reason.empty() ? e.id : e.id + " (" + e.reason + ")";
			const bool exempt = rendererIsStableLane && !capabilityReason.empty() && e.id == lutId && e.reason == capabilityReason;
			if (exempt)
			{
				v.capabilityFallbackListed = true;
				continue;
			}
			const bool shaderLoadFailure =
				text.find("Dolby Vision trims.glsl") != std::string::npos ||
				text.find("DV trims.glsl") != std::string::npos ||
				text.find("SDR tone shape.glsl") != std::string::npos;
			const bool isDvFallback =
				e.id == "Dolby Vision trims" ||
				e.id == "DV tone mapping" ||
				e.id == "DV trims" ||
				text.find("Dolby Vision trims") != std::string::npos ||
				text.find("DV tone mapping") != std::string::npos ||
				text.find("DV trims") != std::string::npos;
			const bool bad = e.id == shaderMissingId || shaderLoadFailure ||
				text.find("appearance") != std::string::npos ||
				(judgeDvTrims && isDvFallback);
			if (!bad)
				continue;
			v.pass = false;
			v.offending += v.offending.empty() ? text : "; " + text;
		}
		return v;
	}

	// The positive visibility check: some logged appearance status ("appearance on: ...") carries the analytic-fallback
	// suffix with exactly this reason (DvHostStage::FinishAppearance: status + " [analytic fallback: " + reason + "]").
	inline bool LogShowsAnalyticAppearanceFallback(const std::vector<std::string>& log, const std::string& reason)
	{
		if (reason.empty())
			return false;
		const std::string suffix = "[analytic fallback: " + reason + "]";
		for (const std::string& line : log)
			if (line.find("appearance on:") != std::string::npos && line.find(suffix) != std::string::npos)
				return true;
		return false;
	}
}
