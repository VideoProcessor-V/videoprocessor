// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cctype>

// input.source_analysis/regions: the GLSL twin of MeasureDomain.h (CB slice 18 S2a: a pure move of X5's MEASURE_HEADER
// ad_lin / ad_luma, unchanged text). Luma in 8-bit codes of the encoded picture (a linear PREKERNEL is re-encoded with 1/2.2
// so the code thresholds mean the same in both light domains). That 1/2.2 is a fixed reference domain for the edge / grain
// thresholds (they were tuned in it), not a claim about the source. AD_KW = the source's luma weights
// (VpMeasure::LumaWeightsGlsl); AD_HDR = a PQ / HLG picture decoded to relative linear first (MeasureDomain; CPU mirror
// VpMeasure::MeasureLumaCode). Needs `src` (the sampled picture) and the uniforms linear_in, ad_trc, ad_a, ad_b, ad_g.
// Header-only, C++14.

#include <string>

namespace VpMeasure
{
	// The source transfer as GLSL, ONE text for every reader (audit 2026-11-28, rule 24): <p>_lin(code) -> relative linear
	// light, <p>_code(linear) -> code, <p>_slope(linear) = d linear / d code; uniforms <p>_trc, <p>_a, <p>_b, <p>_g (the
	// GuardTransferParams mode / a / b / g; CPU mirrors VpMeasure::GuardLinear, AdaptiveDownscale::GuardCode / GuardSlope).
	// The residual guard uses prefix "rs" (its former literal text, unchanged), the grain-domain slope prefix "gd".
	inline std::string TransferGlsl(const std::string& p)
	{
		std::string t = R"GLSL(float P_lin(float c)
{
    c = max(c, 0.0);
    if (P_trc < 0.5)
        return P_a * pow(c + P_b, P_g);
    if (P_trc < 1.5) {
        float e = pow(c, 1.0 / 78.84375);
        // Numerical singularity guard: for valid PQ c in [0, 1], 18.8515625 - 18.6875 * e >= 21/128 = 0.1640625 >> 1e-6;
        // clamping at 1e-6 prevents 0/0 or negative-base pow NaN on WTW/overshoot PQ codes c > 1.0.
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
    }
    float x = (1.0 - P_b) * c + P_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return P_a * pow(max(s, 0.0), P_g);
}
float P_code(float y)
{
    y = max(y, 0.0);
    if (P_trc < 0.5)
        return max(pow(y / P_a, 1.0 / P_g) - P_b, 0.0);
    if (P_trc < 1.5) {
        float v = pow(y * (203.0 / 10000.0), 0.1593017578125);
        return pow((0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v), 78.84375);
    }
    float v = pow(y / P_a, 1.0 / P_g) * 12.0;
    float x = v <= 1.0 ? 0.5 * sqrt(v) : 0.17883277 * log(max(v - 0.28466892, 1e-6)) + 0.55991073;
    return (x - P_b) / max(1.0 - P_b, 1e-6);
}
float P_slope(float y)
{
    float c = max(P_code(y), 1e-3);
    float lo = max(c - 1e-3, 0.0), hi = c + 1e-3;
    return (P_lin(hi) - P_lin(lo)) / (hi - lo);
}
)GLSL";
		std::string out;
		out.reserve(t.size() + 64);
		for (size_t i = 0; i < t.size(); ++i)
		{
			if (t[i] == 'P' && i + 1 < t.size() && t[i + 1] == '_' && (i == 0 || !(std::isalnum(static_cast<unsigned char>(t[i - 1])) || t[i - 1] == '_')))
				out += p;
			else
				out += t[i];
		}
		return out;
	}

	inline const char* MeasureLumaGlsl()
	{
		return R"GLSL(#ifdef AD_HDR
float ad_lin(float c)
{
    c = max(c, 0.0);
    if (ad_trc < 1.5) {
        float e = pow(c, 1.0 / 78.84375);
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
    }
    float x = (1.0 - ad_b) * c + ad_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return ad_a * pow(max(s, 0.0), ad_g);
}
#endif
float ad_luma(ivec2 p)
{
    ivec2 sz = textureSize(src, 0);
    vec3 c = texelFetch(src, clamp(p, ivec2(0), sz - ivec2(1)), 0).rgb;
#ifdef AD_HDR
    c = vec3(ad_lin(c.r), ad_lin(c.g), ad_lin(c.b));
#endif
    float y = dot(c, AD_KW);
    if (linear_in > 0.5)
        y = sign(y) * pow(abs(y), 1.0 / 2.2);
    return y * 255.0;
}
)GLSL";
	}
}
