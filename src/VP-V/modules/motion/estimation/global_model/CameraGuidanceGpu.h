// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model (Plan 19, phase 2): the GPU side of the measurement plan for the vector engine's
// matcher (DejudderWarp.cpp, Dejudder::MotionWarp). A GuidanceFrame is made on the CPU from one
// MeasurementPlan (GlobalModelMeasurement.h) and handed to MotionWarp::SetCameraGuidance before the
// pair's Estimate. The matcher then
//   * writes the model's centre translation into D1's global vector instead of running the D1 search
//     (useModelGlobal),
//   * lets E4's static gate also fire on the model's static verdict (staticScene; with the E4 gate on),
//   * skips every search across a cut / flash (skipMatcher): the searches are written as untrusted, so the
//     consistency pass and the frame trust hold the pair exactly as a failed match does,
//   * runs the guided pass below before the block search (narrow) and before the second sweep (E1 skip).
//     The pass writes one texel per matcher block: (vx, vy, sad, w) when the block passed verification,
//     z = -1 when it did not. The block search and the second sweep keep an accepted texel (as E4 keeps the
//     previous vectors); every other block runs today's search in the same dispatch: the escalation.
// Without a frame (or an inactive one) nothing is bound or dispatched: today's matcher exactly.
//
// This is the GPU mirror of Reference::Match (ReferenceMatcher.cpp): narrow = whole pixels c + (dx, dy)
// with |dx|, |dy| <= R in dy-outer / dx-inner order (strict <, the first wins ties), then the eight
// half-pixel neighbours; accepted iff sad <= tolerance. E1 skip: the first sweep's vector within e1Agree of
// the prediction and its sad <= tolerance; the GPU recomputes that sad at the first-sweep vector (zero-mean
// in a fade), where the reference reuses the first sweep's stored sad (plain): in a fade the GPU accepts
// more blocks, each still verified. Zero-mean SAD in a fade. Taps clamp per sample (the reference
// clamps the window origin; the two differ only at the picture edge, where both escalate on failure).
#pragma once

#include <cmath>
#include <string>
#include <vector>

#include "GlobalModelMeasurement.h"

namespace VpMotion
{
	// F85 / Audit D exact grain-compensation law (ONE shared C++ reference + GLSL helper used identically
	// across SEARCH_BODY_SERIAL, SEARCH_BODY, REFINE_BODY_SERIAL, REFINE_BODY, QPEL_BODY_SERIAL, QPEL_BODY,
	// SPLIT_SEARCH_BODY, SMOOTH_BODY, and CameraGuidanceGpu):
	//
	// Bilinear sampling of frame B at fractional offset (fx, fy) averages 2 or 4 independent half-res grain
	// samples with squared weight sum w(fx, fy) = ((1 - fx)^2 + fx^2) * ((1 - fy)^2 + fy^2), reducing the
	// half-res difference variance from 2 * s^2 at an integer shift to (1 + w(fx, fy)) * s^2.
	// Adding back the removed variance (1 - w) * s^2 restores an unbiased noise expectation of 2 * s^2 at
	// every integer, half-pel, quarter-pel, and arbitrary candidate vector:
	//   score(v) = (sqrt(pi/2) * SAD(v) / 144)^2 + (1 - w(fx, fy)) * s^2
	// where SAD(v) / 144 and s are both in half-res 8-bit matcher code units (255 limited, 219 full range).
	// When s == 0 (clean or unknown), (1 - w) * s^2 == 0 and margin == 0 -> exact plain SAD comparison.
	constexpr float kHalfNormalStdFromMad = 1.2533141373155001f;    // sqrt(pi / 2)
	// Derived 2-SE off-integer variance margin over N half-normal samples at integer shift (sigma_D^2 = 2 * s^2):
	// CV(|D|) = sqrt(pi/2 - 1), SE(M_0) = (CV / sqrt(N)) * sigma_D, delta-method SE(M_0^2) = (4 * CV / sqrt(N)) * s^2,
	// so 2 * SE(M_0^2) = (8 * sqrt(pi / 2 - 1) / sqrt(N)) * s^2 = kSubpelOffIntMarginCoeff * sqrt(144 / N) * s^2.
	// At N = 144 (8x8+2 search/refine/qpel/guidance): 0.50367375 * s^2.
	// At N = 16 (4x4 split sub-block search, Audit B S8): 3 * 0.50367375 * s^2 = 1.51102126 * s^2.
	constexpr float kSubpelDefaultSampleCount = 144.0f;
	constexpr float kSubpelOffIntMarginCoeff = 0.50367375f;
	// Derived 3-SE MAD comparison noise margin for SMOOTH_BODY (Audit D S9 / F83) over N = 144 samples:
	// Two distinct displacements share frame-A grain and have independent frame-B grain (Corr(|D1|,|D2|) ~ 1/4):
	// SE(MAD1 - MAD2) = sqrt(3 * (1 - 2/pi)) / 12 * s -> 3 * SE = sqrt(3 * (1 - 2/pi)) / 4 * s = 0.26100991 * s.
	constexpr float kSmoothNoiseMarginCoeff = 0.26100991f;
	// Matched two-frame residual MAD expectation E|D| = (2 / sqrt(pi)) * s -> s = (sqrt(pi) / 2) * MAD = 0.88622693 * MAD.
	constexpr float kHalfNormalSigmaFromMad = 0.8862269254527579f;

	inline float SubpelBilinearNoiseWeight(float vx, float vy)
	{
		const float fx = std::fabs(vx - std::round(vx));
		const float fy = std::fabs(vy - std::round(vy));
		const float wx = (1.0f - fx) * (1.0f - fx) + fx * fx;
		const float wy = (1.0f - fy) * (1.0f - fy) + fy * fy;
		return wx * wy;
	}

	inline bool SubpelIsInteger(float vx, float vy)
	{
		return std::fabs(vx - std::round(vx)) < 1e-4f && std::fabs(vy - std::round(vy)) < 1e-4f;
	}

	inline float SubpelGrainScore(float meanSad, float vx, float vy, float s2)
	{
		const float s2Safe = (std::isfinite(s2) && s2 > 0.0f) ? s2 : 0.0f;
		const float m = kHalfNormalStdFromMad * meanSad;
		return m * m + (1.0f - SubpelBilinearNoiseWeight(vx, vy)) * s2Safe;
	}

	inline float SubpelEquivSad(float meanSad, float vx, float vy, float s2)
	{
		if (!(std::isfinite(s2) && s2 > 0.0f))
			return meanSad;
		const float sc = SubpelGrainScore(meanSad, vx, vy, s2);
		return std::sqrt(sc > 0.0f ? sc : 0.0f) / kHalfNormalStdFromMad;
	}

	inline float SubpelOffIntMarginN(float baseVx, float baseVy, float candVx, float candVy, float s2, float sampleCount)
	{
		if (!(std::isfinite(s2) && s2 > 0.0f))
			return 0.0f;
		const float nSafe = (std::isfinite(sampleCount) && sampleCount > 0.0f) ? sampleCount : kSubpelDefaultSampleCount;
		return (SubpelIsInteger(baseVx, baseVy) && !SubpelIsInteger(candVx, candVy))
			? (kSubpelOffIntMarginCoeff * std::sqrt(kSubpelDefaultSampleCount / nSafe) * s2)
			: 0.0f;
	}

	inline float SubpelOffIntMargin(float baseVx, float baseVy, float candVx, float candVy, float s2)
	{
		return SubpelOffIntMarginN(baseVx, baseVy, candVx, candVy, s2, kSubpelDefaultSampleCount);
	}

	inline bool SubpelBeatsN(
		float baseMeanSad, float baseVx, float baseVy,
		float bestMeanSad, float bestVx, float bestVy, bool moved,
		float candMeanSad, float candVx, float candVy, float s2, float sampleCount)
	{
		if (!(std::isfinite(s2) && s2 > 0.0f))
			return candMeanSad < bestMeanSad;
		const float baseSc = SubpelGrainScore(baseMeanSad, baseVx, baseVy, s2);
		const float bestSc = SubpelGrainScore(bestMeanSad, bestVx, bestVy, s2);
		const float candSc = SubpelGrainScore(candMeanSad, candVx, candVy, s2);
		const float margin = SubpelOffIntMarginN(baseVx, baseVy, candVx, candVy, s2, sampleCount);
		return (candSc + margin < baseSc) && (!moved || candSc < bestSc);
	}

	inline bool SubpelBeats(
		float baseMeanSad, float baseVx, float baseVy,
		float bestMeanSad, float bestVx, float bestVy, bool moved,
		float candMeanSad, float candVx, float candVy, float s2)
	{
		return SubpelBeatsN(baseMeanSad, baseVx, baseVy, bestMeanSad, bestVx, bestVy, moved,
			candMeanSad, candVx, candVy, s2, kSubpelDefaultSampleCount);
	}

	inline float SmoothNoiseMargin(float curEquivSad, float tolerance, float s2)
	{
		const float sKnown = (std::isfinite(s2) && s2 > 0.0f) ? std::sqrt(s2) : 0.0f;
		const float boundedCur = (std::isfinite(curEquivSad) && curEquivSad > 0.0f)
			? (tolerance > 0.0f && curEquivSad > tolerance ? tolerance : curEquivSad)
			: 0.0f;
		const float sFromResidual = kHalfNormalSigmaFromMad * boundedCur;
		const float sEff = sKnown > sFromResidual ? sKnown : sFromResidual;
		return kSmoothNoiseMarginCoeff * sEff;
	}

	inline const char* SubpelGrainScoreGlsl()
	{
		return R"GLSL(
const float VPM_HALF_NORMAL_C = 1.253314137;
const float VPM_SUBPEL_OFF_INT_MARGIN = 0.50367375;
const float VPM_SMOOTH_NOISE_MARGIN = 0.26100991;
const float VPM_MAD_TO_HALF_SIGMA = 0.886226925;

float vpm_subpel_w(vec2 v)
{
    vec2 f = abs(v - round(v));
    vec2 w = (vec2(1.0) - f) * (vec2(1.0) - f) + f * f;
    return w.x * w.y;
}

bool vpm_is_int_vec(vec2 v)
{
    vec2 f = abs(v - round(v));
    return f.x < 1e-4 && f.y < 1e-4;
}

float vpm_subpel_score(float mean_sad, vec2 v, float s2)
{
    float m = VPM_HALF_NORMAL_C * mean_sad;
    float s2_safe = max(s2, 0.0);
    return m * m + (1.0 - vpm_subpel_w(v)) * s2_safe;
}

float vpm_subpel_equiv_sad(float mean_sad, vec2 v, float s2)
{
    if (!(s2 > 0.0))
        return mean_sad;
    return sqrt(max(vpm_subpel_score(mean_sad, v, s2), 0.0)) / VPM_HALF_NORMAL_C;
}

bool vpm_subpel_beats_n(
    float base_mean_sad, vec2 base_v,
    float best_mean_sad, vec2 best_v, bool moved,
    float cand_mean_sad, vec2 cand_v, float s2, float sample_count)
{
    if (!(s2 > 0.0))
        return cand_mean_sad < best_mean_sad;
    float base_sc = vpm_subpel_score(base_mean_sad, base_v, s2);
    float best_sc = vpm_subpel_score(best_mean_sad, best_v, s2);
    float cand_sc = vpm_subpel_score(cand_mean_sad, cand_v, s2);
    float n_safe = max(sample_count, 1.0);
    float margin = (vpm_is_int_vec(base_v) && !vpm_is_int_vec(cand_v))
        ? (VPM_SUBPEL_OFF_INT_MARGIN * sqrt(144.0 / n_safe) * s2)
        : 0.0;
    return (cand_sc + margin < base_sc) && (!moved || cand_sc < best_sc);
}

bool vpm_subpel_beats(
    float base_mean_sad, vec2 base_v,
    float best_mean_sad, vec2 best_v, bool moved,
    float cand_mean_sad, vec2 cand_v, float s2)
{
    return vpm_subpel_beats_n(base_mean_sad, base_v, best_mean_sad, best_v, moved, cand_mean_sad, cand_v, s2, 144.0);
}

float vpm_smooth_noise_margin(float cur_equiv_sad, float tol, float s2)
{
    float s_known = s2 > 0.0 ? sqrt(s2) : 0.0;
    float bounded_cur = cur_equiv_sad > 0.0 ? (tol > 0.0 ? min(cur_equiv_sad, tol) : cur_equiv_sad) : 0.0;
    float s_eff = max(s_known, VPM_MAD_TO_HALF_SIGMA * bounded_cur);
    return VPM_SMOOTH_NOISE_MARGIN * s_eff;
}

float vpm_block_grain_s2(ivec2 b)
{
#ifdef VPM_GRAIN_LEVEL_TEX
    ivec2 gsz = textureSize(vpm_grain_level, 0);
    vec2 src_pos = (vec2(b) + vec2(0.5)) * vpm_grain_block_to_src;
    ivec2 gc = clamp(ivec2(floor((src_pos - vpm_grain_origin) / max(vpm_grain_block_px, 1.0))), ivec2(0), gsz - ivec2(1));
    float nb = texelFetch(vpm_grain_level, gc, 0).x;
    bool nb_ok = ((floatBitsToUint(nb) & 0x7f800000u) != 0x7f800000u) && nb > 0.0;
    return nb_ok ? (nb * vpm_grain_var_scale) : max(vpm_grain_s2, 0.0);
#elif defined(VPM_GRAIN_S2)
    return max(vpm_grain_s2, 0.0);
#else
    return 0.0;
#endif
}
)GLSL";
	}
}

namespace CameraModel
{
	struct GuidanceFrame
	{
		bool active = false;
		bool skipMatcher = false;
		bool useModelGlobal = false;
		float globalFwd[2] = { 0, 0 }, globalBwd[2] = { 0, 0 };   // source px over the pair
		bool staticScene = false;
		bool narrow = false;           // the plan has narrow blocks
		bool e1Skip = false;
		bool fadeNormalised = false;
		int gridW = 0, gridH = 0;      // the record's block grid
		double blockSize = 0;          // source px per record block
		double narrowRadiusPx = 0;     // source px
		double e1AgreePx = 0;          // source px
		std::vector<float> guide;      // RGBA per record block: seed xy, prediction xy (source px)
		std::vector<float> code;       // per record block: hint + 4 * eligible
		// Non-empty when the plan asks for something the GPU matcher does not do yet (visible on the status
		// line): the guided candidate inside the search lists, tiny-mover ROIs / forced split.
		const char* gpuNotApplied = "";
		bool HasBlocks() const
		{
			return gridW > 0 && gridH > 0 && blockSize > 0 && guide.size() == static_cast<size_t>(gridW) * gridH * 4 &&
				code.size() == static_cast<size_t>(gridW) * gridH;
		}
	};

	inline GuidanceFrame MakeGuidanceFrame(const MeasurementPlan& plan)
	{
		GuidanceFrame g;
		if (!plan.active)
			return g;
		g.active = true;
		g.skipMatcher = plan.skipMatcher;
		g.useModelGlobal = plan.useModelGlobal;
		g.globalFwd[0] = static_cast<float>(plan.globalX);
		g.globalFwd[1] = static_cast<float>(plan.globalY);
		g.globalBwd[0] = static_cast<float>(plan.globalBwdX);
		g.globalBwd[1] = static_cast<float>(plan.globalBwdY);
		g.staticScene = plan.staticScene;
		g.fadeNormalised = plan.fadeNormalised;
		g.e1Skip = plan.e1Skip;
		PackGuideTexels(plan, g.guide, g.code);
		g.gridW = plan.gridW;
		g.gridH = plan.gridH;
		g.blockSize = plan.blockSize;
		g.narrowRadiusPx = plan.narrowRadiusPx;
		g.e1AgreePx = plan.e1AgreePx;
		g.narrow = plan.counters.narrowBlocks > 0;
		if (plan.guidedCandidate && !plan.rois.empty())
			g.gpuNotApplied = "guided candidate and tiny-mover ROIs: CPU plan only (GPU follow-up)";
		else if (plan.guidedCandidate)
			g.gpuNotApplied = "guided candidate: CPU plan only (GPU follow-up)";
		else if (!plan.rois.empty())
			g.gpuNotApplied = "tiny-mover ROIs: CPU plan only (FinerGrid blocks keep today's search)";
		if (!g.HasBlocks())
		{
			g.narrow = false;
			g.e1Skip = false;
		}
		return g;
	}

	// The guided pass (libplacebo compute body; one thread per matcher block, 8x8 groups). Bindings:
	// from_half (nearest), to_half (linear), camera_guide (RGBA32F), camera_code (R32F), dst (RGBA32F storage),
	// and with CG_E1 also `sweep` (the first sweep / the engine's seeds). Defines: CG_E1 (E1 mode, else
	// narrow), CG_FADE (zero-mean cost), COST_W (E1: keep the seed's weight, as the second sweep does).
	// Uniforms: cg_scale (matcher px per source px), cg_ratio (matcher block centre -> record block:
	// 8 / (cg_scale * record block size)), cg_sign (+1 forward, -1 backward), cg_radius (int),
	// cg_tol (codes per sample, the matcher's tolerance), cg_agree (matcher px).
	inline const char* GuidedPassHeaderGlsl()
	{
		static const std::string header = std::string(VpMotion::SubpelGrainScoreGlsl()) + R"GLSL(
ivec2 cg_half_size;
float cg_from(ivec2 p) { return texelFetch(from_half, clamp(p, ivec2(0), cg_half_size - ivec2(1)), 0).r; }
float cg_to(vec2 p) { return texture(to_half, (p + vec2(0.5)) / vec2(cg_half_size)).r; }
// The block's 8x8 plus a 2-pixel margin, per sample (the search's sad() / 144).
#ifdef CG_FADE
float cg_from_mean(ivec2 o)
{
    float mf = 0.0;
    for (int y = -2; y < 10; y++)
        for (int x = -2; x < 10; x++)
            mf += cg_from(o + ivec2(x, y));
    return mf / 144.0;
}
#endif
float cg_cost(ivec2 o, vec2 v, float mf)
{
#ifdef CG_FADE
    float mt = 0.0;
    for (int y = -2; y < 10; y++)
        for (int x = -2; x < 10; x++) {
            ivec2 p = o + ivec2(x, y);
            mt += cg_to(vec2(p) + v);
        }
    mt /= 144.0;
#endif
    float s = 0.0;
    for (int y = -2; y < 10; y++)
        for (int x = -2; x < 10; x++) {
            ivec2 p = o + ivec2(x, y);
#ifdef CG_FADE
            s += abs((cg_from(p) - mf) - (cg_to(vec2(p) + v) - mt));
#else
            s += abs(cg_from(p) - cg_to(vec2(p) + v));
#endif
        }
    return s / 144.0;
}
)GLSL";
		return header.c_str();
	}

	inline const char* GuidedPassBodyGlsl()
	{
		return R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 blocks = imageSize(dst);
if (b.x < blocks.x && b.y < blocks.y) {
    cg_half_size = textureSize(from_half, 0);
    ivec2 gsize = textureSize(camera_code, 0);
    ivec2 g = clamp(ivec2(floor((vec2(b) + vec2(0.5)) * cg_ratio)), ivec2(0), gsize - ivec2(1));
    int code = int(texelFetch(camera_code, g, 0).r + 0.5);
    int hint = code % 4;
    int eligible = code / 4;
    vec4 gd = texelFetch(camera_guide, g, 0);
    ivec2 o = b * 8;
    vec4 res = vec4(0.0, 0.0, -1.0, 0.0);
#ifdef CG_E1
    vec4 sw = texelFetch(sweep, b, 0);
    vec2 pred = cg_sign * gd.zw * cg_scale;
    if (eligible == 1 && length(sw.xy - pred) <= cg_agree) {
        float mf = 0.0;
#ifdef CG_FADE
        mf = cg_from_mean(o);
#endif
        float s = cg_cost(o, sw.xy, mf);
#ifdef COST_W
        float w_ = sw.w;
#else
        float w_ = 1.0;
#endif
        if (s <= cg_tol)
            res = vec4(sw.xy, s, w_);
    }
#else
    if (hint == 1) {
        float mf = 0.0;
#ifdef CG_FADE
        mf = cg_from_mean(o);
#endif
        ivec2 c = ivec2(floor(cg_sign * gd.xy * cg_scale + vec2(0.5)));
        vec2 best = vec2(c);
        float best_s = 3.0e38;
        int best_d2 = 0x7fffffff;
        for (int dy = -cg_radius; dy <= cg_radius; dy++)
            for (int dx = -cg_radius; dx <= cg_radius; dx++) {
                vec2 v = vec2(c + ivec2(dx, dy));
                float s = cg_cost(o, v, mf);
                int d2 = dx * dx + dy * dy;
                if (s < best_s || (s == best_s && d2 < best_d2)) { best_s = s; best_d2 = d2; best = v; }
            }
        float g_s2 = vpm_block_grain_s2(b);
        vec2 base = best;
        float base_s = best_s;
        bool moved_half = false;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                if (dx == 0 && dy == 0) continue;
                vec2 v = base + 0.5 * vec2(dx, dy);
                float s = cg_cost(o, v, mf);
                if (vpm_subpel_beats(base_s, base, best_s, best, moved_half, s, v, g_s2)) {
                    best_s = s;
                    best = v;
                    moved_half = true;
                }
            }
        if (best_s <= cg_tol)
            res = vec4(best, best_s, 1.0);
    }
#endif
    imageStore(dst, b, res);
}
)GLSL";
	}
}
