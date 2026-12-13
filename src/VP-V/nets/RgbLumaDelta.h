// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/LumaWeights.h>

#include <algorithm>
#include <cmath>

// RGB capture: repair the luma, then add the luma delta to R, G and B (barrier B1, owner
// 2026-10-24).
//
// Why: native RGB ingest (r210/R12B/R12L) is one rgba16 plane plus the matcher's r16 luma plane
// (GpuRgbUnpack.cpp), and libplacebo never fires a LUMA hook for RGB, so a LUMA-hooked net would
// silently never run on RGB capture. VP runs net A on the r16 luma plane instead and applies the
// result to RGB as a delta. Adding the same d to R, G and B changes Y' = Kr R + Kg G + Kb B by
// exactly d (Kr + Kg + Kb = 1) and leaves the colour differences (R - Y', B - Y') untouched: the
// repair stays luma-only, as the nets were trained (neutral chroma).
//
// The luma the net saw and the RGB must be in the SAME transfer domain (both gamma/PQ coded, as
// captured). No clamp by default: float targets keep BTB/WTW (owner rule vp-btb-wtw-preserve).
// When clampToUnit / vp_clamp_unit is enabled for a [0, 1] UNORM target, the scalar delta d is
// clamped to per-pixel gamut headroom [min(0, -min_c), max(0, 1 - max_c)] before adding to R, G, B
// so colour differences (C_i - Y') stay invariant instead of hue-twisting under per-channel clip.
//
// Two forms with ONE behaviour: the CPU helper below, and the GPU pass text (kRgbLumaDeltaPass)
// the pl_dispatch runner executes; NetRunnerTests runs the pass through the CPU executor and
// checks it against the helper. Header-only, C++14.
namespace VpNets
{
	struct RgbDeltaOptions
	{
		bool clampToUnit = false;
		// The delta is computed in the net's (trained) luma range and added in the RGB's range:
		// d_rgb = d_net * deltaScale. Full-range RGB with a limited-range-trained net: 1023 / 876.
		float deltaScale = 1.0f;
	};

	// Full-range normalised luma -> the limited 10-bit range the nets were trained on (code / 1023):
	// y_lim = (y_full * 876 + 64) / 1023. No clamp: below-black / above-white stay (BTB/WTW).
	constexpr float kFullToLimitedScale = 876.0f / 1023.0f;
	constexpr float kFullToLimitedOffset = 64.0f / 1023.0f;
	constexpr float kLimitedToFullDeltaScale = 1023.0f / 876.0f;
	inline float FullToLimited(float yFull) { return yFull * kFullToLimitedScale + kFullToLimitedOffset; }

	// rgba: `channels` floats per pixel (3 or 4), rows `rgbaStride` floats apart. Luma planes: one
	// float per pixel, rows `lumaStride` floats apart. Alpha is left as is.
	inline void AddLumaDeltaToRgb(const float* lumaBefore, const float* lumaAfter, int lumaStride,
		float* rgba, int rgbaStride, int channels, int width, int height, const RgbDeltaOptions& opt = RgbDeltaOptions())
	{
		for (int y = 0; y < height; ++y)
		{
			const float* lb = lumaBefore + static_cast<size_t>(y) * lumaStride;
			const float* la = lumaAfter + static_cast<size_t>(y) * lumaStride;
			float* px = rgba + static_cast<size_t>(y) * rgbaStride;
			for (int x = 0; x < width; ++x, px += channels)
			{
				float d = (la[x] - lb[x]) * opt.deltaScale;
				if (!std::isfinite(d)) d = 0.0f;
				if (opt.clampToUnit && channels >= 3)
				{
					const float c0 = std::isfinite(px[0]) ? px[0] : 0.0f;
					const float c1 = std::isfinite(px[1]) ? px[1] : 0.0f;
					const float c2 = std::isfinite(px[2]) ? px[2] : 0.0f;
					const float cMin = (std::min)(c0, (std::min)(c1, c2));
					const float cMax = (std::max)(c0, (std::max)(c1, c2));
					const float dLo = (std::min)(0.0f, -cMin);
					const float dHi = (std::max)(0.0f, 1.0f - cMax);
					d = (std::max)(dLo, (std::min)(dHi, d));
					px[0] = (std::max)(0.0f, (std::min)(1.0f, c0 + d));
					px[1] = (std::max)(0.0f, (std::min)(1.0f, c1 + d));
					px[2] = (std::max)(0.0f, (std::min)(1.0f, c2 + d));
				}
				else
				{
					for (int c = 0; c < 3 && c < channels; ++c)
						px[c] += d;
				}
			}
		}
	}

	// The GPU form, in the exporter's mpv pass format: hook the RGB plane, bind the luma before
	// and after the net. Same-size planes; texel-exact reads (no filtering).
	constexpr const char* kRgbLumaDeltaPass =
		"//!PARAM vp_delta_scale\n"
		"//!TYPE float\n"
		"//!MINIMUM 0.0\n"
		"//!MAXIMUM 4.0\n"
		"1.0\n"
		"\n"
		"//!PARAM vp_clamp_unit\n"
		"//!TYPE float\n"
		"//!MINIMUM 0.0\n"
		"//!MAXIMUM 1.0\n"
		"0.0\n"
		"\n"
		"//!DESC VP RGB luma delta (repaired luma - luma, added to R, G and B)\n"
		"//!HOOK RGB\n"
		"//!BIND HOOKED\n"
		"//!BIND LUMA_BEFORE\n"
		"//!BIND LUMA_AFTER\n"
		"//!COMPONENTS 4\n"
		"\n"
		"vec4 hook() {\n"
		"    ivec2 p = ivec2(HOOKED_pos * HOOKED_size);\n"
		"    vec4 c = texelFetch(HOOKED_raw, p, 0) * HOOKED_mul;\n"
		"    float d = (texelFetch(LUMA_AFTER_raw, p, 0).x * LUMA_AFTER_mul - texelFetch(LUMA_BEFORE_raw, p, 0).x * LUMA_BEFORE_mul) * vp_delta_scale;\n"
		"    if ((floatBitsToUint(d) & 0x7f800000u) == 0x7f800000u) d = 0.0;\n"
		"    if (vp_clamp_unit > 0.5) {\n"
		"        c.x = ((floatBitsToUint(c.x) & 0x7f800000u) == 0x7f800000u) ? 0.0 : c.x;\n"
		"        c.y = ((floatBitsToUint(c.y) & 0x7f800000u) == 0x7f800000u) ? 0.0 : c.y;\n"
		"        c.z = ((floatBitsToUint(c.z) & 0x7f800000u) == 0x7f800000u) ? 0.0 : c.z;\n"
		"        float d_lo = min(0.0, -min(c.x, min(c.y, c.z)));\n"
		"        float d_hi = max(0.0, 1.0 - max(c.x, max(c.y, c.z)));\n"
		"        d = clamp(d, d_lo, d_hi);\n"
		"        return vec4(clamp(c.x + d, 0.0, 1.0), clamp(c.y + d, 0.0, 1.0), clamp(c.z + d, 0.0, 1.0), c.w);\n"
		"    }\n"
		"    return vec4(c.x + d, c.y + d, c.z + d, c.w);\n"
		"}\n";

	// Luma from R'G'B' in the net's trained range: y = (kr R + kg G + kb B) * vp_range_scale +
	// vp_range_offset (full -> limited: 876/1023, 64/1023; native: 1, 0). For D's RGB splice in the
	// POST_KERNEL hook (and RGB front-end paths without a matcher luma). Same transfer domain as
	// the RGB it reads (the caller's responsibility; D's light domain is barrier R8).
	constexpr const char* kLumaFromRgbPass =
		"//!PARAM vp_kr\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n" VP_LUMA_BT709_KR_TEXT "\n\n"
		"//!PARAM vp_kb\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n" VP_LUMA_BT709_KB_TEXT "\n\n"
		"//!PARAM vp_range_scale\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 2.0\n1.0\n\n"
		"//!PARAM vp_range_offset\n//!TYPE float\n//!MINIMUM -1.0\n//!MAXIMUM 1.0\n0.0\n\n"
		"//!DESC VP luma from RGB (the net's trained range)\n"
		"//!HOOK RGB\n"
		"//!BIND HOOKED\n"
		"//!COMPONENTS 1\n"
		"\n"
		"vec4 hook() {\n"
		"    ivec2 p = ivec2(HOOKED_pos * HOOKED_size);\n"
		"    vec4 c = texelFetch(HOOKED_raw, p, 0) * HOOKED_mul;\n"
		"    float y = " VP_LUMA_DOT_PARAM_GLSL_TEXT ";\n"
		"    if ((floatBitsToUint(y) & 0x7f800000u) == 0x7f800000u) y = 0.0;\n"
		"    return vec4(y * vp_range_scale + vp_range_offset, 0.0, 0.0, 1.0);\n"
		"}\n";
}
