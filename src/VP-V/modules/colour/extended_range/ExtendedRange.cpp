// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/core/GpuAttribution.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/sampling.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ExtendedRange
{
	namespace
	{
		// Audit 2026-10-16 + GEM-013 (PERF-3): vectorized vec3 transfers in relative linear light,
		// odd below 0, analytic above 1, with CPU-precomputed BT.1886 constants (bt.x = k = p^2.4,
		// bt.y = span = (1+p)^2.4 - k, bt.z = 1/span). Mirrors ToLinear / FromLinear below.
		const char* const TRANSFER_GLSL = R"GLSL(
vec3 er_sanitize_finite(vec3 v)
{
    uvec3 u = floatBitsToUint(v);
    return vec3(
        (u.x & 0x7f800000u) != 0x7f800000u ? v.x : 0.0,
        (u.y & 0x7f800000u) != 0x7f800000u ? v.y : 0.0,
        (u.z & 0x7f800000u) != 0x7f800000u ? v.z : 0.0);
}
float er_sanitize_finite1(float x) { return (floatBitsToUint(x) & 0x7f800000u) != 0x7f800000u ? x : 0.0; }
vec3 er_pow_pos(vec3 base, vec3 exp_v)
{
    return mix(vec3(0.0), pow(max(base, vec3(1e-30)), exp_v), greaterThan(base, vec3(0.0)));
}
vec3 er_to_linear_bt(vec3 v, float kind, float p, vec2 bt)
{
    vec3 a = abs(v);
    vec3 r = a;
    if (kind < 0.5) {
        r = er_pow_pos(a, vec3(p));
    } else if (kind < 1.5) {
        r = (er_pow_pos(a + vec3(p), vec3(2.4)) - vec3(bt.x)) * bt.y;
    } else if (kind < 2.5) {
        vec3 lo = a * (1.0 / 12.92);
        vec3 hi = er_pow_pos((a + vec3(0.055)) * (1.0 / 1.055), vec3(2.4));
        r = mix(hi, lo, lessThanEqual(a, vec3(0.04045)));
    }
    return mix(r, -r, lessThan(v, vec3(0.0)));
}
vec3 er_from_linear_bt(vec3 l, float kind, float p, vec2 bt)
{
    vec3 a = abs(l);
    vec3 r = a;
    if (kind < 0.5) {
        r = er_pow_pos(a, vec3(1.0 / max(p, 1e-6)));
    } else if (kind < 1.5) {
        r = er_pow_pos(a * bt.y + vec3(bt.x), vec3(1.0 / 2.4)) - vec3(p);
    } else if (kind < 2.5) {
        vec3 lo = a * 12.92;
        vec3 hi = vec3(1.055) * er_pow_pos(a, vec3(1.0 / 2.4)) - vec3(0.055);
        r = mix(hi, lo, lessThanEqual(a, vec3(0.0031308)));
    }
    return mix(r, -r, lessThan(l, vec3(0.0)));
}
vec3 er_to_linear(vec3 v, float kind, float p)
{
    return er_to_linear_bt(v, kind, p, vec2(er_out_bt.x, er_out_bt.z));
}
vec3 er_from_linear(vec3 l, float kind, float p)
{
    return er_from_linear_bt(l, kind, p, er_out_bt.xy);
}
)GLSL";

		// The carry: the source transfer re-encoded to the output's, the
		// primaries converted here, before scaling, where libplacebo converts
		// without the switch (a non-linear shader such as SSIM then sees the
		// same values; converting after scaling differed by up to 40 codes on
		// saturated colours, measured); then either the picture clipped to
		// 0..1 or the remainder value - clipped (ER_REMAINDER), per channel.
		// Audit 2026-10-16 + GEM-013: two pure powers fuse gamma+primaries into
		// a single linearisation (6 pow instead of 9); any other pair goes
		// through relative linear light with CPU-precomputed BT.1886 constants.
		const char* const CARRY_BODY = R"GLSL(
color.rgb = er_sanitize_finite(color.rgb);
color.a = er_sanitize_finite1(color.a);
float er_alpha_in = (er_premul > 0.5 && color.a > 1e-6) ? color.a : 1.0;
if (er_premul > 0.5)
    color.rgb /= er_alpha_in;
if (er_convert_gamma > 0.5 || er_convert_primaries > 0.5) {
    if (er_src_kind < 0.5 && er_out_kind < 0.5) {
        float er_inv_out = 1.0 / max(er_out_param, 1e-6);
        if (er_convert_primaries > 0.5) {
            vec3 er_l = sign(color.rgb) * er_pow_pos(abs(color.rgb), vec3(er_src_param));
            if (er_gamut_clip > 0.5) {
                vec3 er_l_in = clamp(er_l, 0.0, 1.0);
                vec3 er_l_ex = er_l - er_l_in;
                vec3 er_base = clamp(er_matrix * er_l_in, 0.0, 1.0);
                vec3 er_ex_pos = max(er_l_ex, vec3(0.0));
                vec3 er_ex_neg = min(er_l_ex, vec3(0.0));
                er_l = max(er_base + er_matrix * er_ex_pos, vec3(0.0)) + min(er_matrix * er_ex_neg, vec3(0.0));
            } else {
                er_l = er_matrix * er_l;
            }
            color.rgb = sign(er_l) * er_pow_pos(abs(er_l), vec3(er_inv_out));
        } else if (er_convert_gamma > 0.5) {
            color.rgb = sign(color.rgb) * er_pow_pos(abs(color.rgb), vec3(er_src_param * er_inv_out));
        }
    } else {
        vec3 er_l = er_to_linear_bt(color.rgb, er_src_kind, er_src_param, vec2(er_src_bt.x, er_src_bt.z));
        if (er_convert_primaries > 0.5) {
            if (er_gamut_clip > 0.5) {
                vec3 er_l_in = clamp(er_l, 0.0, 1.0);
                vec3 er_l_ex = er_l - er_l_in;
                vec3 er_base = clamp(er_matrix * er_l_in, 0.0, 1.0);
                vec3 er_ex_pos = max(er_l_ex, vec3(0.0));
                vec3 er_ex_neg = min(er_l_ex, vec3(0.0));
                er_l = max(er_base + er_matrix * er_ex_pos, vec3(0.0)) + min(er_matrix * er_ex_neg, vec3(0.0));
            } else {
                er_l = er_matrix * er_l;
            }
        }
        color.rgb = er_from_linear(er_l, er_out_kind, er_out_param);
    }
}
color.rgb = er_sanitize_finite(color.rgb);
if (er_no_neg_btb > 0.5)
    color.rgb = max(color.rgb, vec3(0.0));
vec3 er_clipped = clamp(color.rgb, 0.0, 1.0);
#ifdef ER_REMAINDER
if (er_linear_remainder > 0.5)
    color = vec4(er_sanitize_finite(er_to_linear(color.rgb, er_out_kind, er_out_param) -
        er_to_linear(er_clipped, er_out_kind, er_out_param)), 1.0);
else
    color = vec4(er_sanitize_finite(color.rgb - er_clipped), 1.0);
color.rgb = er_sanitize_finite(color.rgb * er_alpha_in);
#else
if (er_premul > 0.5) er_clipped *= er_alpha_in;
color.rgb = er_clipped;
#endif
)GLSL";

		// Efficiency audit 2026-10-24 #7: the carry in ONE pass with two
		// outputs. The clipped picture leaves through the pass's own target
		// (exactly the old clipped pass: same sampling, same body); the
		// remainder is computed from the same sampled colour with the same
		// expressions as the old ER_REMAINDER pass and stored into the
		// remainder texture at this fragment's texel (a storage image in a
		// raster pass: D3D11 OMSetRenderTargetsAndUnorderedAccessViews).
		// Byte-identical by construction; proven by the GPU test in
		// docs/design/efficiency-byte-identical-tests.md (#7).
		const char* const CARRY_ONE_PASS_TAIL = R"GLSL(
{
    vec3 er_rem;
    if (er_linear_remainder > 0.5)
        er_rem = er_to_linear(color.rgb, er_out_kind, er_out_param) -
            er_to_linear(er_clipped, er_out_kind, er_out_param);
    else
        er_rem = color.rgb - er_clipped;
    er_rem = er_sanitize_finite(er_rem * er_alpha_in);
    imageStore(er_remainder_out, ivec2(gl_FragCoord.xy), vec4(er_rem, 1.0));
}
if (er_premul > 0.5) er_clipped *= er_alpha_in;
color.rgb = er_clipped;
)GLSL";

		// The restore: the remainder at the output pixel's position in the
		// carry's rectangle, added back. GEM-011 (PERF-1 AMEND): exact 1:1
		// aligned rects compile ER_RESTORE_1TO1 (1 texelFetch, 16x fewer);
		// upscale compiles ER_RESTORE_2X2 (2x2 textureLod, 4x fewer);
		// downscale keeps 4x4 textureLod. Compile-time selection avoids
		// FXC flattening dynamic-branch texture() calls.
		const char* const RESTORE_HEADER_1TO1 = R"GLSL(
vec3 er_remainder_at(vec2 q)
{
    if (er_out_rect.z == 0.0 || er_out_rect.w == 0.0)
        return vec3(0.0);
    vec2 u = (q - er_out_rect.xy) / er_out_rect.zw;
    if (!(u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0))
        return vec3(0.0);
    vec2 s = er_carry_rect.xy + u * er_carry_rect.zw;
    vec2 c0 = er_carry_rect.xy, c1 = er_carry_rect.xy + er_carry_rect.zw;
    ivec2 isize = textureSize(er_remainder, 0);
    ivec2 cmin = max(ivec2(floor(min(c0, c1))), ivec2(0));
    ivec2 cmax = min(max(ivec2(ceil(max(c0, c1))) - 1, cmin), isize - 1);
    return texelFetch(er_remainder, clamp(ivec2(floor(s)), cmin, cmax), 0).rgb;
}
)GLSL";
		const char* const RESTORE_HEADER_2X2 = R"GLSL(
vec3 er_remainder_at(vec2 q)
{
    if (er_out_rect.z == 0.0 || er_out_rect.w == 0.0)
        return vec3(0.0);
    vec2 u = (q - er_out_rect.xy) / er_out_rect.zw;
    if (!(u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0))
        return vec3(0.0);
    vec2 s = er_carry_rect.xy + u * er_carry_rect.zw;
    vec2 c0 = er_carry_rect.xy, c1 = er_carry_rect.xy + er_carry_rect.zw;
    vec2 cmin = min(c0, c1) + vec2(0.5);
    vec2 cmax = max(cmin, max(c0, c1) - vec2(0.5));
    vec2 size = vec2(textureSize(er_remainder, 0));
    vec3 sum = vec3(0.0);
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 2; i++) {
            vec2 p = clamp(s + ((vec2(i, j) + 0.5) / 2.0 - 0.5), cmin, cmax);
            sum += textureLod(er_remainder, p / size, 0.0).rgb;
        }
    return sum / 4.0;
}
)GLSL";
		const char* const RESTORE_HEADER_4X4 = R"GLSL(
vec3 er_remainder_at(vec2 q)
{
    if (er_out_rect.z == 0.0 || er_out_rect.w == 0.0)
        return vec3(0.0);
    vec2 u = (q - er_out_rect.xy) / er_out_rect.zw;
    if (!(u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0))
        return vec3(0.0);
    vec2 s = er_carry_rect.xy + u * er_carry_rect.zw;
    vec2 fp = max(abs(er_carry_rect.zw / er_out_rect.zw), vec2(1.0));
    vec2 c0 = er_carry_rect.xy, c1 = er_carry_rect.xy + er_carry_rect.zw;
    vec2 cmin = min(c0, c1) + vec2(0.5);
    vec2 cmax = max(cmin, max(c0, c1) - vec2(0.5));
    vec2 size = vec2(textureSize(er_remainder, 0));
    vec3 sum = vec3(0.0);
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            vec2 p = clamp(s + ((vec2(i, j) + 0.5) / 4.0 - 0.5) * fp, cmin, cmax);
            sum += textureLod(er_remainder, p / size, 0.0).rgb;
        }
    return sum / 16.0;
}
)GLSL";

		const char* RestoreHeaderForRects(const pl_rect2df& carryRect, const pl_rect2df& outRect)
		{
			const float cw = carryRect.x1 - carryRect.x0, ch = carryRect.y1 - carryRect.y0;
			const float ow = outRect.x1 - outRect.x0, oh = outRect.y1 - outRect.y0;
			if (ow != 0.0f && oh != 0.0f)
			{
				const float sx = carryRect.x0 - outRect.x0;
				const float sy = carryRect.y0 - outRect.y0;
				if (cw * ow > 0.0f && ch * oh > 0.0f &&
					std::fabs(cw - ow) < 1e-4f && std::fabs(ch - oh) < 1e-4f &&
					std::fabs(sx - std::floor(sx + 0.5f)) < 1e-4f &&
					std::fabs(sy - std::floor(sy + 0.5f)) < 1e-4f)
					return RESTORE_HEADER_1TO1;
				if (std::fabs(cw / ow) <= 1.0001f && std::fabs(ch / oh) <= 1.0001f)
					return RESTORE_HEADER_2X2;
			}
			return RESTORE_HEADER_4X4;
		}

		const char* LateGamutHeaderForRects(const pl_rect2df& carryRect, const pl_rect2df& outRect)
		{
			static const std::string kHeader1To1 = std::string(TRANSFER_GLSL) + RESTORE_HEADER_1TO1;
			static const std::string kHeader2x2 = std::string(TRANSFER_GLSL) + RESTORE_HEADER_2X2;
			static const std::string kHeader4x4 = std::string(TRANSFER_GLSL) + RESTORE_HEADER_4X4;
			const char* const restoreHeader = RestoreHeaderForRects(carryRect, outRect);
			if (restoreHeader == RESTORE_HEADER_1TO1)
				return kHeader1To1.c_str();
			if (restoreHeader == RESTORE_HEADER_2X2)
				return kHeader2x2.c_str();
			return kHeader4x4.c_str();
		}

		const std::string& CachedCarryOnePassBody()
		{
			static const std::string kBody = CarryOnePassBody();
			return kBody;
		}

		const char* const RESTORE_BODY = R"GLSL(
bvec4 er_f = notEqual(floatBitsToUint(color) & 0x7f800000u, uvec4(0x7f800000u));
color = vec4(er_f.x ? color.r : 0.0, er_f.y ? color.g : 0.0, er_f.z ? color.b : 0.0, er_f.w ? color.a : 0.0);
vec3 er_rem = er_remainder_at(gl_FragCoord.xy);
if (er_premul > 0.5) er_rem *= max(color.a, 0.0);
else if (er_premul < -0.5 && color.a > 1e-6) er_rem /= color.a;
color.rgb += er_rem;
)GLSL";

		// Audit 2026-10-16 + GEM-014 (PERF-4 AMEND) + T3-P2-1: the LUT's edge slope (er_lut, er_lut_max);
		// shared with CalibrationLutStage (LutSlopeGlsl()). Hoists base + 2D slices for additive axial
		// slopes (preserving DisplayModel::BuildLut auto-calibration end slopes), and on multi-axis OOB
		// smoothly blends in Freudenthal simplex chain slopes when the corner knots exhibit [0, 1]-clamped
		// wide-to-narrow gamut clipping so neutral BTB/WTW greys remain tint-free.
		const char* const LUT_SLOPE_GLSL = R"GLSL(
bool er_lut_all_finite(vec3 v)
{
    uvec3 u = floatBitsToUint(v);
    return (u.x & 0x7f800000u) != 0x7f800000u &&
           (u.y & 0x7f800000u) != 0x7f800000u &&
           (u.z & 0x7f800000u) != 0x7f800000u;
}
float er_lut_spread3(vec3 v)
{
    return max(v.r, max(v.g, v.b)) - min(v.r, min(v.g, v.b));
}
float er_lut_ramp_down(float val, float lo, float hi)
{
    return clamp((hi - val) / (hi - lo), 0.0, 1.0);
}
float er_lut_ramp_up(float val, float lo, float hi)
{
    return clamp((val - lo) / (hi - lo), 0.0, 1.0);
}
float er_lut_comp(vec3 v, int i)
{
    return i == 0 ? v.x : (i == 1 ? v.y : v.z);
}
vec3 er_lut_unit_step(int i, float s)
{
    return i == 0 ? vec3(s, 0.0, 0.0) : (i == 1 ? vec3(0.0, s, 0.0) : vec3(0.0, 0.0, s));
}
vec3 er_lut_pick3(int i, vec3 v0, vec3 v1, vec3 v2)
{
    return i == 0 ? v0 : (i == 1 ? v1 : v2);
}
vec3 er_lut_at(vec3 i)
{
    ivec3 lutMax = max(ivec3(0), textureSize(er_lut, 0) - ivec3(1));
    return texelFetch(er_lut, clamp(ivec3(i + 0.5), ivec3(0), lutMax), 0).rgb;
}
vec3 er_lut_mix(vec3 a, vec3 b, float t)
{
    return t <= 0.0 ? a : (t >= 1.0 ? b : mix(a, b, t));
}
vec3 er_lut_sample(vec3 p)
{
    vec3 g = clamp(p, 0.0, 1.0) * er_lut_max;
    vec3 i0 = min(floor(g), er_lut_max - 1.0);
    vec3 f = g - i0;
    vec3 c00 = er_lut_mix(er_lut_at(i0), er_lut_at(i0 + vec3(1.0, 0.0, 0.0)), f.x);
    vec3 c10 = er_lut_mix(er_lut_at(i0 + vec3(0.0, 1.0, 0.0)), er_lut_at(i0 + vec3(1.0, 1.0, 0.0)), f.x);
    vec3 c01 = er_lut_mix(er_lut_at(i0 + vec3(0.0, 0.0, 1.0)), er_lut_at(i0 + vec3(1.0, 0.0, 1.0)), f.x);
    vec3 c11 = er_lut_mix(er_lut_at(i0 + vec3(0.0, 1.0, 1.0)), er_lut_at(i0 + vec3(1.0, 1.0, 1.0)), f.x);
    return er_lut_mix(er_lut_mix(c00, c10, f.y), er_lut_mix(c01, c11, f.y), f.z);
}
vec3 er_lut_slice_x(float sx, vec2 gyz)
{
    vec2 i0 = min(floor(gyz), er_lut_max.yz - 1.0);
    vec2 f = gyz - i0;
    vec3 c0 = er_lut_mix(er_lut_at(vec3(sx, i0.x, i0.y)), er_lut_at(vec3(sx, i0.x + 1.0, i0.y)), f.x);
    vec3 c1 = er_lut_mix(er_lut_at(vec3(sx, i0.x, i0.y + 1.0)), er_lut_at(vec3(sx, i0.x + 1.0, i0.y + 1.0)), f.x);
    return er_lut_mix(c0, c1, f.y);
}
vec3 er_lut_slice_y(float sy, vec2 gxz)
{
    vec2 i0 = min(floor(gxz), er_lut_max.xz - 1.0);
    vec2 f = gxz - i0;
    vec3 c0 = er_lut_mix(er_lut_at(vec3(i0.x, sy, i0.y)), er_lut_at(vec3(i0.x + 1.0, sy, i0.y)), f.x);
    vec3 c1 = er_lut_mix(er_lut_at(vec3(i0.x, sy, i0.y + 1.0)), er_lut_at(vec3(i0.x + 1.0, sy, i0.y + 1.0)), f.x);
    return er_lut_mix(c0, c1, f.y);
}
vec3 er_lut_slice_z(float sz, vec2 gxy)
{
    vec2 i0 = min(floor(gxy), er_lut_max.xy - 1.0);
    vec2 f = gxy - i0;
    vec3 c0 = er_lut_mix(er_lut_at(vec3(i0.x, i0.y, sz)), er_lut_at(vec3(i0.x + 1.0, i0.y, sz)), f.x);
    vec3 c1 = er_lut_mix(er_lut_at(vec3(i0.x, i0.y + 1.0, sz)), er_lut_at(vec3(i0.x + 1.0, i0.y + 1.0, sz)), f.x);
    return er_lut_mix(c0, c1, f.y);
}
float er_lut_clamped_gamut_weight(bool upper)
{
    const float lo12 = 1.0 / 4096.0;
    const float hi10 = 1.0 / 1024.0;
    const float hi8 = 1.0 / 256.0;
    vec3 ic = upper ? er_lut_max : vec3(0.0);
    vec3 iopp = upper ? vec3(0.0) : er_lut_max;
    vec3 ii = upper ? max(er_lut_max - vec3(1.0), vec3(0.0)) : min(vec3(1.0), er_lut_max);
    vec3 K0 = er_lut_at(ic);
    vec3 Kopp = er_lut_at(iopp);
    vec3 K1 = er_lut_at(ii);
    if (!er_lut_all_finite(K0) || !er_lut_all_finite(Kopp) || !er_lut_all_finite(K1))
        return 0.0;
    float rail = upper ? 1.0 : 0.0;
    float opp_rail = upper ? 0.0 : 1.0;
    float rail_dist = max(abs(K0.r - rail), max(abs(K0.g - rail), abs(K0.b - rail)));
    float opp_dist = max(abs(Kopp.r - opp_rail), max(abs(Kopp.g - opp_rail), abs(Kopp.b - opp_rail)));
    float w = er_lut_ramp_down(rail_dist, lo12, hi10) *
              er_lut_ramp_down(opp_dist, lo12, hi10) *
              er_lut_ramp_down(er_lut_spread3(K0), lo12, hi10) *
              er_lut_ramp_down(er_lut_spread3(Kopp), lo12, hi10) *
              er_lut_ramp_down(er_lut_spread3(K1), lo12, hi10);
    if (w <= 0.0)
        return 0.0;
    vec3 s_sum = vec3(0.0);
    for (int a = 0; a < 3; ++a) {
        vec3 ia = a == 0 ? vec3(ii.x, ic.y, ic.z) : (a == 1 ? vec3(ic.x, ii.y, ic.z) : vec3(ic.x, ic.y, ii.z));
        vec3 Ka = er_lut_at(ia);
        if (!er_lut_all_finite(Ka))
            return 0.0;
        float oob01 = max(0.0, max(max(Ka.r, max(Ka.g, Ka.b)) - 1.0, -min(Ka.r, min(Ka.g, Ka.b))));
        w *= er_lut_ramp_down(oob01, lo12, hi10);
        vec3 sa = (upper ? K0 - Ka : Ka - K0) * er_lut_comp(er_lut_max, a);
        if (er_lut_comp(sa, a) > 0.0)
            s_sum += sa;
    }
    return w * er_lut_ramp_up(er_lut_spread3(s_sum), hi10, hi8);
}
vec3 er_lut_slope(vec3 c, vec3 axis, float d)
{
    if (!er_lut_all_finite(c) || (floatBitsToUint(d) & 0x7f800000u) == 0x7f800000u)
        return vec3(0.0);
    float n = dot(axis, er_lut_max);
    if (!(n > 0.0))
        return vec3(0.0);
    vec3 e = axis / n;
    vec3 a = er_lut_sample(c);
    vec3 b = er_lut_sample(d > 0.0 ? c - e : c + e);
    if (!er_lut_all_finite(a) || !er_lut_all_finite(b))
        return vec3(0.0);
    vec3 s = (d > 0.0 ? a - b : b - a) * n;
    // S4-H4: never extrapolate with a non-positive diagonal outer-cell slope (clipped/overshooting external .cube).
    return dot(s, axis) > 0.0 ? s : vec3(0.0);
}
vec3 er_lut_extrapolate_delta(vec3 c, vec3 d)
{
    if (!er_lut_all_finite(c) || !er_lut_all_finite(d) || all(equal(d, vec3(0.0))))
        return vec3(0.0);
    vec3 g = clamp(c, 0.0, 1.0) * er_lut_max;
    vec3 base;
    if (d.r != 0.0)
        base = er_lut_slice_x(d.r > 0.0 ? er_lut_max.x : 0.0, g.yz);
    else if (d.g != 0.0)
        base = er_lut_slice_y(d.g > 0.0 ? er_lut_max.y : 0.0, g.xz);
    else
        base = er_lut_slice_z(d.b > 0.0 ? er_lut_max.z : 0.0, g.xy);
    if (!er_lut_all_finite(base))
        return vec3(0.0);
    vec3 stepX = base, stepY = base, stepZ = base;
    vec3 axX = vec3(0.0), axY = vec3(0.0), axZ = vec3(0.0);
    // S4-H4 + W23-NX-S3-M1: clamp non-positive diagonal outer-cell slopes to zero and prevent
    // negative off-diagonal gamut terms from pulling any active OOB axis backwards across 0..1.
    if (d.r != 0.0) {
        stepX = er_lut_slice_x(d.r > 0.0 ? max(er_lut_max.x - 1.0, 0.0) : min(1.0, er_lut_max.x), g.yz);
        if (er_lut_all_finite(stepX)) {
            vec3 s = (d.r > 0.0 ? base - stepX : stepX - base) * er_lut_max.x;
            if (s.r > 0.0) axX = d.r * s;
        }
    }
    if (d.g != 0.0) {
        stepY = er_lut_slice_y(d.g > 0.0 ? max(er_lut_max.y - 1.0, 0.0) : min(1.0, er_lut_max.y), g.xz);
        if (er_lut_all_finite(stepY)) {
            vec3 s = (d.g > 0.0 ? base - stepY : stepY - base) * er_lut_max.y;
            if (s.g > 0.0) axY = d.g * s;
        }
    }
    if (d.b != 0.0) {
        stepZ = er_lut_slice_z(d.b > 0.0 ? max(er_lut_max.z - 1.0, 0.0) : min(1.0, er_lut_max.z), g.xy);
        if (er_lut_all_finite(stepZ)) {
            vec3 s = (d.b > 0.0 ? base - stepZ : stepZ - base) * er_lut_max.z;
            if (s.b > 0.0) axZ = d.b * s;
        }
    }
    vec3 delta = axX + axY + axZ;
    int posCount = (d.r > 0.0 ? 1 : 0) + (d.g > 0.0 ? 1 : 0) + (d.b > 0.0 ? 1 : 0);
    int negCount = (d.r < 0.0 ? 1 : 0) + (d.g < 0.0 ? 1 : 0) + (d.b < 0.0 ? 1 : 0);
    if (posCount >= 2 || negCount >= 2) {
        bool upper = posCount >= 2;
        float w = er_lut_clamped_gamut_weight(upper);
        if (w > 0.0) {
            vec3 d_hemi = upper ? max(d, vec3(0.0)) : min(d, vec3(0.0));
            vec3 td = abs(d_hemi) * er_lut_max;
            int a0 = 0, a1 = 1, a2 = 2;
            if (er_lut_comp(td, a1) > er_lut_comp(td, a0)) { int t = a0; a0 = a1; a1 = t; }
            if (er_lut_comp(td, a2) > er_lut_comp(td, a1)) { int t = a1; a1 = a2; a2 = t; }
            if (er_lut_comp(td, a1) > er_lut_comp(td, a0)) { int t = a0; a0 = a1; a1 = t; }
            float td0 = er_lut_comp(td, a0), td1 = er_lut_comp(td, a1), td2 = er_lut_comp(td, a2);
            float stepSign = upper ? -1.0 : 1.0;
            vec3 e0 = td0 > 0.0 ? er_lut_unit_step(a0, stepSign / er_lut_comp(er_lut_max, a0)) : vec3(0.0);
            vec3 e1 = td1 > 0.0 ? er_lut_unit_step(a1, stepSign / er_lut_comp(er_lut_max, a1)) : vec3(0.0);
            vec3 e2 = td2 > 0.0 ? er_lut_unit_step(a2, stepSign / er_lut_comp(er_lut_max, a2)) : vec3(0.0);
            vec3 P0 = base;
            vec3 P1 = td0 > 0.0 ? er_lut_pick3(a0, stepX, stepY, stepZ) : P0;
            vec3 P2 = td1 > 0.0 ? er_lut_sample(c + e0 + e1) : P1;
            vec3 P3 = td2 > 0.0 ? er_lut_sample(c + e0 + e1 + e2) : P2;
            if (er_lut_all_finite(P1) && er_lut_all_finite(P2) && er_lut_all_finite(P3)) {
                vec3 st0 = upper ? (P0 - P1) : (P1 - P0);
                if (!(er_lut_comp(st0, a0) > 0.0)) st0 = vec3(0.0);
                vec3 st1 = upper ? (P1 - P2) : (P2 - P1);
                if (!(er_lut_comp(st1, a1) > 0.0)) st1 = vec3(0.0);
                vec3 st2 = upper ? (P2 - P3) : (P3 - P2);
                if (!(er_lut_comp(st2, a2) > 0.0)) st2 = vec3(0.0);
                vec3 delta_hemi_fr = (upper ? 1.0 : -1.0) * (td0 * st0 + td1 * st1 + td2 * st2);
                vec3 delta_hemi_ax = ((upper ? d.r > 0.0 : d.r < 0.0) ? axX : vec3(0.0)) +
                                     ((upper ? d.g > 0.0 : d.g < 0.0) ? axY : vec3(0.0)) +
                                     ((upper ? d.b > 0.0 : d.b < 0.0) ? axZ : vec3(0.0));
                delta += w * (delta_hemi_fr - delta_hemi_ax);
            }
        }
    }
    if (d.r > 0.0) delta.r = max(delta.r, 0.0); else if (d.r < 0.0) delta.r = min(delta.r, 0.0);
    if (d.g > 0.0) delta.g = max(delta.g, 0.0); else if (d.g < 0.0) delta.g = min(delta.g, 0.0);
    if (d.b > 0.0) delta.b = max(delta.b, 0.0); else if (d.b < 0.0) delta.b = min(delta.b, 0.0);
    return delta;
}
)GLSL";
		const char* const SCALED_AT_GLSL = R"GLSL(
float er_sanitize_finite1(float x) { return (floatBitsToUint(x) & 0x7f800000u) != 0x7f800000u ? x : 0.0; }
vec3 er_sanitize_finite(vec3 v) { return vec3(er_sanitize_finite1(v.x), er_sanitize_finite1(v.y), er_sanitize_finite1(v.z)); }
vec4 er_scaled_at(vec2 q)
{
    if (er_out_rect.z == 0.0 || er_out_rect.w == 0.0)
        return vec4(0.5, 0.5, 0.5, 1.0);
    vec2 u = (q - er_out_rect.xy) / er_out_rect.zw;
    if (!(u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0))
        return vec4(0.5, 0.5, 0.5, 1.0);
    vec2 s = er_scaled_rect.xy + u * er_scaled_rect.zw;
    vec2 s0 = er_scaled_rect.xy, s1 = er_scaled_rect.xy + er_scaled_rect.zw;
    ivec2 size = textureSize(er_scaled, 0);
    ivec2 smin = max(ivec2(floor(min(s0, s1))), ivec2(0));
    ivec2 smax = min(max(ivec2(ceil(max(s0, s1))) - 1, smin), size - 1);
    return texelFetch(er_scaled, clamp(ivec2(floor(s)), smin, smax), 0);
}
)GLSL";

		const char* const LATE_LUT_BODY = R"GLSL(
color = vec4(er_sanitize_finite(color.rgb), er_sanitize_finite1(color.a));
vec4 er_vs = er_scaled_at(gl_FragCoord.xy);
er_vs = vec4(er_sanitize_finite(er_vs.rgb), er_sanitize_finite1(er_vs.a));
vec3 er_v = (er_scaled_premul > 0.5 && er_vs.a > 1e-6) ? (er_vs.rgb / er_vs.a) : er_vs.rgb;
vec3 er_c = clamp(er_v, 0.0, 1.0);
vec3 er_d = er_lut_extrapolate_delta(er_c, er_v - er_c);
color.rgb += (er_out_premul > 0.5) ? (er_d * max(color.a, 0.0)) : er_d;
)GLSL";

		// Audit 2026-10-16: the late restore after libplacebo's gamut
		// mapping: the linear remainder (source primaries) through the matrix,
		// added in the output's relative linear light without sign-inverting
		// off-diagonal cross-talk.
		const char* const LATE_GAMUT_BODY = R"GLSL(
color = vec4(er_sanitize_finite(color.rgb), er_sanitize_finite1(color.a));
vec3 er_r = er_remainder_at(gl_FragCoord.xy);
if (any(notEqual(er_r, vec3(0.0)))) {
    if (er_scaled_premul > 0.5 && color.a > 1e-6) er_r /= color.a;
    float er_div_a = (er_out_premul > 0.5 && color.a > 1e-6) ? color.a : 1.0;
    float er_out_a = (er_out_premul > 0.5) ? max(color.a, 0.0) : 1.0;
    vec3 er_base_l = er_to_linear(color.rgb / er_div_a, er_out_kind, er_out_param);
    vec3 er_l = max(er_base_l + er_matrix * max(er_r, vec3(0.0)), vec3(0.0)) + min(er_matrix * min(er_r, vec3(0.0)), vec3(0.0));
    color.rgb = er_from_linear(er_l, er_out_kind, er_out_param) * er_out_a;
}
)GLSL";

		bool ContainsBt709(enum pl_color_primaries primaries)
		{
			return primaries == PL_COLOR_PRIM_BT_709 || primaries == PL_COLOR_PRIM_DISPLAY_P3 ||
				primaries == PL_COLOR_PRIM_BT_2020;
		}

		pl_hook_res Failure()
		{
			pl_hook_res res{};
			res.failed = true;
			return res;
		}

		bool ZeroMatrix(const pl_matrix3x3& m)
		{
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					if (m.m[r][c] != 0.0f)
						return false;
			return true;
		}

		bool AllFinite3(const float v[3])
		{
			return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
		}

		void LutAt(const LutView& lut, int r, int g, int b, float out[3])
		{
			const size_t index = (static_cast<size_t>(b) * lut.size[1] + g) * lut.size[0] + r;
			for (int c = 0; c < 3; ++c)
				out[c] = lut.data[index * 3 + c];
		}

		float Spread3(const float v[3])
		{
			const float hi = (std::max)(v[0], (std::max)(v[1], v[2]));
			const float lo = (std::min)(v[0], (std::min)(v[1], v[2]));
			return hi - lo;
		}

		float RampDown(float val, float lo, float hi)
		{
			return (std::min)((std::max)((hi - val) / (hi - lo), 0.0f), 1.0f);
		}

		float RampUp(float val, float lo, float hi)
		{
			return (std::min)((std::max)((val - lo) / (hi - lo), 0.0f), 1.0f);
		}

		float CornerClampedGamutWeight(const LutView& lut, bool upper)
		{
			constexpr float kLo12 = 1.0f / 4096.0f;
			constexpr float kHi10 = 1.0f / 1024.0f;
			constexpr float kHi8 = 1.0f / 256.0f;
			const int ic[3] = {
				upper ? lut.size[0] - 1 : 0,
				upper ? lut.size[1] - 1 : 0,
				upper ? lut.size[2] - 1 : 0
			};
			const int iopp[3] = {
				upper ? 0 : lut.size[0] - 1,
				upper ? 0 : lut.size[1] - 1,
				upper ? 0 : lut.size[2] - 1
			};
			const int ii[3] = {
				upper ? (std::max)(lut.size[0] - 2, 0) : (std::min)(1, lut.size[0] - 1),
				upper ? (std::max)(lut.size[1] - 2, 0) : (std::min)(1, lut.size[1] - 1),
				upper ? (std::max)(lut.size[2] - 2, 0) : (std::min)(1, lut.size[2] - 1)
			};
			float K0[3], Kopp[3], K1[3];
			LutAt(lut, ic[0], ic[1], ic[2], K0);
			LutAt(lut, iopp[0], iopp[1], iopp[2], Kopp);
			LutAt(lut, ii[0], ii[1], ii[2], K1);
			if (!AllFinite3(K0) || !AllFinite3(Kopp) || !AllFinite3(K1))
				return 0.0f;
			const float rail = upper ? 1.0f : 0.0f;
			const float oppRail = upper ? 0.0f : 1.0f;
			const float railDist = (std::max)(std::fabs(K0[0] - rail),
				(std::max)(std::fabs(K0[1] - rail), std::fabs(K0[2] - rail)));
			const float oppDist = (std::max)(std::fabs(Kopp[0] - oppRail),
				(std::max)(std::fabs(Kopp[1] - oppRail), std::fabs(Kopp[2] - oppRail)));
			float w = RampDown(railDist, kLo12, kHi10) *
				RampDown(oppDist, kLo12, kHi10) *
				RampDown(Spread3(K0), kLo12, kHi10) *
				RampDown(Spread3(Kopp), kLo12, kHi10) *
				RampDown(Spread3(K1), kLo12, kHi10);
			if (w <= 0.0f)
				return 0.0f;
			float sSum[3] = { 0.0f, 0.0f, 0.0f };
			for (int a = 0; a < 3; ++a)
			{
				int ia[3] = { ic[0], ic[1], ic[2] };
				ia[a] = ii[a];
				float Ka[3];
				LutAt(lut, ia[0], ia[1], ia[2], Ka);
				if (!AllFinite3(Ka))
					return 0.0f;
				const float hiKa = (std::max)(Ka[0], (std::max)(Ka[1], Ka[2]));
				const float loKa = (std::min)(Ka[0], (std::min)(Ka[1], Ka[2]));
				const float oob01 = (std::max)(0.0f, (std::max)(hiKa - 1.0f, -loKa));
				w *= RampDown(oob01, kLo12, kHi10);
				const float n = static_cast<float>(lut.size[a] - 1);
				float sa[3];
				for (int k = 0; k < 3; ++k)
					sa[k] = (upper ? K0[k] - Ka[k] : Ka[k] - K0[k]) * n;
				if (sa[a] > 0.0f)
					for (int k = 0; k < 3; ++k)
						sSum[k] += sa[k];
			}
			return w * RampUp(Spread3(sSum), kHi10, kHi8);
		}

		void LutSampleRaw(const LutView& lut, const float p[3], float out[3])
		{
			int i0[3];
			float f[3];
			for (int k = 0; k < 3; ++k)
			{
				const int last = lut.size[k] - 1;
				const float g = (std::min)((std::max)(p[k], 0.0f), 1.0f) * static_cast<float>(last);
				i0[k] = (std::min)(static_cast<int>(std::floor(g)), last - 1);
				f[k] = g - static_cast<float>(i0[k]);
			}
			float corner[8][3];
			for (int n = 0; n < 8; ++n)
				LutAt(lut, i0[0] + (n & 1), i0[1] + ((n >> 1) & 1), i0[2] + ((n >> 2) & 1), corner[n]);
			auto lerpExact = [](float a, float b, float t) -> float
			{
				return t <= 0.0f ? a : (t >= 1.0f ? b : a + (b - a) * t);
			};
			for (int c = 0; c < 3; ++c)
			{
				const float x00 = lerpExact(corner[0][c], corner[1][c], f[0]);
				const float x10 = lerpExact(corner[2][c], corner[3][c], f[0]);
				const float x01 = lerpExact(corner[4][c], corner[5][c], f[0]);
				const float x11 = lerpExact(corner[6][c], corner[7][c], f[0]);
				const float y0 = lerpExact(x00, x10, f[1]);
				const float y1 = lerpExact(x01, x11, f[1]);
				out[c] = lerpExact(y0, y1, f[2]);
			}
		}

		float TransferKindValue(const Transfer& t) { return static_cast<float>(static_cast<int>(t.kind)); }

		// GEM-013: CPU-precomputed BT.1886 constants (k = b^2.4, span = (1+b)^2.4 - k, inv_span = 1/span).
		void Bt1886Constants(const Transfer& t, float out[3])
		{
			if (t.kind == TransferKind::Bt1886)
			{
				const double b = static_cast<double>(t.param);
				const double k = std::pow(b, 2.4);
				const double span = std::pow(1.0 + b, 2.4) - k;
				out[0] = static_cast<float>(k);
				out[1] = static_cast<float>(span);
				out[2] = static_cast<float>(span > 0.0 ? 1.0 / span : 1.0);
			}
			else
			{
				out[0] = 0.0f;
				out[1] = 1.0f;
				out[2] = 1.0f;
			}
		}
	}

	const char* ToString(Reason reason)
	{
		switch (reason)
		{
		case Reason::Active: return "active";
		case Reason::Off: return "off";
		case Reason::HdrSource: return "off for HDR sources (tone mapped to SDR)";
		case Reason::HdrOutput: return "off for an SDR source on an HDR output";
		case Reason::CalibrationLut: return "off with a calibration LUT";
		case Reason::SourceTransfer: return "off: the source transfer is not supported";
		case Reason::OutputTransfer: return "off: the output transfer is not supported";
		case Reason::SourcePrimaries: return "off: SDR source primaries other than BT.709";
		case Reason::OutputPrimaries: return "off: the output primaries do not contain BT.709";
		case Reason::HookFailed: return "off: libplacebo disabled its hook";
		case Reason::HdrMapped: return "off: HDR source tone/gamut mapped to the output";
		case Reason::LutUnsupported: return "off: the calibration LUT is not a plain 3D normalized LUT";
		case Reason::TemporalMix: return "off: libplacebo frame mixing (smooth motion) with a calibration LUT or gamut mapping";
		}
		return "off";
	}

	double PowerGamma(enum pl_color_transfer transfer)
	{
		switch (transfer)
		{
		case PL_COLOR_TRC_GAMMA18: return 1.8;
		case PL_COLOR_TRC_GAMMA20: return 2.0;
		case PL_COLOR_TRC_GAMMA22: return 2.2;
		case PL_COLOR_TRC_GAMMA24: return 2.4;
		case PL_COLOR_TRC_GAMMA26: return 2.6;
		case PL_COLOR_TRC_GAMMA28: return 2.8;
		default: return 0.0;
		}
	}

	// Audit 2026-10-16.
	bool DescribeTransfer(const pl_color_space& colour, bool piecewise, Transfer& out)
	{
		const double gamma = PowerGamma(colour.transfer);
		if (gamma > 0.0)
		{
			out.kind = TransferKind::Power;
			out.param = static_cast<float>(gamma);
			return true;
		}
		if (!piecewise)
			return false;
		if (colour.transfer == PL_COLOR_TRC_SRGB)
		{
			out.kind = TransferKind::Srgb;
			out.param = 0.0f;
			return true;
		}
		if (colour.transfer == PL_COLOR_TRC_BT_1886)
		{
			// libplacebo: L = a (v + b)^2.4 with L(0) = black, L(1) = white,
			// so (b / (1 + b))^2.4 = L(0) / L(1). Read from its own linearize.
			float lo[3] = { 0.0f, 0.0f, 0.0f }, hi[3] = { 1.0f, 1.0f, 1.0f };
			pl_color_linearize(&colour, lo);
			pl_color_linearize(&colour, hi);
			if (!(hi[0] > 0.0f) || !(lo[0] >= 0.0f) || !(lo[0] < hi[0]))
				return false;
			const double q = std::pow(static_cast<double>(lo[0]) / hi[0], 1.0 / 2.4);
			if (!(q < 1.0))
				return false;
			out.kind = TransferKind::Bt1886;
			out.param = static_cast<float>(q / (1.0 - q));
			return true;
		}
		return false;
	}

	double ToLinear(const Transfer& t, double v)
	{
		const double a = std::fabs(v);
		double r = a;
		switch (t.kind)
		{
		case TransferKind::Power:
			r = std::pow(a, static_cast<double>(t.param));
			break;
		case TransferKind::Bt1886:
		{
			const double b = (std::isfinite(t.param) && t.param > 0.0) ? static_cast<double>(t.param) : 0.0;
			const double k = std::pow(b, 2.4);
			const double span = std::pow(1.0 + b, 2.4) - k;
			r = span > 0.0 ? (std::pow(a + b, 2.4) - k) / span : a;
			break;
		}
		case TransferKind::Srgb:
			r = a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4);
			break;
		case TransferKind::Identity:
			break;
		}
		return v < 0.0 ? -r : r;
	}

	double FromLinear(const Transfer& t, double l)
	{
		const double a = std::fabs(l);
		double r = a;
		switch (t.kind)
		{
		case TransferKind::Power:
			r = std::pow(a, 1.0 / (std::max)(static_cast<double>(t.param), 1e-6));
			break;
		case TransferKind::Bt1886:
		{
			const double b = (std::isfinite(t.param) && t.param > 0.0) ? static_cast<double>(t.param) : 0.0;
			const double k = std::pow(b, 2.4);
			const double span = std::pow(1.0 + b, 2.4) - k;
			r = std::pow((std::max)(a * span + k, 0.0), 1.0 / 2.4) - b;
			break;
		}
		case TransferKind::Srgb:
			r = a <= 0.0031308 ? a * 12.92 : 1.055 * std::pow(a, 1.0 / 2.4) - 0.055;
			break;
		case TransferKind::Identity:
			break;
		}
		return l < 0.0 ? -r : r;
	}

	const char* TransferName(const Transfer& t)
	{
		switch (t.kind)
		{
		case TransferKind::Power: return "power";
		case TransferKind::Bt1886: return "BT.1886";
		case TransferKind::Srgb: return "sRGB";
		case TransferKind::Identity: return "signal";
		}
		return "?";
	}

	// S2-H2: output-transfer gate shared by DvHostStage (DV trims) and AppearanceStage (CAM16).
	// Accepts PQ, pure-power gamma (GAMMA18..GAMMA28), BT.1886 and sRGB (with BT.1886 black offset b
	// read from libplacebo's own linearize on the inferred display); all others (HLG, linear, log, unknown)
	// return supported = false.
	OutputTransfer DescribeOutputTransfer(const pl_color_space& targetColor)
	{
		OutputTransfer out;
		const enum pl_color_transfer trc = targetColor.transfer;
		if (trc == PL_COLOR_TRC_PQ)
		{
			out.supported = true;
			out.pq = true;
			return out;
		}
		if (trc == PL_COLOR_TRC_BT_1886 || trc == PL_COLOR_TRC_SRGB)
		{
			pl_color_space display = targetColor;
			pl_color_space_infer(&display);
			Transfer t;
			if (DescribeTransfer(display, true, t))
			{
				out.supported = true;
				out.kind = static_cast<int>(t.kind);
				out.param = static_cast<double>(t.param);
			}
			return out;
		}
		if (PowerGamma(trc) > 0.0)
			out.supported = true;
		return out;
	}

	// Audit 2026-10-16: the LUT carry's math (CPU mirror of LATE_LUT_*).
	bool LutCarryable(const pl_custom_lut* lut)
	{
		if (!lut || !lut->data)
			return false;
		for (int i = 0; i < 3; ++i)
			if (lut->size[i] < 2 || lut->size[i] > 256)
				return false;
		return ZeroMatrix(lut->shaper_in) && ZeroMatrix(lut->shaper_out);
	}

	size_t CountNonPositiveBoundarySlopes(const pl_custom_lut* lut)
	{
		if (!LutCarryable(lut))
			return 0;
		LutView view;
		view.size[0] = lut->size[0];
		view.size[1] = lut->size[1];
		view.size[2] = lut->size[2];
		view.data = lut->data;
		const int nr = view.size[0], ng = view.size[1], nb = view.size[2];
		size_t nonPositive = 0;
		float a[3], b[3];
		for (int ib = 0; ib < nb; ++ib)
			for (int ig = 0; ig < ng; ++ig)
			{
				LutAt(view, 0, ig, ib, a);
				LutAt(view, 1, ig, ib, b);
				if (!(b[0] - a[0] > 0.0f)) ++nonPositive;
				LutAt(view, nr - 1, ig, ib, a);
				LutAt(view, nr - 2, ig, ib, b);
				if (!(a[0] - b[0] > 0.0f)) ++nonPositive;
			}
		for (int ib = 0; ib < nb; ++ib)
			for (int ir = 0; ir < nr; ++ir)
			{
				LutAt(view, ir, 0, ib, a);
				LutAt(view, ir, 1, ib, b);
				if (!(b[1] - a[1] > 0.0f)) ++nonPositive;
				LutAt(view, ir, ng - 1, ib, a);
				LutAt(view, ir, ng - 2, ib, b);
				if (!(a[1] - b[1] > 0.0f)) ++nonPositive;
			}
		for (int ig = 0; ig < ng; ++ig)
			for (int ir = 0; ir < nr; ++ir)
			{
				LutAt(view, ir, ig, 0, a);
				LutAt(view, ir, ig, 1, b);
				if (!(b[2] - a[2] > 0.0f)) ++nonPositive;
				LutAt(view, ir, ig, nb - 1, a);
				LutAt(view, ir, ig, nb - 2, b);
				if (!(a[2] - b[2] > 0.0f)) ++nonPositive;
			}
		return nonPositive;
	}

	void LutSample(const LutView& lut, const float p[3], float out[3])
	{
		if (!lut.data || lut.size[0] < 2 || lut.size[1] < 2 || lut.size[2] < 2 || !AllFinite3(p))
		{
			out[0] = out[1] = out[2] = 0.0f;
			return;
		}
		LutSampleRaw(lut, p, out);
		for (int k = 0; k < 3; ++k)
			if (!std::isfinite(out[k]))
				out[k] = 0.0f;
	}

	void LutEdgeSlope(const LutView& lut, const float c[3], int axis, bool upper, float out[3])
	{
		out[0] = out[1] = out[2] = 0.0f;
		if (!lut.data || axis < 0 || axis > 2 || lut.size[axis] < 2 || !AllFinite3(c))
			return;
		const float n = static_cast<float>(lut.size[axis] - 1);
		float q[3] = { c[0], c[1], c[2] };
		q[axis] += upper ? -1.0f / n : 1.0f / n;
		float a[3], b[3];
		LutSampleRaw(lut, c, a);
		LutSampleRaw(lut, q, b);
		if (!AllFinite3(a) || !AllFinite3(b))
			return;
		for (int k = 0; k < 3; ++k)
			out[k] = (upper ? a[k] - b[k] : b[k] - a[k]) * n;
		// S4-H4: never extrapolate with a non-positive diagonal outer-cell slope (matches er_lut_extrapolate_delta).
		if (!(out[axis] > 0.0f))
			out[0] = out[1] = out[2] = 0.0f;
	}

	void LutExtrapolate(const LutView& lut, const float v[3], float out[3])
	{
		if (!lut.data || lut.size[0] < 2 || lut.size[1] < 2 || lut.size[2] < 2 || !AllFinite3(v))
		{
			out[0] = out[1] = out[2] = 0.0f;
			return;
		}
		float c[3], d[3], nmax[3];
		for (int k = 0; k < 3; ++k)
		{
			c[k] = (std::min)((std::max)(v[k], 0.0f), 1.0f);
			d[k] = v[k] - c[k];
			nmax[k] = static_cast<float>(lut.size[k] - 1);
		}
		LutSampleRaw(lut, c, out);
		if (!AllFinite3(out))
		{
			out[0] = out[1] = out[2] = 0.0f;
			return;
		}
		if (d[0] == 0.0f && d[1] == 0.0f && d[2] == 0.0f)
			return;

		float stepPts[3][3] = {
			{ out[0], out[1], out[2] },
			{ out[0], out[1], out[2] },
			{ out[0], out[1], out[2] }
		};
		float axTerms[3][3] = {};
		for (int axis = 0; axis < 3; ++axis)
		{
			if (d[axis] == 0.0f)
				continue;
			float q[3] = { c[0], c[1], c[2] };
			q[axis] += (d[axis] > 0.0f ? -1.0f : 1.0f) / nmax[axis];
			LutSampleRaw(lut, q, stepPts[axis]);
			if (!AllFinite3(stepPts[axis]))
				continue;
			float slope[3];
			for (int k = 0; k < 3; ++k)
				slope[k] = (d[axis] > 0.0f ? out[k] - stepPts[axis][k] : stepPts[axis][k] - out[k]) * nmax[axis];
			if (slope[axis] > 0.0f)
				for (int k = 0; k < 3; ++k)
					axTerms[axis][k] = d[axis] * slope[k];
		}
		float delta[3] = {
			axTerms[0][0] + axTerms[1][0] + axTerms[2][0],
			axTerms[0][1] + axTerms[1][1] + axTerms[2][1],
			axTerms[0][2] + axTerms[1][2] + axTerms[2][2]
		};

		const int posCount = (d[0] > 0.0f ? 1 : 0) + (d[1] > 0.0f ? 1 : 0) + (d[2] > 0.0f ? 1 : 0);
		const int negCount = (d[0] < 0.0f ? 1 : 0) + (d[1] < 0.0f ? 1 : 0) + (d[2] < 0.0f ? 1 : 0);
		if (posCount >= 2 || negCount >= 2)
		{
			const bool upper = posCount >= 2;
			const float w = CornerClampedGamutWeight(lut, upper);
			if (w > 0.0f)
			{
				float td[3];
				for (int k = 0; k < 3; ++k)
				{
					const float dHemi = upper ? (std::max)(d[k], 0.0f) : (std::min)(d[k], 0.0f);
					td[k] = std::fabs(dHemi) * nmax[k];
				}
				int a0 = 0, a1 = 1, a2 = 2;
				if (td[a1] > td[a0]) std::swap(a0, a1);
				if (td[a2] > td[a1]) std::swap(a1, a2);
				if (td[a1] > td[a0]) std::swap(a0, a1);

				const float stepSign = upper ? -1.0f : 1.0f;
				float e0[3] = {}, e1[3] = {}, e2[3] = {};
				if (td[a0] > 0.0f) e0[a0] = stepSign / nmax[a0];
				if (td[a1] > 0.0f) e1[a1] = stepSign / nmax[a1];
				if (td[a2] > 0.0f) e2[a2] = stepSign / nmax[a2];

				const float* const P0 = out;
				const float* const P1 = td[a0] > 0.0f ? stepPts[a0] : P0;
				float p2Buf[3] = { P1[0], P1[1], P1[2] };
				if (td[a1] > 0.0f)
				{
					const float q2[3] = { c[0] + e0[0] + e1[0], c[1] + e0[1] + e1[1], c[2] + e0[2] + e1[2] };
					LutSampleRaw(lut, q2, p2Buf);
				}
				float p3Buf[3] = { p2Buf[0], p2Buf[1], p2Buf[2] };
				if (td[a2] > 0.0f)
				{
					const float q3[3] = {
						c[0] + e0[0] + e1[0] + e2[0],
						c[1] + e0[1] + e1[1] + e2[1],
						c[2] + e0[2] + e1[2] + e2[2]
					};
					LutSampleRaw(lut, q3, p3Buf);
				}
				if (AllFinite3(P1) && AllFinite3(p2Buf) && AllFinite3(p3Buf))
				{
					float st0[3], st1[3], st2[3];
					for (int k = 0; k < 3; ++k)
					{
						st0[k] = upper ? (P0[k] - P1[k]) : (P1[k] - P0[k]);
						st1[k] = upper ? (P1[k] - p2Buf[k]) : (p2Buf[k] - P1[k]);
						st2[k] = upper ? (p2Buf[k] - p3Buf[k]) : (p3Buf[k] - p2Buf[k]);
					}
					if (!(st0[a0] > 0.0f)) st0[0] = st0[1] = st0[2] = 0.0f;
					if (!(st1[a1] > 0.0f)) st1[0] = st1[1] = st1[2] = 0.0f;
					if (!(st2[a2] > 0.0f)) st2[0] = st2[1] = st2[2] = 0.0f;
					const float signHemi = upper ? 1.0f : -1.0f;
					for (int k = 0; k < 3; ++k)
					{
						const float fr = signHemi * (td[a0] * st0[k] + td[a1] * st1[k] + td[a2] * st2[k]);
						float ax = 0.0f;
						for (int a = 0; a < 3; ++a)
							if (upper ? d[a] > 0.0f : d[a] < 0.0f)
								ax += axTerms[a][k];
						delta[k] += w * (fr - ax);
					}
				}
			}
		}

		// W23-NX-S3-M1: prevent negative off-diagonal gamut terms from pulling any active OOB axis backwards across 0..1.
		for (int k = 0; k < 3; ++k)
		{
			if (d[k] > 0.0f)
				delta[k] = (std::max)(delta[k], 0.0f);
			else if (d[k] < 0.0f)
				delta[k] = (std::min)(delta[k], 0.0f);
		}
		for (int k = 0; k < 3; ++k)
		{
			out[k] += delta[k];
			if (!std::isfinite(out[k]))
				out[k] = 0.0f;
		}
	}

	const char* LutSlopeGlsl()
	{
		return LUT_SLOPE_GLSL;
	}

	Decision Decide(bool enabled, const pl_color_space& source, const pl_color_space& output,
		bool calibrationLut)
	{
		Decision d = Decide(enabled, Settings{}, source, output, nullptr, PL_LUT_UNKNOWN);
		// No LUT data in this form: the LUT carry cannot be built (old
		// behaviour; the HDR reasons come first, as they always did).
		if (calibrationLut && d.reason != Reason::Off && d.reason != Reason::HdrSource &&
			d.reason != Reason::HdrOutput && d.reason != Reason::HdrMapped)
			d = Decision{ Reason::CalibrationLut };
		return d;
	}

	Decision Decide(bool enabled, const Settings& settings, const pl_color_space& sourceIn,
		const pl_color_space& outputIn, const pl_custom_lut* lut, enum pl_lut_type lutType)
	{
		Decision d;
		if (!enabled) return d;
		const bool sourceHdr = pl_color_transfer_is_hdr(sourceIn.transfer);
		const bool outputHdr = pl_color_transfer_is_hdr(outputIn.transfer);
		// 4: HDR passthrough (equal spaces) and F53 HDR/DV-to-SDR remainder carry+restore.
		if (sourceHdr)
		{
			if (!outputHdr)
			{
				if (!settings.hdrToSdr || settings.hdrRemainderSpace == HdrRemainderSpace::None)
				{
					d.reason = Reason::HdrSource;
					return d;
				}
				if (lut)
				{
					if (!settings.calibrationLut) { d.reason = Reason::CalibrationLut; return d; }
					if (lutType != PL_LUT_NORMALIZED || !LutCarryable(lut)) { d.reason = Reason::LutUnsupported; return d; }
				}
				d.hdrToSdr = true;
				d.hdrRemainderSpace = settings.hdrRemainderSpace;
				d.sourcePrimaries = sourceIn.primaries;
				d.sourceTransfer = sourceIn.transfer;
				if (settings.hdrRemainderSpace == HdrRemainderSpace::RgbFullRange && !settings.hdrSourceIsFloat)
				{
					// F53 Case 2: integer full-range RGB cannot hold < 0 or > 1; report float-only status and skip carry.
					d.hdrRgbFloatOnly = true;
					d.hdrRemainderPreserved = false;
					d.reason = Reason::HdrSource;
					return d;
				}
				d.reason = Reason::Active;
				d.hdrRgbFloatOnly = (settings.hdrRemainderSpace == HdrRemainderSpace::RgbFullRange);
				d.hdrRemainderPreserved = true;
				d.source = d.output = Transfer{ TransferKind::Identity, 0.0f };
				d.lut = lut;
				return d;
			}
			if (!settings.hdrPassthrough) { d.reason = Reason::HdrSource; return d; }
			if (!pl_color_space_equal(&sourceIn, &outputIn) || settings.hdrDynamicToneMapping)
			{
				d.reason = Reason::HdrMapped;
				return d;
			}
		}
		else if (outputHdr) { d.reason = Reason::HdrOutput; return d; }
		// 3: the calibration LUT.
		if (lut)
		{
			if (!settings.calibrationLut) { d.reason = Reason::CalibrationLut; return d; }
			if (lutType != PL_LUT_NORMALIZED || !LutCarryable(lut)) { d.reason = Reason::LutUnsupported; return d; }
		}
		if (sourceHdr)
		{
			d.reason = Reason::Active;
			d.hdrPassthrough = true;
			d.source = d.output = Transfer{ TransferKind::Identity, 0.0f };
			d.sourcePrimaries = sourceIn.primaries;
			d.lut = lut;
			return d;
		}
		// The colour spaces as libplacebo's renderer infers them (black levels
		// for BT.1886's b).
		pl_color_space source = sourceIn, output = outputIn;
		pl_color_space_infer_map(&source, &output);
		const bool piecewise = settings.piecewiseTransfers;
		if (!DescribeTransfer(source, piecewise, d.source)) { d.reason = Reason::SourceTransfer; return d; }
		if (!DescribeTransfer(output, piecewise, d.output)) { d.reason = Reason::OutputTransfer; return d; }
		// 2: the primaries.
		const bool samePrimaries = sourceIn.primaries == outputIn.primaries;
		bool contained = ContainsBt709(outputIn.primaries) &&
			(sourceIn.primaries == PL_COLOR_PRIM_BT_709 || samePrimaries);
		bool wide = false;
		if (!contained)
		{
			if (!settings.wideSourcePrimaries)
			{
				d.reason = ContainsBt709(outputIn.primaries) ? Reason::SourcePrimaries : Reason::OutputPrimaries;
				return d;
			}
			if (sourceIn.primaries == PL_COLOR_PRIM_UNKNOWN || outputIn.primaries == PL_COLOR_PRIM_UNKNOWN)
			{
				d.reason = sourceIn.primaries == PL_COLOR_PRIM_UNKNOWN ? Reason::SourcePrimaries : Reason::OutputPrimaries;
				return d;
			}
			contained = samePrimaries || pl_primaries_superset(pl_raw_primaries_get(outputIn.primaries),
				pl_raw_primaries_get(sourceIn.primaries));
			wide = !contained;
		}
		d.reason = Reason::Active;
		d.sourceGamma = d.source.kind == TransferKind::Power ? d.source.param : 0.0f;
		d.outputGamma = d.output.kind == TransferKind::Power ? d.output.param : 0.0f;
		d.convertGamma = d.source.kind != d.output.kind || d.source.param != d.output.param;
		d.sourcePrimaries = sourceIn.primaries;
		d.lut = lut;
		if (!samePrimaries)
		{
			const pl_matrix3x3 m = pl_get_color_mapping_matrix(pl_raw_primaries_get(sourceIn.primaries),
				pl_raw_primaries_get(outputIn.primaries), PL_INTENT_RELATIVE_COLORIMETRIC);
			for (int row = 0; row < 3; ++row)
				for (int column = 0; column < 3; ++column)
					d.matrix[column * 3 + row] = m.m[row][column];
			if (wide && !lut)
				d.libplaceboMapsPrimaries = true;   // the late restore applies the matrix
			else
			{
				d.convertPrimaries = true;
				d.gamutClip = wide;
			}
		}
		return d;
	}

	Decision ForTemporal(const Decision& decision, bool frameMixing)
	{
		if (decision.Active() && frameMixing && decision.LateRestore())
			return Decision{ Reason::TemporalMix };
		return decision;
	}

	double RestoreHdrRemainderSample(double v, HdrRemainderSpace space, bool isFloatInput)
	{
		if (!std::isfinite(v))
			return 0.0;
		const double clamped = (v < 0.0) ? 0.0 : ((v > 1.0) ? 1.0 : v);
		switch (space)
		{
		case HdrRemainderSpace::RgbFullRange:
			// F53 Case 2: integer full-range RGB cannot hold < 0 or > 1; float input carries exact remainder.
			return isFloatInput ? (clamped + (v - clamped)) : clamped;
		case HdrRemainderSpace::DvPostReshape:
		{
			// F53 Case 3: PQ has no negative light (unsigned >= 0); Dolby Vision PQ is clamped to 1.0 by upstream libplacebo (colorspace.c:489), while HDR10 preserves WTW > 1.0.
			const double nonNeg = (v < 0.0) ? 0.0 : v;
			const double c = (nonNeg > 1.0) ? 1.0 : nonNeg;
			return c + (nonNeg - c);
		}
		case HdrRemainderSpace::YCbCrLimited:
			// F53 Case 1: limited-range YCbCr preserves both BTB (< 0) and WTW (> 1) remainder without white kink.
			return clamped + (v - clamped);
		case HdrRemainderSpace::None:
		default:
			return clamped;
		}
	}

	std::string Describe(const Decision& d)
	{
		if (!d.Active())
		{
			if (d.hdrToSdr && d.hdrRgbFloatOnly && d.hdrRgbStatusNote != nullptr)
				return std::string(ToString(d.reason)) + " (" + d.hdrRgbStatusNote + ")";
			return ToString(d.reason);
		}
		if (d.hdrToSdr)
		{
			const char* spaceText =
				d.hdrRemainderSpace == HdrRemainderSpace::YCbCrLimited ? "HDR->SDR YCbCr limited" :
				d.hdrRemainderSpace == HdrRemainderSpace::RgbFullRange ? "HDR->SDR RGB full-range (float input only)" :
				d.hdrRemainderSpace == HdrRemainderSpace::DvPostReshape ? d.dvPostReshapeHookPoint : "HDR->SDR";
			char hdrBuf[320];
			std::snprintf(hdrBuf, sizeof(hdrBuf),
				"active, %s, primaries %s%s",
				spaceText,
				pl_color_primaries_name(d.sourcePrimaries),
				d.lut ? ", carried around the calibration LUT" : "");
			return hdrBuf;
		}
		char buffer[320];
		std::snprintf(buffer, sizeof(buffer),
			"active, transfer %s %.3g -> %s %.3g%s, primaries %s%s%s%s",
			TransferName(d.source), d.source.param, TransferName(d.output), d.output.param,
			d.convertGamma ? "" : " (none)",
			pl_color_primaries_name(d.sourcePrimaries),
			d.convertPrimaries ? " (converted by VP)" : d.libplaceboMapsPrimaries ? " (libplacebo gamut mapping, linear remainder)" : " (none)",
			d.gamutClip ? ", gamut clip (calibration LUT)" : d.hdrPassthrough ? ", HDR passthrough" : "",
			d.lut ? ", carried around the calibration LUT" : "");
		return buffer;
	}

	Hooks::Hooks()
	{
		carry.stages = PL_HOOK_RGB;
		carry.input = PL_HOOK_SIG_TEX;
		carry.priv = this;
		carry.hook = &Hooks::RunCarry;
		carry.signature = 0x5650585253504C54ull;   // "VPXRSPLT"
		restore.stages = PL_HOOK_SCALED;
		restore.input = PL_HOOK_SIG_COLOR;
		restore.priv = this;
		restore.hook = &Hooks::RunRestore;
		restore.signature = 0x5650585252535452ull;   // "VPXRRSTR"
		restoreTexture = restore;
		restoreTexture.input = PL_HOOK_SIG_TEX;
		restoreTexture.hook = &Hooks::RunRestoreTexture;
		restoreTexture.signature = 0x5650585252535454ull;   // "VPXRRSTT"
		// Audit 2026-10-16: the late restore.
		late.stages = PL_HOOK_PRE_OUTPUT;
		late.priv = this;
		late.input = PL_HOOK_SIG_TEX;
		late.hook = &Hooks::RunLate;
		late.signature = 0x565058524C415445ull;   // "VPXRLATE"
	}

	void Hooks::SetFrame(const Decision& decisionIn, const pl_color_space& outputIn)
	{
		decision = decisionIn;
		output = outputIn;
		gammaRatio = decision.outputGamma > 0.0f ? decision.sourceGamma / decision.outputGamma : 1.0f;
		scaledValid = false;   // audit 2026-10-16: set again by this frame's SCALED restore
		scaledPremultiplied = false;
	}

	bool Hooks::EnsureFloat(pl_gpu gpu, pl_gpu& owner, pl_tex& tex, int w, int h, bool storable)
	{
		if (tex && owner == gpu && tex->params.w == w && tex->params.h == h && (!storable || tex->params.storable))
			return true;
		if (owner && owner == gpu)
			pl_tex_destroy(owner, &tex);
		else
			tex = nullptr;
		owner = nullptr;
		const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR));
		if (!fmt)
			return false;
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.renderable = true;
		tp.storable = storable && (fmt->caps & PL_FMT_CAP_STORABLE) != 0;
		if (storable && !tp.storable)
			return false;
		tex = pl_tex_create(gpu, &tp);
		if (!tex)
			return false;
		owner = gpu;
		return true;
	}

	// The split into VP's own float textures (the clipped picture, handed on;
	// the remainder, kept). Efficiency audit 2026-10-24 #7: one pass with two
	// outputs when the GPU can store into the remainder; otherwise (or after
	// a one-pass failure, latched with its reason) the two original passes.
	pl_hook_res Hooks::RunCarry(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("extended_range");
		Hooks* self = static_cast<Hooks*>(priv);
		if (!params->tex)
			return Failure();
		const int w = params->tex->params.w, h = params->tex->params.h;
		if (self->gpu && self->gpu != params->gpu)
			self->ForgetGpuHandles();
		pl_gpu ownerA = self->gpu, ownerB = self->gpu;
		bool onePass = self->onePassAllowed && self->carryOnePassReason == CarryPassReason::None;
		if (onePass && !params->gpu->glsl.compute)
		{
			self->carryOnePassReason = CarryPassReason::NoCompute;
			onePass = false;
		}
		if (!EnsureFloat(params->gpu, ownerA, self->clipped, w, h))
			return Failure();
		// GEM-W1B V1 colour-dv-hdr MUST-5: the clipped texture now exists on this GPU, so Release/the next frame own it
		// even when the remainder below fails (the owner stayed null: the next frame leaked it and made another).
		self->gpu = params->gpu;
		if (onePass && !EnsureFloat(params->gpu, ownerB, self->remainder, w, h, true))
		{
			// Not storable here: the two-pass form, a plain renderable texture.
			self->carryOnePassReason = CarryPassReason::NotStorable;
			onePass = false;
		}
		if (!onePass && !EnsureFloat(params->gpu, ownerB, self->remainder, w, h))
			return Failure();
		self->gpu = params->gpu;
		const float convertGamma = self->decision.convertGamma ? 1.0f : 0.0f;
		const float convertPrimaries = self->decision.convertPrimaries ? 1.0f : 0.0f;
		const float gamutClip = self->decision.gamutClip ? 1.0f : 0.0f;
		const float sourceKind = TransferKindValue(self->decision.source);
		const float outputKind = TransferKindValue(self->decision.output);
		const float linearRemainder = self->decision.libplaceboMapsPrimaries ? 1.0f : 0.0f;
		const float premul = params->repr.alpha == PL_ALPHA_PREMULTIPLIED ? 1.0f : 0.0f;
		const float noNegBtb = (self->decision.hdrToSdr &&
			self->decision.hdrRemainderSpace == HdrRemainderSpace::DvPostReshape) ? 1.0f : 0.0f;
		if (onePass)
		{
			if (self->RunCarryOnePass(params, convertGamma, convertPrimaries, sourceKind, outputKind, linearRemainder, premul))
			{
				++self->carryOnePassFrames;
				self->carryRect = params->rect;
				self->scaledPremultiplied = premul > 0.5f;
				pl_hook_res res{};
				res.output = PL_HOOK_SIG_TEX;
				res.tex = self->clipped;
				res.repr = params->repr;
				res.color = params->color;
				res.components = params->components;
				res.rect = params->rect;
				return res;
			}
			// Latched: the two passes from now on (same output; visible in
			// CarryPassesDescribe for the diagnostic readout).
			self->carryOnePassReason = CarryPassReason::OnePassFailed;
		}
		++self->carryTwoPassFrames;
		static const std::string kRemainderHeader = std::string("#define ER_REMAINDER 1\n") + TRANSFER_GLSL;
		float srcBt[3], outBt[3];
		Bt1886Constants(self->decision.source, srcBt);
		Bt1886Constants(self->decision.output, outBt);
		for (int pass = 0; pass < 2; ++pass)
		{
			pl_shader sh = pl_dispatch_begin(params->dispatch);
			pl_sample_src src{};
			src.tex = params->tex;
			src.components = 4;
			const pl_shader_var variables[13] = {
				{ pl_var_float("er_convert_gamma"), &convertGamma, true },
				{ pl_var_float("er_convert_primaries"), &convertPrimaries, true },
				{ pl_var_float("er_gamut_clip"), &gamutClip, true },
				{ pl_var_float("er_src_kind"), &sourceKind, true },
				{ pl_var_float("er_src_param"), &self->decision.source.param, true },
				{ pl_var_float("er_out_kind"), &outputKind, true },
				{ pl_var_float("er_out_param"), &self->decision.output.param, true },
				{ pl_var_float("er_linear_remainder"), &linearRemainder, true },
				{ pl_var_float("er_premul"), &premul, true },
				{ pl_var_mat3("er_matrix"), self->decision.matrix, true },
				{ pl_var_vec3("er_src_bt"), srcBt, true },
				{ pl_var_vec3("er_out_bt"), outBt, true },
				{ pl_var_float("er_no_neg_btb"), &noNegBtb, true } };
			pl_custom_shader custom{};
			custom.description = pass == 0 ? "VP extended range: remainder" : "VP extended range: clipped picture";
			custom.header = pass == 0 ? kRemainderHeader.c_str() : TRANSFER_GLSL;
			custom.input = PL_SHADER_SIG_COLOR;
			custom.output = PL_SHADER_SIG_COLOR;
			custom.variables = variables;
			custom.num_variables = 13;
			custom.body = CARRY_BODY;
			if (!pl_shader_sample_direct(sh, &src) || !pl_shader_custom(sh, &custom))
			{
				pl_dispatch_abort(params->dispatch, &sh);
				return Failure();
			}
			pl_dispatch_params dp{};
			dp.shader = &sh;
			dp.target = pass == 0 ? self->remainder : self->clipped;
			if (!pl_dispatch_finish(params->dispatch, &dp))
				return Failure();
		}
		self->carryRect = params->rect;
		self->scaledPremultiplied = premul > 0.5f;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = self->clipped;
		res.repr = params->repr;
		res.color = params->color;
		res.components = params->components;
		res.rect = params->rect;
		return res;
	}

	bool Hooks::RunCarryOnePass(const pl_hook_params* params, const float& convertGamma,
		const float& convertPrimaries, const float& sourceKind, const float& outputKind,
		const float& linearRemainder, const float& premul)
	{
		pl_shader sh = pl_dispatch_begin(params->dispatch);
		pl_sample_src src{};
		src.tex = params->tex;
		src.components = 4;
		const float gamutClip = decision.gamutClip ? 1.0f : 0.0f;
		const float noNegBtb = (decision.hdrToSdr &&
			decision.hdrRemainderSpace == HdrRemainderSpace::DvPostReshape) ? 1.0f : 0.0f;
		float srcBt[3], outBt[3];
		Bt1886Constants(decision.source, srcBt);
		Bt1886Constants(decision.output, outBt);
		const pl_shader_var variables[13] = {
			{ pl_var_float("er_convert_gamma"), &convertGamma, true },
			{ pl_var_float("er_convert_primaries"), &convertPrimaries, true },
			{ pl_var_float("er_gamut_clip"), &gamutClip, true },
			{ pl_var_float("er_src_kind"), &sourceKind, true },
			{ pl_var_float("er_src_param"), &decision.source.param, true },
			{ pl_var_float("er_out_kind"), &outputKind, true },
			{ pl_var_float("er_out_param"), &decision.output.param, true },
			{ pl_var_float("er_linear_remainder"), &linearRemainder, true },
			{ pl_var_float("er_premul"), &premul, true },
			{ pl_var_mat3("er_matrix"), decision.matrix, true },
			{ pl_var_vec3("er_src_bt"), srcBt, true },
			{ pl_var_vec3("er_out_bt"), outBt, true },
			{ pl_var_float("er_no_neg_btb"), &noNegBtb, true } };
		pl_shader_desc out{};
		out.desc.name = "er_remainder_out";
		out.desc.type = PL_DESC_STORAGE_IMG;
		out.desc.access = PL_DESC_ACCESS_WRITEONLY;
		out.binding.object = remainder;
		pl_custom_shader custom{};
		custom.description = "VP extended range: clipped picture + remainder";
		custom.header = TRANSFER_GLSL;
		custom.input = PL_SHADER_SIG_COLOR;
		custom.output = PL_SHADER_SIG_COLOR;
		custom.variables = variables;
		custom.num_variables = 13;
		custom.descriptors = &out;
		custom.num_descriptors = 1;
		custom.body = CachedCarryOnePassBody().c_str();
		if (!pl_shader_sample_direct(sh, &src) || !pl_shader_custom(sh, &custom))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return false;
		}
		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = clipped;
		return pl_dispatch_finish(params->dispatch, &dp);
	}

	std::string CarryOnePassBody()
	{
		// The old body without ER_REMAINDER ends with "color.rgb = er_clipped;":
		// keep everything before the #ifdef (conversion + clamp), then the tail.
		std::string body = CARRY_BODY;
		body.erase(body.find("#ifdef ER_REMAINDER"));
		return body + CARRY_ONE_PASS_TAIL;
	}

	const char* CarryBody() { return CARRY_BODY; }

	const char* CarryPassReasonText(CarryPassReason reason)
	{
		switch (reason)
		{
		case CarryPassReason::None: return "one pass";
		case CarryPassReason::NoCompute: return "two passes (GPU has no storage images)";
		case CarryPassReason::NotStorable: return "two passes (rgba32f not storable)";
		case CarryPassReason::OnePassFailed: return "two passes (one-pass shader failed)";
		case CarryPassReason::Off: return "two passes (efficiency_fixes off)";
		}
		return "two passes";
	}

	std::string Hooks::CarryPassesDescribe() const
	{
		std::string s = "ER carry: ";
		s += CarryPassReasonText(CarryPasses());
		s += " (frames: one-pass " + std::to_string(carryOnePassFrames) + ", two-pass " +
			std::to_string(carryTwoPassFrames) + ")";
		return s;
	}

	// The restore on a shader: libplacebo's own delinearize when the stage
	// is linear, then the offset back and the primaries matrix.
	bool Hooks::AppendRestore(pl_shader sh, pl_color_space& color, const pl_rect2df& rect, bool premul) const
	{
		if (!remainder)
			return false;
		// After linear-light (or sigmoid) scaling libplacebo hands this stage
		// linear values: back to the output transfer it was told, with its
		// own exact inverse (including its SDR black handling).
		if (color.transfer == PL_COLOR_TRC_LINEAR)
		{
			color.transfer = (decision.hdrToSdr && decision.sourceTransfer != PL_COLOR_TRC_UNKNOWN)
				? decision.sourceTransfer : output.transfer;
			pl_shader_delinearize(sh, &color);
		}
		const float outRect[4] = { rect.x0, rect.y0, rect.x1 - rect.x0, rect.y1 - rect.y0 };
		const float carry[4] = { carryRect.x0, carryRect.y0, carryRect.x1 - carryRect.x0, carryRect.y1 - carryRect.y0 };
		const float premulFlag = (premul ? 1.0f : 0.0f) - (scaledPremultiplied ? 1.0f : 0.0f);
		const pl_shader_var variables[3] = {
			{ pl_var_vec4("er_out_rect"), outRect, true },
			{ pl_var_vec4("er_carry_rect"), carry, true },
			{ pl_var_float("er_premul"), &premulFlag, true } };
		pl_shader_desc remainderDesc{};
		remainderDesc.desc.name = "er_remainder";
		remainderDesc.desc.type = PL_DESC_SAMPLED_TEX;
		remainderDesc.binding.object = remainder;
		remainderDesc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		remainderDesc.binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
		pl_custom_shader custom{};
		custom.description = "VP extended range: restore";
		custom.header = RestoreHeaderForRects(carryRect, rect);
		custom.input = PL_SHADER_SIG_COLOR;
		custom.output = PL_SHADER_SIG_COLOR;
		custom.descriptors = &remainderDesc;
		custom.num_descriptors = 1;
		custom.variables = variables;
		custom.num_variables = 3;
		custom.body = RESTORE_BODY;
		return pl_shader_custom(sh, &custom);
	}

	// Inline, in the scaler's own pass (no intermediate texture): exact.
	pl_hook_res Hooks::RunRestore(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("extended_range");
		Hooks* self = static_cast<Hooks*>(priv);
		if (!self->gpu || self->gpu != params->gpu)
		{
			if (self->gpu && self->gpu != params->gpu)
				self->ForgetGpuHandles();
			return Failure();
		}
		pl_color_space color = params->color;
		if (!self->AppendRestore(params->sh, color, params->rect, params->repr.alpha == PL_ALPHA_PREMULTIPLIED))
			return Failure();
		++self->applied;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_COLOR;
		res.sh = params->sh;
		res.repr = params->repr;
		res.color = color;
		res.components = params->components > 0 ? params->components : 4;
		res.rect = params->rect;
		return res;
	}

	void Hooks::ForgetGpuHandles()
	{
		// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
		gpu = nullptr;
		clipped = remainder = restoreTex = lateTex = lutTex = nullptr;
		scaledValid = false;
		scaledPremultiplied = false;
		lutSignature = 0;
		lutData = nullptr;
		lutSize[0] = lutSize[1] = lutSize[2] = 0;
		lutClampedBoundarySlopes = 0;
		carryOnePassReason = CarryPassReason::None;
	}

	void Hooks::Release()
	{
		if (gpu)
			for (pl_tex* tex : { &clipped, &remainder, &restoreTex, &lateTex, &lutTex })
				pl_tex_destroy(gpu, tex);
		ForgetGpuHandles();
	}

	size_t Hooks::LutClampedBoundarySlopes() const
	{
		return lutClampedBoundarySlopes;
	}

	// After another hook's texture output at PRE_KERNEL / POST_KERNEL (the
	// SSIM downscaler, the Stage 8 blend) libplacebo rejects the inline
	// restore at SCALED once ("resizing non-resizable stage") and disables it
	// for the renderer's life: measured. There the restore renders its own
	// full-float texture. (Not used otherwise: a texture input makes
	// libplacebo store the scaled picture in an intermediate texture first;
	// with those hooks it is stored anyway. Precision of that texture (hunt 2,
	// 08 #9): rgba32f on the Beta build (output_fbo_float32 always set,
	// fbo_float32 default on: LibplaceboRenderParameters.cpp); half float,
	// up to about a quarter code, only on the Stable 7.360 build or with
	// fbo_float32 off by hand.)
	pl_hook_res Hooks::RunRestoreTexture(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("extended_range");
		Hooks* self = static_cast<Hooks*>(priv);
		if (!self->gpu || self->gpu != params->gpu)
		{
			if (self->gpu && self->gpu != params->gpu)
				self->ForgetGpuHandles();
			return Failure();
		}
		if (!params->tex)
			return Failure();
		// Only its own texture is resized: the carry's may be this frame's
		// current image (Release() would free both).
		const int w = params->tex->params.w, h = params->tex->params.h;
		pl_gpu owner = self->gpu;
		if (!EnsureFloat(params->gpu, owner, self->restoreTex, w, h))
			return Failure();
		self->gpu = params->gpu;
		pl_shader sh = pl_dispatch_begin(params->dispatch);
		pl_sample_src src{};
		src.tex = params->tex;
		src.components = 4;
		pl_color_space color = params->color;
		const bool premul = params->repr.alpha == PL_ALPHA_PREMULTIPLIED;
		if (!pl_shader_sample_direct(sh, &src) || !self->AppendRestore(sh, color, params->rect, premul))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return Failure();
		}
		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = self->restoreTex;
		if (!pl_dispatch_finish(params->dispatch, &dp))
			return Failure();
		++self->applied;
		// Audit 2026-10-16: the late LUT restore reads v back from here.
		self->scaledRect = params->rect;
		self->scaledValid = true;
		self->scaledPremultiplied = premul;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = self->restoreTex;
		res.repr = params->repr;
		res.color = color;
		res.components = params->components > 0 ? params->components : 4;
		res.rect = params->rect;
		return res;
	}

	bool PrepareCarryableLut3dUpload(pl_gpu gpu, const pl_custom_lut* lut, CarryableLut3dUpload& out)
	{
		out = CarryableLut3dUpload();
		if (!gpu || !LutCarryable(lut))
			return false;
		const int maxDim = (std::max)({ lut->size[0], lut->size[1], lut->size[2] });
		if (gpu->limits.max_tex_3d_dim < static_cast<uint32_t>(maxDim))
			return false;
		const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
		if (!fmt)
			return false;
		const size_t count = static_cast<size_t>(lut->size[0]) * lut->size[1] * lut->size[2];
		out.rgba.resize(count * 4);
		for (size_t i = 0; i < count; ++i)
		{
			out.rgba[i * 4 + 0] = lut->data[i * 3 + 0];
			out.rgba[i * 4 + 1] = lut->data[i * 3 + 1];
			out.rgba[i * 4 + 2] = lut->data[i * 3 + 2];
			out.rgba[i * 4 + 3] = 1.0f;
		}
		out.texParams = pl_tex_params{};
		out.texParams.w = lut->size[0];
		out.texParams.h = lut->size[1];
		out.texParams.d = lut->size[2];
		out.texParams.format = fmt;
		out.texParams.sampleable = true;
		out.texParams.initial_data = out.rgba.data();
		out.clampedBoundarySlopes = CountNonPositiveBoundarySlopes(lut);
		return true;
	}

	// Audit 2026-10-16: the target LUT as VP's own rgba32f 3D texture
	// (texelFetch only), re-uploaded when the LUT changes.
	bool Hooks::EnsureLut(pl_gpu gpu)
	{
		const pl_custom_lut* lut = decision.lut;
		if (!LutCarryable(lut))
			return false;
		if (lutTex && lutSignature == lut->signature && lutData == lut->data &&
			lutSize[0] == lut->size[0] && lutSize[1] == lut->size[1] && lutSize[2] == lut->size[2])
			return true;
		if (lutTex)
			pl_tex_destroy(gpu, &lutTex);
		lutSignature = 0;
		lutData = nullptr;
		lutSize[0] = lutSize[1] = lutSize[2] = 0;
		lutClampedBoundarySlopes = 0;
		CarryableLut3dUpload upload;
		if (!PrepareCarryableLut3dUpload(gpu, lut, upload))
			return false;
		lutTex = pl_tex_create(gpu, &upload.texParams);
		if (!lutTex)
			return false;
		lutSignature = lut->signature;
		lutData = lut->data;
		for (int i = 0; i < 3; ++i)
			lutSize[i] = lut->size[i];
		lutClampedBoundarySlopes = upload.clampedBoundarySlopes;
		return true;
	}

	// Audit 2026-10-16: the late restore, the first hook at PRE_OUTPUT, into
	// VP's own float texture. LUT mode: v from the SCALED restore's texture,
	// the LUT's edge slope; gamut mode: the linear remainder through the
	// matrix after libplacebo's gamut mapping.
	// The late restore's shader, appended to VP's pass over the stage's texture.
	bool Hooks::AppendLate(pl_shader sh, const pl_rect2df& rect, bool outputPremul) const
	{
		const bool lutMode = decision.lut != nullptr;
		const float outRect[4] = { rect.x0, rect.y0, rect.x1 - rect.x0, rect.y1 - rect.y0 };
		const pl_rect2df& sr = scaledRect;
		const float scaled[4] = { sr.x0, sr.y0, sr.x1 - sr.x0, sr.y1 - sr.y0 };
		const float carry[4] = { carryRect.x0, carryRect.y0, carryRect.x1 - carryRect.x0, carryRect.y1 - carryRect.y0 };
		const float lutMax[3] = { static_cast<float>(lutSize[0] - 1), static_cast<float>(lutSize[1] - 1),
			static_cast<float>(lutSize[2] - 1) };
		const float scaledPremulFlag = scaledPremultiplied ? 1.0f : 0.0f;
		const float outPremulFlag = outputPremul ? 1.0f : 0.0f;
		const float outputKind = TransferKindValue(decision.output);
		float outBt[3];
		Bt1886Constants(decision.output, outBt);
		const char* header = nullptr;
		pl_shader_var variables[8];
		pl_shader_desc descriptors[2]{};
		int numVariables = 0, numDescriptors = 0;
		variables[numVariables++] = { pl_var_vec4("er_out_rect"), outRect, true };
		variables[numVariables++] = { pl_var_float("er_out_premul"), &outPremulFlag, true };
		if (lutMode)
		{
			static const std::string kLutLateHeader = std::string(LUT_SLOPE_GLSL) + SCALED_AT_GLSL;
			header = kLutLateHeader.c_str();
			variables[numVariables++] = { pl_var_vec4("er_scaled_rect"), scaled, true };
			variables[numVariables++] = { pl_var_vec3("er_lut_max"), lutMax, true };
			variables[numVariables++] = { pl_var_float("er_scaled_premul"), &scaledPremulFlag, true };
			pl_shader_desc& s = descriptors[numDescriptors++];
			s.desc.name = "er_scaled";
			s.desc.type = PL_DESC_SAMPLED_TEX;
			s.binding.object = restoreTex;
			s.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			s.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_shader_desc& table = descriptors[numDescriptors++];
			table.desc.name = "er_lut";
			table.desc.type = PL_DESC_SAMPLED_TEX;
			table.binding.object = lutTex;
			table.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			table.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		}
		else
		{
			header = LateGamutHeaderForRects(carryRect, rect);
			variables[numVariables++] = { pl_var_vec4("er_carry_rect"), carry, true };
			variables[numVariables++] = { pl_var_float("er_out_kind"), &outputKind, true };
			variables[numVariables++] = { pl_var_float("er_out_param"), &decision.output.param, true };
			variables[numVariables++] = { pl_var_mat3("er_matrix"), decision.matrix, true };
			variables[numVariables++] = { pl_var_vec3("er_out_bt"), outBt, true };
			variables[numVariables++] = { pl_var_float("er_scaled_premul"), &scaledPremulFlag, true };
			pl_shader_desc& rem = descriptors[numDescriptors++];
			rem.desc.name = "er_remainder";
			rem.desc.type = PL_DESC_SAMPLED_TEX;
			rem.binding.object = remainder;
			rem.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			rem.binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
		}
		pl_custom_shader custom{};
		custom.description = lutMode ? "VP extended range: late restore (LUT)" : "VP extended range: late restore (gamut)";
		custom.header = header;
		custom.input = PL_SHADER_SIG_COLOR;
		custom.output = PL_SHADER_SIG_COLOR;
		custom.descriptors = descriptors;
		custom.num_descriptors = numDescriptors;
		custom.variables = variables;
		custom.num_variables = numVariables;
		custom.body = lutMode ? LATE_LUT_BODY : LATE_GAMUT_BODY;
		return pl_shader_custom(sh, &custom);
	}

	// 0: nothing to add this frame, 1: ready, -1: failure.
	int Hooks::LateReady(pl_gpu gpu)
	{
		if (!this->gpu || this->gpu != gpu)
		{
			if (this->gpu && this->gpu != gpu)
				ForgetGpuHandles();
			return -1;
		}
		const bool lutMode = decision.lut != nullptr;
		const bool gamutMode = decision.libplaceboMapsPrimaries || (decision.hdrToSdr && !lutMode);
		// Nothing to add (no SCALED picture this frame): leave the stage
		// untouched rather than fail (a failure disables the hook for good).
		if (lutMode == gamutMode || (lutMode && (!scaledValid || !restoreTex)))
			return 0;
		if (lutMode && !EnsureLut(gpu))
			return -1;
		if (gamutMode && !remainder)
			return -1;
		return 1;
	}

	// The texture form: VP's own pass into its float texture. Audit
	// 2026-10-16 (GPU run): an inline form in libplacebo's PRE_OUTPUT shader
	// is rejected ("User hook tried resizing non-resizable stage!", then
	// disabled), as at SCALED; so the picture goes through libplacebo's
	// intermediate texture first: rgba32f on the Beta build (hunt 2, 08 #9;
	// half float - about 1/4 code - only on Stable 7.360 or fbo_float32 off).
	pl_hook_res Hooks::RunLate(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("extended_range");
		Hooks* self = static_cast<Hooks*>(priv);
		if (!params->tex)
			return Failure();
		const int ready = self->LateReady(params->gpu);
		if (ready == 0)
			return pl_hook_res{};
		if (ready < 0)
			return Failure();
		const int w = params->tex->params.w, h = params->tex->params.h;
		pl_gpu owner = self->gpu;
		if (!EnsureFloat(params->gpu, owner, self->lateTex, w, h))
			return Failure();
		pl_shader sh = pl_dispatch_begin(params->dispatch);
		pl_sample_src src{};
		src.tex = params->tex;
		src.components = 4;
		if (!pl_shader_sample_direct(sh, &src) || !self->AppendLate(sh, params->rect, params->repr.alpha == PL_ALPHA_PREMULTIPLIED))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return Failure();
		}
		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = self->lateTex;
		if (!pl_dispatch_finish(params->dispatch, &dp))
			return Failure();
		++self->applied;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = self->lateTex;
		res.repr = params->repr;
		res.color = params->color;
		res.components = params->components > 0 ? params->components : 4;
		res.rect = params->rect;
		return res;
	}

	void Prepare(const Decision& decision, Hooks& hooks, pl_color_space& sourceColor,
		const pl_color_space& output, std::vector<const pl_hook*>& list, bool singlePlaneRgb)
	{
		if (!decision.Active())
			return;
		hooks.SetFrame(decision, output);
		// F53: for HDR/DV-to-SDR, keep libplacebo's sourceColor intact so tone mapping & DV reshaping
		// still execute normally while Carry runs at PL_HOOK_RGB (post-reshape) and Restore runs at
		// PL_HOOK_PRE_OUTPUT (post-tone-mapping; plus SCALED capture when a calibration LUT is attached).
		if (!decision.hdrToSdr)
		{
			sourceColor = output;
			// Audit 2026-10-16: a wide source gamut keeps libplacebo's gamut
			// mapping (the carry re-encoded the transfer only).
			if (decision.libplaceboMapsPrimaries)
				sourceColor.primaries = decision.sourcePrimaries;
		}
		// The restore renders its own texture: after the carry's texture output
		// libplacebo rejects an inline hook at SCALED (measured; 10a found the
		// same after any texture-output hook at PRE/POST_KERNEL).
		(void)singlePlaneRgb;
		const bool textureRestore = true;
		if (decision.ScaledRestore())
			list.insert(list.begin(), hooks.Restore(textureRestore));
		if (decision.LateRestore())
			list.insert(list.begin(), hooks.LateRestore());
		list.push_back(hooks.Carry());
	}
}
