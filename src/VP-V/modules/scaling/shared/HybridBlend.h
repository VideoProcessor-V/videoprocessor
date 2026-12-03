// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CF-2 B1 (refs/123 v2 N1.2): THE hybrid blend law, written once for both placements (B1: the end placement in
// scaling/output/AdaptiveDownscale's upscale form; B2: scaling/route_4k). Header-only, C++14, no libplacebo.
//
//   out = sharp + (1 - w) (alias_safe - sharp)            on luma; the sharp branch's chroma stays
//   eg  = 1 - (1 - e) (1 - g)                             Owner-confirmed H4 polarity (clean edges lean sharp; grain lean only)
//   w   = clamp(w_base x eg, 0, 1) x motion_term
//
//   sharp       libplacebo's main scaler output (the POST_KERNEL picture; a LUMA prescaler there = the CNN evaluation arm)
//   alias_safe  ScalerPass from the PRE_KERNEL source picture (the faithful branch)
//   w_base      the setting x the bitrate term (AdaptiveDownscale::BitrateScale of the shared quality reading)
//   e           the edge ramp (edge_lo .. edge_hi) at the output pixel's source position
//   g           the grain scale (map or scalar)
//   motion_term the motion map's factor; motion_floor when the vectors are absent or invalid (N1.4: the alias-safe lean)
//
// The motion term multiplies AFTER the clamp (today's order: motion on / off never moves an in-range weight). No clamp of the
// output: codes below black and above white (BTB / WTW) pass exactly as the branches give them. WeightGlsl() is the same law
// for the shaders; the CPU functions below are its mirror (tests, the M1 harness model).

#include <VP-V/core/Ramp.h>   // RampMath::Clamp01: the shared clamp (U25)

#include <cmath>

namespace HybridBlend
{
	struct Terms
	{
		float wBase = 1.0f;   // the setting x the bitrate term
		float edge = 0.0f;    // e, the edge ramp 0..1 (edge_term = 1 - e)
		float grain = 1.0f;   // g, the grain term
		float motion = 1.0f;  // the motion term (MotionTerm)
	};

	// Fail-safe unit-range clamp: non-finite values (NaN, +/-Inf) map to 0 (alias-safe / off).
	inline float SanitizeUnit(float x)
	{
		return std::isfinite(x) ? RampMath::Clamp01(x) : 0.0f;
	}

	inline float EdgeTerm(float e)
	{
		return std::isfinite(e) ? 1.0f - RampMath::Clamp01(e) : 0.0f;
	}

	// Valid vectors: the map's factor; absent / invalid (no estimate, resync, a drop): the floor (the alias-safe lean).
	// motionStrength (0..1): continuum blend from standard unadapted blend (0 -> 1) to full motion factor (1 -> raw).
	inline float MotionTerm(bool vectorsValid, float mapFactor, float motionFloor, float motionStrength = 1.0f)
	{
		const float raw = SanitizeUnit(vectorsValid ? mapFactor : motionFloor);
		const float s = SanitizeUnit(motionStrength);
		return 1.0f - s * (1.0f - raw);
	}

	inline float Weight(const Terms& t)
	{
		const float ec = SanitizeUnit(t.edge);
		const float gc = SanitizeUnit(t.grain);
		const float eg = 1.0f - (1.0f - ec) * (1.0f - gc);
		return SanitizeUnit(t.wBase * eg) * SanitizeUnit(t.motion);
	}

	// One channel's luma form: the sharp value plus (1 - w) times the luma difference.
	inline float BlendLuma(float sharpY, float safeY, float w)
	{
		return sharpY + (1.0f - w) * (safeY - sharpY);
	}

	// The RGB form the shader writes: every channel moves by the same luma difference (kw = the source's luma weights).
	inline void BlendRgb(const float sharp[3], const float safe[3], const float kw[3], float w, float out[3])
	{
		const float ys = sharp[0] * kw[0] + sharp[1] * kw[1] + sharp[2] * kw[2];
		const float yf = safe[0] * kw[0] + safe[1] * kw[1] + safe[2] * kw[2];
		const float d = (1.0f - w) * (yf - ys);
		for (int c = 0; c < 3; ++c)
			out[c] = sharp[c] + d;
	}

	// The law as GLSL (one function, the same order as Weight).
	inline const char* WeightGlsl()
	{
		return "float hb_weight(float w_base, float e, float g, float m)\n"
			"{\n"
			"    float ec = clamp(e, 0.0, 1.0);\n"
			"    float gc = clamp(g, 0.0, 1.0);\n"
			"    float eg = 1.0 - (1.0 - ec) * (1.0 - gc);\n"
			"    return clamp(w_base * eg, 0.0, 1.0) * clamp(m, 0.0, 1.0);\n"
			"}\n";
	}

	// Shared edge ramp (U25: delegates to RampMath::Smoothstep on CPU; exact Hermite cubic in GLSL).
	// Returns e in [0, 1] for gradient magnitude `grad` across [edgeLo, edgeHi]; non-finite maps to 1 (alias-safe).
	inline float EdgeRamp(float grad, float edgeLo, float edgeHi)
	{
		if (!std::isfinite(grad) || !std::isfinite(edgeLo) || !std::isfinite(edgeHi))
			return 1.0f;
		return RampMath::Smoothstep(edgeLo, edgeHi, grad);
	}

	inline const char* EdgeRampGlsl()
	{
		return R"GLSL(
float hb_edge_ramp(float grad, float edge_lo, float edge_hi)
{
    if ((floatBitsToUint(grad) & 0x7fffffffu) >= 0x7f800000u)
        return 1.0;
    if (!(edge_hi > edge_lo))
        return grad < edge_lo ? 0.0 : 1.0;
    float t = clamp((grad - edge_lo) / (edge_hi - edge_lo), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
)GLSL";
	}

	// Shared P10g block variance -> grain blend term g in [grainFloor, 1].
	// Non-finite or negative variance maps fail-closed to grainFloor (alias-safe).
	inline float GrainBlockTerm(float nb, float grainLo, float grainHi, float grainFloor, float energyScale)
	{
		const float fl = SanitizeUnit(grainFloor);
		if (!std::isfinite(nb) || nb < 0.0f || !std::isfinite(energyScale) || energyScale < 0.0f)
			return fl;
		const float energy = std::sqrt(nb) * energyScale;
		const float r = EdgeRamp(energy, grainLo, grainHi);
		return fl + (1.0f - fl) * (1.0f - r);
	}

	inline const char* GrainBlockGlsl()
	{
		return R"GLSL(
float hb_grain_block(float nb, float grain_lo, float grain_hi, float grain_floor, float energy_scale)
{
    if ((floatBitsToUint(nb) & 0x7fffffffu) >= 0x7f800000u || nb < 0.0)
        return grain_floor;
    float energy = sqrt(max(nb, 0.0)) * energy_scale;
    float r = hb_edge_ramp(energy, grain_lo, grain_hi);
    return mix(grain_floor, 1.0, 1.0 - r);
}
)GLSL";
	}

	// H1: d(reference gamma-2.2 code) / d(source code) at a pixel whose hooked-picture luma is `hookedLuma`.
	// mode: 0 = gamma22 source codes (slope = 1); 1 = linear light (decode code via inverse transfer);
	//       2 = coded non-2.2 transfer (PQ, HLG, BT.1886 — hookedLuma is the source code directly).
	inline double GrainTransferLin(float trcMode, float a, float b, float g, double c)
	{
		c = c > 0.0 ? c : 0.0;
		if (trcMode < 0.5f)
			return static_cast<double>(a) * std::pow(c + static_cast<double>(b), static_cast<double>(g));
		if (trcMode < 1.5f)
		{
			const double e = std::pow(c, 1.0 / 78.84375);
			const double n = (e > 0.8359375 ? e - 0.8359375 : 0.0) / ((18.8515625 - 18.6875 * e) > 1e-6 ? (18.8515625 - 18.6875 * e) : 1e-6);
			return std::pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
		}
		const double x = (1.0 - static_cast<double>(b)) * c + static_cast<double>(b);
		const double s = (x <= 0.5 ? 4.0 * x * x : std::exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
		return static_cast<double>(a) * std::pow(s > 0.0 ? s : 0.0, static_cast<double>(g));
	}

	inline double GrainTransferCode(float trcMode, float a, float b, float g, double y)
	{
		y = y > 0.0 ? y : 0.0;
		if (trcMode < 0.5f)
		{
			const double v = std::pow(y / (a > 1e-6f ? static_cast<double>(a) : 1e-6), 1.0 / (g > 1e-6f ? static_cast<double>(g) : 2.2)) - static_cast<double>(b);
			return v > 0.0 ? v : 0.0;
		}
		if (trcMode < 1.5f)
		{
			const double v = std::pow(y * (203.0 / 10000.0), 0.1593017578125);
			return std::pow((0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v), 78.84375);
		}
		const double v = std::pow(y / (a > 1e-6f ? static_cast<double>(a) : 1e-6), 1.0 / (g > 1e-6f ? static_cast<double>(g) : 1.2)) * 12.0;
		const double x = v <= 1.0 ? 0.5 * std::sqrt(v) : 0.17883277 * std::log(v - 0.28466892 > 1e-6 ? v - 0.28466892 : 1e-6) + 0.55991073;
		const double denom = (1.0 - static_cast<double>(b)) > 1e-6 ? (1.0 - static_cast<double>(b)) : 1e-6;
		return (x - static_cast<double>(b)) / denom;
	}

	inline float GrainDomainSlope(float mode, float trcMode, float a, float b, float g, double hookedLuma)
	{
		if (mode < 0.5f)
			return 1.0f;
		const double c = (mode < 1.5f) ? GrainTransferCode(trcMode, a, b, g, hookedLuma) : (hookedLuma > 0.0 ? hookedLuma : 0.0);
		const double h = 1.0 / 16384.0;
		const double lo = c > h ? c - h : 0.0;
		const double hi = (c + h) > (lo + h) ? (c + h) : (lo + h);
		const double linHi = GrainTransferLin(trcMode, a, b, g, hi);
		const double linLo = GrainTransferLin(trcMode, a, b, g, lo);
		const double refHi = std::pow(linHi > 0.0 ? linHi : 0.0, 1.0 / 2.2);
		const double refLo = std::pow(linLo > 0.0 ? linLo : 0.0, 1.0 / 2.2);
		const double s = (refHi - refLo) / (hi - lo);
		if (!std::isfinite(s))
			return 1.0f;
		const double clamped = s < (1.0 / 16.0) ? (1.0 / 16.0) : (s > 16.0 ? 16.0 : s);
		return static_cast<float>(clamped);
	}

	inline const char* GrainDomainGlsl()
	{
		return R"GLSL(
float gd_lin(float c)
{
    c = max(c, 0.0);
    if (gd_trc < 0.5)
        return gd_a * pow(c + gd_b, gd_g);
    if (gd_trc < 1.5) {
        float e = pow(c, 1.0 / 78.84375);
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
    }
    float x = (1.0 - gd_b) * c + gd_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return gd_a * pow(max(s, 0.0), gd_g);
}
float gd_code(float y)
{
    y = max(y, 0.0);
    if (gd_trc < 0.5)
        return max(pow(y / max(gd_a, 1e-6), 1.0 / (gd_g > 1e-6 ? gd_g : 2.2)) - gd_b, 0.0);
    if (gd_trc < 1.5) {
        float v = pow(y * (203.0 / 10000.0), 0.1593017578125);
        return pow((0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v), 78.84375);
    }
    float v = pow(y / max(gd_a, 1e-6), 1.0 / (gd_g > 1e-6 ? gd_g : 1.2)) * 12.0;
    float x = v <= 1.0 ? 0.5 * sqrt(v) : 0.17883277 * log(max(v - 0.28466892, 1e-6)) + 0.55991073;
    return (x - gd_b) / max(1.0 - gd_b, 1e-6);
}
float hb_grain_slope(float hooked_luma)
{
    if (gd_mode < 0.5)
        return 1.0;
    float c = (gd_mode < 1.5) ? gd_code(hooked_luma) : max(hooked_luma, 0.0);
    const float h = 1.0 / 16384.0;
    float lo = max(c - h, 0.0);
    float hi = max(c + h, lo + h);
    float s = (pow(max(gd_lin(hi), 0.0), 1.0 / 2.2) - pow(max(gd_lin(lo), 0.0), 1.0 / 2.2)) / (hi - lo);
    if ((floatBitsToUint(s) & 0x7fffffffu) >= 0x7f800000u)
        s = 1.0;
    return clamp(s, 1.0 / 16.0, 16.0);
}
)GLSL";
	}
}
