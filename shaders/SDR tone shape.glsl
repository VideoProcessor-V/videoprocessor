/*
 * SDR tone shape and headroom for VideoProcessor's VP Renderer (libplacebo)
 *
 * Delta 13 (docs/VP-delta-11-shadow-boost.md). Installed by the renderer for
 * SDR sources when an input profile sets sdr_tone_shape: knee or
 * sdr_white_headroom above 0 - not as a standard shader. Hooked at PREOUTPUT
 * (libplacebo's PL_HOOK_PRE_OUTPUT), before the LED compensation: after
 * scaling, the Stage 10 restore and the target LUT, before the encode.
 * Values are the target's signal (0-1, above-white above 1) in the output
 * gamma. The reference is SdrToneShape::Map
 * (src/VP-V/modules/colour/sdr_tone_shape/SdrToneShape.h); the two must stay identical.
 *
 *   headroom   reference white at (1 - headroom) of peak (linear scale)
 *   knee_start where the roll-off starts (fraction of peak, linear)
 *   strength   0 = straight line (headroom only), 1 = the full knee
 *   eotf       the output gamma (linearises the signal)
 *   recovery   detail the knee compressed, added back (0 = off)
 *
 * Copyright (C) 2026 Victor McPherson
 * SPDX-License-Identifier: GPL-3.0-only
 */

//!PARAM headroom
//!DESC Reference white below peak (fraction)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 0.5
0.0

//!PARAM knee_start
//!DESC Roll-off start (fraction of peak, linear)
//!TYPE DYNAMIC float
//!MINIMUM 0.5
//!MAXIMUM 0.99
0.8

//!PARAM strength
//!DESC Knee strength (0 = straight)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM eotf
//!DESC Output gamma used to linearise
//!TYPE DYNAMIC float
//!MINIMUM 1.0
//!MAXIMUM 3.0
2.2

//!PARAM recovery
//!DESC Contrast recovery under the knee (0 = off)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
0.0

//!PARAM grain_gate
//!DESC P10g grain gate on contrast recovery (1 = clean, 0 = heavy grain)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
1.0

//!PARAM p10g_use_tex
//!DESC 1 = sample per-block P10G_TEX grain level (N_b in .x); 0 = scalar grain_gate only
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM p10g_scale
//!DESC 2^(10 - sourceBits) mapping sqrt(N_b) from source codes to 10-bit codes
//!TYPE DYNAMIC float
//!MINIMUM 0.01
//!MAXIMUM 16.0
1.0

//!PARAM p10g_scale_x
//!DESC Active source crop width divided by P10G_TEX block size (signed for flipped crops; 0 = legacy full texture span)
//!TYPE DYNAMIC float
//!MINIMUM -4096.0
//!MAXIMUM 4096.0
0.0

//!PARAM p10g_scale_y
//!DESC Active source crop height divided by P10G_TEX block size (signed for flipped crops; 0 = legacy full texture span)
//!TYPE DYNAMIC float
//!MINIMUM -4096.0
//!MAXIMUM 4096.0
0.0

//!PARAM p10g_off_x
//!DESC (renderImage.crop.x0 - P10g originPx.x) / blockPx
//!TYPE DYNAMIC float
//!MINIMUM -4096.0
//!MAXIMUM 4096.0
0.0

//!PARAM p10g_off_y
//!DESC (renderImage.crop.y0 - P10g originPx.y) / blockPx
//!TYPE DYNAMIC float
//!MINIMUM -4096.0
//!MAXIMUM 4096.0
0.0

//!PARAM luma_kr
//!DESC Output primaries red luminance weight (ITU-R BT.709 default 0.2126)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.2126

//!PARAM luma_kb
//!DESC Output primaries blue luminance weight (ITU-R BT.709 default 0.0722)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0722

//!TEXTURE P10G_TEX
//!SIZE 1 1
//!FORMAT rgba32f
//!FILTER NEAREST
//!BORDER CLAMP
00000000000000000000000000000000

//!HOOK PREOUTPUT
//!BIND HOOKED
//!BIND P10G_TEX
//!DESC VideoProcessor SDR tone shape

vec3 to_linear(vec3 v)
{
    vec3 a = abs(v);
    bvec3 pos = greaterThan(a, vec3(0.0));
    return sign(v) * mix(vec3(0.0), pow(mix(vec3(1.0), a, pos), vec3(eotf)), pos);
}

#ifndef luma_kr
#define luma_kr 0.2126
#endif
#ifndef luma_kb
#define luma_kb 0.0722
#endif

vec4 sdr_sanitize_rgba(vec4 v)
{
    uvec4 b = floatBitsToUint(v);
    bvec4 bad = equal(b & uvec4(0x7f800000u), uvec4(0x7f800000u));
    return vec4(
        bad.r ? 0.0 : v.r,
        bad.g ? 0.0 : v.g,
        bad.b ? 0.0 : v.b,
        bad.a ? 1.0 : v.a);
}

float sdr_p10g_tap(float v)
{
    return (floatBitsToUint(v) & 0x7f800000u) != 0x7f800000u ? max(v, 0.0) : 0.0;
}

vec3 sdr_pos_tap(vec3 raw, vec3 fallback_pos)
{
    uvec3 b = floatBitsToUint(raw);
    if (any(equal(b & uvec3(0x7f800000u), uvec3(0x7f800000u))))
        return fallback_pos;
    return max(to_linear(raw), vec3(0.0));
}

vec4 hook()
{
    vec4 color = sdr_sanitize_rgba(HOOKED_texOff(0));
    if (headroom == 0.0 && strength == 0.0)
        return color;
    // GEM-015 (Gemini PERF-5, as written): headroom only (no knee) is a scale in linear light, i.e. one
    // factor in the signal: (L (1 - h))^(1/eotf) = v (1 - h)^(1/eotf), sign kept. Within an ulp of the full form.
    if (strength <= 0.0) { color.rgb *= pow(1.0 - headroom, 1.0 / max(eotf, 1e-6)); return color; }
    vec3 L = to_linear(color.rgb);
    vec3 y = L * (1.0 - headroom);
    vec3 shaped = y;
    vec3 slope = vec3(1.0);
    if (strength > 0.0)
    {
        // Audit 2026-10-16 (above-white preserved): the knee as before up to
        // the placed white (1 - headroom), so 0..1 is unchanged; above it
        // the curve continues as its tangent at the white (C1, strictly
        // increasing, slope >= exp(-1)) instead of squeezing the source's
        // above-white toward peak. Mirrors SdrToneShape::Knee.
        float white = 1.0 - headroom;
        float k = max(1.0 - knee_start, 1e-6);
        vec3 yc = min(y, vec3(white));
        vec3 e = exp(-(max(yc, vec3(knee_start)) - vec3(knee_start)) / k);
        vec3 rolled = vec3(knee_start) + vec3(k) * (vec3(1.0) - e);
        vec3 above = step(vec3(knee_start), yc) * step(vec3(0.0), color.rgb);
        vec3 m = vec3(1.0 - strength) + strength * e;
        vec3 kneed = mix(yc, rolled, strength) + m * max(y - vec3(white), vec3(0.0));
        shaped = mix(y, kneed, above);
        slope = mix(vec3(1.0), m, above);
        if (recovery > 0.0 && grain_gate > 0.0 && any(greaterThan(above, vec3(0.0))))
        {
            // W4-6.7 (T2#4): stride-1 smooth 3x3 binomial Gaussian ([1,2,1]x[1,2,1]/16, reusing center L)
            // + luminance-proportional hue-preserving recovery gated by P10g grain_gate.
            // Evaluate recovery strictly on non-negative linear channels (with FXC-safe neighbor finiteness fallback)
            // so negative out-of-gamut/BTB channels never cancel Y_shaped near zero, and cap scalar gain at
            // peak_unshaped / peak_shaped so contrast recovery never invents artificial WTW above white.
            L = max(L, vec3(0.0));
            vec3 s1 = sdr_pos_tap(HOOKED_texOff(vec2(-1.0,  0.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2( 1.0,  0.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2( 0.0, -1.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2( 0.0,  1.0)).rgb, L);
            vec3 s2 = sdr_pos_tap(HOOKED_texOff(vec2(-1.0, -1.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2( 1.0, -1.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2(-1.0,  1.0)).rgb, L) +
                      sdr_pos_tap(HOOKED_texOff(vec2( 1.0,  1.0)).rgb, L);
            vec3 blur = (4.0 * L + 2.0 * s1 + s2) * (1.0 / 16.0);
            vec3 lumaW = vec3(luma_kr, max(1.0 - luma_kr - luma_kb, 0.0), luma_kb);
            vec3 shaped_pos = max(shaped, vec3(0.0));
            float Y = dot(L, lumaW);
            float Y_blur = dot(blur, lumaW);
            float Y_shaped = dot(shaped_pos, lumaW);
            float detail_Y = Y - Y_blur;
            float slope_Y = dot(slope, lumaW);
            float eff_grain_gate = grain_gate;
            if (p10g_use_tex > 0.5)
            {
                vec2 p10g_sz = vec2(textureSize(P10G_TEX, 0));
                bool has_geom = (abs(p10g_scale_x) > 0.0 && abs(p10g_scale_y) > 0.0);
                vec2 p10g_sc = has_geom ? vec2(p10g_scale_x, p10g_scale_y) : p10g_sz;
                vec2 p10g_of = has_geom ? vec2(p10g_off_x, p10g_off_y) : vec2(0.0);
                vec2 p10g_min = min(p10g_of, p10g_of + p10g_sc);
                vec2 p10g_end = max(p10g_of, p10g_of + p10g_sc);
                ivec2 p10g_max = max(ivec2(p10g_sz) - ivec2(1), ivec2(0));
                ivec2 p10g_lo = clamp(ivec2(floor(p10g_min + vec2(1e-6))), ivec2(0), p10g_max);
                ivec2 p10g_hi = clamp(ivec2(ceil(p10g_end - vec2(1e-6))) - ivec2(1), p10g_lo, p10g_max);
                vec2 p10g_u = clamp(HOOKED_pos * p10g_sc + p10g_of - vec2(0.5), vec2(p10g_lo), vec2(p10g_hi));
                vec2 p10g_f0 = floor(p10g_u);
                vec2 p10g_fr = clamp(p10g_u - p10g_f0, vec2(0.0), vec2(1.0));
                ivec2 i0 = clamp(ivec2(p10g_f0), p10g_lo, p10g_hi);
                ivec2 i1 = clamp(ivec2(p10g_f0) + ivec2(1), p10g_lo, p10g_hi);
                float n00 = sdr_p10g_tap(texelFetch(P10G_TEX, ivec2(i0.x, i0.y), 0).x);
                float n10 = sdr_p10g_tap(texelFetch(P10G_TEX, ivec2(i1.x, i0.y), 0).x);
                float n01 = sdr_p10g_tap(texelFetch(P10G_TEX, ivec2(i0.x, i1.y), 0).x);
                float n11 = sdr_p10g_tap(texelFetch(P10G_TEX, ivec2(i1.x, i1.y), 0).x);
                float nb = mix(mix(n00, n10, p10g_fr.x), mix(n01, n11, p10g_fr.x), p10g_fr.y);
                float sigma10 = sqrt(nb) * p10g_scale;
                eff_grain_gate *= 1.0 - smoothstep(0.5, 2.5, sigma10);
            }
            float gain = (Y_shaped > 1e-4) ? max(0.0, (Y_shaped + recovery * eff_grain_gate * (1.0 - slope_Y) * (1.0 - headroom) * detail_Y) / Y_shaped) : 1.0;
            float peak_shaped = max(max(shaped_pos.r, shaped_pos.g), shaped_pos.b);
            float peak_unshaped = max(max(max(y.r, y.g), y.b), peak_shaped);
            if (peak_shaped > 1e-6)
                gain = min(gain, peak_unshaped / peak_shaped);
            // Scale positive channels proportionally (preserving exact R:G:B chromaticity and keeping BTB untouched).
            shaped = mix(shaped, shaped * gain, vec3(greaterThanEqual(color.rgb, vec3(0.0))));
        }
    }
    {
        vec3 a = abs(shaped);
        bvec3 pos = greaterThan(a, vec3(0.0));
        color.rgb = sign(shaped) * mix(vec3(0.0), pow(mix(vec3(1.0), a, pos), vec3(1.0 / max(eotf, 1e-6))), pos);
    }
    return color;
}
