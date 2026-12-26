/*
 * Dolby Vision Level 2 trims for VideoProcessor's VP Renderer (libplacebo)
 *
 * DV extension item 3 (2026-10-17, renderer key dv_trims: default on (not certified; owner G3 2026-12-05: left on pending review)).
 * NOT Dolby display management and NOT certified: an independent
 * reimplementation of the L2 trim (slope/offset/power, chroma weight,
 * saturation gain) applied to libplacebo's tone-mapped output. Installed by
 * the renderer for the Dolby Vision tunnel only, not as a standard shader.
 * Hooked at PREOUTPUT (after tone mapping and the encode to the output's
 * signal). The reference is DolbyVisionTrims::ApplyPixel
 * (src/VP-V/modules/colour/display_mapping/DolbyVisionTrims.h); the two must stay
 * identical.
 *
 *   dv_slope, dv_offset, dv_power  the CDL on PQ(Y) / PQ(peak)
 *   dv_chroma_weight          saturation follows (Y'/Y)^chroma_weight
 *   dv_sat_gain               saturation gain
 *   dv_signal_pq              1: PQ output; 0: gamma output (gamma, peak_nits)
 *   dv_trc_kind, dv_trc_param the gamma output's transfer (GEM-008): 0 a pure power (dv_gamma),
 *                             1 BT.1886 (param = b, the black offset), 2 sRGB (piecewise)
 *   dv_peak_nits              the display peak the trims refer to
 *   dv_peak_pq                PQ of dv_peak_nits (GEM-012: computed once on the CPU)
 *   dv_near_black_nits        the luminance of DV_NEAR_BLACK_PQ (GEM-012: DvMath::NitsFromPq(64 / 4095) on the CPU)
 *   dv_kr, dv_kb              luminance coefficients (kg = 1 - kr - kb)
 *   dv_ext                    1: the CM v4.0 L8 extras below are active (feat/dv-l8);
 *                             0: the L2 arithmetic exactly (DvTrimSelection::ApplyPixel)
 *   dv_rotate                 1: the hue vector is not neutral
 *   dv_mid_contrast           L8 target_mid_contrast bend (0 = neutral)
 *   dv_clip_trim              L8 clip_trim highlight bend (0 = neutral)
 *   dv_sat_r .. dv_sat_m      L8 saturation vector: chroma gain at R/Y/G/C/B/M (1 = neutral)
 *   dv_hue_r .. dv_hue_m      L8 hue vector: rotation in degrees at R/Y/G/C/B/M (0 = neutral)
 *   dv_space                  1: the trims in ICtCp (BT.2100) for the Dolby-style DV tone
 *                             mapping (DvDolbyStyle::ApplyPixelIctcp, kept identical)
 *   dv_lms00 .. dv_lms22      output linear RGB -> LMS (the output primaries to BT.2100 LMS)
 *   dv_ilms00 .. dv_ilms22    its inverse (computed once on the CPU)
 * With L8 the reference is DvTrimSelection::ApplyPixel
 * (src/VP-V/modules/colour/display_mapping/DvTrimSelection.h).
 *
 * Copyright (C) 2026 Victor McPherson
 * SPDX-License-Identifier: GPL-3.0-only
 */

//!PARAM dv_slope
//!DESC Trim slope (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_offset
//!DESC Trim offset (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -1.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_power
//!DESC Trim power (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_chroma_weight
//!DESC Trim chroma weight (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -1.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_sat_gain
//!DESC Trim saturation gain (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_signal_pq
//!DESC 1 = PQ output signal, 0 = gamma
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
1.0

//!PARAM dv_gamma
//!DESC Output gamma (gamma signal)
//!TYPE DYNAMIC float
//!MINIMUM 1.0
//!MAXIMUM 3.0
2.2

//!PARAM dv_trc_kind
//!DESC Output transfer of a gamma signal: 0 power (dv_gamma), 1 BT.1886, 2 sRGB
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
0.0

//!PARAM dv_trc_param
//!DESC BT.1886 black offset b (0 = pure 2.4)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 100.0
0.0

//!PARAM dv_peak_nits
//!DESC Display peak (nits)
//!TYPE DYNAMIC float
//!MINIMUM 1.0
//!MAXIMUM 10000.0
1000.0

//!PARAM dv_peak_pq
//!DESC PQ of the display peak (set by the host)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.751827

//!PARAM dv_near_black_nits
//!DESC Luminance of the near-black PQ code 64 (set by the host)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.00535808

//!PARAM dv_kr
//!DESC Luminance coefficient R
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.2627

//!PARAM dv_kb
//!DESC Luminance coefficient B
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0593

//!PARAM dv_ext
//!DESC L8 extras active (feat/dv-l8)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_rotate
//!DESC L8 hue vector active
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_mid_contrast
//!DESC L8 mid contrast (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -0.5
//!MAXIMUM 0.5
0.0

//!PARAM dv_clip_trim
//!DESC L8 clip trim (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -0.5
//!MAXIMUM 0.5
0.0

//!PARAM dv_sat_r
//!DESC L8 saturation at red (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_sat_y
//!DESC L8 saturation at yellow (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_sat_g
//!DESC L8 saturation at green (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_sat_c
//!DESC L8 saturation at cyan (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_sat_b
//!DESC L8 saturation at blue (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_sat_m
//!DESC L8 saturation at magenta (1 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 2.0
1.0

//!PARAM dv_hue_r
//!DESC L8 hue rotation at red in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_hue_y
//!DESC L8 hue rotation at yellow in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_hue_g
//!DESC L8 hue rotation at green in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_hue_c
//!DESC L8 hue rotation at cyan in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_hue_b
//!DESC L8 hue rotation at blue in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_hue_m
//!DESC L8 hue rotation at magenta in degrees (0 = neutral)
//!TYPE DYNAMIC float
//!MINIMUM -45.0
//!MAXIMUM 45.0
0.0

//!PARAM dv_space
//!DESC 0: luminance trims; 1: ICtCp trims (dv_tone_mapping dolby_style)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_lms00
//!DESC Output RGB -> LMS (BT.2100) row 0 col 0
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.4120

//!PARAM dv_lms01
//!DESC Output RGB -> LMS (BT.2100) row 0 col 1
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.5239

//!PARAM dv_lms02
//!DESC Output RGB -> LMS (BT.2100) row 0 col 2
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.0640

//!PARAM dv_lms10
//!DESC Output RGB -> LMS (BT.2100) row 1 col 0
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.1667

//!PARAM dv_lms11
//!DESC Output RGB -> LMS (BT.2100) row 1 col 1
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.7204

//!PARAM dv_lms12
//!DESC Output RGB -> LMS (BT.2100) row 1 col 2
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.1128

//!PARAM dv_lms20
//!DESC Output RGB -> LMS (BT.2100) row 2 col 0
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.0241

//!PARAM dv_lms21
//!DESC Output RGB -> LMS (BT.2100) row 2 col 1
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.0755

//!PARAM dv_lms22
//!DESC Output RGB -> LMS (BT.2100) row 2 col 2
//!TYPE DYNAMIC float
//!MINIMUM -4.0
//!MAXIMUM 4.0
0.9004

//!PARAM dv_ilms00
//!DESC LMS -> output RGB row 0 col 0 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
3.437555

//!PARAM dv_ilms01
//!DESC LMS -> output RGB row 0 col 1 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
-2.50722

//!PARAM dv_ilms02
//!DESC LMS -> output RGB row 0 col 2 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
0.06975897

//!PARAM dv_ilms10
//!DESC LMS -> output RGB row 1 col 0 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
-0.7914317

//!PARAM dv_ilms11
//!DESC LMS -> output RGB row 1 col 1 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
1.983825

//!PARAM dv_ilms12
//!DESC LMS -> output RGB row 1 col 2 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
-0.1922744

//!PARAM dv_ilms20
//!DESC LMS -> output RGB row 2 col 0 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
-0.02564634

//!PARAM dv_ilms21
//!DESC LMS -> output RGB row 2 col 1 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
-0.09923901

//!PARAM dv_ilms22
//!DESC LMS -> output RGB row 2 col 2 (the inverse of dv_lms)
//!TYPE DYNAMIC float
//!MINIMUM -8.0
//!MAXIMUM 8.0
1.124873

//!PARAM dv_hue_ictcp
//!DESC R2-FIX-DVFID T2.2 (dv_trims_ictcp_hue): 1 = L8 hue sectors in ICtCp angles; 0 = the RGB hexagon (base)
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_tm_active
//!DESC T2.1 (dv_trims_tone_chroma): 1 = invert rational tone curve to recover I_source for chroma_weight; 0 = base I2/I1
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_tm_c1
//!DESC T2.1: ST 2094-10 rational tone curve coefficient c1
//!TYPE DYNAMIC float
//!MINIMUM -1000000.0
//!MAXIMUM 1000000.0
0.0

//!PARAM dv_tm_c2
//!DESC T2.1: ST 2094-10 rational tone curve coefficient c2
//!TYPE DYNAMIC float
//!MINIMUM -1000000.0
//!MAXIMUM 1000000.0
1.0

//!PARAM dv_tm_c3
//!DESC T2.1: ST 2094-10 rational tone curve coefficient c3
//!TYPE DYNAMIC float
//!MINIMUM -1000000.0
//!MAXIMUM 1000000.0
0.0

//!PARAM dv_tm_smin
//!DESC T2.1: tone curve source min PQ anchor
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_tm_smax
//!DESC T2.1: tone curve source max PQ anchor
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
1.0

//!PARAM dv_tm_tmin
//!DESC T2.1: tone curve target min PQ anchor
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.0

//!PARAM dv_tm_tmax
//!DESC T2.1: tone curve target max PQ anchor
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1.0
1.0

//!PARAM dv_tm_slope_min
//!DESC T2.1: tone curve slope at sMin
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1000000.0
1.0

//!PARAM dv_tm_slope_max
//!DESC T2.1: tone curve slope at sMax
//!TYPE DYNAMIC float
//!MINIMUM 0.0
//!MAXIMUM 1000000.0
1.0

//!HOOK PREOUTPUT
//!BIND HOOKED
//!DESC VideoProcessor Dolby Vision L2/L8 trims (non-certified)

#define PQ_M1 (2610.0 / 16384.0)
#define PQ_M2 (2523.0 / 4096.0 * 128.0)
#define PQ_C1 (3424.0 / 4096.0)
#define PQ_C2 (2413.0 / 4096.0 * 32.0)
#define PQ_C3 (2392.0 / 4096.0 * 32.0)

float dv_pow_pos(float base, float exp_v)
{
    return base > 0.0 ? pow(max(base, 1e-30), exp_v) : 0.0;
}

float pq_from_nits(float nits)
{
    float p = dv_pow_pos(max(nits, 0.0) / 10000.0, PQ_M1);
    return dv_pow_pos((PQ_C1 + PQ_C2 * p) / (1.0 + PQ_C3 * p), PQ_M2);
}

float nits_from_pq(float pq)
{
    float e = dv_pow_pos(max(pq, 0.0), 1.0 / PQ_M2);
    // GEM-W1B V1 colour-dv-hdr MUST-2: the denominator floored (DolbyVisionTrims::NitsFromPq mirrors this).
    float den = PQ_C2 - PQ_C3 * e;
    return 10000.0 * dv_pow_pos(max(e - PQ_C1, 0.0) / (den > 1e-4 ? den : 1e-4), 1.0 / PQ_M1);
}

// GEM-008 (Gemini colour-dv-hdr SHOULD-3): BT.1886 and sRGB outputs in relative linear light, odd below 0.
// A mirror of ExtendedRange's er_lin1 / er_enc1 (ExtendedRange.cpp TRANSFER_GLSL; the C++ reference
// DolbyVisionTrims::ToNits / FromNits calls ExtendedRange::ToLinear / FromLinear): kind 1 BT.1886 (p = b), 2 sRGB.
float dv_trc_lin(float v)
{
    float a = abs(v);
    float r = a;
    if (dv_trc_kind < 1.5) {
        float b = max(dv_trc_param, 0.0);
        float k = dv_pow_pos(b, 2.4);
        float denom = max(dv_pow_pos(1.0 + b, 2.4) - k, 1e-6);
        r = (dv_pow_pos(a + b, 2.4) - k) / denom;
    } else {
        r = a <= 0.04045 ? a * (1.0 / 12.92) : dv_pow_pos((a + 0.055) * (1.0 / 1.055), 2.4);
    }
    return v < 0.0 ? -r : r;
}

float dv_trc_enc(float l)
{
    float a = abs(l);
    float r = a;
    if (dv_trc_kind < 1.5) {
        float b = max(dv_trc_param, 0.0);
        float k = dv_pow_pos(b, 2.4);
        float span = max(dv_pow_pos(1.0 + b, 2.4) - k, 1e-6);
        r = dv_pow_pos(a * span + k, 1.0 / 2.4) - b;
    } else {
        r = a <= 0.0031308 ? a * 12.92 : 1.055 * dv_pow_pos(a, 1.0 / 2.4) - 0.055;
    }
    return l < 0.0 ? -r : r;
}

float to_nits(float v)
{
    if ((floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u)
        return 0.0;
    float peak = max(dv_peak_nits, 1e-6);
    float gam = max(dv_gamma, 1e-6);
    if (dv_signal_pq > 0.5)
        return sign(v) * nits_from_pq(abs(v));   // below-black kept
    if (dv_trc_kind > 0.5)
        return dv_trc_lin(v) * peak;     // GEM-008: BT.1886 / sRGB
    return sign(v) * dv_pow_pos(abs(v), gam) * peak;
}

float from_nits(float n)
{
    float peak = max(dv_peak_nits, 1e-6);
    float gam = max(dv_gamma, 1e-6);
    if (dv_signal_pq > 0.5)
        return sign(n) * pq_from_nits(abs(n));
    if (dv_trc_kind > 0.5)
        return dv_trc_enc(n / peak);     // GEM-008: BT.1886 / sRGB
    return sign(n) * dv_pow_pos(abs(n) / peak, 1.0 / gam);
}

// DolbyVisionTrims constants: the offset fade-in (16 PQ codes), the near-black
// luminance (64 PQ codes) below which the change is additive, and the cap on
// the luminance ratio chroma follows (review C1/C2).
#define DV_OFFSET_FADE_PQ (16.0 / 4095.0)
#define DV_NEAR_BLACK_PQ (64.0 / 4095.0)
#define DV_MAX_CHROMA_RATIO 4.0

// The shoulder (review S3): identity up to k = 2 - x_max, then a C1 roll-off
// reaching exactly 1 at x_max with slope 0; x_max <= 1: identity.
float dv_shoulder(float x, float x_max)
{
    if (x_max <= 1.0)
        return x;
    float k = 2.0 - x_max;
    if (x <= k)
        return x;
    float u = clamp((x - k) / (2.0 * (1.0 - k)), 0.0, 1.0);
    return k + (1.0 - k) * (2.0 * u - u * u);
}

// feat/dv-l8: the L8 bends on the trimmed value (DvTrimSelection::MidContrast / ClipTrim).
float dv_mid_bend(float v)
{
    if (dv_mid_contrast == 0.0 || !(v > 0.0) || !(v < 1.0))
        return v;
    return v + dv_mid_contrast * (v - 0.5) * 4.0 * v * (1.0 - v);
}

float dv_clip_bend(float v)
{
    if (dv_clip_trim == 0.0)
        return v;
    float u = clamp((v - 0.5) / 0.5, 0.0, 1.0);
    return v + dv_clip_trim * u * u * (1.0 - u);
}

float dv_hue_interp(float a0, float a1, float a2, float a3, float a4, float a5, float hdeg)
{
    if ((floatBitsToUint(hdeg) & 0x7f800000u) == 0x7f800000u)
        return a0;
    float pos = mod(hdeg / 60.0, 6.0);
    if (pos < 0.0)
        pos += 6.0;
    float fl = floor(pos);
    int i0 = clamp(int(fl), 0, 5);
    float f = clamp(pos - fl, 0.0, 1.0);
    float v[7] = float[7](a0, a1, a2, a3, a4, a5, a0);
    return v[i0] * (1.0 - f) + v[i0 + 1] * f;
}

bool dv_sat_neutral()
{
    return dv_sat_r == 1.0 && dv_sat_y == 1.0 && dv_sat_g == 1.0 && dv_sat_c == 1.0 && dv_sat_b == 1.0 && dv_sat_m == 1.0;
}

// The L8 path (dv_ext = 1): DvTrimSelection::ApplyPixel, kept identical.
vec4 dv_sanitize_rgba(vec4 v)
{
    uvec4 b = floatBitsToUint(v);
    bvec4 bad = equal(b & uvec4(0x7f800000u), uvec4(0x7f800000u));
    return vec4(
        bad.r ? 0.0 : v.r,
        bad.g ? 0.0 : v.g,
        bad.b ? 0.0 : v.b,
        bad.a ? 1.0 : v.a);
}

vec4 dv_hook_ext(vec4 color)
{
    vec3 L = vec3(to_nits(color.r), to_nits(color.g), to_nits(color.b));
    float kg = 1.0 - dv_kr - dv_kb;
    float Y = dv_kr * L.r + kg * L.g + dv_kb * L.b;
    if (!(Y > 0.0))
        return color;
    float peak_pq = max(dv_peak_pq, 1e-6);   // GEM-012: per frame on the CPU
    float t = pq_from_nits(Y) / peak_pq;
    float inside = min(t, 1.0);
    float fade = clamp(inside / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
    float v = inside * dv_slope + dv_offset * fade;
    v = dv_shoulder(max(v, 0.0), dv_slope + dv_offset);
    v = clamp(v, 0.0, 1.0);
    if (dv_power != 1.0)
        v = dv_power <= 0.0 ? 1.0 : dv_pow_pos(v, dv_power);   // GEM-012: pow(v, 1.0) skipped; SM5 0^0 safe
    v = dv_clip_bend(dv_mid_bend(v));
    if (t > 1.0)
        v += t - 1.0;
    float Y2 = nits_from_pq(v * peak_pq);
    float r = Y2 / max(Y, 1e-6);
    vec3 C = L - vec3(Y);
    // SCO-C-8: above the trims' peak (t > 1) C becomes its in-range part C_in = C * Yw / Y (Yw = nits_from_pq(peak_pq));
    // the above-white excess C_ex passes unchanged (DvTrimSelection::ApplyPixel). t <= 1: C untouched.
    vec3 c_ex = vec3(0.0);
    if (t > 1.0) {
        vec3 c_in = C * (nits_from_pq(peak_pq) / Y);
        c_ex = C - c_in;
        C = c_in;
    }
    float hue_sat = 1.0;
    bool rotated = false;
    bool sat_neutral = dv_sat_neutral();
    float x = C.r - 0.5 * (C.g + C.b);
    float y = 0.86602540378443864676 * (C.g - C.b);
    if ((dv_rotate > 0.5 || !sat_neutral) && !(x == 0.0 && y == 0.0)) {
        float hdeg = degrees(atan(y, x));
        if (hdeg < 0.0)
            hdeg += 360.0;
        if (!sat_neutral)
            hue_sat = dv_hue_interp(dv_sat_r, dv_sat_y, dv_sat_g, dv_sat_c, dv_sat_b, dv_sat_m, hdeg);
        float turn = dv_rotate > 0.5 ? dv_hue_interp(dv_hue_r, dv_hue_y, dv_hue_g, dv_hue_c, dv_hue_b, dv_hue_m, hdeg) : 0.0;
        if (turn != 0.0) {
            float a = radians(turn);
            float x2 = x * cos(a) - y * sin(a);
            float y2 = x * sin(a) + y * cos(a);
            float m = (C.r + C.g + C.b) / 3.0;
            C = vec3(m + 2.0 / 3.0 * x2, m - x2 / 3.0 + y2 / 1.73205080756887729353, m - x2 / 3.0 - y2 / 1.73205080756887729353);
            C -= vec3(dv_kr * C.r + kg * C.g + dv_kb * C.b);
            rotated = true;
        }
    }
    float sat = clamp(dv_sat_gain * hue_sat * (dv_chroma_weight == 0.0 ? 1.0 : pow(max(r, 1e-6), dv_chroma_weight)), 0.0, 2.0);
    float y_near = max(dv_near_black_nits, 1e-6);   // GEM-012: the CPU reference's value
    float w = clamp((Y - y_near) / y_near, 0.0, 1.0);
    float additive = 1.0 + (sat - 1.0) * clamp(Y / y_near, 0.0, 1.0);
    float multiplicative = sat * min(r, DV_MAX_CHROMA_RATIO);
    float gain = mix(additive, multiplicative, w);
    if (t > 1.0) {
        if (rotated) {
            for (int c = 0; c < 3; c++) {
                if (L[c] >= 0.0 && C[c] < 0.0)
                    gain = min(gain, max(Y2 + c_ex[c], 0.0) / -C[c]);
            }
        } else {
            float wtw_blend = clamp((t - 1.0) / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
            float floor_gain = 1.0 - wtw_blend;
            for (int c = 0; c < 3; c++) {
                if (gain > floor_gain && L[c] >= 0.0 && C[c] < 0.0)
                    gain = min(gain, max(max(Y2 + c_ex[c], 0.0) / -C[c], floor_gain));
            }
        }
    } else {
        for (int c = 0; c < 3; c++) {
            if (L[c] >= 0.0 && C[c] < 0.0) {
                float limit = Y2 / -C[c];
                if (rotated)
                    gain = min(gain, limit);
                else if (gain > 1.0)
                    gain = min(gain, max(limit, 1.0));
            }
        }
        // F57: brightening trim peak-channel guard (constant luminance & hue, never pushes in-range channel above peak).
        // Smoothly fade out above peak_nits over existing DV_OFFSET_FADE_PQ so 599 vs 601 nits has zero hard step.
        float peak_nits = max(dv_peak_nits, 1e-6);
        float head = max(peak_nits - Y2, 0.0);
        float fade_w = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
        for (int c = 0; c < 3; c++) {
            if (C[c] > 0.0) {
                float tc = pq_from_nits(L[c] > 0.0 ? L[c] : 0.0) / peak_pq;
                float c_fade = clamp((tc - 1.0) / fade_w, 0.0, 1.0);
                if (c_fade < 1.0) {
                    float guarded = min(gain, head / C[c]);
                    gain = mix(guarded, gain, c_fade);
                }
            }
        }
    }
    vec3 outn = vec3(Y2) + gain * C;
    if (t > 1.0) {
        outn += c_ex;
    } else {
        float peak_nits = max(dv_peak_nits, 1e-6);
        float fade_w = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
        for (int c = 0; c < 3; c++) {
            float tc = pq_from_nits(L[c] > 0.0 ? L[c] : 0.0) / peak_pq;
            float c_fade = clamp((tc - 1.0) / fade_w, 0.0, 1.0);
            if (c_fade < 1.0)
                outn[c] = mix(min(outn[c], peak_nits), outn[c], c_fade);
        }
    }
    color.rgb = vec3(from_nits(outn.r), from_nits(outn.g), from_nits(outn.b));
    return dv_sanitize_rgba(color);
}

// feat/dv-l8 task 5: the trims in ICtCp (DvDolbyStyle::ApplyPixelIctcp).
// ICtCp <-> PQ LMS (ITU-R BT.2100), written out: no matrix functions in the shader.
vec3 dv_lms_to_ictcp(vec3 p)
{
    return vec3(0.5 * p.x + 0.5 * p.y,
                (6610.0 * p.x - 13613.0 * p.y + 7003.0 * p.z) / 4096.0,
                (17933.0 * p.x - 17390.0 * p.y - 543.0 * p.z) / 4096.0);
}

vec3 dv_ictcp_to_lms(vec3 c)
{
    return vec3(dot(vec3(0.99999999999999978, 0.008609037037932761, 0.11102962500302598), c),
                dot(vec3(0.99999999999999978, -0.0086090370379327524, -0.11102962500302593), c),
                dot(vec3(0.99999999999999978, 0.56003133571067909, -0.3206271749873188), c));
}

vec3 dv_mul_rows(vec3 r0, vec3 r1, vec3 r2, vec3 v)
{
    return vec3(dot(r0, v), dot(r1, v), dot(r2, v));
}

vec3 dv_from_ictcp(vec3 ictcp)
{
    vec3 pq = dv_ictcp_to_lms(ictcp);
    vec3 lms = vec3(nits_from_pq(pq.x), nits_from_pq(pq.y), nits_from_pq(pq.z)) / 10000.0;
    return dv_mul_rows(vec3(dv_ilms00, dv_ilms01, dv_ilms02), vec3(dv_ilms10, dv_ilms11, dv_ilms12),
                       vec3(dv_ilms20, dv_ilms21, dv_ilms22), lms) * 10000.0;
}

// A channel below the tolerance, above peak_nits when peak_cap is active (F57), or not finite is out of gamut.
bool dv_out_of_gamut(vec3 o, float tolerance, bool peak_cap, float peak_nits)
{
    for (int c = 0; c < 3; c++) {
        if ((floatBitsToUint(o[c]) & 0x7f800000u) == 0x7f800000u)
            return true;
        if (!(o[c] >= tolerance))
            return true;
        if (peak_cap && !(o[c] <= peak_nits))
            return true;
    }
    return false;
}

// T2.1 (dv_trims_tone_chroma): analytic inverse of VP's Dolby-style curve (mirrors DvFidelity::InverseToneMapIntensity;
// approximate: libplacebo's gamut mapping and tone mode sit between that curve and this pass).
float dv_inv_tone_map(float y)
{
    if (dv_tm_active < 0.5)
        return y;
    if (y < dv_tm_tmin) {
        if (dv_tm_smin > 0.0 && dv_tm_tmin > 0.0)
            return dv_tm_smin * (y / dv_tm_tmin);
        return dv_tm_slope_min > 1e-6 ? dv_tm_smin + (y - dv_tm_tmin) / dv_tm_slope_min : dv_tm_smin;
    }
    if (y > dv_tm_tmax)
        return dv_tm_slope_max > 1e-6 ? dv_tm_smax + (y - dv_tm_tmax) / dv_tm_slope_max : dv_tm_smax;
    float denom = dv_tm_c2 - dv_tm_c3 * y;
    return abs(denom) > 1e-7 ? (y - dv_tm_c1) / denom : y;
}

// T2.2 (dv_trims_ictcp_hue): BT.2100 ICtCp angles (deg) of BT.2020 R/Y/G/C/B/M at 100 nits, applied at every intensity
// (an approximation; pinned to DvFidelity::IctcpPrimaryAnglesDeg by DvFidelitySwitchTests)
// (derived from kRgb2020ToLms -> SMPTE ST 2084 PQ -> kLmsToIctcp -> atan2(Cp, Ct); mirrors DvFidelity::IctcpHueEval).
const float DV_ICTCP_PHI[6] = float[6](106.822105, 171.416288, 195.670072, 259.476971, 319.335197, 36.153827);

float dv_ictcp_u_from_ctcp(float ct, float cp)
{
    float phi = mod(degrees(atan(cp, ct)) + 360.0, 360.0);
    for (int k = 0; k < 6; k++) {
        int kn = (k + 1) % 6;
        float span = mod(DV_ICTCP_PHI[kn] - DV_ICTCP_PHI[k] + 360.0, 360.0);
        float d = mod(phi - DV_ICTCP_PHI[k] + 360.0, 360.0);
        if (d <= span || k == 5)
            return float(k) + clamp(d / max(span, 1e-6), 0.0, 1.0);
    }
    return 0.0;
}

bool dv_out_of_gamut_ext(vec3 o, vec3 chan_floor, bool peak_cap, float peak_nits)
{
    for (int c = 0; c < 3; c++) {
        if ((floatBitsToUint(o[c]) & 0x7f800000u) == 0x7f800000u)
            return true;
        if (!(o[c] >= chan_floor[c]))
            return true;
        if (peak_cap && !(o[c] <= peak_nits))
            return true;
    }
    return false;
}

vec3 dv_ictcp_bisect(float I2, float ct, float cp, vec2 ex, bool above, float gain, float tolerance, bool peak_cap, float peak_nits)
{
    vec3 outn = dv_from_ictcp(above ? vec3(I2, ct * gain + ex.x, cp * gain + ex.y) : vec3(I2, ct * gain, cp * gain));
    if (dv_out_of_gamut(outn, tolerance, peak_cap, peak_nits)) {
        float lo = 0.0;
        float hi = gain;
        vec3 best = dv_from_ictcp(above ? vec3(I2, ex.x, ex.y) : vec3(I2, 0.0, 0.0));
        for (int iter = 0; iter < 10; iter++) {
            float mid = 0.5 * (lo + hi);
            vec3 cand = dv_from_ictcp(above ? vec3(I2, ct * mid + ex.x, cp * mid + ex.y) : vec3(I2, ct * mid, cp * mid));
            if (!dv_out_of_gamut(cand, tolerance, peak_cap, peak_nits)) {
                lo = mid;
                best = cand;
            } else {
                hi = mid;
            }
        }
        outn = best;
    }
    return outn;
}

vec3 dv_ictcp_bisect_ext(float I2, float ct, float cp, vec2 ex, bool above, float gain, vec3 chan_floor, bool peak_cap, float peak_nits)
{
    vec3 outn = dv_from_ictcp(above ? vec3(I2, ct * gain + ex.x, cp * gain + ex.y) : vec3(I2, ct * gain, cp * gain));
    if (dv_out_of_gamut_ext(outn, chan_floor, peak_cap, peak_nits)) {
        float lo = 0.0;
        float hi = gain;
        vec3 best = dv_from_ictcp(above ? vec3(I2, ex.x, ex.y) : vec3(I2, 0.0, 0.0));
        for (int iter = 0; iter < 10; iter++) {
            float mid = 0.5 * (lo + hi);
            vec3 cand = dv_from_ictcp(above ? vec3(I2, ct * mid + ex.x, cp * mid + ex.y) : vec3(I2, ct * mid, cp * mid));
            if (!dv_out_of_gamut_ext(cand, chan_floor, peak_cap, peak_nits)) {
                lo = mid;
                best = cand;
            } else {
                hi = mid;
            }
        }
        outn = best;
    }
    return outn;
}

vec4 dv_hook_ictcp(vec4 color)
{
    vec3 L = vec3(to_nits(color.r), to_nits(color.g), to_nits(color.b));
    vec3 r0 = vec3(dv_lms00, dv_lms01, dv_lms02);
    vec3 r1 = vec3(dv_lms10, dv_lms11, dv_lms12);
    vec3 r2 = vec3(dv_lms20, dv_lms21, dv_lms22);
    vec3 lms_all = dv_mul_rows(r0, r1, r2, L / 10000.0);
    if (L.r < 0.0 || L.g < 0.0 || L.b < 0.0 || lms_all.x < 0.0 || lms_all.y < 0.0 || lms_all.z < 0.0) {
        vec3 ir0 = vec3(dv_ilms00, dv_ilms01, dv_ilms02);
        vec3 ir1 = vec3(dv_ilms10, dv_ilms11, dv_ilms12);
        vec3 ir2 = vec3(dv_ilms20, dv_ilms21, dv_ilms22);
        vec3 lms_pos = max(lms_all, vec3(0.0));
        vec3 lms_carry = lms_all - lms_pos;
        float lms_pos_sum = lms_pos.x + lms_pos.y + lms_pos.z;
        if (!(lms_pos_sum > 0.0))
            return color;
        vec3 lmspq = vec3(pq_from_nits(lms_pos.x * 10000.0), pq_from_nits(lms_pos.y * 10000.0), pq_from_nits(lms_pos.z * 10000.0));
        vec3 ictcp = dv_lms_to_ictcp(lmspq);
        if (!(ictcp.x > 0.0))
            return color;
        float peak_pq = max(dv_peak_pq, 1e-6);
        float t = ictcp.x / peak_pq;
        float inside = min(t, 1.0);
        float fade = clamp(inside / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
        float v = inside * dv_slope + dv_offset * fade;
        v = dv_shoulder(max(v, 0.0), dv_slope + dv_offset);
        v = clamp(v, 0.0, 1.0);
        if (dv_power != 1.0)
            v = dv_power <= 0.0 ? 1.0 : dv_pow_pos(v, dv_power);
        if (dv_ext > 0.5)
            v = dv_clip_bend(dv_mid_bend(v));
        if (t > 1.0)
            v += t - 1.0;
        float I2 = v * peak_pq;
        vec3 pos_rgb = dv_mul_rows(ir0, ir1, ir2, lms_pos) * 10000.0;
        float hue_sat = 1.0;
        float delta_rad = 0.0;
        if (dv_ext > 0.5) {
            bool sat_neutral = dv_sat_neutral();
            if (dv_hue_ictcp > 0.5) {
                if ((dv_rotate > 0.5 || !sat_neutral) && !(ictcp.y == 0.0 && ictcp.z == 0.0)) {
                    float u = dv_ictcp_u_from_ctcp(ictcp.y, ictcp.z);
                    float hdeg = u * 60.0;
                    if (!sat_neutral)
                        hue_sat = dv_hue_interp(dv_sat_r, dv_sat_y, dv_sat_g, dv_sat_c, dv_sat_b, dv_sat_m, hdeg);
                    if (dv_rotate > 0.5)
                        delta_rad = radians(dv_hue_interp(dv_hue_r, dv_hue_y, dv_hue_g, dv_hue_c, dv_hue_b, dv_hue_m, hdeg));
                }
            } else {
                float kg = 1.0 - dv_kr - dv_kb;
                float Y = dv_kr * pos_rgb.r + kg * pos_rgb.g + dv_kb * pos_rgb.b;
                vec3 C = pos_rgb - vec3(Y);
                float x = C.r - 0.5 * (C.g + C.b);
                float y = 0.86602540378443864676 * (C.g - C.b);
                if ((dv_rotate > 0.5 || !sat_neutral) && !(x == 0.0 && y == 0.0)) {
                    float hdeg = degrees(atan(y, x));
                    if (hdeg < 0.0)
                        hdeg += 360.0;
                    if (!sat_neutral)
                        hue_sat = dv_hue_interp(dv_sat_r, dv_sat_y, dv_sat_g, dv_sat_c, dv_sat_b, dv_sat_m, hdeg);
                    if (dv_rotate > 0.5)
                        delta_rad = radians(dv_hue_interp(dv_hue_r, dv_hue_y, dv_hue_g, dv_hue_c, dv_hue_b, dv_hue_m, hdeg));
                }
            }
        }
        float ratio = I2 / ictcp.x;
        if (dv_tm_active > 0.5) {
            float i_src = dv_inv_tone_map(ictcp.x);
            ratio = i_src > 1e-6 ? (I2 / i_src) : 1.0;
        }
        float gain = clamp(dv_sat_gain * hue_sat * (dv_chroma_weight == 0.0 ? 1.0 : pow(max(ratio, 1e-6), dv_chroma_weight)), 0.0, 2.0);
        float ct_in = ictcp.y;
        float cp_in = ictcp.z;
        vec2 ex = vec2(0.0);
        if (t > 1.0) {
            ct_in = ictcp.y / t;
            cp_in = ictcp.z / t;
            ex = vec2(ictcp.y - ct_in, ictcp.z - cp_in);
        }
        float ct = ct_in;
        float cp = cp_in;
        if (delta_rad != 0.0) {
            ct = ct_in * cos(delta_rad) - cp_in * sin(delta_rad);
            cp = ct_in * sin(delta_rad) + cp_in * cos(delta_rad);
        }
        vec3 outn = dv_from_ictcp(t > 1.0 ? vec3(I2, ct * gain + ex.x, cp * gain + ex.y) : vec3(I2, ct * gain, cp * gain));
        float i1_nits = nits_from_pq(ictcp.x);
        float i2_nits = nits_from_pq(I2);
        float lum_scale = max(1.0, i1_nits > 1e-6 ? (i2_nits / i1_nits) : 1.0);
        vec3 pos_clamped = max(pos_rgb, vec3(0.0));
        float tolerance = -1e-4 * (pos_clamped.r + pos_clamped.g + pos_clamped.b);
        vec3 floor_nits = min(pos_rgb, vec3(0.0)) * lum_scale;
        vec3 chan_floor = floor_nits + vec3(tolerance);
        float peak_nits_ext = max(dv_peak_nits, 1e-6);
        // F57: smoothly fade peak-channel guard out over existing DV_OFFSET_FADE_PQ above peak_nits
        // so pixels crossing the display peak have zero hard step (mirrors DvDolbyStyle::ApplyPixelIctcp).
        float peak_fade_ext = 1.0;
        if (!(t > 1.0)) {
            float max_pos_ext = max(max(pos_rgb.r, pos_rgb.g), pos_rgb.b);
            float t_max_ext = pq_from_nits(max_pos_ext > 0.0 ? max_pos_ext : 0.0) / peak_pq;
            float fade_w_ext = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
            peak_fade_ext = clamp((t_max_ext - 1.0) / fade_w_ext, 0.0, 1.0);
        }
        vec3 base_out;
        if (peak_fade_ext <= 0.0) {
            vec3 out_g = dv_ictcp_bisect_ext(I2, ct, cp, ex, t > 1.0, gain, chan_floor, true, peak_nits_ext);
            base_out = min(max(out_g, floor_nits), vec3(peak_nits_ext));
        } else if (peak_fade_ext >= 1.0) {
            vec3 out_u = dv_ictcp_bisect_ext(I2, ct, cp, ex, t > 1.0, gain, chan_floor, false, peak_nits_ext);
            base_out = max(out_u, floor_nits);
        } else {
            vec3 out_g = dv_ictcp_bisect_ext(I2, ct, cp, ex, t > 1.0, gain, chan_floor, true, peak_nits_ext);
            vec3 out_u = dv_ictcp_bisect_ext(I2, ct, cp, ex, t > 1.0, gain, chan_floor, false, peak_nits_ext);
            vec3 base_g = min(max(out_g, floor_nits), vec3(peak_nits_ext));
            vec3 base_u = max(out_u, floor_nits);
            base_out = mix(base_g, base_u, peak_fade_ext);
        }
        vec3 carry_rgb = dv_mul_rows(ir0, ir1, ir2, lms_carry) * 10000.0;
        float carry_scale = (I2 < ictcp.x && i1_nits > 1e-6) ? (i2_nits / i1_nits) : 1.0;
        vec3 final_nits = base_out + carry_rgb * carry_scale;
        color.rgb = vec3(from_nits(final_nits.r), from_nits(final_nits.g), from_nits(final_nits.b));
        return dv_sanitize_rgba(color);
    }
    vec3 pos = max(L, vec3(0.0));
    vec3 carry = L - pos;
    if (!(pos.r + pos.g + pos.b > 0.0))
        return color;
    vec3 lms = dv_mul_rows(vec3(dv_lms00, dv_lms01, dv_lms02), vec3(dv_lms10, dv_lms11, dv_lms12),
                           vec3(dv_lms20, dv_lms21, dv_lms22), pos / 10000.0);
    vec3 lmspq = vec3(pq_from_nits(lms.x * 10000.0), pq_from_nits(lms.y * 10000.0), pq_from_nits(lms.z * 10000.0));
    vec3 ictcp = dv_lms_to_ictcp(lmspq);
    if (!(ictcp.x > 0.0))
        return color;
    float peak_pq = max(dv_peak_pq, 1e-6);   // GEM-012: per frame on the CPU
    float t = ictcp.x / peak_pq;
    float inside = min(t, 1.0);
    float fade = clamp(inside / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
    float v = inside * dv_slope + dv_offset * fade;
    v = dv_shoulder(max(v, 0.0), dv_slope + dv_offset);
    v = clamp(v, 0.0, 1.0);
    if (dv_power != 1.0)
        v = dv_power <= 0.0 ? 1.0 : dv_pow_pos(v, dv_power);   // GEM-012: pow(v, 1.0) skipped; SM5 0^0 safe
    if (dv_ext > 0.5)
        v = dv_clip_bend(dv_mid_bend(v));
    if (t > 1.0)
        v += t - 1.0;
    float I2 = v * peak_pq;
    float hue_sat = 1.0;
    float delta_rad = 0.0;
    if (dv_ext > 0.5) {
        bool sat_neutral = dv_sat_neutral();
        if (dv_hue_ictcp > 0.5) {
            // R2-FIX-DVFID T2.2 (dv_trims_ictcp_hue on): sectors in ICtCp angles.
            if ((dv_rotate > 0.5 || !sat_neutral) && !(ictcp.y == 0.0 && ictcp.z == 0.0)) {
                float u = dv_ictcp_u_from_ctcp(ictcp.y, ictcp.z);
                float hdeg = u * 60.0;
                if (!sat_neutral)
                    hue_sat = dv_hue_interp(dv_sat_r, dv_sat_y, dv_sat_g, dv_sat_c, dv_sat_b, dv_sat_m, hdeg);
                if (dv_rotate > 0.5) {
                    float turn = dv_hue_interp(dv_hue_r, dv_hue_y, dv_hue_g, dv_hue_c, dv_hue_b, dv_hue_m, hdeg);
                    delta_rad = radians(turn);
                }
            }
        } else {
            // Base (GEM-012): Y / C / x / y feed only the L8 hue lookups: the RGB hexagon of the linear chroma.
            float kg = 1.0 - dv_kr - dv_kb;
            float Y = dv_kr * pos.r + kg * pos.g + dv_kb * pos.b;
            vec3 C = pos - vec3(Y);
            float x = C.r - 0.5 * (C.g + C.b);
            float y = 0.86602540378443864676 * (C.g - C.b);
            if ((dv_rotate > 0.5 || !sat_neutral) && !(x == 0.0 && y == 0.0)) {
                float hdeg = degrees(atan(y, x));
                if (hdeg < 0.0)
                    hdeg += 360.0;
                if (!sat_neutral)
                    hue_sat = dv_hue_interp(dv_sat_r, dv_sat_y, dv_sat_g, dv_sat_c, dv_sat_b, dv_sat_m, hdeg);
                if (dv_rotate > 0.5)
                    delta_rad = radians(dv_hue_interp(dv_hue_r, dv_hue_y, dv_hue_g, dv_hue_c, dv_hue_b, dv_hue_m, hdeg));
            }
        }
    }
    // R2-FIX-DVFID T2.1: base ratio I2 / I1 unless dv_trims_tone_chroma is on (dv_tm_active).
    float ratio = I2 / ictcp.x;
    if (dv_tm_active > 0.5) {
        float i_src = dv_inv_tone_map(ictcp.x);
        ratio = i_src > 1e-6 ? (I2 / i_src) : 1.0;
    }
    float gain = clamp(dv_sat_gain * hue_sat * (dv_chroma_weight == 0.0 ? 1.0 : pow(max(ratio, 1e-6), dv_chroma_weight)), 0.0, 2.0);
    // SCO-C-8: above the trims' peak (t > 1) the saturation and rotation act on (Ct, Cp) / t; the remainder
    // (Ct, Cp) * (1 - 1/t) passes unchanged (DvDolbyStyle::ApplyPixelIctcp). t <= 1: the base's expressions.
    float ct_in = ictcp.y;
    float cp_in = ictcp.z;
    vec2 ex = vec2(0.0);
    if (t > 1.0) {
        ct_in = ictcp.y / t;
        cp_in = ictcp.z / t;
        ex = vec2(ictcp.y - ct_in, ictcp.z - cp_in);
    }
    float ct = ct_in;
    float cp = cp_in;
    if (delta_rad != 0.0) {   // GEM-012: no cos / sin for an unrotated pixel
        ct = ct_in * cos(delta_rad) - cp_in * sin(delta_rad);
        cp = ct_in * sin(delta_rad) + cp_in * cos(delta_rad);
    }
    float k = gain;
    float tolerance = -1e-4 * (pos.r + pos.g + pos.b);   // DvDolbyStyle::kBelowTolerance
    float peak_nits_ic = max(dv_peak_nits, 1e-6);
    // GEM-W1B V1 colour-dv-hdr MUST-1 / MUST-2 + F57: bisection on k in [0, gain] (10 steps) keeping the last in-gamut
    // result, the grey the floor; non-finite or > peak_nits (when in-range) counts as out of gamut.
    // Smoothly fade the peak-channel guard out over existing DV_OFFSET_FADE_PQ above peak_nits so 599..601 nits has zero hard step.
    float peak_fade_ic = 1.0;
    if (!(t > 1.0)) {
        float max_pos_ic = max(max(pos.r, pos.g), pos.b);
        float t_max_ic = pq_from_nits(max_pos_ic > 0.0 ? max_pos_ic : 0.0) / peak_pq;
        float fade_w_ic = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
        peak_fade_ic = clamp((t_max_ic - 1.0) / fade_w_ic, 0.0, 1.0);
    }
    vec3 outn;
    if (peak_fade_ic <= 0.0) {
        vec3 out_g = dv_ictcp_bisect(I2, ct, cp, ex, t > 1.0, k, tolerance, true, peak_nits_ic);
        outn = min(max(out_g, vec3(0.0)) + carry, vec3(peak_nits_ic));
    } else if (peak_fade_ic >= 1.0) {
        vec3 out_u = dv_ictcp_bisect(I2, ct, cp, ex, t > 1.0, k, tolerance, false, peak_nits_ic);
        outn = max(out_u, vec3(0.0)) + carry;
    } else {
        vec3 out_g = dv_ictcp_bisect(I2, ct, cp, ex, t > 1.0, k, tolerance, true, peak_nits_ic);
        vec3 out_u = dv_ictcp_bisect(I2, ct, cp, ex, t > 1.0, k, tolerance, false, peak_nits_ic);
        vec3 outn_g = min(max(out_g, vec3(0.0)) + carry, vec3(peak_nits_ic));
        vec3 outn_u = max(out_u, vec3(0.0)) + carry;
        outn = mix(outn_g, outn_u, peak_fade_ic);
    }
    color.rgb = vec3(from_nits(outn.r), from_nits(outn.g), from_nits(outn.b));
    return dv_sanitize_rgba(color);
}


vec4 hook()
{
    vec4 color = dv_sanitize_rgba(HOOKED_texOff(0));
    bool dv_l8_neutral = dv_ext < 0.5 || (dv_mid_contrast == 0.0 && dv_clip_trim == 0.0
        && dv_rotate < 0.5 && dv_sat_neutral());
    bool dv_base_neutral = dv_slope == 1.0 && dv_offset == 0.0 && dv_power == 1.0
        && dv_sat_gain == 1.0 && (dv_chroma_weight == 0.0 || ((dv_space < 0.5 || dv_tm_active < 0.5) && dv_l8_neutral));
    if (dv_base_neutral && dv_l8_neutral)
        return color;
    if (dv_space > 0.5)
        return dv_hook_ictcp(color);
    if (dv_ext > 0.5)
        return dv_hook_ext(color);
    vec3 L = vec3(to_nits(color.r), to_nits(color.g), to_nits(color.b));
    float kg = 1.0 - dv_kr - dv_kb;
    float Y = dv_kr * L.r + kg * L.g + dv_kb * L.b;
    if (!(Y > 0.0))
        return color;
    float peak_pq = max(dv_peak_pq, 1e-6);   // GEM-012: per frame on the CPU
    float t = pq_from_nits(Y) / peak_pq;
    float inside = min(t, 1.0);
    float fade = clamp(inside / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
    float v = inside * dv_slope + dv_offset * fade;
    v = dv_shoulder(max(v, 0.0), dv_slope + dv_offset);
    v = clamp(v, 0.0, 1.0);
    if (dv_power != 1.0)
        v = dv_power <= 0.0 ? 1.0 : dv_pow_pos(v, dv_power);   // GEM-012: pow(v, 1.0) skipped; SM5 0^0 safe
    if (t > 1.0)
        v += t - 1.0;
    float Y2 = nits_from_pq(v * peak_pq);
    float r = Y2 / max(Y, 1e-6);
    float sat = clamp(dv_sat_gain * (dv_chroma_weight == 0.0 ? 1.0 : pow(max(r, 1e-6), dv_chroma_weight)), 0.0, 2.0);
    float y_near = max(dv_near_black_nits, 1e-6);   // GEM-012: the CPU reference's value
    float w = clamp((Y - y_near) / y_near, 0.0, 1.0);
    float additive = 1.0 + (sat - 1.0) * clamp(Y / y_near, 0.0, 1.0);
    float multiplicative = sat * min(r, DV_MAX_CHROMA_RATIO);
    float gain = mix(additive, multiplicative, w);
    // SCO-C-8: above the trims' peak (t > 1) the saturation acts on C_in = C * Yw / Y (Yw = nits_from_pq(peak_pq)) and
    // the above-white excess C_ex = C - C_in passes unchanged (DolbyVisionTrims::ApplyPixel). t <= 1: C_in = C.
    vec3 c_in = L - vec3(Y);
    vec3 c_ex = vec3(0.0);
    if (t > 1.0) {
        vec3 c_all = c_in;
        c_in = c_all * (nits_from_pq(peak_pq) / Y);
        c_ex = c_all - c_in;
    }
    // Gamut: a gain above 1 (or WTW excess c_ex < 0 with floor_gain faded across fade_t above t = 1) keeps channels non-negative.
    if (t > 1.0) {
        float wtw_blend = clamp((t - 1.0) / max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6), 0.0, 1.0);
        float floor_gain = 1.0 - wtw_blend;
        for (int c = 0; c < 3; c++) {
            if (gain > floor_gain && L[c] >= 0.0 && c_in[c] < 0.0)
                gain = min(gain, max(max(Y2 + c_ex[c], 0.0) / -c_in[c], floor_gain));
        }
    } else {
        for (int c = 0; c < 3; c++) {
            if (gain > 1.0 && L[c] >= 0.0 && c_in[c] < 0.0)
                gain = min(gain, max(Y2 / -c_in[c], 1.0));
        }
        // F57: brightening trim peak-channel guard (constant luminance & hue, never pushes in-range channel above peak).
        // Smoothly fade out above peak_nits over existing DV_OFFSET_FADE_PQ so 599 vs 601 nits has zero hard step.
        float peak_nits = max(dv_peak_nits, 1e-6);
        float head = max(peak_nits - Y2, 0.0);
        float fade_w = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
        for (int c = 0; c < 3; c++) {
            if (c_in[c] > 0.0) {
                float tc = pq_from_nits(L[c] > 0.0 ? L[c] : 0.0) / peak_pq;
                float c_fade = clamp((tc - 1.0) / fade_w, 0.0, 1.0);
                if (c_fade < 1.0) {
                    float guarded = min(gain, head / c_in[c]);
                    gain = mix(guarded, gain, c_fade);
                }
            }
        }
    }
    vec3 outn = vec3(Y2) + gain * c_in;
    if (t > 1.0) {
        outn += c_ex;
    } else {
        float peak_nits = max(dv_peak_nits, 1e-6);
        float fade_w = max(DV_OFFSET_FADE_PQ / peak_pq, 1e-6);
        for (int c = 0; c < 3; c++) {
            float tc = pq_from_nits(L[c] > 0.0 ? L[c] : 0.0) / peak_pq;
            float c_fade = clamp((tc - 1.0) / fade_w, 0.0, 1.0);
            if (c_fade < 1.0)
                outn[c] = mix(min(outn[c], peak_nits), outn[c], c_fade);
        }
    }
    color.rgb = vec3(from_nits(outn.r), from_nits(outn.g), from_nits(outn.b));
    return dv_sanitize_rgba(color);
}
